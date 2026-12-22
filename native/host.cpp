#include "model.h"
#include "edge.h"
#include "reports.h"
#include <objbase.h>
#include <roapi.h>
#include <shellapi.h>
#include <gdiplus.h>
#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "runtimeobject.lib")
#pragma comment(lib, "gdiplus.lib")

namespace {
#ifdef GLANCE_BENCH
constexpr wchar_t className[] = L"Glance.Benchmark.Panel";
#else
constexpr wchar_t className[] = L"Glance.Native.Panel";
#endif
constexpr UINT trayMessage = WM_APP + 41, readyMessage = WM_APP + 42, controlMessage = WM_APP + 43;
constexpr UINT_PTR pointerTimer = 0x4731, refreshTimer = 0x4732, inboxTimer = 0x4733;
enum Command { Show = 1, Hide, Quit, Settings, Demo };

// The worker is created only by the first real read. Its mailbox owns all data:
// notifications carry no pointers, so a late post cannot leak or revive a window.
class Reader {
    std::mutex mutex;
    std::condition_variable wake;
    std::thread worker;
    bool closing = false, pending = false, progress = false;
    uint64_t epoch = 0;
    std::optional<Snapshot> result;

    void run(HWND target) {
        const HRESULT apartment = RoInitialize(RO_INIT_MULTITHREADED);
        std::unique_ptr<Observer> observer;
        std::unique_lock<std::mutex> lock(mutex);
        while (true) {
            wake.wait(lock, [&] { return pending || closing; });
            if (closing) break;
            pending = false;
            const auto generation = epoch;
            const bool includeProgress = progress;
            lock.unlock();
            Snapshot next;
            try {
                if (FAILED(apartment)) next.error = true;
                else {
                    if (!observer) observer = std::make_unique<Observer>();
                    next = observer->read(includeProgress);
                }
            } catch (...) {
                observer.reset();
                next.error = true;
                next.notice = L"无法读取本机会话";
            }
            lock.lock();
            if (!closing && generation == epoch) {
                result = std::move(next);
                PostMessageW(target, readyMessage, 0, 0);
            }
        }
        lock.unlock();
        observer.reset();
        if (SUCCEEDED(apartment)) RoUninitialize();
    }
public:
    void request(HWND target, bool includeProgress) {
        std::lock_guard<std::mutex> lock(mutex);
        if (closing) return;
        if (!worker.joinable()) worker = std::thread(&Reader::run, this, target);
        progress = includeProgress;
        pending = true;
        wake.notify_one();
    }
    void cancel(bool stop = false) {
        std::lock_guard<std::mutex> lock(mutex);
        ++epoch;
        pending = false;
        result.reset();
        if (stop) { closing = true; wake.notify_one(); }
    }
    bool take(Snapshot& out) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!result) return false;
        out = std::move(*result);
        result.reset();
        return true;
    }
    ~Reader() {
        cancel(true);
        if (worker.joinable()) worker.join();
    }
};

HICON makeIcon() {
    using namespace Gdiplus;
    Bitmap bmp(32, 32, PixelFormat32bppARGB);
    Graphics g(&bmp);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    SolidBrush blue(Color(255, 0, 122, 255));
    GraphicsPath shape;
    shape.AddArc(1, 1, 16, 16, 180, 90);
    shape.AddArc(15, 1, 16, 16, 270, 90);
    shape.AddArc(15, 15, 16, 16, 0, 90);
    shape.AddArc(1, 15, 16, 16, 90, 90);
    shape.CloseFigure();
    g.FillPath(&blue, &shape);
    Pen pen(Color(255, 255, 255, 255), 3.4f);
    pen.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
    g.DrawLine(&pen, 9, 13, 9, 19);
    g.DrawLine(&pen, 16, 7, 16, 25);
    g.DrawLine(&pen, 23, 10, 23, 22);
    HICON icon = nullptr;
    bmp.GetHICON(&icon);
    return icon;
}

bool pressed() {
    return GetAsyncKeyState(VK_LBUTTON) < 0 || GetAsyncKeyState(VK_RBUTTON) < 0 ||
           GetAsyncKeyState(VK_MBUTTON) < 0;
}

struct Host {
    App a;
    Reader reader;
    Inbox inbox;
    bool inboxPending = false;
    NOTIFYICONDATAW tray{};
    const UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    glance::edge::Dwell dwell;
    POINT anchor{}, previous{};
    RECT bounds{};
    int width = 348, height = 350;
    bool visible = false, initialized = false, placing = false, menu = false;
    bool havePoint = false, down = false, lastProgress = false, lastLeft = false, lastEdge = true;
    ULONGLONG awaySince = 0;

    void addTray() {
        tray.cbSize = sizeof(tray);
        tray.hWnd = a.hwnd;
        tray.uID = 1;
        tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
        tray.uCallbackMessage = trayMessage;
        if (!tray.hIcon) tray.hIcon = makeIcon();
        wcscpy_s(tray.szTip, L"Glance");
        if (Shell_NotifyIconW(NIM_ADD, &tray)) {
            tray.uVersion = NOTIFYICON_VERSION_4;
            Shell_NotifyIconW(NIM_SETVERSION, &tray);
        }
    }

    void timers() {
        KillTimer(a.hwnd, pointerTimer);
        KillTimer(a.hwnd, refreshTimer);
        if (visible && !a.demo) SetTimer(a.hwnd, refreshTimer, 2000, nullptr);
        if (visible ? !a.pinned : a.edge)
            SetTimer(a.hwnd, pointerTimer, visible ? 45 : 120, nullptr);
    }

    // Keep the monitor chosen at invocation. Crossing a DPI boundary can
    // synchronously issue WM_DPICHANGED during SetWindowPos.
    void place() {
        if (placing || !visible) return;
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoW(MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST), &info)) return;
        const auto& work = info.rcWork;
        placing = true;
        for (int i = 0; i < 2; ++i) {
            int dpi = a.dpi;
            int w = std::min<int>(work.right - work.left, MulDiv(width, dpi, 96));
            int h = std::min<int>(work.bottom - work.top, MulDiv(height, dpi, 96));
            int gap = MulDiv(12, dpi, 96);
            int x = std::clamp<int>(a.left ? work.left + gap : work.right - gap - w,
                                    work.left, work.right - w);
            int y = work.top + (work.bottom - work.top - h) / 2;
#ifdef GLANCE_BENCH
            x=GetSystemMetrics(SM_XVIRTUALSCREEN)-w-64;
#endif
            RECT current{};
            if (!GetWindowRect(a.hwnd, &current) || x != current.left || y != current.top ||
                x+w != current.right || y+h != current.bottom)
                SetWindowPos(a.hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
            if (dpi == a.dpi) break;
        }
        placing = false;
    }

    void show(bool pin) {
        if (visible) { pinPanel(a, pin); return; }
        if (!GetCursorPos(&anchor)) return;
        visible = true;
        a.pinned = pin;
        a.cached = !a.demo && !a.data.cards.empty();
        if (!a.demo) inbox.merge(a.data);
        down = pressed();
        awaySince = 0;
        place();
        shownUI(a);
        requestData(a);
        // A launcher can specify SW_HIDE in STARTUPINFO. Ignore that one-time
        // show hint when the user explicitly reveals a tray-started panel.
        SetWindowPos(a.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        timers();
    }

    void hide() {
        if (!visible) return;
        visible = false;
        a.pinned = false;
        reader.cancel();
        KillTimer(a.hwnd, inboxTimer);
        inboxPending = false;
        ShowWindow(a.hwnd, SW_HIDE);
        hiddenUI(a);
        // Keep only the small snapshot for immediate display on re-open.
        // The next read replaces it and clears the "updating" indicator.
        dwell.requireExit();
        havePoint = false;
        timers();
    }

    void poll() {
        if (menu || (visible ? a.pinned : !a.edge)) return;
        POINT p{};
        if (!GetCursorPos(&p)) return;
        if (!visible) {
            // Resting cursor: one position read. No screen enumeration, heap
            // allocation, button checks or data requests on this path.
            if (havePoint && p.x == previous.x && p.y == previous.y && !dwell.pending()) return;
            previous = p;
            havePoint = true;
            if (!glance::edge::inside(p, bounds)) {
                MONITORINFO info{};
                info.cbSize = sizeof(info);
                if (!GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONULL), &info)) return;
                bounds = info.rcMonitor;
            }
            const bool nearEdge = glance::edge::distance(p, bounds, a.left) < 3;
            if (dwell.update(p, bounds, a.left, nearEdge && pressed(), GetTickCount64())) show(false);
            return;
        }
        RECT box{};
        if (!GetWindowRect(a.hwnd, &box)) return;
        const bool mouseDown = pressed();
        if (mouseDown && !down && !glance::edge::inside(p, box) && !GetCapture()) {
            hide();
            return;
        }
        down = mouseDown;
        if (down || GetCapture() || glance::edge::inReach(p, box, anchor, a.left, MulDiv(10, a.dpi, 96))) {
            awaySince = 0;
            return;
        }
        auto now = GetTickCount64();
        if (!awaySince) awaySince = now;
        else if (now - awaySince >= 450) hide();
    }

    void command(UINT cmd) {
        switch (cmd) {
        case Show: show(true); break;
        case Hide: hide(); break;
        case Settings: show(true); openSettings(a); break;
        case Demo:
            hide();  // cancel cached UI and outstanding reads before switching sources
            a.demo = !a.demo;
            a.data = {};
            show(true);
            break;
        case Quit:
            hide();  // flush any pending settings before the timer disappears
            DestroyWindow(a.hwnd);
            break;
        }
    }
    void popup() {
        if (menu) return;
        HMENU pop = CreatePopupMenu();
        if (!pop) return;
        menu = true;
        awaySince = 0;
        POINT p{};
        GetCursorPos(&p);
        AppendMenuW(pop, MF_STRING, a.pinned ? Hide : Show, a.pinned ? L"收起 Glance" : L"显示并固定 Glance");
        AppendMenuW(pop, MF_STRING, Settings, L"外观设置…");
        AppendMenuW(pop, MF_STRING | (a.demo ? MF_CHECKED : 0), Demo, L"示例数据");
        AppendMenuW(pop, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(pop, MF_STRING, Quit, L"退出 Glance");
        // The tray menu needs a foreground owner to dismiss on outside clicks.
        HWND prior = GetForegroundWindow();
        SetForegroundWindow(a.hwnd);
        UINT chosen = TrackPopupMenuEx(pop, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON |
                                       TPM_RIGHTALIGN | TPM_BOTTOMALIGN, p.x, p.y, a.hwnd, nullptr);
        DestroyMenu(pop);
        if (prior && GetForegroundWindow() == a.hwnd) SetForegroundWindow(prior);
        menu = false;
        if (!initialized) return;
        PostMessageW(a.hwnd, WM_NULL, 0, 0);
        command(chosen);
    }
};

Host* running = nullptr;
bool owns(const App& a) { return running && &running->a == &a; }

LRESULT CALLBACK procedure(HWND window, UINT msg, WPARAM w, LPARAM l) {
    auto& h = *running;
    App& a = h.a;
    if (msg == WM_NCCREATE) a.hwnd = window;
    LRESULT answer = 0;
    if (h.initialized && handleUI(a, msg, w, l, answer)) return answer;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_DESTROY) {
        h.initialized = false;
        h.reader.cancel(true);
        Shell_NotifyIconW(NIM_DELETE, &h.tray);
        if (h.tray.hIcon) DestroyIcon(h.tray.hIcon);
        PostQuitMessage(0);
        return 0;
    }
    if (!h.initialized) return DefWindowProcW(window, msg, w, l);
    if (h.taskbarCreated && msg == h.taskbarCreated) { h.addTray(); return 0; }
    switch (msg) {
    case WM_COPYDATA: {
        const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(l);
        if (!data || data->dwData != 0x474C4E43 || !data->lpData || !data->cbData || data->cbData > 4096)
            return FALSE;
        try {
            Card card;
            if (!parseReport(static_cast<const char*>(data->lpData), data->cbData, card)) return FALSE;
            h.inbox.accept(std::move(card));
            if (h.visible && !a.demo && !h.inboxPending)
                h.inboxPending = SetTimer(window, inboxTimer, 60, nullptr) != 0;
            return TRUE;
        } catch (...) { return FALSE; }
    }
    case WM_CLOSE: h.hide(); return 0;
    case controlMessage: h.command(static_cast<UINT>(w)); return 0;
    case trayMessage:
        switch (LOWORD(l)) {
        case NIN_SELECT: case NIN_KEYSELECT:
            if (a.pinned) h.hide(); else h.show(true);
            break;
        case WM_CONTEXTMENU: h.popup(); break;
        }
        return 0;
    case WM_TIMER:
        if (w == inboxTimer) {
            KillTimer(window, inboxTimer);
            h.inboxPending = false;
            if (h.visible && !a.demo) { h.inbox.merge(a.data); refreshUI(a); }
        }
        if (w == pointerTimer) h.poll();
        if (w == refreshTimer && h.visible && !a.demo) requestData(a);
        return 0;
    case readyMessage:
        if (h.visible && !a.demo && h.reader.take(a.data)) {
            a.cached = false;
            h.inbox.merge(a.data);
            refreshUI(a);
        }
        return 0;
    case WM_DPICHANGED:
        a.dpi = LOWORD(w);
        if (!h.placing && h.visible) { h.place(); refreshUI(a); }
        return 0;
    case WM_DISPLAYCHANGE: case WM_SETTINGCHANGE: case WM_THEMECHANGED:
        h.bounds = {};
        h.havePoint = false;
        a.material = applyMaterial(window, a.theme);
        if (h.visible) { h.place(); refreshUI(a); }
        return 0;
    }
    return DefWindowProcW(window, msg, w, l);
}

int mainLoop(HINSTANCE module, const std::vector<std::wstring>& args) {
    auto flag = [&](const wchar_t* s) { return std::find(args.begin(), args.end(), s) != args.end(); };
    const UINT control = flag(L"--quit") ? Quit : flag(L"--hide") ? Hide : flag(L"--show") ? Show : 0;
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\Glance.Native.Panel");
    if (!mutex) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS || control) {
        if (HWND target = FindWindowW(className, nullptr); target && (control || !flag(L"--tray")))
            PostMessageW(target, controlMessage, control ? control : Show, 0);
        CloseHandle(mutex);
        return 0;
    }
    Host host;
    running = &host;
    auto& a = host.a;
    loadOptions(a);
    host.lastProgress = a.progress;
    host.lastEdge = a.edge;
    host.lastLeft = a.left;
    WNDCLASSW wc{};
    wc.lpfnWndProc = procedure;
    wc.hInstance = module;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = className;
    if (!RegisterClassW(&wc) || !CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
            className, L"Glance", WS_POPUP, 0, 0, 348, 350, nullptr, nullptr, module, nullptr)) {
        CloseHandle(mutex);
        return 2;
    }
    a.dpi = static_cast<int>(GetDpiForWindow(a.hwnd));
    a.material = applyMaterial(a.hwnd, a.theme);
    host.initialized = true;
    host.addTray();
    if (flag(L"--tray")) host.timers(); else host.show(true);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    running = nullptr;
    CloseHandle(mutex);
    return static_cast<int>(message.wParam);
}
} // namespace

void resizePanel(App& a, int widthDip, int heightDip) {
    if (!owns(a)) return;
    running->width = widthDip;
    running->height = heightDip;
    running->place();
}
void hidePanel(App& a) { if (owns(a)) running->hide(); }
void pinPanel(App& a, bool pin) {
    if (a.pinned == pin) return;
    a.pinned = pin;
    if (!owns(a)) return;
    running->awaySince = 0;
    running->down = pressed();
    running->timers();
    refreshUI(a);
}
void requestData(App& a) {
    if (!owns(a) || !running->visible) return;
    if (a.demo) {
        if (a.data.cards.empty()) a.data = sampleData();
        refreshUI(a);
    } else running->reader.request(a.hwnd, a.progress);
}
void optionsChanged(App& a) {
    if (!owns(a)) return;
    auto& h = *running;
    saveOptions(a);
    if (a.left != h.lastLeft || a.edge != h.lastEdge) {
        h.lastLeft = a.left;
        h.lastEdge = a.edge;
        h.havePoint = false;
        h.dwell.requireExit();
        h.timers();
        h.place();
    }
    if (a.progress != h.lastProgress) {
        h.lastProgress = a.progress;
        if (!a.demo && h.visible) {
            h.reader.cancel();
            a.cached = false;
            a.data = {};
            refreshUI(a);
            requestData(a);
        }
    }
}

int WINAPI wWinMain(HINSTANCE module, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int argc = 0;
    auto argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;
    std::vector<std::wstring> args(argv, argv + argc);
    LocalFree(argv);
    if (args.size() == 2 && args[1] == L"--mcp") {
        const HRESULT init = RoInitialize(RO_INIT_SINGLETHREADED);
        if (FAILED(init)) return 1;
        int code = reportLoop();
        RoUninitialize();
        return code;
    }
    Gdiplus::GdiplusStartupInput startup;
    ULONG_PTR token = 0;
    if (Gdiplus::GdiplusStartup(&token, &startup, nullptr) != Gdiplus::Ok) return 1;
    // Shell integrations run on the UI apartment. Session I/O uses its own MTA.
    const HRESULT apartment = RoInitialize(RO_INIT_SINGLETHREADED);
    int code = diagnosticMode(args);
    if (code < 0) code = mainLoop(module, args);
    if (SUCCEEDED(apartment)) RoUninitialize();
    Gdiplus::GdiplusShutdown(token);
    return code;
}

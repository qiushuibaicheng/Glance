// Build as a console app with ui.obj, material.obj and observer.obj, NOT host.obj.
// The host's benchmark path locates the actual HWND beyond the virtual desktop.
#define GLANCE_BENCH
#include "../native/host.cpp"
#include <psapi.h>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#pragma comment(lib, "psapi.lib")

namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Ms = std::chrono::duration<double, std::milli>;
constexpr int sessions = 48;
constexpr double MiB = 1024.0 * 1024.0;

void check(bool ok, const char* error) {
    if (!ok) throw std::runtime_error(error);
}

struct Fixture {
    fs::path root;
    Fixture() {
        root = fs::temp_directory_path() / (L"Glance-test-" + std::to_wstring(GetCurrentProcessId()) +
                                            L"-" + std::to_wstring(GetTickCount64()));
        check(fs::create_directory(root), "temporary directory unavailable");
    }
    ~Fixture() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    void prepare() const {
        // Never construct a host/observer until the process-local override succeeds.
        check(SetEnvironmentVariableW(L"CODEX_HOME", root.c_str()) != 0, "isolation failed");
        wchar_t verify[32768]{};
        const auto n = GetEnvironmentVariableW(L"CODEX_HOME", verify, 32768);
        check(n > 0 && n < 32768 && root == verify, "CODEX_HOME verification failed");
        SYSTEMTIME local{}, utc{};
        GetLocalTime(&local);
        GetSystemTime(&utc);
        char bucket[32], stamp[40];
        sprintf_s(bucket, "%04d/%02d/%02d", local.wYear, local.wMonth, local.wDay);
        sprintf_s(stamp, "%04d-%02d-%02dT%02d:%02d:%02dZ", utc.wYear, utc.wMonth,
                  utc.wDay, utc.wHour, utc.wMinute, utc.wSecond);
        const auto dir = root / "sessions" / bucket;
        fs::create_directories(dir);
        const std::string prefix = std::string("{\"timestamp\":\"") + stamp + "\",";
        const auto filler = prefix + R"("type":"response_item","payload":{"type":"function_call_output","output":")" +
                            std::string(48 * 1024, 'x') + "\"}}\n";
        std::ofstream index(root / "session_index.jsonl", std::ios::binary);
        uintmax_t bytes = 0;
        for (int i = 0; i < sessions; ++i) {
            const auto id = "sample-" + std::to_string(i);
            index << "{\"id\":\"" << id << "\",\"thread_name\":\"核对测试结果 " << i << "\"}\n";
            auto path = dir / ("rollout-2026-01-01T00-00-00-" + id + ".jsonl");
            std::ofstream file(path, std::ios::binary);
            file << prefix << R"("type":"session_meta","payload":{"cwd":"D:/demo","id":")" << id
                 << R"(","base_instructions":")" << std::string(4096, 'm') << "\"}}\n"
                 << prefix << R"("type":"event_msg","payload":{"type":"task_started","turn_id":"test"}})" << '\n';
            for (int j = 0; j < 19; ++j) file << filler;
            file << prefix << R"("type":"event_msg","payload":{"type":"exec_command_end","turn_id":"test"}})" << '\n';
            file.close();
            check(file.good(), "fixture write failed");
            bytes += fs::file_size(path);
        }
        index.close();
        check(index.good(), "index write failed");
        std::printf("Synthetic input: %d sessions, %.2f MiB\n", sessions, static_cast<double>(bytes) / MiB);
    }
};

unsigned paints = 0, deliveries = 0;
LRESULT CALLBACK measured(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_PAINT) ++paints;
    if (msg == readyMessage) ++deliveries;
    if (msg == running->taskbarCreated || msg == trayMessage || msg == controlMessage) return 0;
    return procedure(hwnd, msg, w, l);
}

// Wait for messages rather than spinning; do not insert a sleep into open times.
template<class Predicate>
void pump(int durationMs, Predicate done) {
    auto end = Clock::now() + std::chrono::milliseconds(durationMs);
    while (!done()) {
        const auto remaining = Ms(end - Clock::now()).count();
        if (remaining <= 0) break;
        MSG msg{};
        if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            check(msg.message != WM_QUIT, "window unexpectedly closed");
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        } else {
            auto wait = MsgWaitForMultipleObjectsEx(0, nullptr, DWORD(remaining) + 1, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            check(wait != WAIT_FAILED, "message wait failed");
        }
    }
}

PROCESS_MEMORY_COUNTERS memory() {
    PROCESS_MEMORY_COUNTERS m{};
    check(GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m) != 0, "memory query failed");
    return m;
}
double cpuMs() {
    FILETIME create{}, exitTime{}, kernel{}, user{};
    check(GetProcessTimes(GetCurrentProcess(), &create, &exitTime, &kernel, &user) != 0, "CPU query failed");
    auto ticks = [](FILETIME t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return static_cast<double>(ticks(kernel) + ticks(user)) / 10000.0;
}
void steady(const char* phase) {
    const unsigned frames = paints, reads = deliveries;
    const auto start = Clock::now();
    const double before = cpuMs();
    pump(6000, [] { return false; });
    const double busy = cpuMs() - before;
    const double wall = Ms(Clock::now() - start).count();
    const auto m = memory();
    std::printf("%s: %.0f ms, CPU %.3f ms (%.3f%% of one logical core), WS %.2f MiB, "
                "peak WS %.2f MiB, snapshots %u, paints %u\n", phase, wall, busy, 100.0 * busy / wall,
                m.WorkingSetSize / MiB, m.PeakWorkingSetSize / MiB, deliveries - reads, paints - frames);
    std::fflush(stdout);
}
double openAndPaint(Host& h, double& initialMs, bool warm) {
    check(!h.visible, "stale visible state");
    const auto start = Clock::now();
    h.show(true);
    UpdateWindow(h.a.hwnd);
    initialMs = Ms(Clock::now() - start).count();
    if (warm) check(h.a.cached && h.a.data.cards.size() == sessions, "missing retained snapshot");
    pump(15000, [&] { return !h.a.cached && (h.a.data.cards.size() == sessions || h.a.data.error); });
    check(!h.a.cached && h.a.data.cards.size() == sessions && !h.a.data.error, "missing refreshed sessions");
    const unsigned before = paints;
    UpdateWindow(h.a.hwnd);
    const double elapsed = Ms(Clock::now() - start).count();
    check(paints > before, "no synchronous paint with data");
    RECT r{};
    check(GetWindowRect(h.a.hwnd, &r) && r.right <= GetSystemMetrics(SM_XVIRTUALSCREEN), "not offscreen");
    check(GetForegroundWindow() != h.a.hwnd, "panel activated");
    for (const auto& c : h.a.data.cards)
        check(c.id.find(L"sample-") == 0 && c.state == L"active", "unexpected fixture");
    return elapsed;
}

void test() {
    Host host;
    running = &host;
    auto& a = host.a;
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = measured;
    wc.lpszClassName = className;
    check(RegisterClassW(&wc) != 0, "class registration failed");
    check(CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, className,
          L"Glance test", WS_POPUP, GetSystemMetrics(SM_XVIRTUALSCREEN) - 4096, 0,
          348, 350, nullptr, nullptr, wc.hInstance, nullptr) != nullptr, "window creation failed");
    try {
        a.dpi = static_cast<int>(GetDpiForWindow(a.hwnd));
        a.material = applyMaterial(a.hwnd, a.theme);
        host.initialized = true;
        host.timers();
        std::printf("Initially hidden: WS %.2f MiB\n", memory().WorkingSetSize / MiB);
        double shellMs = 0;
        const double cold = openAndPaint(host, shellMs, false);
        std::array<double, 6> warm{}, cached{};
        for (size_t i = 0; i < warm.size(); ++i) {
            host.hide();
            warm[i] = openAndPaint(host, cached[i], true);
        }
        std::sort(cached.begin(), cached.end());
        std::sort(warm.begin(), warm.end());
        std::printf("Initial paint: cold shell %.2f ms, cached median (n=6) %.2f ms [%.2f, %.2f]\n",
                    shellMs, (cached[2] + cached[3]) / 2, cached.front(), cached.back());
        std::printf("Refresh until 48 cards painted: cold %.2f ms, warm median (n=6) %.2f ms [%.2f, %.2f]\n",
                    cold, (warm[2] + warm[3]) / 2, warm.front(), warm.back());
        std::fflush(stdout);
        pump(400, [] { return false; }); // let reveal animation finish
        steady("Visible, pinned");
        host.hide();
        const auto reads = deliveries;
        steady("Hidden, edge enabled");
        check(!host.visible && deliveries == reads, "hidden panel woke during test");
    } catch (...) {
        DestroyWindow(a.hwnd);
        running = nullptr;
        throw;
    }
    DestroyWindow(a.hwnd);
    running = nullptr;
}
} // namespace

int main() {
    Gdiplus::GdiplusStartupInput startup;
    ULONG_PTR token = 0;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (Gdiplus::GdiplusStartup(&token, &startup, nullptr) != Gdiplus::Ok) return 1;
    const auto apartment = RoInitialize(RO_INIT_SINGLETHREADED);
    int code = 0;
    try {
        Fixture fixture;
        fixture.prepare();
        test();
    } catch (const std::filesystem::filesystem_error&) {
        std::fprintf(stderr, "Temporary fixture setup failed\n"); code = 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Benchmark failed: %s\n", e.what()); code = 3;
    }
    if (SUCCEEDED(apartment)) RoUninitialize();
    Gdiplus::GdiplusShutdown(token);
    return code;
}

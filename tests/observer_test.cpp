// Standalone synthetic observer tests. Set CODEX_HOME to a freshly created
// temporary directory before constructing any observer, even for --bench.
#include "../native/model.h"
#include <winrt/base.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
namespace fs = std::filesystem;
using namespace std::chrono;
using std::string;
using std::wstring;
constexpr int64_t Day = 86400000;
#define REQUIRE(expr) do { if (!(expr)) throw std::runtime_error("check failed at line " + std::to_string(__LINE__) + ": " #expr); } while (false)

FILETIME shifted(int64_t ms, bool local = false) {
    SYSTEMTIME st{};
    if (local) GetLocalTime(&st); else GetSystemTime(&st);
    if (local) { st.wHour = 12; st.wMinute = st.wSecond = st.wMilliseconds = 0; }
    FILETIME f{};
    REQUIRE(SystemTimeToFileTime(&st, &f));
    ULARGE_INTEGER t{f.dwLowDateTime, f.dwHighDateTime};
    t.QuadPart += ms * 10000;
    return {t.LowPart, t.HighPart};
}
string stamp(int64_t offset = 0) {
    auto f = shifted(offset);
    SYSTEMTIME st{};
    REQUIRE(FileTimeToSystemTime(&f, &st));
    char s[40];
    sprintf_s(s, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", st.wYear, st.wMonth, st.wDay,
              st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return s;
}
string line(const string& type, const string& fields, int64_t offset = 0) {
    return "{\"timestamp\":\"" + stamp(offset) + "\",\"type\":\"" + type + "\",\"payload\":{" + fields + "}}\n";
}
string meta(const string& id, const string& extra = "") {
    return line("session_meta", "\"id\":\"" + id + "\",\"cwd\":\"D:/demo/测试工程\",\"session_id\":\"main\"" + extra);
}
string ev(const string& kind, const string& turn, const string& extra = "", int64_t age = 0) {
    return line("event_msg", "\"type\":\"" + kind + "\",\"turn_id\":\"" + turn + "\"" + extra, age);
}
struct Fixture {
    fs::path root;
    Fixture() {
        root = fs::temp_directory_path() / (L"Glance-模拟-" + std::to_wstring(GetCurrentProcessId()) +
                                            L"-" + std::to_wstring(GetTickCount64()));
        REQUIRE(fs::create_directory(root));
        REQUIRE(SetEnvironmentVariableW(L"CODEX_HOME", root.c_str()));
    }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    fs::path file(const string& id, int days = 0) const {
        SYSTEMTIME d{};
        auto ft = shifted(-days * Day, true);
        REQUIRE(FileTimeToSystemTime(&ft, &d));
        char date[48];
        sprintf_s(date, "%04d/%02d/%02d", d.wYear, d.wMonth, d.wDay);
        auto dir = root / "sessions" / date;
        fs::create_directories(dir);
        return dir / ("rollout-2026-01-01T00-00-00-" + id + ".jsonl");
    }
};
void write(const fs::path& path, const string& bytes, bool append = false) {
    std::ofstream out(path, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
    out << bytes;
    out.close();
    REQUIRE(out.good());
}
void age(const fs::path& path) {
    auto t = shifted(-2 * Day);
    HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(h != INVALID_HANDLE_VALUE);
    const auto ok = SetFileTime(h, nullptr, nullptr, &t);
    CloseHandle(h);
    REQUIRE(ok);
}
Card card(const Snapshot& snapshot, const wstring& id) {
    for (auto& c : snapshot.cards) if (c.id == id) return c;
    throw std::runtime_error("expected a card");
}
void identities() {
    Fixture f;
    Observer observer;
    REQUIRE(observer.read(false).cards.empty());
    const auto index = f.root / "session_index.jsonl";
    write(index, R"({"id":"main","thread_name":"早期标题"})" "\n" R"({"id":"main","thread_name":"核对文档"})" "\n");
    auto main = meta("main") + ev("task_started", "a", R"(,"root_turn_id":"a")");
    write(f.file("main"), main);
    write(f.file("old", 12), meta("old") + ev("task_started", "o"));
    age(f.file("old", 12));
    write(f.file("outside", 31), meta("outside") + ev("task_started", "o"));
    write(f.file("review", 6), meta("review", R"(,"parent_thread_id":"main","agent_path":"/root/review")") + main);
    auto s = observer.read(false);
    REQUIRE(s.cards.size() == 2);
    REQUIRE(card(s, L"main").title == L"核对文档");
    REQUIRE(card(s, L"main").state == L"active");
    auto child = card(s, L"review");
    REQUIRE(child.id == L"review" && child.parentId == L"main" && child.title == L"review");
    REQUIRE(child.state == L"unknown" && child.project == L"测试工程");
    write(f.file("review", 6), ev("task_started", "b") + ev("task_complete", "b", R"(,"error":null)"), true);
    write(f.file("nested"), meta("nested", R"(,"source":{"subagent":{"thread_spawn":{"parent_thread_id":"review"}}})") +
          ev("turn_started", "c") + ev("turn_completed", "c", R"(,"error":{"message":"ignored"})"));
    write(f.file("old", 12), ev("task_started", "new"), true);
    write(index, R"({"id":"main","thread_name":"检查格式"})" "\n", true);
    s = observer.read(false);
    REQUIRE(s.cards.size() == 4 && !s.error);
    REQUIRE(card(s, L"main").title == L"检查格式");
    REQUIRE(card(s, L"review").state == L"replied");
    REQUIRE(card(s, L"nested").parentId == L"review" && card(s, L"nested").state == L"failed");
    REQUIRE(card(s, L"old").state == L"active");
    fs::remove(f.file("old", 12));
    REQUIRE(observer.read(false).cards.size() == 3);
}
void lifecycle() {
    Fixture f;
    const auto path = f.file("a");
    write(path, meta("a") + ev("task_started", "a", "", -181000));
    Observer observer;
    auto get = [&] {return card(observer.read(false), L"a");};
    REQUIRE(get().state == L"stale");
    write(path, ev("exec_command_end", "a"), true);
    REQUIRE(get().state == L"active");
    const auto complete = ev("task_complete", "a", R"(,"last_agent_message":"中文")");
    auto split = complete.find("中") + 1;
    write(path, complete.substr(0, split), true);
    REQUIRE(get().state == L"active");
    write(path, complete.substr(split), true);
    REQUIRE(get().state == L"replied");
    write(path, ev("turn_started", "b") + ev("turn_aborted", "a") +
          ev("task_complete", "b", R"(,"thread_id":"other")"), true);
    REQUIRE(get().state == L"active");
    write(path, ev("turn_aborted", "b") + ev("agent_message", "b"), true);
    REQUIRE(get().state == L"stopped");
    write(path, meta("a") + ev("user_message", "c"));
    REQUIRE(get().state == L"unknown");
}
void excerpts() {
    Fixture f;
    Observer observer;
    const auto path = f.file("p");
    write(path, meta("p") + ev("task_started", "a") +
        ev("item_completed", "a", R"(,"item":{"type":"AgentMessage","phase":"commentary","content":[{"type":"Text","text":"正在核对示例 D:/example/file"}]})") +
        ev("item_completed", "a", R"(,"item":{"type":"Reasoning","phase":"commentary","content":[{"type":"Text","text":"ignored"}]})") +
        ev("item_completed", "a", R"(,"item":{"type":"CommandExecution","command":"ignored"})") +
        ev("agent_message", "a", R"(,"phase":"final_answer","message":"ignored")") +
        ev("agent_message", "a", R"(,"phase":"commentary","message":"提问？")"));
    auto progress = [&](bool opt = true){return card(observer.read(opt), L"p").progress;};
    REQUIRE(progress(false).empty());
    REQUIRE(progress() == L"正在核对示例…");
    write(path, ev("agent_message", "a", R"(,"phase":"commentary","message":"进行中 API_KEY=ignored")"), true);
    REQUIRE(progress() == L"进行中…");
    REQUIRE(progress(false).empty());
    REQUIRE(progress() == L"进行中…");
    write(path, ev("task_started", "b") + ev("agent_message", "a", R"(,"phase":"commentary","message":"旧进度")"), true);
    REQUIRE(progress().empty());
}
void largeLogs() {
    Fixture f;
    auto filler = line("response_item", "\"output\":\"" + string(65000, 'a') + "\"");
    auto log = meta("large") + ev("task_started", "z");
    for (int i = 0; i < 51; ++i) log += filler;
    write(f.file("large"), log + ev("item_completed", "z", R"(,"item":{"type":"FileChange"})"));
    write(f.file("huge"), meta("huge") + ev("task_started", "x") +
             line("response_item", "\"x\":\"" + string(10 * 1024 * 1024, 'x') + "\"") + ev("exec_command_end", "x"));
    Observer observer;
    auto s = observer.read(false);
    REQUIRE(card(s, L"large").state == L"active");
    REQUIRE(card(s, L"large").activity == L"处理了文件变更");
    REQUIRE(card(s, L"huge").state == L"unknown");
    write(f.file("large"), ev("task_complete", "z"), true);
    REQUIRE(card(observer.read(false), L"large").state == L"replied");
}
void bench() {
    Fixture f;
    auto junk = line("response_item", "\"output\":\"" + string(8100, 'a') + "\"");
    string padding;
    for (int i = 0; i < 115; ++i) padding += junk;
    for (int i = 0; i < 4096; ++i) {
        auto id = "entry-" + std::to_string(i);
        auto path = f.file(id, i / 142);
        if (i < 48) write(path, meta(id) + ev("task_started", "work") + padding + ev("exec_command_end", "work"));
        else { write(path, ""); age(path); }
    }
    Observer observer;
    auto read = [&](){
        const auto before = steady_clock::now();
        const auto data = observer.read(false);
        REQUIRE(data.cards.size() == 48);
        REQUIRE(std::all_of(data.cards.begin(), data.cards.end(), [](const Card& c){return c.state==L"active";}));
        return duration<double,std::milli>(steady_clock::now() - before).count();
    };
    const auto cold = read();
    std::vector<double> times;
    for (int i = 0; i < 19; ++i) times.push_back(read());
    std::sort(times.begin(), times.end());
    std::cout << "4096 files, 48 recent, 43 MiB synthetic; first " << cold
              << " ms; median of 19 warm reads " << times[9] << " ms\n";
}
} // namespace

int main(int argc, char** argv) {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        identities(); lifecycle(); excerpts(); largeLogs();
        std::cout << "Observer synthetic tests passed.\n";
        if (argc > 1 && std::string_view(argv[1]) == "--bench") bench();
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    catch (...) { std::cerr << "Unexpected platform error\n"; return 2; }
}

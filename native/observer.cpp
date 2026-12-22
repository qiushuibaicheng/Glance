// The observer only retains card fields, stream offsets and file identities.
// All reads run on the caller's worker thread. No timer, service or watcher.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "model.h"
#include <windows.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cwctype>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

#pragma comment(lib, "windowsapp.lib")

namespace {
using namespace winrt::Windows::Data::Json;
using std::wstring;
using std::wstring_view;
using std::string_view;
using U64 = unsigned long long;
constexpr int64_t Day = 86400000, Quiet = 180000;
constexpr size_t MiB = 1024 * 1024, Block = 128 * 1024, MaxFiles = 4096, MaxCards = 48;

U64 pair32(DWORD hi, DWORD lo) { return (U64(hi) << 32) | lo; }
U64 ticks(FILETIME t) { return pair32(t.dwHighDateTime, t.dwLowDateTime); }
int64_t millis(U64 t) { return static_cast<int64_t>(t / 10000) - 11644473600000LL; }
int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// Accept UTC timestamps with fractions, plus explicit offsets. Never interpret a
// local wall clock as UTC when deriving the age of a card.
int64_t timestamp(wstring_view s, int64_t fallback) {
    if (s.size() < 20 || s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':')
        return fallback;
    auto number = [&](size_t pos, size_t width) -> WORD {
        WORD n = 0;
        for (size_t i = pos; i < pos + width; ++i) {
            if (s[i] < '0' || s[i] > '9') return 65535;
            n = WORD(n * 10 + s[i] - '0');
        }
        return n;
    };
    SYSTEMTIME t{};
    t.wYear = number(0, 4); t.wMonth = number(5, 2); t.wDay = number(8, 2);
    t.wHour = number(11, 2); t.wMinute = number(14, 2); t.wSecond = number(17, 2);
    size_t i = 19;
    if (s[i] == '.') {
        int factor = 100;
        while (++i < s.size() && s[i] >= '0' && s[i] <= '9') {
            t.wMilliseconds += WORD((s[i] - '0') * factor);
            factor /= 10;
        }
    }
    int offset = 0;
    if (i + 6 == s.size() && (s[i] == '+' || s[i] == '-') && s[i + 3] == ':') {
        const int h = number(i + 1, 2), m = number(i + 4, 2);
        if (h > 23 || m > 59) return fallback;
        offset = (h * 60 + m) * (s[i] == '+' ? 1 : -1);
    } else if (i + 1 != s.size() || s[i] != 'Z') return fallback;
    FILETIME ft{};
    return SystemTimeToFileTime(&t, &ft) ? millis(ticks(ft)) - offset * 60000LL : fallback;
}

wstring env(const wchar_t* key) {
    DWORD len = GetEnvironmentVariableW(key, nullptr, 0);
    if (!len) return {};
    wstring value(len, 0);
    const DWORD size = GetEnvironmentVariableW(key, value.data(), len);
    if (!size || size >= len) return {};
    value.resize(size);
    return value;
}
wstring codexHome() {
    auto home = env(L"CODEX_HOME");
    if (!home.empty()) return home;
    const auto profile = env(L"USERPROFILE");
    return profile.empty() ? wstring() : profile + L"\\.codex";
}

struct Stamp {
    U64 size = 0, modified = 0, created = 0, fileId = 0;
    bool same(const Stamp& other) const { return created == other.created && fileId == other.fileId; }
    bool unchanged(const Stamp& other) const {
        return same(other) && size == other.size && modified == other.modified;
    }
};
struct File {
    HANDLE h;
    Stamp stamp;
    explicit File(const wstring& path)
      : h(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (h == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(h, &info) ||
            info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            throw std::runtime_error("unavailable");
        }
        stamp = {pair32(info.nFileSizeHigh, info.nFileSizeLow), ticks(info.ftLastWriteTime),
                 ticks(info.ftCreationTime), pair32(info.nFileIndexHigh, info.nFileIndexLow)};
    }
    ~File() { CloseHandle(h); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    std::string get(U64 offset, size_t count) const {
        if (!count) return {};
        OVERLAPPED at{};
        at.Offset = DWORD(offset);
        at.OffsetHigh = DWORD(offset >> 32);
        std::string s(count, 0);
        DWORD n = 0;
        // h is synchronous. Supplying the offset avoids a separate seek syscall.
        if (!ReadFile(h, s.data(), DWORD(count), &n, &at) || n != count)
            throw std::runtime_error("file changed");
        return s;
    }
};

JsonObject parse(string_view line) {
    if (line.substr(0, 3) == "\xef\xbb\xbf") line.remove_prefix(3);
    JsonObject obj{nullptr};
    JsonObject::TryParse(winrt::to_hstring(line), obj);
    return obj;
}
wstring text(const JsonObject& obj, const wchar_t* key) {
    return obj ? wstring(obj.GetNamedString(key, L"")) : wstring();
}
JsonObject sub(const JsonObject& obj, const wchar_t* key) {
    return obj ? obj.GetNamedObject(key, nullptr) : JsonObject(nullptr);
}
bool idChar(wchar_t ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
}
wstring validId(wstring s) {
    if (s.size() > 96 || !std::all_of(s.begin(), s.end(), idChar)) return {};
    return s;
}
wstring clean(wstring_view s, size_t limit) {
    wstring out;
    bool space = false;
    for (size_t i = 0; i < s.size() && out.size() < limit; ++i) {
        const wchar_t ch = s[i];
        if (ch < 32 || std::iswspace(ch) || (ch >= 0x7f && ch <= 0x9f) ||
            (ch >= 0x200b && ch <= 0x200f) || (ch >= 0x202a && ch <= 0x202e) ||
            (ch >= 0x2060 && ch <= 0x206f) || ch == 0xfeff) { space = !out.empty(); continue; }
        if (space && out.size() + 1 >= limit) break;
        if (space) out += L' ';
        space = false;
        if (IS_HIGH_SURROGATE(ch)) {
            if (i + 1 == s.size() || !IS_LOW_SURROGATE(s[i + 1]) || out.size() + 2 > limit) break;
            out += ch; out += s[++i];
        } else if (!IS_LOW_SURROGATE(ch)) out += ch;
    }
    return out;
}
wstring label(wstring_view s) {
    if (s.find_first_of(L"/\\") != wstring::npos) return {};
    return clean(s, 64);
}
wstring leaf(wstring_view s) {
    while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.remove_suffix(1);
    return label(s.substr(s.find_last_of(L"/\\") + 1));
}

// Only public commentary is eligible. This suppression is deliberately
// conservative and complements the default of no message bodies.
wstring excerpt(const JsonObject& item, bool legacy) {
    auto questions = item.GetNamedArray(L"questions", nullptr);
    auto moderation = sub(item, L"moderation");
    if ((questions && questions.Size()) || (moderation && moderation.GetNamedBoolean(L"moderated", false))
        || text(item, L"delivery") == L"async") return {};
    wstring value;
    if (legacy) value = text(item, L"message");
    else if (auto content = item.GetNamedArray(L"content", nullptr)) {
        for (uint32_t i = 0; i < content.Size(); ++i) {
            const auto v = content.GetAt(i);
            if (v.ValueType() != JsonValueType::Object) continue;
            const auto part = v.GetObject();
            const auto kind = text(part, L"type");
            if (kind == L"Text" || kind == L"text") {
                if (!value.empty()) value += L' ';
                value += text(part, L"text");
            }
        }
    }
    if (value.find_first_of(L"?？") != wstring::npos) return {};
    value = clean(value, 160);
    wstring lower = value;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t ch){ return wchar_t(std::towlower(ch)); });
    size_t cut = lower.find_first_of(L"/\\@");
    if (cut > 1 && cut < lower.size() && lower[cut - 1] == ':') cut -= 2;
    for (auto marker : {L"authorization", L"bearer", L"passw", L"cookie", L"api_key", L"apikey", L"api key",
                        L"api-key", L"secret", L"token", L"密钥", L"密码", L"令牌", L"私钥", L"-----begin",
                        L"sk-", L"ghp_", L"gho_", L"ghu_", L"ghs_", L"ghr_", L"github_pat_", L"akia", L"xoxb-"})
        cut = std::min(cut, lower.find(marker));
    size_t run = 0;
    for (size_t i = 0; i < lower.size(); ++i) {
        run = idChar(lower[i]) ? run + 1 : 0;
        if (run >= 28) { cut = std::min(cut, i + 1 - run); break; }
    }
    auto out = clean(wstring_view(value).substr(0, cut), cut < 120 ? 119 : 120);
    if (!out.empty() && cut < 120) out += L'…';
    return out;
}

struct State {
    Card card;
    Stamp stamp;
    U64 offset = 0;
    wstring turn;
    bool partial = false;
};
void metadata(State& state, const JsonObject& root) {
    auto p = sub(root, L"payload");
    Card& c = state.card;
    // Some child files replay the parent's session_meta. Filename identity
    // remains authoritative. session_id is the group, not the thread.
    if (!p || text(root, L"type") != L"session_meta" || text(p, L"id") != c.id) return;
    c.parentId = validId(text(p, L"parent_thread_id"));
    if (c.parentId.empty())
        c.parentId = validId(text(sub(sub(sub(p, L"source"), L"subagent"), L"thread_spawn"), L"parent_thread_id"));
    c.project = leaf(text(p, L"cwd"));
    if (!c.parentId.empty()) {
        const auto path = text(p, L"agent_path");
        c.title = path.find(L"/root/") == 0 ? leaf(path) : label(text(p, L"agent_nickname"));
    }
}

enum class Kind { Start, End, Failed, Aborted, Activity };
struct Event {
    Kind kind = Kind::Activity;
    int64_t time = 0;
    wstring turn, activity, progress;
};
bool decode(const JsonObject& root, const Card& card, bool progress, int64_t fallback, Event& e) {
    if (text(root, L"type") != L"event_msg") return false;
    const auto p = sub(root, L"payload");
    const auto thread = text(p, L"thread_id");
    if (!thread.empty() && thread != card.id) return false;
    e.turn = validId(text(p, L"turn_id"));
    if (!card.parentId.empty() && !e.turn.empty() && e.turn == text(p, L"root_turn_id")) return false;
    const auto kind = text(p, L"type");
    if (kind == L"task_started" || kind == L"turn_started") e.kind = Kind::Start;
    else if (kind == L"task_complete" || kind == L"turn_complete" || kind == L"turn_completed") {
        const auto err = p.GetNamedValue(L"error", nullptr);
        e.kind = err && err.ValueType() != JsonValueType::Null ? Kind::Failed : Kind::End;
    } else if (kind == L"turn_aborted") e.kind = Kind::Aborted;
    else {
        const auto item = kind == L"item_completed" ? sub(p, L"item") : p;
        const auto type = text(item, L"type");
        if (type == L"AgentMessage" || type == L"agent_message") {
            const bool comment = text(item, L"phase") == L"commentary";
            e.activity = comment ? L"更新了进展" : L"发出了回复";
            if (progress && comment) e.progress = excerpt(item, type == L"agent_message");
        } else if (type == L"UserMessage" || type == L"user_message") e.activity = L"收到了用户消息";
        else if (type == L"CommandExecution" || type == L"exec_command_end") e.activity = L"执行了本地命令";
        else if (type == L"FileChange" || type == L"patch_apply_end") e.activity = L"处理了文件变更";
        else if (type == L"McpToolCall" || type == L"mcp_tool_call_end") e.activity = L"调用了 MCP 工具";
        else if (type == L"SubAgentActivity") e.activity = L"子 Agent 有新动态";
        else if (type == L"Plan") e.activity = L"更新了计划";
        else return false;
    }
    e.time = timestamp(text(root, L"timestamp"), fallback);
    return true;
}
void apply(State& s, const Event& e) {
    if (e.kind != Kind::Start && !e.turn.empty() && !s.turn.empty() && e.turn != s.turn) return;
    Card& c = s.card;
    switch (e.kind) {
    case Kind::Start:
        c.state = L"active"; c.activity = L"本轮已开始"; c.progress.clear(); s.turn = e.turn;
        break;
    case Kind::End: c.state = L"replied"; c.activity = L"本轮结束"; break;
    case Kind::Failed: c.state = L"failed"; c.activity = L"本轮失败"; break;
    case Kind::Aborted: c.state = L"stopped"; c.activity = L"本轮中断"; break;
    case Kind::Activity:
        if (c.state != L"active" && c.state != L"unknown") return;
        c.activity = e.activity;
        if (!e.progress.empty() && (c.state == L"active" || !e.turn.empty())) c.progress = e.progress;
        break;
    }
    if (s.turn.empty()) s.turn = e.turn;
    c.updatedAt = e.time;
}

// Read backwards to the latest start event, then replay sanitized events in
// order. A block can bisect a UTF-8 codepoint. Decode only complete JSONL lines.
void readEvents(const File& f, State& s, bool progress, int64_t now) {
    const U64 end = f.stamp.size;
    const int64_t mtime = millis(f.stamp.modified);
    const U64 budget = now - mtime < Quiet ? 9 * MiB : 2 * MiB;
    const U64 floor = end - s.offset > budget ? end - budget : s.offset;
    U64 at = end;
    bool trailing = true, done = false, skipping = false;
    std::vector<Event> events;
    std::string carry;
    while (at > floor && !done) {
        const size_t n = size_t(std::min<U64>(Block, at - floor));
        at -= n;
        auto bytes = f.get(at, n);
        bytes += carry;
        string_view part(bytes);
        if (trailing || skipping) {
            const size_t last = part.rfind('\n');
            if (last == string_view::npos) continue;
            if (trailing) s.offset = at + last + 1;
            part = part.substr(0, last);
            trailing = skipping = false;
        }
        while (!part.empty()) {
            const size_t pos = part.rfind('\n');
            if (pos == string_view::npos && at > floor) break;
            if (pos == string_view::npos && floor > 0 && end - floor == budget) {
                s.partial = true;
                break; // the bounded window does not include this record's start
            }
            auto line = part.substr(pos == string_view::npos ? 0 : pos + 1);
            part = pos == string_view::npos ? string_view{} : part.substr(0, pos);
            // Reject response bodies, tools, and context before allocating UTF-16
            // or a JSON object. The actual type and thread are checked in decode.
            if (line.find("\"event_msg\"") == string_view::npos && line.find("\\u") == string_view::npos) continue;
            try {
                const auto root = parse(line);
                if (!root) { s.partial = true; continue; }
                Event event;
                if (!decode(root, s.card, progress, mtime, event)) continue;
                done = event.kind == Kind::Start;
                events.push_back(std::move(event));
                if (events.size() >= 4096) { s.partial = true; done = true; }
                if (done) break;
            } catch (const winrt::hresult_error&) { s.partial = true; }
        }
        if (part.size() > MiB) {
            s.partial = true;
            skipping = true;
            carry.clear();
        } else carry.assign(part);
    }
    for (auto it = events.rbegin(); it != events.rend(); ++it) apply(s, *it);
}

void refresh(State& s, const File& f, const wstring& id, bool progress, int64_t now) {
    if (!s.card.id.empty() && s.stamp.unchanged(f.stamp)) return;
    if (s.card.id.empty() || !s.stamp.same(f.stamp) || s.stamp.size >= f.stamp.size ||
        f.stamp.size - s.offset > 9 * MiB) {
        s = {};
        s.card.id = id; s.card.state = L"unknown";
        s.card.activity = L"未发现可识别的事件";
        s.card.updatedAt = millis(f.stamp.modified);
    }
    if (!s.offset) {
        auto header = f.get(0, size_t(std::min<U64>(f.stamp.size, 8192)));
        if (header.find('\n') == std::string::npos && header.size() < f.stamp.size)
            header += f.get(header.size(), size_t(std::min<U64>(f.stamp.size, 2 * Block)) - header.size());
        const auto lineEnd = header.find('\n');
        if (lineEnd != std::string::npos) {
            try { metadata(s, parse(string_view(header).substr(0, lineEnd))); }
            catch (const winrt::hresult_error&) { s.partial = true; }
        } else if (header.size() >= 2 * Block) s.partial = true;
    }
    readEvents(f, s, progress, now);
    s.stamp = f.stamp;
}

struct Candidate { wstring path, id; U64 modified, size, created; };
struct Listing {
    std::vector<Candidate> files;
    bool capped = false, missing = false;
};
struct FindHandle {
    HANDLE h;
    ~FindHandle() { if (h != INVALID_HANDLE_VALUE) FindClose(h); }
};
// WIN32_FIND_DATA supplies modification time without a stat call per entry.
// A session can resume days after its directory was created.
Listing listRecent(const wstring& home, int64_t now) {
    Listing list;
    SYSTEMTIME local{};
    GetLocalTime(&local);
    FILETIME date{};
    SystemTimeToFileTime(&local, &date);
    size_t seen = 0;
    for (int d = 0; d < 30; ++d) {
        ULARGE_INTEGER stamp{};
        stamp.QuadPart = ticks(date) - U64(d) * Day * 10000;
        FILETIME ft{stamp.LowPart, stamp.HighPart};
        SYSTEMTIME day{};
        FileTimeToSystemTime(&ft, &day);
        wchar_t suffix[40];
        swprintf_s(suffix, L"\\sessions\\%04d\\%02d\\%02d\\", day.wYear, day.wMonth, day.wDay);
        const auto dir = home + suffix;
        WIN32_FIND_DATAW info{};
        FindHandle finder{FindFirstFileExW((dir + L"rollout-*.jsonl").c_str(), FindExInfoBasic, &info,
                                           FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH)};
        if (finder.h == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (error != ERROR_PATH_NOT_FOUND && error != ERROR_FILE_NOT_FOUND) list.missing = true;
            continue;
        }
        do {
            if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            const wstring_view name(info.cFileName);
            if (name.size() <= 34 || name[27] != '-' || name.substr(name.size() - 6) != L".jsonl") continue;
            if (++seen > MaxFiles) { list.capped = true; break; }
            if (millis(ticks(info.ftLastWriteTime)) < now - Day) continue;
            auto token = name.substr(28, name.size() - 34);
            auto id = validId(wstring(token.substr(0, token.find('_'))));
            if (!id.empty()) list.files.push_back({dir + info.cFileName, std::move(id), ticks(info.ftLastWriteTime),
                pair32(info.nFileSizeHigh, info.nFileSizeLow), ticks(info.ftCreationTime)});
        } while (FindNextFileW(finder.h, &info));
        if (list.capped) break;
        if (GetLastError() != ERROR_NO_MORE_FILES) list.missing = true;
    }
    auto& files = list.files;
    const size_t count = std::min(MaxCards, files.size());
    std::partial_sort(files.begin(), files.begin() + count, files.end(), [](const Candidate& a, const Candidate& b) {
        return a.modified != b.modified ? a.modified > b.modified : a.path > b.path;
    });
    files.resize(count);
    return list;
}
} // namespace

struct Observer::Impl {
    const wstring home = codexHome();
    std::map<wstring, State> cache;
    std::map<wstring, wstring> titles;
    Stamp indexStamp;
    bool hadProgress = false;
    int64_t checkedAt = 0;

    void loadTitles(const std::vector<Candidate>& files) {
        const wstring path = home + L"\\session_index.jsonl";
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) throw std::runtime_error("missing index");
        if (indexStamp.size == pair32(info.nFileSizeHigh, info.nFileSizeLow) &&
            indexStamp.modified == ticks(info.ftLastWriteTime) && indexStamp.created == ticks(info.ftCreationTime) &&
            std::all_of(files.begin(), files.end(), [&](const auto& f){ return titles.count(f.id); })) return;
        const File index(path);
        titles.clear();
        for (auto& f : files) titles.emplace(f.id, wstring());
        const auto n = size_t(std::min<U64>(MiB, index.stamp.size));
        const auto bytes = index.get(index.stamp.size - n, n);
        string_view rest(bytes);
        bool skip = index.stamp.size > n;
        std::set<string_view> ids;
        std::vector<std::string> keys;
        for (const auto& f : files) keys.emplace_back(winrt::to_string(f.id));
        for (const auto& key : keys) ids.insert(key);
        for (;;) {
            const auto end = rest.find('\n');
            if (end == string_view::npos) break;
            const auto line = rest.substr(0, end);
            rest.remove_prefix(end + 1);
            if (skip) { skip = false; continue; }
            // Only the canonical first-field form gets this fast path. Unknown
            // order and escaped strings always use the JSON parser.
            constexpr string_view prefix = "{\"id\":\"";
            if (line.substr(0, prefix.size()) == prefix) {
                const auto last = line.find_first_of("\"\\", prefix.size());
                if (last != string_view::npos && line[last] == '"' &&
                    !ids.count(line.substr(prefix.size(), last - prefix.size()))) continue;
            }
            try {
                const auto entry = parse(line);
                const auto it = titles.find(text(entry, L"id"));
                if (it != titles.end()) it->second = label(text(entry, L"thread_name"));
            } catch (const winrt::hresult_error&) { /* an index row may be malformed */ }
        }
        indexStamp = index.stamp;
    }
    Snapshot read(bool progress) {
        Snapshot out;
        if (home.empty()) { out.error = true; out.notice = L"无法定位 Codex 目录"; return out; }
        const int64_t now = nowMs();
        auto listing = listRecent(home, now);
        out.notice = L"近 30 天创建、24 小时内有写入的最近 48 个 Codex 会话";
        if (listing.capped) out.notice += L" · 仅检查前 4096 个文件";
        if (!listing.files.empty()) {
            try { loadTitles(listing.files); }
            catch (const std::runtime_error&) {
                titles.clear(); indexStamp = {}; out.notice += L" · 标题索引不可用";
            }
        }
        // Never retain a previously opted-in excerpt after disabling progress.
        if (hadProgress != progress) cache.clear();
        hadProgress = progress;
        std::map<wstring, State> next;
        std::set<wstring> seen;
        bool partial = false;
        // Directory enumeration already supplied a stamp. Avoid opening every
        // unchanged file on every frame, but recheck handles periodically on
        // filesystems with delayed metadata updates.
        const bool verify = now < checkedAt || now - checkedAt >= 10000;
        if (verify) checkedAt = now;
        // First opens of freshly written logs are expensive on Windows. Only
        // overlap those opens. Parsing remains serial, so large UTF-8 buffers
        // and WinRT apartment state are never multiplied across readers.
        std::array<std::unique_ptr<File>, MaxCards> handles;
        const bool cold = cache.empty() && listing.files.size() >= 8;
        if (cold) {
            std::atomic_size_t cursor{0};
            const auto openNext = [&] {
                for (;;) {
                    size_t i = cursor.fetch_add(1, std::memory_order_relaxed);
                    if (i >= listing.files.size()) return;
                    try { handles[i] = std::make_unique<File>(listing.files[i].path); }
                    catch (...) { /* retry serially, for instance after a rename */ }
                }
            };
            std::array<std::thread, 3> helpers;
            for (auto& t : helpers) {
                try { t = std::thread(openNext); }
                catch (...) { break; }
            }
            openNext();
            for (auto& t : helpers) if (t.joinable()) t.join();
        }
        for (size_t i = 0; i < listing.files.size(); ++i) {
            const auto& f = listing.files[i];
            try {
                auto state = std::move(cache[f.path]);
                if (verify || state.card.id.empty() || state.stamp.size != f.size ||
                    state.stamp.modified != f.modified || state.stamp.created != f.created) {
                    auto file = std::move(handles[i]);
                    if (!file) file = std::make_unique<File>(f.path);
                    refresh(state, *file, f.id, progress, now);
                }
                partial |= state.partial;
                auto c = state.card;
                next.emplace(f.path, std::move(state));
                if (!seen.insert(c.id).second) continue;
                const auto title = titles.find(c.id);
                if (title != titles.end() && !title->second.empty()) c.title = title->second;
                if (c.title.empty()) c.title = c.parentId.empty() ? L"未命名会话" : L"未命名子 Agent";
                if (c.project.empty()) c.project = L"未知项目";
                if (c.state == L"active" && now - c.updatedAt >= Quiet) c.state = L"stale";
                out.cards.push_back(std::move(c));
            } catch (const std::runtime_error&) { listing.missing = true; }
        }
        cache.swap(next);
        if (listing.missing) out.notice += L" · 部分记录暂不可用";
        if (partial) out.notice += L" · 部分记录不完整";
        out.error = listing.missing && out.cards.empty();
        return out;
    }
};

Observer::Observer() : impl(std::make_unique<Impl>()) {}
Observer::~Observer() = default;
Snapshot Observer::read(bool includeProgress) { return impl->read(includeProgress); }

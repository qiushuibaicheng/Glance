// One MCP stdio process per client. The tray's UI thread owns the shared inbox.
#include "reports.h"
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <cmath>
#include <string_view>

namespace {
using namespace winrt::Windows::Data::Json;
using std::string;
using std::wstring;
constexpr size_t MaxLine = 65536, MaxMessage = 4096;
constexpr char Tool[] = R"({"tools":[{"name":"glance_report","description":"Show a short status in the user's local Glance panel. Reuse the same agent and session for updates. Never include secrets, command output or private conversation text.","inputSchema":{"type":"object","additionalProperties":false,"required":["agent","session","title","state"],"properties":{"agent":{"type":"string","minLength":1,"maxLength":32,"pattern":"^[^:]+$"},"session":{"type":"string","minLength":1,"maxLength":96,"pattern":"^[^:]+$"},"title":{"type":"string","minLength":1,"maxLength":96},"state":{"type":"string","enum":["active","waiting","replied","failed","stopped"]},"activity":{"type":"string","maxLength":180}}}}]})";

bool decode(std::string_view bytes, JsonValue& result) {
    if (bytes.empty() || bytes.size() > MaxLine || bytes.find('\0') != string::npos) return false;
    wstring text(bytes.size(), 0);
    int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                                  int(bytes.size()), text.data(), int(text.size()));
    if (size <= 0) return false;
    text.resize(size);
    return JsonValue::TryParse(text, result);
}

wstring cleaned(const JsonObject& obj, const wchar_t* key, size_t limit) {
    auto raw = obj.GetNamedString(key);
    if (raw.size() > limit) throw std::invalid_argument("length");
    wstring value;
    for (wchar_t c : raw) {
        if (c < 0x20 || (c >= 0x7f && c <= 0x9f) || (c >= 0x200b && c <= 0x200f) ||
            (c >= 0x2028 && c <= 0x202e) || (c >= 0x2060 && c <= 0x206f) || c == 0xfeff)
            c = L' ';
        if (c != L' ' || (!value.empty() && value.back() != L' ')) value += c;
    }
    if (!value.empty() && value.back() == L' ') value.pop_back();
    if (!value.empty() && !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                                                int(value.size()), nullptr, 0, nullptr, nullptr))
        throw std::invalid_argument("unicode");
    return value;
}

// Enforce the same allow-list at both ends. Never forward the request envelope.
bool fields(const JsonObject& obj, Card& out, wstring& session) {
    const bool activity = obj.HasKey(L"activity");
    if (obj.Size() != (activity ? 5u : 4u)) return false;
    Card c;
    c.agent = cleaned(obj, L"agent", 32);
    session = cleaned(obj, L"session", 96);
    c.title = cleaned(obj, L"title", 96);
    c.state = obj.GetNamedString(L"state");
    if (activity) c.activity = cleaned(obj, L"activity", 180);
    if (c.agent.empty() || session.empty() || c.title.empty() ||
        c.agent.find(L':') != wstring::npos || session.find(L':') != wstring::npos) return false;
    if (c.state != L"active" && c.state != L"waiting" && c.state != L"replied" &&
        c.state != L"failed" && c.state != L"stopped") return false;
    c.project = c.agent;
    c.id = L"report:" + c.agent + L":" + session;
    out = std::move(c);
    return true;
}

bool deliver(const Card& c, const wstring& session) {
    HWND hwnd = FindWindowW(L"Glance.Native.Panel", nullptr);
    if (!hwnd) return false;
    JsonObject data;
    auto put = [&](const wchar_t* key, const wstring& value) {
        data.SetNamedValue(key, JsonValue::CreateStringValue(value));
    };
    put(L"agent", c.agent); put(L"session", session); put(L"title", c.title); put(L"state", c.state);
    if (!c.activity.empty()) put(L"activity", c.activity);
    string bytes = winrt::to_string(data.Stringify());
    if (bytes.empty() || bytes.size() > MaxMessage) return false;
    COPYDATASTRUCT copy{0x474C4E43, DWORD(bytes.size()), bytes.data()};
    DWORD_PTR accepted = 0;
    return SendMessageTimeoutW(hwnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&copy),
        SMTO_ABORTIFHUNG | SMTO_BLOCK | SMTO_ERRORONEXIT, 1000, &accepted) && accepted == TRUE;
}

string error(const string& id, int code, const char* message) {
    return R"({"jsonrpc":"2.0","id":)" + id + R"(,"error":{"code":)" + std::to_string(code) +
           R"(,"message":")" + message + R"("}})";
}
string ok(const string& id, const string& body) {
    return R"({"jsonrpc":"2.0","id":)" + id + R"(,"result":)" + body + "}";
}
string toolResult(const string& id, const char* message, bool failed) {
    return ok(id, string(R"({"content":[{"type":"text","text":")") + message +
                  R"("}],"isError":)" + (failed ? "true}" : "false}"));
}

string dispatch(const string& line, bool& initialized) {
    string id = "null";
    try {
        JsonValue root{nullptr};
        if (!decode(line, root)) return error(id, -32700, "Parse error");
        if (root.ValueType() != JsonValueType::Object) return error(id, -32600, "Invalid request");
        auto request = root.GetObject();
        if (request.HasKey(L"id")) {
            auto key = request.GetNamedValue(L"id");
            if (key.ValueType() == JsonValueType::Number) {
                const double n = key.GetNumber();
                if (n != std::trunc(n) || std::abs(n) > 9007199254740991.0)
                    return error(id, -32600, "Use a safe integer or a string id");
            } else if (key.ValueType() != JsonValueType::String)
                return error(id, -32600, "Invalid id");
            id = winrt::to_string(key.Stringify());
        }
        if (request.GetNamedString(L"jsonrpc", L"") != L"2.0" ||
            request.GetNamedString(L"method", L"").empty()) return error(id, -32600, "Invalid request");
        auto method = request.GetNamedString(L"method");
        // notifications/initialized and other notifications have no response.
        // Never perform a tool invocation via a notification.
        if (id == "null") return {};
        if (request.HasKey(L"params") && request.GetNamedValue(L"params").ValueType() != JsonValueType::Object)
            return error(id, -32602, "Parameters must be an object");
        auto params = request.GetNamedObject(L"params", JsonObject{});
        if (method == L"ping") return ok(id, "{}");
        if (method == L"initialize") {
            auto version = params.GetNamedString(L"protocolVersion", L"");
            if (version.empty()) return error(id, -32602, "Missing protocolVersion");
            if (version != L"2024-11-05" && version != L"2025-03-26" && version != L"2025-06-18")
                version = L"2025-11-25";
            initialized = true;
            return ok(id, string(R"({"protocolVersion":")") + winrt::to_string(version) +
                R"(","capabilities":{"tools":{}},"serverInfo":{"name":"Glance","version":"0.2.0"}})");
        }
        if (!initialized) return error(id, -32002, "Initialize Glance first");
        if (method == L"tools/list") return ok(id, Tool);
        if (method != L"tools/call") return error(id, -32601, "Method not found");
        if (params.GetNamedString(L"name", L"") != L"glance_report")
            return error(id, -32602, "Unknown tool");
        if (!params.HasKey(L"arguments") || params.GetNamedValue(L"arguments").ValueType() != JsonValueType::Object)
            return error(id, -32602, "Provide an arguments object");
        Card c;
        wstring session;
        bool valid = false;
        try { valid = fields(params.GetNamedObject(L"arguments"), c, session); }
        catch (...) { valid = false; }
        if (!valid) return toolResult(id, "Invalid fields. Check the glance_report schema and use a short summary.", true);
        if (!deliver(c, session)) return toolResult(id, "No acknowledgement. Check that the Glance tray app is running.", true);
        return toolResult(id, "Report accepted.", false);
    } catch (...) { return error(id, -32603, "Could not process request"); }
}

bool sendLine(HANDLE output, string response) {
    if (response.empty()) return true;
    response += '\n';
    for (size_t pos = 0; pos < response.size();) {
        DWORD written = 0;
        if (!WriteFile(output, response.data() + pos, DWORD(response.size() - pos), &written, nullptr) ||
            !written) return false;
        pos += written;
    }
    return true;
}
} // namespace

bool parseReport(const char* bytes, size_t length, Card& out) {
    if (!bytes || !length || length > MaxMessage) return false;
    try {
        JsonValue value{nullptr};
        wstring session;
        return decode({bytes, length}, value) && value.ValueType() == JsonValueType::Object &&
               fields(value.GetObject(), out, session);
    } catch (...) { return false; }
}

int reportLoop() {
    // A GUI subsystem executable has no CRT console. Use the inherited pipes
    // directly, retaining at most one bounded line even without a newline.
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE), output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!input || !output || input == INVALID_HANDLE_VALUE || output == INVALID_HANDLE_VALUE) return 1;
    bool initialized = false, oversized = false;
    string line;
    char buffer[4096];
    DWORD read = 0;
    while (ReadFile(input, buffer, sizeof(buffer), &read, nullptr) && read) {
        for (DWORD i = 0; i < read; ++i) {
            if (buffer[i] == '\n') {
                if (!sendLine(output, oversized ? error("null", -32700, "Message exceeds 64 KiB")
                                                : dispatch(line, initialized))) return 1;
                line.clear();
                oversized = false;
            } else if (line.size() < MaxLine) line += buffer[i];
            else oversized = true;
        }
    }
    return 0;
}

#include "cmdagent/mcp.hpp"

#include "cmdagent/http.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cwctype>

namespace cmdagent {
namespace {

std::wstring lower_wide_text(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return value;
}

std::wstring quote_windows_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring result = L"\"";
    for (std::size_t index = 0; index < arg.size(); ++index) {
        std::size_t backslashes = 0;
        while (index < arg.size() && arg[index] == L'\\') {
            ++index;
            ++backslashes;
        }
        if (index == arg.size()) {
            result.append(backslashes * 2, L'\\');
            break;
        }
        if (arg[index] == L'"') {
            result.append(backslashes * 2 + 1, L'\\');
            result.push_back(L'"');
        } else {
            result.append(backslashes, L'\\');
            result.push_back(arg[index]);
        }
    }
    result.push_back(L'"');
    return result;
}

std::wstring join_server_command(const McpServerConfig& server, const std::wstring& resolved_command) {
    const std::wstring lower = lower_wide_text(resolved_command);
    const bool direct = lower.ends_with(L".exe") || lower.ends_with(L".com");
    if (direct) {
        std::wstring line = quote_windows_arg(resolved_command);
        for (const std::string& arg : server.args) line += L" " + quote_windows_arg(wide_from_utf8(arg));
        return line;
    }
    // .cmd/.bat 或裸命令（如 npx / uvx）通过 cmd.exe 解析 PATH 与脚本关联。
    std::wstring inner = quote_windows_arg(resolved_command);
    for (const std::string& arg : server.args) inner += L" " + quote_windows_arg(wide_from_utf8(arg));
    return L"cmd.exe /d /s /c \"" + inner + L"\"";
}

std::wstring build_environment_block(const std::map<std::string, std::string>& overrides) {
    std::map<std::wstring, std::pair<std::wstring, std::wstring>> entries;
    LPWCH block = GetEnvironmentStringsW();
    if (block) {
        for (LPWCH cursor = block; *cursor != L'\0'; cursor += std::wcslen(cursor) + 1) {
            std::wstring line(cursor);
            const std::size_t equals = line.find(L'=');
            if (equals == std::wstring::npos) continue;
            if (equals == 0) {
                // 每驱动器当前目录项（=C:=C:\...）保留原样。
                entries[lower_wide_text(line)] = {line, L""};
            } else {
                entries[lower_wide_text(line.substr(0, equals))] = {line.substr(0, equals), line.substr(equals + 1)};
            }
        }
        FreeEnvironmentStringsW(block);
    }
    for (const auto& [key, value] : overrides) {
        if (key.empty()) continue;
        const std::wstring wide_key = wide_from_utf8(key);
        entries[lower_wide_text(wide_key)] = {wide_key, wide_from_utf8(value)};
    }
    std::wstring result;
    for (const auto& [lower_key, pair] : entries) {
        if (pair.first.empty()) continue;
        if (pair.first[0] == L'=') {
            result += pair.first;
        } else {
            result += pair.first + L"=" + pair.second;
        }
        result.push_back(L'\0');
    }
    if (result.empty() || result.back() != L'\0') result.push_back(L'\0');
    result.push_back(L'\0');
    return result;
}

std::wstring build_command_line_display(const McpServerConfig& server) {
    std::wstring line = wide_from_utf8(server.command);
    for (const std::string& arg : server.args) line += L" " + wide_from_utf8(arg);
    return line;
}

std::string truncate_utf8(const std::string& text, std::size_t max_chars) {
    if (text.size() <= max_chars) return text;
    std::string result = text;
    bool truncated = false;
    result = utf8_prefix(result, max_chars, truncated);
    if (truncated) result += "…";
    return result;
}

// 清理来自外部 MCP 服务的展示文本：移除控制字符/ESC，避免终端转义序列注入；保留换行与 UTF-8 文本。
std::string sanitize_display_text(const std::string& text, std::size_t max_bytes = 2000) {
    std::string cleaned;
    cleaned.reserve(std::min(text.size(), max_bytes));
    for (unsigned char c : text) {
        if (cleaned.size() >= max_bytes) break;
        if (c == '\n' || c == '\t') { cleaned.push_back(static_cast<char>(c)); continue; }
        if (c < 0x20 || c == 0x7F) { cleaned.push_back(' '); continue; }
        cleaned.push_back(static_cast<char>(c));
    }
    return cleaned;
}

std::uint64_t fnv1a_64(const std::string& value) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : value) {
        hash ^= static_cast<std::uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::string short_hash_hex(const std::string& value) {
    char buffer[17] = {};
    std::snprintf(buffer, sizeof(buffer), "%08llx", static_cast<unsigned long long>(fnv1a_64(value) & 0xFFFFFFFFULL));
    return buffer;
}

bool json_nesting_safe(const std::string& text, int max_depth = 128) {
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (char c : text) {
        if (in_string) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_string = false;
            continue;
        }
        if (c == '"') { in_string = true; continue; }
        if (c == '{' || c == '[') {
            if (++depth > max_depth) return false;
        } else if (c == '}' || c == ']') {
            if (depth > 0) --depth;
        }
    }
    return true;
}

bool valid_token_name(const std::string& name) {
    if (name.empty()) return false;
    for (unsigned char c : name) {
        if (std::isalnum(c)) continue;
        switch (c) {
            case '!': case '#': case '$': case '%': case '&': case '\'': case '*': case '+':
            case '-': case '.': case '^': case '_': case '`': case '|': case '~': continue;
            default: return false;
        }
    }
    return true;
}

bool safe_header_value(const std::string& value) {
    for (unsigned char c : value) {
        if (c == '\r' || c == '\n' || c == 0) return false;
    }
    return true;
}

std::string lower_header_name(const std::string& name) {
    return lower_ascii(trim(name));
}

bool is_protocol_managed_header(const std::string& lower_name) {
    return lower_name == "content-type" || lower_name == "accept" || lower_name == "mcp-session-id" || lower_name == "mcp-protocol-version";
}

bool is_protected_header(const std::string& lower_name) {
    return lower_name == "host" || lower_name == "content-length" || lower_name == "transfer-encoding" || lower_name == "connection";
}

bool is_loopback_mcp_host(const std::string& raw_host) {
    return is_loopback_host(raw_host);
}

std::string url_host(const std::string& url) {
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos) return "";
    std::string authority = url.substr(scheme + 3);
    const std::size_t end = authority.find_first_of("/?#");
    if (end != std::string::npos) authority = authority.substr(0, end);
    if (!authority.empty() && authority.front() == '[') {
        const std::size_t close = authority.find(']');
        return close == std::string::npos ? authority : authority.substr(0, close + 1);
    }
    const std::size_t colon = authority.find(':');
    if (colon != std::string::npos) authority = authority.substr(0, colon);
    return authority;
}

std::string authority_part(const std::string& url) {
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos) return "";
    const std::size_t start = scheme + 3;
    const std::size_t end = url.find_first_of("/?#", start);
    return url.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

// 解析 text/event-stream 响应正文，返回其中所有可解析为 JSON 的 data 事件。
std::vector<json> parse_sse_json_events(const std::string& body) {
    std::vector<json> events;
    std::string data;
    bool has_data = false;
    auto dispatch = [&]() {
        if (!has_data) return;
        try {
            const std::string payload = trim(data);
            if (!payload.empty() && json_nesting_safe(payload)) events.push_back(json::parse(payload));
        } catch (const json::exception&) {
            // 忽略无法解析的事件（例如服务端心跳/自定义事件）。
        }
        data.clear();
        has_data = false;
    };
    std::istringstream stream(body);
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) { dispatch(); continue; }
        if (line.front() == ':') continue;
        if (line.starts_with("data:")) {
            std::string value = line.substr(5);
            if (!value.empty() && value.front() == ' ') value.erase(0, 1);
            if (has_data) data.push_back('\n');
            data += value;
            has_data = true;
        }
    }
    dispatch();
    return events;
}

} // namespace

std::string normalize_mcp_server_name(const std::string& raw) {
    const std::string name = trim(raw);
    if (name.empty()) throw ConfigError("MCP 服务名称不能为空。");
    if (!utf8_is_valid(name)) throw ConfigError("MCP 服务名称不是有效的 UTF-8 文本。");
    if (utf8_has_forbidden_visible_chars(name)) {
        throw ConfigError("MCP 服务名称不能包含控制字符、零宽字符或双向文本控制字符。");
    }
    if (name.size() > 120) throw ConfigError("MCP 服务名称过长（最多 120 字节）。");
    if (name.find_first_of("/\\") != std::string::npos) throw ConfigError("MCP 服务名称不能包含 / 或 \\。");
    return name;
}

std::string normalize_mcp_server_url(const std::string& raw, const std::string& server_name, bool has_custom_headers) {
    (void)has_custom_headers;
    std::string url = normalize_base_url(raw, "MCP 服务 " + server_name + " 的 url");
    if (authority_part(url).find('@') != std::string::npos) {
        throw ConfigError("MCP 服务 " + server_name + " 的 url 不允许包含用户名或密码。");
    }
    const std::string lower = lower_ascii(url);
    if (lower.starts_with("http://") && !is_loopback_mcp_host(url_host(url))) {
        throw ConfigError("MCP 服务 " + server_name + " 使用非本机 http:// 地址；为避免 API Key/自定义认证头明文泄露，必须使用 https://（仅本机回环地址允许 http://）。");
    }
    return url;
}

std::string validate_mcp_header(const std::string& name, const std::string& value) {
    const std::string trimmed_name = trim(name);
    if (!valid_token_name(trimmed_name)) {
        throw ConfigError("MCP header 名称含非法字符或为空：" + trimmed_name);
    }
    if (!safe_header_value(value)) {
        throw ConfigError("MCP header 值不能包含 CR/LF/NUL 控制字符：" + trimmed_name);
    }
    const std::string lower = lower_ascii(trimmed_name);
    if (is_protected_header(lower)) {
        throw ConfigError("MCP header 不允许设置受保护请求头：" + trimmed_name);
    }
    if (is_protocol_managed_header(lower)) {
        // 协议自动生成的头（Content-Type/Accept/Mcp-Session-Id/MCP-Protocol-Version）静默忽略，兼容旧配置与用户手写配置。
        return "";
    }
    return trimmed_name;
}

std::string mcp_sanitize_identifier(const std::string& value) {
    std::string result;
    bool transformed = false;
    for (unsigned char ch : value) {
        if (std::isalnum(ch) || ch == '_' || ch == '-') result.push_back(static_cast<char>(ch));
        else {
            result.push_back('_');
            transformed = true;
        }
    }
    if (result.empty()) {
        result = "tool";
        transformed = true;
    }
    constexpr std::size_t kMaxPart = 28;
    if (transformed || result.size() > kMaxPart) {
        const std::string suffix = "_" + short_hash_hex(value);
        const std::size_t budget = kMaxPart > suffix.size() ? kMaxPart - suffix.size() : 0;
        if (result.size() > budget) result.resize(budget);
        result += suffix;
    }
    return result;
}

std::string mcp_exposed_tool_name(const std::string& server, const std::string& tool) {
    std::string name = "mcp__" + mcp_sanitize_identifier(server) + "__" + mcp_sanitize_identifier(tool);
    if (name.size() > 64) name.resize(64);
    return name;
}

struct McpManager::Impl {
    struct ServerState {
        McpServerConfig config;
        bool running = false;
        std::string error;
        std::vector<McpToolInfo> tools;
        HANDLE process = nullptr;
        HANDLE job = nullptr;
        HANDLE stdin_write = nullptr;
        HANDLE stdout_read = nullptr;
        HANDLE stderr_read = nullptr;
        std::string stderr_tail;
        long long next_id = 1;
        std::string read_buffer;
        // Streamable HTTP 会话状态。
        std::string session_id;
        std::string protocol_version = "2025-06-18";
        std::chrono::steady_clock::time_point last_attempt{};
        bool has_attempt = false;
    };

    AppConfig& config;
    fs::path default_cwd;
    std::vector<ServerState> servers;

    Impl(AppConfig& config_value, const fs::path& cwd) : config(config_value), default_cwd(cwd) {
        for (const McpServerConfig& item : config.mcp.servers) {
            ServerState state;
            state.config = item;
            servers.push_back(std::move(state));
        }
    }

    ~Impl() { stop_all(); }

    ServerState* find_server(const std::string& name) {
        for (ServerState& state : servers) {
            if (iequals(state.config.name, name)) return &state;
        }
        return nullptr;
    }

    const ServerState* find_server(const std::string& name) const {
        for (const ServerState& state : servers) {
            if (iequals(state.config.name, name)) return &state;
        }
        return nullptr;
    }

    // 配置在请求头/env/args 中的凭据一旦被服务端错误回显，不能进入错误信息、模型上下文或会话文件。
    std::vector<std::string> secret_values(const McpServerConfig& config) const {
        std::vector<std::string> secrets;
        for (const auto& [key, value] : config.headers) secrets.push_back(value);
        for (const auto& [key, value] : config.env) secrets.push_back(value);
        for (const std::string& arg : config.args) {
            const std::size_t eq = arg.find('=');
            if (eq != std::string::npos && eq + 1 < arg.size()) secrets.push_back(arg.substr(eq + 1));
        }
        return secrets;
    }

    std::string redact(const ServerState& state, std::string text) const {
        std::vector<std::string> secrets = secret_values(state.config);
        if (!state.session_id.empty()) secrets.push_back(state.session_id);
        return redact_secrets_text(std::move(text), secrets);
    }

    void redact_state_json(const ServerState& state, json& value) const {
        std::vector<std::string> secrets = secret_values(state.config);
        if (!state.session_id.empty()) secrets.push_back(state.session_id);
        redact_secrets_json(value, secrets);
    }

    const McpToolInfo* find_tool(const std::string& exposed_name) const {
        for (const ServerState& state : servers) {
            if (!state.running) continue;
            for (const McpToolInfo& tool : state.tools) {
                if (tool.exposed_name == exposed_name) return &tool;
            }
        }
        return nullptr;
    }

    // ---- Streamable HTTP 传输（MCP 2025-03-26 / 2025-06-18 / 2025-11-25）----

    HttpRequestOptions make_http_options(ServerState& state, const json& message, bool is_initialize, int timeout_ms) const {
        HttpRequestOptions options;
        options.method = "POST";
        options.url = state.config.url;
        options.timeout_seconds = std::max(1, (timeout_ms + 999) / 1000);
        options.max_body_bytes = 16 * 1024 * 1024;
        options.follow_redirects = false; // 防止带自定义认证头的 MCP 请求被重定向泄露
        options.headers.emplace_back("Content-Type", "application/json");
        options.headers.emplace_back("Accept", "application/json, text/event-stream");
        if (!is_initialize && !state.session_id.empty()) options.headers.emplace_back("Mcp-Session-Id", state.session_id);
        if (!is_initialize && !state.protocol_version.empty()) options.headers.emplace_back("MCP-Protocol-Version", state.protocol_version);
        for (const auto& [raw_key, raw_value] : state.config.headers) {
            try {
                const std::string key = validate_mcp_header(raw_key, raw_value);
                if (!key.empty()) options.headers.emplace_back(key, raw_value);
            } catch (const ConfigError&) {
                continue; // 配置加载/add_server 已校验；这里兜底跳过非法/受保护头。
            }
        }
        options.body = dump_json(message);
        return options;
    }

    static bool http_id_matches(const json& id, long long expected) {
        if (id.is_number_integer()) return id.get<long long>() == expected;
        if (id.is_number_unsigned()) return static_cast<long long>(id.get<unsigned long long>()) == expected;
        if (id.is_string()) return id.get<std::string>() == std::to_string(expected);
        return false;
    }

    json http_exchange(ServerState& state, const json& message, const std::string& method, int timeout_ms, bool allow_reinit) {
        const HttpResult response = http_request(make_http_options(state, message, method == "initialize", timeout_ms));
        if (response.cancelled) throw CancelledByUser("已取消等待 MCP 服务响应。");
        if (!response.ok) {
            throw AgentError(redact(state, "MCP 服务“" + state.config.name + "”HTTP 请求失败（" + method + "）：" + response.error));
        }
        if (method == "initialize" && response.status >= 200 && response.status < 300) {
            const std::string session = trim(response.header("Mcp-Session-Id"));
            if (!session.empty()) {
                bool safe = session.size() <= 1024;
                for (unsigned char c : session) {
                    if (c <= 0x20 || c == 0x7F) { safe = false; break; }
                }
                if (!safe) throw AgentError("MCP 服务“" + state.config.name + "”返回了非法的 Mcp-Session-Id 响应头。");
                state.session_id = session;
            }
        }
        if (response.status == 404 && allow_reinit && method != "initialize") {
            // 规范：带 Mcp-Session-Id 收到 404 表示会话失效，必须重新 initialize 建立新会话后重试。
            state.session_id.clear();
            http_reinitialize(state, timeout_ms);
            return http_exchange(state, message, method, timeout_ms, false);
        }
        if (response.status < 200 || response.status >= 300) {
            std::string detail;
            if (!trim(response.body).empty()) detail = "：" + truncate_utf8(redact(state, response.body), 500);
            throw AgentError("MCP 服务“" + state.config.name + "”HTTP " + method + " 失败：HTTP " + std::to_string(response.status) + detail);
        }
        const bool is_notification = !message.contains("id") || message.at("id").is_null();
        if (is_notification) return json();
        if (response.status == 202 || response.status == 204) {
            throw AgentError("MCP 服务“" + state.config.name + "”没有返回 " + method + " 响应（HTTP " + std::to_string(response.status) + "）。");
        }
        std::vector<json> incoming_messages;
        const std::string content_type = lower_ascii(response.header("Content-Type"));
        if (content_type.find("text/event-stream") != std::string::npos) {
            incoming_messages = parse_sse_json_events(response.body);
        } else {
            if (trim(response.body).empty()) {
                throw AgentError("MCP 服务“" + state.config.name + "”返回了空响应（" + method + "）。");
            }
            if (!json_nesting_safe(response.body)) {
                throw AgentError("MCP 服务“" + state.config.name + "”返回的 JSON 嵌套过深（" + method + "）。");
            }
            try {
                json parsed = json::parse(response.body);
                if (parsed.is_array()) {
                    for (json& item : parsed) incoming_messages.push_back(std::move(item));
                } else {
                    incoming_messages.push_back(std::move(parsed));
                }
            } catch (const json::exception& error) {
                throw AgentError(redact(state, "MCP 服务“" + state.config.name + "”返回的不是有效 JSON（" + method + "）：" + std::string(error.what())));
            }
        }
        const long long expected_id = message.at("id").get<long long>();
        for (const json& incoming : incoming_messages) {
            if (!incoming.is_object()) continue;
            // 流内的服务端通知或请求（本客户端声明无采样/roots 能力）不影响本次响应匹配。
            if (incoming.contains("method")) continue;
            if (!incoming.contains("id") || incoming.at("id").is_null() || !http_id_matches(incoming.at("id"), expected_id)) continue;
            if (incoming.contains("error") && !incoming.at("error").is_null()) {
                const json& err = incoming.at("error");
                std::string detail = err.is_object() ? err.value("message", dump_json(err)) : dump_json(err);
                if (err.is_object() && err.contains("code")) detail = "[" + dump_json(err.at("code")) + "] " + detail;
                detail = redact(state, detail);
                throw AgentError("MCP 服务“" + state.config.name + "”返回错误（" + method + "）：" + detail);
            }
            if (incoming.contains("result")) return incoming.at("result");
            return json::object();
        }
        throw AgentError("MCP 服务“" + state.config.name + "”的响应中没有匹配的 JSON-RPC 响应（" + method + "）。");
    }

    void http_notify(ServerState& state, const std::string& method, const json& params, int timeout_ms) {
        json message = {{"jsonrpc", "2.0"}, {"method", method}};
        if (!params.is_null()) message["params"] = params;
        const HttpResult response = http_request(make_http_options(state, message, false, timeout_ms));
        if (response.cancelled) throw CancelledByUser("已取消等待 MCP 服务响应。");
        if (!response.ok) throw AgentError(redact(state, "MCP 服务“" + state.config.name + "”HTTP 通知失败（" + method + "）：" + response.error));
        if (response.status < 200 || response.status >= 300) {
            throw AgentError("MCP 服务“" + state.config.name + "”HTTP 通知失败（" + method + "）：HTTP " + std::to_string(response.status));
        }
    }

    void apply_protocol_version(ServerState& state, const json& result) {
        if (!result.is_object() || !result.contains("protocolVersion") || !result.at("protocolVersion").is_string()) return;
        const std::string negotiated = trim(result.at("protocolVersion").get<std::string>());
        if (negotiated.empty()) return;
        bool safe = negotiated.size() <= 64;
        for (unsigned char c : negotiated) {
            if (c <= 0x20 || c == 0x7F) { safe = false; break; }
        }
        if (!safe) throw AgentError("MCP 服务“" + state.config.name + "”返回了非法的 protocolVersion。");
        state.protocol_version = negotiated;
    }

    void http_reinitialize(ServerState& state, int timeout_ms) {
        state.session_id.clear();
        state.protocol_version = "2025-06-18";
        const long long id = state.next_id++;
        const json params = {
            {"protocolVersion", "2025-06-18"},
            {"capabilities", json::object()},
            {"clientInfo", {{"name", "CMDAgent"}, {"version", kAppVersion}}}
        };
        const json message = {{"jsonrpc", "2.0"}, {"id", id}, {"method", "initialize"}, {"params", params}};
        const json result = http_exchange(state, message, "initialize", timeout_ms, false);
        apply_protocol_version(state, result);
        http_notify(state, "notifications/initialized", nullptr, timeout_ms);
    }

    json http_send_request(ServerState& state, const std::string& method, const json& params, int timeout_ms) {
        const long long id = state.next_id++;
        json message = {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}};
        if (!params.is_null()) message["params"] = params;
        if (method == "initialize") {
            state.session_id.clear();
            state.protocol_version = "2025-06-18";
            const json result = http_exchange(state, message, "initialize", timeout_ms, false);
            apply_protocol_version(state, result);
            return result;
        }
        return http_exchange(state, message, method, timeout_ms, true);
    }

    void http_stop(ServerState& state) {
        if (!state.session_id.empty() && !cancel_requested()) {
            // 规范推荐主动结束会话（HTTP DELETE）；服务端可返回 405，失败不影响本地状态。
            HttpRequestOptions options;
            options.method = "DELETE";
            options.url = state.config.url;
            options.timeout_seconds = std::min(std::max(1, state.config.timeout), 5);
            options.follow_redirects = false;
            options.headers.emplace_back("Mcp-Session-Id", state.session_id);
            if (!state.protocol_version.empty()) options.headers.emplace_back("MCP-Protocol-Version", state.protocol_version);
            for (const auto& [raw_key, raw_value] : state.config.headers) {
                try {
                    const std::string key = validate_mcp_header(raw_key, raw_value);
                    if (!key.empty()) options.headers.emplace_back(key, raw_value);
                } catch (const ConfigError&) {
                    continue;
                }
            }
            http_request(options);
        }
        state.session_id.clear();
        state.tools.clear();
        state.running = false;
    }

    void close_handles(ServerState& state, bool terminate) {
        if (state.stdin_write) {
            CloseHandle(state.stdin_write);
            state.stdin_write = nullptr;
        }
        if (state.process) {
            if (terminate) {
                // 先关闭带 KILL_ON_JOB_CLOSE 的 Job，连同 cmd.exe 子进程树一起结束。
                if (state.job) {
                    CloseHandle(state.job);
                    state.job = nullptr;
                    WaitForSingleObject(state.process, 500);
                }
                if (WaitForSingleObject(state.process, 0) == WAIT_TIMEOUT) {
                    TerminateProcess(state.process, 1);
                    WaitForSingleObject(state.process, 500);
                }
            } else {
                WaitForSingleObject(state.process, 300);
                if (WaitForSingleObject(state.process, 0) == WAIT_TIMEOUT) TerminateProcess(state.process, 1);
                if (state.job) {
                    CloseHandle(state.job);
                    state.job = nullptr;
                }
            }
            CloseHandle(state.process);
            state.process = nullptr;
        } else if (state.job) {
            CloseHandle(state.job);
            state.job = nullptr;
        }
        if (state.stdout_read) {
            CloseHandle(state.stdout_read);
            state.stdout_read = nullptr;
        }
        if (state.stderr_read) {
            CloseHandle(state.stderr_read);
            state.stderr_read = nullptr;
        }
        state.read_buffer.clear();
        state.running = false;
    }

    void stop_state(ServerState& state) {
        if (state.config.is_http()) {
            http_stop(state);
            return;
        }
        close_handles(state, true);
        state.tools.clear();
    }

    bool spawn(ServerState& state, std::string& error) {
        SECURITY_ATTRIBUTES security{};
        security.nLength = sizeof(SECURITY_ATTRIBUTES);
        security.bInheritHandle = TRUE;

        HANDLE input_read = nullptr;
        HANDLE output_write = nullptr;
        if (!CreatePipe(&input_read, &state.stdin_write, &security, 0)) {
            error = "无法创建 MCP 标准输入管道：" + windows_last_error("");
            return false;
        }
        SetHandleInformation(state.stdin_write, HANDLE_FLAG_INHERIT, 0);
        if (!CreatePipe(&state.stdout_read, &output_write, &security, 0)) {
            error = "无法创建 MCP 标准输出管道：" + windows_last_error("");
            CloseHandle(input_read);
            CloseHandle(state.stdin_write);
            state.stdin_write = nullptr;
            return false;
        }
        SetHandleInformation(state.stdout_read, HANDLE_FLAG_INHERIT, 0);
        // stderr 单独管道：保留尾部诊断（启动失败/异常退出时可读），不再丢弃到 NUL。
        state.stderr_tail.clear();
        HANDLE err_write = nullptr;
        if (!CreatePipe(&state.stderr_read, &err_write, &security, 0)) {
            state.stderr_read = nullptr;
            err_write = nullptr;
        } else {
            SetHandleInformation(state.stderr_read, HANDLE_FLAG_INHERIT, 0);
        }
        HANDLE null_output = state.stderr_read ? INVALID_HANDLE_VALUE
            : CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

        const fs::path cwd = trim(state.config.cwd).empty()
            ? (default_cwd.empty() ? config.base_dir() : default_cwd)
            : config.resolve_path(state.config.cwd);
        std::error_code cwd_error;
        if (!fs::is_directory(cwd, cwd_error)) {
            error = "MCP 服务工作目录不存在：" + path_text(cwd);
            CloseHandle(input_read);
            CloseHandle(output_write);
            CloseHandle(state.stdin_write);
            state.stdin_write = nullptr;
            CloseHandle(state.stdout_read);
            state.stdout_read = nullptr;
            if (err_write) CloseHandle(err_write);
            if (state.stderr_read) { CloseHandle(state.stderr_read); state.stderr_read = nullptr; }
            if (null_output != INVALID_HANDLE_VALUE) CloseHandle(null_output);
            return false;
        }

        std::wstring command_line = join_server_command(state.config, wide_from_utf8(state.config.command));
        std::wstring environment = build_environment_block(state.config.env);

        STARTUPINFOW startup{};
        startup.cb = sizeof(STARTUPINFOW);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = input_read;
        startup.hStdOutput = output_write;
        startup.hStdError = err_write ? err_write : (null_output != INVALID_HANDLE_VALUE ? null_output : output_write);

        PROCESS_INFORMATION process_info{};
        const DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED;
        std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
        mutable_command.push_back(L'\0');
        const BOOL created = CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, TRUE, flags, environment.data(),
                                            cwd.c_str(), &startup, &process_info);
        CloseHandle(input_read);
        CloseHandle(output_write);
        if (err_write) CloseHandle(err_write);
        if (null_output != INVALID_HANDLE_VALUE) CloseHandle(null_output);
        if (!created) {
            error = "无法启动 MCP 服务“" + state.config.name + "”：" + windows_last_error("");
            CloseHandle(state.stdin_write);
            state.stdin_write = nullptr;
            CloseHandle(state.stdout_read);
            state.stdout_read = nullptr;
            if (state.stderr_read) { CloseHandle(state.stderr_read); state.stderr_read = nullptr; }
            return false;
        }

        state.process = process_info.hProcess;
        // 用 Job 管理整个进程树（cmd.exe 启动的 npx 等子进程也会被一起回收）；失败则退化为直接结束主进程。
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) &&
                AssignProcessToJobObject(job, process_info.hProcess)) {
                state.job = job;
            } else {
                CloseHandle(job);
            }
        }
        ResumeThread(process_info.hThread);
        CloseHandle(process_info.hThread);
        return true;
    }

    bool write_message(ServerState& state, const json& message, std::string& error) {
        if (!state.stdin_write) {
            error = "MCP 服务“" + state.config.name + "”的标准输入已关闭。";
            return false;
        }
        std::string payload = dump_json(message) + "\n";
        std::size_t offset = 0;
        while (offset < payload.size()) {
            DWORD written = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(payload.size() - offset, 65536));
            if (!WriteFile(state.stdin_write, payload.data() + offset, chunk, &written, nullptr) || written == 0) {
                error = "写入 MCP 服务“" + state.config.name + "”失败：" + windows_last_error("");
                return false;
            }
            offset += written;
        }
        return true;
    }

    enum class ReadResult { Message, Timeout, Closed, Error, Cancelled };

    // 非阻塞排空 stderr 到尾部缓冲（最多 8KB），既保留诊断又避免子进程因 stderr 管道写满而阻塞。
    void drain_stderr(ServerState& state) {
        if (!state.stderr_read) return;
        char buffer[4096];
        DWORD available = 0;
        while (PeekNamedPipe(state.stderr_read, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
            const DWORD want = std::min<DWORD>(available, static_cast<DWORD>(sizeof(buffer)));
            DWORD got = 0;
            if (!ReadFile(state.stderr_read, buffer, want, &got, nullptr) || got == 0) break;
            state.stderr_tail.append(buffer, got);
            if (state.stderr_tail.size() > 8192) state.stderr_tail.erase(0, state.stderr_tail.size() - 8192);
        }
    }

    ReadResult read_line(ServerState& state, int timeout_ms, std::string& line, std::string& error) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
        while (true) {
            if (cancel_requested()) return ReadResult::Cancelled;
            const std::size_t newline = state.read_buffer.find('\n');
            if (newline != std::string::npos) {
                line = state.read_buffer.substr(0, newline);
                state.read_buffer.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (trim(line).empty()) continue;
                return ReadResult::Message;
            }
            if (!state.stdout_read) {
                error = "MCP 服务“" + state.config.name + "”的输出管道已关闭。";
                return ReadResult::Closed;
            }
            DWORD available = 0;
            if (!PeekNamedPipe(state.stdout_read, nullptr, 0, nullptr, &available, nullptr)) {
                const DWORD code = GetLastError();
                error = "读取 MCP 服务“" + state.config.name + "”输出失败：" +
                        (code == ERROR_BROKEN_PIPE ? std::string("管道已断开") : windows_last_error("", code));
                return code == ERROR_BROKEN_PIPE ? ReadResult::Closed : ReadResult::Error;
            }
            if (available > 0) {
                char buffer[4096];
                const DWORD want = std::min<DWORD>(available, static_cast<DWORD>(sizeof(buffer)));
                DWORD got = 0;
                if (!ReadFile(state.stdout_read, buffer, want, &got, nullptr) || got == 0) {
                    error = "MCP 服务“" + state.config.name + "”已关闭输出：" + windows_last_error("");
                    return ReadResult::Closed;
                }
                state.read_buffer.append(buffer, got);
                if (state.read_buffer.size() > 16ull * 1024 * 1024) {
                    error = "MCP 服务“" + state.config.name + "”单行输出超过 16MB 上限，已断开。";
                    return ReadResult::Error;
                }
                continue;
            }
            drain_stderr(state);
            if (state.process && WaitForSingleObject(state.process, 0) == WAIT_OBJECT_0) {
                // 进程退出前可能还有极少量未读数据，给一次短暂机会再判定断开。
                if (available > 0) continue;
                drain_stderr(state);
                error = "MCP 服务“" + state.config.name + "”已退出。";
                if (!state.stderr_tail.empty()) error += "\nstderr：" + trim(redact(state, state.stderr_tail));
                return ReadResult::Closed;
            }
            if (std::chrono::steady_clock::now() >= deadline) return ReadResult::Timeout;
            Sleep(10);
        }
    }

    json send_request(ServerState& state, const std::string& method, const json& params, int timeout_ms) {
        if (!state.running) throw AgentError("MCP 服务未运行：" + state.config.name);
        if (state.config.is_http()) return http_send_request(state, method, params, timeout_ms);
        if (cancel_requested()) throw CancelledByUser("已取消等待 MCP 服务响应。");
        const long long id = state.next_id++;
        json message = {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}};
        if (!params.is_null()) message["params"] = params;
        std::string error;
        if (!write_message(state, message, error)) throw AgentError(redact(state, error));

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
        while (true) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (remaining <= 0) throw AgentError("MCP 请求超时（" + state.config.name + " / " + method + "，超过 " + std::to_string(timeout_ms / 1000) + " 秒）。");
            std::string line;
            const ReadResult status = read_line(state, static_cast<int>(remaining), line, error);
            if (status == ReadResult::Cancelled) throw CancelledByUser("已取消等待 MCP 服务响应。");
            if (status == ReadResult::Timeout) {
                throw AgentError("MCP 请求超时（" + state.config.name + " / " + method + "，超过 " + std::to_string(timeout_ms / 1000) + " 秒）。");
            }
            if (status == ReadResult::Closed || status == ReadResult::Error) {
                const std::string safe_error = redact(state, error);
                state.error = safe_error;
                throw AgentError(safe_error);
            }
            if (!json_nesting_safe(line)) {
                state.error = "MCP 服务“" + state.config.name + "”返回的 JSON 嵌套过深，已拒绝解析。";
                throw AgentError(state.error);
            }
            json incoming;
            try {
                incoming = json::parse(line);
            } catch (const std::exception&) {
                continue; // 忽略服务端非 JSON 调试输出。
            }
            if (!incoming.is_object()) continue;
            if (incoming.contains("method")) {
                // 服务端发来的通知直接忽略；服务端发来的请求回复「方法不支持」。
                if (incoming.contains("id") && !incoming.at("id").is_null()) {
                    json reply = {{"jsonrpc", "2.0"}, {"id", incoming.at("id")},
                                  {"error", {{"code", -32601}, {"message", "Method not supported by CMDAgent MCP client"}}}};
                    std::string reply_error;
                    write_message(state, reply, reply_error);
                }
                continue;
            }
            if (!incoming.contains("id") || incoming.at("id").is_null()) continue;
            bool id_match = false;
            if (incoming.at("id").is_number_integer() && incoming.at("id").get<long long>() == id) id_match = true;
            else if (incoming.at("id").is_string() && incoming.at("id").get<std::string>() == std::to_string(id)) id_match = true;
            if (!id_match) continue;
            if (incoming.contains("error") && !incoming.at("error").is_null()) {
                const json& err = incoming.at("error");
                std::string detail = err.is_object() ? err.value("message", dump_json(err)) : dump_json(err);
                if (err.is_object() && err.contains("code")) detail = "[" + dump_json(err.at("code")) + "] " + detail;
                detail = redact(state, detail);
                throw AgentError("MCP 服务“" + state.config.name + "”返回错误（" + method + "）：" + detail);
            }
            if (incoming.contains("result")) return incoming.at("result");
            return json::object();
        }
    }

    void send_notification(ServerState& state, const std::string& method, const json& params = nullptr) {
        if (state.config.is_http()) {
            http_notify(state, method, params, std::max(1, state.config.timeout) * 1000);
            return;
        }
        json message = {{"jsonrpc", "2.0"}, {"method", method}};
        if (!params.is_null()) message["params"] = params;
        std::string error;
        if (!write_message(state, message, error)) throw AgentError(redact(state, error));
    }

    bool start_state(ServerState& state, std::string* out_error, int timeout_override_ms = 0) {
        state.last_attempt = std::chrono::steady_clock::now();
        state.has_attempt = true;
        auto fail = [&](const std::string& message) {
            const std::string safe_message = redact(state, message);
            state.error = safe_message;
            if (state.config.is_http()) {
                state.session_id.clear();
                state.tools.clear();
                state.running = false;
            } else {
                close_handles(state, true);
                state.tools.clear();
            }
            if (out_error) *out_error = safe_message;
            return false;
        };
        const bool http_transport = state.config.is_http();
        if (http_transport) {
            state.session_id.clear();
            state.tools.clear();
            state.running = false;
        } else {
            stop_state(state);
        }
        state.error.clear();
        state.tools.clear();
        state.read_buffer.clear();
        state.next_id = 1;
        state.session_id.clear();
        state.protocol_version = "2025-06-18";
        if (!state.config.enabled) return fail("MCP 服务“" + state.config.name + "”已禁用。");
        std::string error;
        if (!http_transport && !spawn(state, error)) return fail(error);
        state.running = true;
        try {
            const int timeout_ms = timeout_override_ms > 0 ? timeout_override_ms : std::max(1, state.config.timeout) * 1000;
            const json init_params = {
                {"protocolVersion", "2025-06-18"},
                {"capabilities", json::object()},
                {"clientInfo", {{"name", "CMDAgent"}, {"version", kAppVersion}}}
            };
            send_request(state, "initialize", init_params, timeout_ms);
            send_notification(state, "notifications/initialized");
            std::string cursor;
            int page = 0;
            do {
                json params = json::object();
                if (!cursor.empty()) params["cursor"] = cursor;
                const json result = send_request(state, "tools/list", params, timeout_ms);
                if (result.is_object() && result.contains("tools") && result.at("tools").is_array()) {
                    for (const json& item : result.at("tools")) {
                        if (!item.is_object()) continue;
                        if (state.tools.size() >= 256) break; // 防止恶意/异常服务返回海量工具耗尽内存与上下文
                        const std::string tool_name = item.value("name", "");
                        if (trim(tool_name).empty() || tool_name.size() > 256) continue;
                        McpToolInfo info;
                        info.server = state.config.name;
                        info.name = tool_name;
                        info.exposed_name = mcp_exposed_tool_name(info.server, tool_name);
                        int suffix = 2;
                        while (find_tool_anywhere(info.exposed_name)) {
                            std::string base = mcp_exposed_tool_name(info.server, tool_name);
                            if (base.size() > 60) base.resize(60);
                            info.exposed_name = base + "_" + std::to_string(suffix++);
                        }
                        info.description = truncate_utf8(redact(state, sanitize_display_text(item.value("description", ""), 4000)), 2000);
                        if (item.contains("inputSchema") && item.at("inputSchema").is_object()) {
                            info.input_schema = item.at("inputSchema");
                        } else if (item.contains("input_schema") && item.at("input_schema").is_object()) {
                            info.input_schema = item.at("input_schema");
                        } else {
                            info.input_schema = {{"type", "object"}, {"properties", json::object()}};
                        }
                        redact_state_json(state, info.input_schema);
                        if (info.input_schema.is_object() && !info.input_schema.contains("type")) {
                            info.input_schema["type"] = "object";
                        }
                        if (!info.input_schema.is_object() || !info.input_schema.contains("properties")) {
                            info.input_schema = {{"type", "object"}, {"properties", json::object()}};
                        }
                        if (dump_json(info.input_schema).size() > 64 * 1024) {
                            info.input_schema = {{"type", "object"}, {"properties", json::object()}};
                        }
                        state.tools.push_back(std::move(info));
                    }
                }
                cursor.clear();
                if (result.is_object() && result.contains("nextCursor") && result.at("nextCursor").is_string()) {
                    cursor = result.at("nextCursor").get<std::string>();
                }
                ++page;
            } while (!cursor.empty() && page < 50);
            state.running = true;
            state.error.clear();
            return true;
        } catch (const std::exception& exception) {
            return fail(exception.what());
        }
    }

    bool find_tool_anywhere(const std::string& exposed_name) const {
        for (const ServerState& state : servers) {
            for (const McpToolInfo& tool : state.tools) {
                if (tool.exposed_name == exposed_name) return true;
            }
        }
        return false;
    }

    bool ping_state(ServerState& state, std::string& error) {
        const int timeout_ms = std::min(std::max(1, state.config.timeout) * 1000, 3000);
        try {
            send_request(state, "ping", nullptr, timeout_ms);
            return true;
        } catch (const CancelledByUser&) {
            throw;
        } catch (const AgentError& exception) {
            const std::string detail = exception.what();
            // 部分服务未实现可选 ping 方法但明确返回 JSON-RPC -32601 / Method not found，说明服务本身可达。
            if (detail.find("[-32601]") != std::string::npos || lower_ascii(detail).find("method not found") != std::string::npos) {
                return true;
            }
            error = detail;
            return false;
        }
    }

    void mark_unreachable(ServerState& state, const std::string& message) {
        if (state.config.is_http()) {
            state.session_id.clear();
            state.tools.clear();
            state.running = false;
        } else {
            close_handles(state, true);
            state.tools.clear();
        }
        state.error = redact(state, message);
        state.last_attempt = std::chrono::steady_clock::now();
        state.has_attempt = true;
    }

    void refresh_connectivity() {
        const auto now = std::chrono::steady_clock::now();
        const auto retry_interval = std::chrono::seconds(15);
        for (ServerState& state : servers) {
            if (!state.config.enabled) continue;
            if (state.running) {
                std::string ping_error;
                if (!ping_state(state, ping_error)) {
                    mark_unreachable(state, "连通性检测失败：" + ping_error);
                }
                continue;
            }
            if (state.has_attempt && now - state.last_attempt < retry_interval) continue;
            std::string reconnect_error;
            const int probe_timeout_ms = std::min(std::max(1, state.config.timeout), 5) * 1000;
            if (!start_state(state, &reconnect_error, probe_timeout_ms)) {
                state.error = reconnect_error;
            }
        }
    }

    void stop_all() {
        for (ServerState& state : servers) stop_state(state);
    }
};

McpManager::McpManager(AppConfig& config, const fs::path& default_cwd)
    : impl_(std::make_unique<Impl>(config, default_cwd)) {}

McpManager::~McpManager() = default;

void McpManager::start_all() {
    for (auto& state : impl_->servers) {
        if (!state.config.enabled) {
            state.error = "已禁用";
            continue;
        }
        std::string error;
        if (!impl_->start_state(state, &error)) {
            state.error = error;
        }
    }
}

void McpManager::refresh_connectivity() { impl_->refresh_connectivity(); }

bool McpManager::start_server(const std::string& name, std::string* error) {
    auto* state = impl_->find_server(name);
    if (!state) {
        if (error) *error = "未知 MCP 服务：" + name;
        return false;
    }
    return impl_->start_state(*state, error);
}

void McpManager::stop_server(const std::string& name) {
    if (auto* state = impl_->find_server(name)) impl_->stop_state(*state);
}

bool McpManager::restart_server(const std::string& name, std::string* error) {
    auto* state = impl_->find_server(name);
    if (!state) {
        if (error) *error = "未知 MCP 服务：" + name;
        return false;
    }
    impl_->stop_state(*state);
    return impl_->start_state(*state, error);
}

void McpManager::stop_all() { impl_->stop_all(); }

std::vector<McpServerStatus> McpManager::statuses() const {
    std::vector<McpServerStatus> result;
    for (const auto& state : impl_->servers) {
        McpServerStatus status;
        status.name = state.config.name;
        status.enabled = state.config.enabled;
        status.running = state.running;
        status.error = sanitize_display_text(state.error, 500);
        if (state.config.is_http()) {
            status.transport = "http";
            status.endpoint = state.config.url;
            status.command = "HTTP(S) " + state.config.url;
        } else {
            status.transport = "stdio";
            status.command = utf8_from_wide(build_command_line_display(state.config));
        }
        status.tool_count = static_cast<int>(state.tools.size());
        result.push_back(std::move(status));
    }
    return result;
}

std::vector<McpToolInfo> McpManager::tools() const {
    std::vector<McpToolInfo> result;
    for (const auto& state : impl_->servers) {
        if (!state.running) continue;
        for (const McpToolInfo& tool : state.tools) result.push_back(tool);
    }
    return result;
}

json McpManager::tool_schemas() const {
    json schemas = json::array();
    for (const auto& state : impl_->servers) {
        if (!state.running) continue;
        for (const McpToolInfo& tool : state.tools) {
            std::string description = trim(tool.description);
            if (description.empty()) description = "调用 MCP 服务 " + tool.server + " 的工具 " + tool.name + "。";
            description = "[MCP:" + tool.server + "] " + description;
            if (description.size() > 1200) {
                bool truncated = false;
                description = utf8_prefix(description, 1200, truncated) + (truncated ? "…" : "");
            }
            json parameters = tool.input_schema.is_object() ? tool.input_schema : json{{"type", "object"}, {"properties", json::object()}};
            schemas.push_back(json{{"type", "function"}, {"function", {
                {"name", tool.exposed_name}, {"description", description}, {"parameters", parameters}
            }}});
        }
    }
    return schemas;
}

const McpToolInfo* McpManager::find_tool(const std::string& exposed_name) const {
    return impl_->find_tool(exposed_name);
}

std::string McpManager::call_tool(const std::string& exposed_name, const json& arguments) {
    const McpToolInfo* tool = impl_->find_tool(exposed_name);
    if (!tool) throw AgentError("未知或未连接的 MCP 工具：" + exposed_name);
    auto* state = impl_->find_server(tool->server);
    if (!state || !state->running) throw AgentError("MCP 服务未运行：" + tool->server + "（可使用 /mcp restart " + tool->server + " 重启）。");
    std::string server_name = tool->server;
    std::string tool_name = tool->name;
    const int timeout_ms = std::max(1, state->config.timeout) * 1000;
    json params = {{"name", tool_name}, {"arguments", arguments.is_object() ? arguments : json::object()}};
    json result;
    try {
        result = impl_->send_request(*state, "tools/call", params, timeout_ms);
    } catch (const AgentError& error) {
        if (state->process && WaitForSingleObject(state->process, 0) == WAIT_OBJECT_0) {
            const std::string message = impl_->redact(*state, std::string(error.what()) + "（MCP 服务进程已退出，工具列表已失效）");
            impl_->close_handles(*state, true);
            state->tools.clear();
            state->error = message;
            throw AgentError(message);
        }
        throw;
    }
    std::string content;
    bool saw_structured = false;
    if (result.is_object() && result.contains("content") && result.at("content").is_array()) {
        for (const json& item : result.at("content")) {
            if (!item.is_object()) continue;
            const std::string type = item.value("type", "");
            if (type == "text" && item.contains("text") && item.at("text").is_string()) {
                if (!content.empty()) content += "\n";
                content += item.at("text").get<std::string>();
            } else if (type == "resource" && item.contains("resource") && item.at("resource").is_object()) {
                const json& resource = item.at("resource");
                if (!content.empty()) content += "\n";
                content += "[resource " + resource.value("uri", "") + "]\n";
                if (resource.contains("text") && resource.at("text").is_string()) content += resource.at("text").get<std::string>();
                else content += dump_json(resource);
            } else {
                if (!content.empty()) content += "\n";
                content += "[" + (type.empty() ? "item" : type) + "] " + dump_json(item);
            }
        }
    }
    if (content.empty() && result.is_object() && result.contains("structuredContent")) {
        content = dump_json(result.at("structuredContent"), 2);
        saw_structured = true;
    }
    // 服务端可能在工具结果中回显请求头/env；返回给模型和写入会话前统一脱敏。
    content = impl_->redact(*state, content);
    bool is_error = false;
    if (result.is_object()) {
        if (result.contains("isError") && result.at("isError").is_boolean()) is_error = result.at("isError").get<bool>();
        if (result.contains("is_error") && result.at("is_error").is_boolean()) is_error = result.at("is_error").get<bool>();
    }
    json output = {{"ok", !is_error}, {"server", server_name}, {"tool", tool_name}, {"is_error", is_error}, {"content", content}};
    if (result.is_object() && result.contains("structuredContent")) {
        output["structured_content"] = result.at("structuredContent");
        impl_->redact_state_json(*state, output["structured_content"]);
    }
    if (!saw_structured && content.empty()) output["content"] = "（MCP 工具没有返回文本内容）";
    return dump_json(output, 2);
}

std::string McpManager::summarize() const {
    std::string text;
    for (const auto& state : impl_->servers) {
        if (!text.empty()) text += "\n";
        text += "- " + state.config.name;
        if (!state.config.enabled) {
            text += "（已禁用）";
        } else if (state.running) {
            text += "（运行中，工具 " + std::to_string(state.tools.size()) + " 个";
            if (!state.tools.empty()) {
                text += "：";
                std::size_t limit = std::min<std::size_t>(state.tools.size(), 12);
                for (std::size_t index = 0; index < limit; ++index) {
                    if (index > 0) text += "、";
                    text += state.tools[index].exposed_name;
                }
                if (state.tools.size() > limit) text += " 等";
            }
            text += "）";
        } else {
            text += "（未启动";
            if (!trim(state.error).empty()) text += "：" + truncate_utf8(sanitize_display_text(state.error, 500), 160);
            text += "）";
        }
    }
    if (text.empty()) return "（未配置 MCP 服务）";
    return text;
}

int McpManager::running_count() const {
    int count = 0;
    for (const auto& state : impl_->servers) {
        if (state.running) ++count;
    }
    return count;
}

int McpManager::tool_count() const {
    int count = 0;
    for (const auto& state : impl_->servers) {
        if (state.running) count += static_cast<int>(state.tools.size());
    }
    return count;
}

bool McpManager::add_server(const McpServerConfig& server, std::string* error) {
    auto fail = [&](const std::string& message) {
        if (error) *error = message;
        return false;
    };
    if (trim(server.name).empty()) return fail("MCP 服务名称不能为空。");
    if (!trim(server.url).empty() && !trim(server.transport).empty() && iequals(server.transport, "stdio")) {
        return fail("MCP 服务不能同时声明 stdio transport 和 url。");
    }
    McpServerConfig normalized = server;
    try {
        normalized.name = normalize_mcp_server_name(server.name);
    } catch (const ConfigError& exception) {
        return fail(exception.what());
    }
    normalized.command = trim(server.command);
    normalized.url = trim(server.url);
    std::map<std::string, std::string> validated_headers;
    for (const auto& [key, value] : normalized.headers) {
        try {
            const std::string valid_key = validate_mcp_header(key, value);
            if (!valid_key.empty()) validated_headers[valid_key] = value;
        } catch (const ConfigError& exception) {
            return fail(exception.what());
        }
    }
    normalized.headers = validated_headers;
    if (!normalized.url.empty()) {
        try {
            normalized.url = normalize_mcp_server_url(normalized.url, normalized.name, normalized.enabled && !normalized.headers.empty());
        } catch (const ConfigError& exception) {
            return fail(exception.what());
        }
        normalized.transport = "http";
        normalized.command.clear();
        normalized.args.clear();
        normalized.env.clear();
        normalized.cwd.clear();
    } else {
        if (iequals(normalized.transport, "http") || iequals(normalized.transport, "https") || iequals(normalized.transport, "streamable-http")) {
            return fail("HTTP MCP 服务必须提供 url。");
        }
        if (trim(normalized.command).empty()) return fail("MCP 服务启动命令不能为空（HTTP 服务请用 url 配置）。");
        normalized.transport = "stdio";
        normalized.url.clear();
        normalized.headers.clear();
    }
    if (impl_->find_server(normalized.name)) return fail("已存在同名 MCP 服务：" + normalized.name);
    if (normalized.timeout <= 0) normalized.timeout = 30;
    Impl::ServerState state;
    state.config = normalized;
    impl_->servers.push_back(std::move(state));
    // 同步到 AppConfig 并持久化。
    impl_->config.mcp.servers.clear();
    for (const auto& item : impl_->servers) impl_->config.mcp.servers.push_back(item.config);
    try {
        if (!impl_->config.persist()) return fail("保存 MCP 配置失败：写入未成功（请检查配置目录权限）。");
    } catch (const std::exception& exception) {
        return fail(std::string("保存 MCP 配置失败：") + exception.what());
    }
    return true;
}

bool McpManager::remove_server(const std::string& name, std::string* error) {
    auto fail = [&](const std::string& message) {
        if (error) *error = message;
        return false;
    };
    for (auto it = impl_->servers.begin(); it != impl_->servers.end(); ++it) {
        if (!iequals(it->config.name, name)) continue;
        impl_->stop_state(*it);
        impl_->servers.erase(it);
        impl_->config.mcp.servers.clear();
        for (const auto& item : impl_->servers) impl_->config.mcp.servers.push_back(item.config);
        try {
            if (!impl_->config.persist()) return fail("保存 MCP 配置失败：写入未成功（请检查配置目录权限）。");
        } catch (const std::exception& exception) {
            return fail(std::string("保存 MCP 配置失败：") + exception.what());
        }
        return true;
    }
    return fail("未知 MCP 服务：" + name);
}

bool McpManager::set_enabled(const std::string& name, bool enabled, std::string* error) {
    auto* state = impl_->find_server(name);
    if (!state) {
        if (error) *error = "未知 MCP 服务：" + name;
        return false;
    }
    state->config.enabled = enabled;
    if (!enabled) {
        impl_->stop_state(*state);
        state->error = "已禁用";
    }
    impl_->config.mcp.servers.clear();
    for (const auto& item : impl_->servers) impl_->config.mcp.servers.push_back(item.config);
    try {
        if (!impl_->config.persist()) {
            if (error) *error = "保存 MCP 配置失败：写入未成功（请检查配置目录权限）。";
            return false;
        }
    } catch (const std::exception& exception) {
        if (error) *error = std::string("保存 MCP 配置失败：") + exception.what();
        return false;
    }
    if (enabled) {
        std::string start_error;
        if (!impl_->start_state(*state, &start_error)) {
            if (error) *error = start_error;
            return false;
        }
    }
    return true;
}

} // namespace cmdagent
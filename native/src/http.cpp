#include "cmdagent/http.hpp"

#include <winhttp.h>
#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>

namespace cmdagent {
namespace {

struct ParsedUrl {
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = 0;
    bool secure = false;
};

bool parse_http_url(const std::string& url, ParsedUrl& out, std::string& error) {
    if (url.empty()) { error = "URL 不能为空。"; return false; }
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7F) { error = "URL 不能包含空白或控制字符。"; return false; }
    }
    const std::size_t scheme_sep = url.find("://");
    if (scheme_sep != std::string::npos) {
        const std::size_t authority_end = url.find_first_of("/?#", scheme_sep + 3);
        const std::string authority = url.substr(scheme_sep + 3, (authority_end == std::string::npos ? url.size() : authority_end) - (scheme_sep + 3));
        if (authority.find('@') != std::string::npos) { error = "URL 不允许包含用户名或密码。"; return false; }
    }
    std::wstring wide;
    try { wide = wide_from_utf8(url); } catch (const std::exception&) { error = "URL 编码无效。"; return false; }
    URL_COMPONENTSW components{};
    components.dwStructSize = sizeof(components);
    components.dwSchemeLength = 1;
    components.dwHostNameLength = 1;
    components.dwUrlPathLength = 1;
    components.dwExtraInfoLength = 1;
    if (!WinHttpCrackUrl(wide.c_str(), static_cast<DWORD>(wide.size()), 0, &components)) {
        error = "无效的 URL：" + url;
        return false;
    }
    std::wstring scheme;
    if (components.lpszScheme && components.dwSchemeLength) scheme.assign(components.lpszScheme, components.dwSchemeLength);
    const std::string scheme_utf8 = lower_ascii(utf8_from_wide(scheme));
    if (scheme_utf8 != "http" && scheme_utf8 != "https") {
        error = "仅支持 http:// 或 https:// URL：" + url;
        return false;
    }
    out.secure = scheme_utf8 == "https";
    if (components.lpszHostName && components.dwHostNameLength) out.host.assign(components.lpszHostName, components.dwHostNameLength);
    if (out.host.empty()) { error = "URL 缺少主机名：" + url; return false; }
    if (components.lpszUrlPath && components.dwUrlPathLength) out.path.assign(components.lpszUrlPath, components.dwUrlPathLength);
    if (components.lpszExtraInfo && components.dwExtraInfoLength) out.path.append(components.lpszExtraInfo, components.dwExtraInfoLength);
    if (out.path.empty()) out.path = L"/";
    out.port = components.nPort;
    if (out.port == 0) out.port = out.secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
    return true;
}

bool is_non_public_ipv4(const unsigned char* b) {
    const unsigned int a = b[0], c = b[1], d = b[2];
    if (a == 0 || a == 10 || a == 127) return true; // 0/8, 10/8, loopback
    if (a == 100 && c >= 64 && c <= 127) return true; // CGNAT 100.64/10
    if (a == 169 && c == 254) return true; // link-local
    if (a == 172 && c >= 16 && c <= 31) return true; // 172.16/12
    if (a == 192 && c == 168) return true; // 192.168/16
    if (a == 192 && c == 0 && (d == 0 || d == 2)) return true; // 192.0.0/24, 192.0.2/24
    if (a == 192 && c == 88 && d == 99) return true; // 6to4 relay
    if (a == 198 && (c == 18 || c == 19)) return true; // benchmarking 198.18/15
    if (a == 198 && c == 51 && d == 100) return true; // TEST-NET-2
    if (a == 203 && c == 0 && d == 113) return true; // TEST-NET-3
    if (a >= 224) return true; // multicast + reserved + broadcast
    return false;
}

bool is_non_public_ipv6(const unsigned char* b) {
    bool all_zero_prefix = true;
    for (int i = 0; i < 10; ++i) if (b[i] != 0) { all_zero_prefix = false; break; }
    // :: and ::1
    if (all_zero_prefix && b[10] == 0 && b[11] == 0 && b[12] == 0 && b[13] == 0 && b[14] == 0 && (b[15] <= 1)) return true;
    // IPv4-mapped ::ffff:0:0/96
    if (all_zero_prefix && b[10] == 0xff && b[11] == 0xff) return is_non_public_ipv4(b + 12);
    // NAT64 64:ff9b::/96
    if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xff && b[3] == 0x9b && b[4] == 0 && b[5] == 0 && b[6] == 0 && b[7] == 0 &&
        b[8] == 0 && b[9] == 0 && b[10] == 0 && b[11] == 0) return is_non_public_ipv4(b + 12);
    if ((b[0] & 0xfe) == 0xfc) return true; // fc00::/7 unique local
    if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) return true; // fe80::/10 link-local
    if (b[0] == 0xff) return true; // ff00::/8 multicast
    if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0d && b[3] == 0xb8) return true; // 2001:db8::/32 doc
    return false;
}

bool ip_address_is_non_public(const sockaddr* address) {
    if (!address) return true;
    if (address->sa_family == AF_INET) {
        const auto* sin = reinterpret_cast<const sockaddr_in*>(address);
        const auto* b = reinterpret_cast<const unsigned char*>(&sin->sin_addr);
        return is_non_public_ipv4(b);
    }
    if (address->sa_family == AF_INET6) {
        const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(address);
        return is_non_public_ipv6(sin6->sin6_addr.s6_addr);
    }
    return true;
}

bool host_resolves_to_public_address(std::wstring host, std::string& error) {
    while (!host.empty() && (host.front() == L'[' || host.back() == L']')) {
        if (host.front() == L'[') host.erase(host.begin());
        else host.pop_back();
    }
    if (host.empty()) { error = "缺少主机名"; return false; }
    const std::string host_utf8 = lower_ascii(utf8_from_wide(host));
    if (host_utf8 == "localhost" || host_utf8.ends_with(".localhost")) {
        error = "目标是本机地址 [" + host_utf8 + "]";
        return false;
    }
    static std::once_flag wsa_once;
    static int wsa_error = 0;
    std::call_once(wsa_once, [] {
        WSADATA data{};
        wsa_error = WSAStartup(MAKEWORD(2, 2), &data);
    });
    if (wsa_error != 0) {
        error = "无法初始化网络地址解析";
        return false;
    }
    addrinfoW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfoW* result = nullptr;
    const int rc = GetAddrInfoW(host.c_str(), nullptr, &hints, &result);
    if (rc != 0 || !result) {
        error = "无法解析主机名 [" + host_utf8 + "]";
        return false;
    }
    bool public_found = false;
    bool blocked = false;
    for (addrinfoW* item = result; item; item = item->ai_next) {
        if (ip_address_is_non_public(item->ai_addr)) blocked = true;
        else public_found = true;
    }
    FreeAddrInfoW(result);
    if (blocked || !public_found) {
        error = "目标主机 [" + host_utf8 + "] 解析到本机、内网、链路本地或保留地址";
        return false;
    }
    return true;
}

struct AsyncOp {
    std::recursive_mutex mutex;
    HINTERNET session = nullptr;
    HINTERNET connect = nullptr;
    HINTERNET request = nullptr;
    HINTERNET closing_request = nullptr;
    HANDLE done_event = nullptr;
    HANDLE closed_event = nullptr;
    HANDLE data_event = nullptr;

    bool callback_installed = false;
    bool finished = false;
    bool closing = false;
    bool success = false;
    bool failed = false;
    DWORD error_code = 0;
    std::string error_text;
    int status = 0;
    std::map<std::string, std::string> headers;
    std::string pending;
    std::vector<char> read_buffer;
    std::size_t received_total = 0;
    std::size_t max_body_bytes = 64 * 1024 * 1024;
    bool too_large = false;

    ~AsyncOp() {
        // 仅在尚未进入异步关闭流程时兜底释放（此时还没有注册回调，可从本线程安全关闭）。
        if (request) { WinHttpCloseHandle(request); request = nullptr; }
        if (connect) { WinHttpCloseHandle(connect); connect = nullptr; }
        if (session) { WinHttpCloseHandle(session); session = nullptr; }
        if (done_event) CloseHandle(done_event);
        if (closed_event) CloseHandle(closed_event);
        if (data_event) CloseHandle(data_event);
    }
};

void finish_success_locked(AsyncOp* op) {
    if (op->finished) return;
    op->finished = true;
    op->success = true;
    if (op->done_event) SetEvent(op->done_event);
}

void finish_error_locked(AsyncOp* op, DWORD code, const std::string& text) {
    if (op->finished) return;
    op->finished = true;
    op->failed = true;
    op->error_code = code;
    op->error_text = text;
    if (op->done_event) SetEvent(op->done_event);
}

void parse_raw_headers(AsyncOp* op, HINTERNET handle) {
    DWORD size = 0;
    WinHttpQueryHeaders(handle, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER, &size, WINHTTP_NO_HEADER_INDEX);
    if (size == 0) return;
    std::wstring raw(size / sizeof(wchar_t) + 1, L'\0');
    if (!WinHttpQueryHeaders(handle, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, raw.data(), &size, WINHTTP_NO_HEADER_INDEX)) return;
    raw.resize(size / sizeof(wchar_t));
    while (!raw.empty() && raw.back() == L'\0') raw.pop_back();
    const std::string text = utf8_from_wide(raw);
    std::istringstream lines(text);
    std::string line;
    bool first_line = true;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (first_line) { first_line = false; continue; }
        if (line.empty()) continue;
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string name = lower_ascii(trim(line.substr(0, colon)));
        const std::string value = trim(line.substr(colon + 1));
        if (name.empty()) continue;
        auto found = op->headers.find(name);
        if (found == op->headers.end()) op->headers.emplace(name, value);
        else if (name == "set-cookie") found->second += "\n" + value;
        else found->second += ", " + value;
    }
}

void CALLBACK http_status_callback(HINTERNET handle, DWORD_PTR context, DWORD status, LPVOID info, DWORD length) {
    auto* op = reinterpret_cast<AsyncOp*>(context);
    if (!op) return;
    std::lock_guard<std::recursive_mutex> lock(op->mutex);
    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        if (handle == op->closing_request && op->closed_event) SetEvent(op->closed_event);
        return;
    }
    if (op->closing || op->finished) return;
    switch (status) {
        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE: {
            if (!WinHttpReceiveResponse(op->request, nullptr)) {
                const DWORD code = GetLastError();
                if (code != ERROR_IO_PENDING) finish_error_locked(op, code, "接收 HTTP 响应失败");
            }
            break;
        }
        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE: {
            DWORD status_code = 0;
            DWORD status_size = sizeof(status_code);
            if (!WinHttpQueryHeaders(op->request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                     WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_size, WINHTTP_NO_HEADER_INDEX)) {
                finish_error_locked(op, GetLastError(), "读取 HTTP 状态码失败");
                break;
            }
            op->status = static_cast<int>(status_code);
            parse_raw_headers(op, op->request);
            if (!WinHttpQueryDataAvailable(op->request, nullptr)) {
                const DWORD code = GetLastError();
                if (code != ERROR_IO_PENDING) finish_error_locked(op, code, "读取 HTTP 响应失败");
            }
            break;
        }
        case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE: {
            const DWORD available = info ? *static_cast<DWORD*>(info) : 0;
            if (available == 0) {
                finish_success_locked(op);
                break;
            }
            const DWORD want = std::min<DWORD>(available, 8192);
            op->read_buffer.assign(want, '\0');
            if (!WinHttpReadData(op->request, op->read_buffer.data(), want, nullptr)) {
                const DWORD code = GetLastError();
                if (code != ERROR_IO_PENDING) finish_error_locked(op, code, "读取 HTTP 响应失败");
            }
            break;
        }
        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE: {
            if (length > 0 && info) {
                if (op->received_total + length > op->max_body_bytes) {
                    op->too_large = true;
                    finish_error_locked(op, 0, "HTTP 响应超过允许的大小上限");
                    break;
                }
                op->received_total += length;
                op->pending.append(static_cast<const char*>(info), length);
                if (op->data_event) SetEvent(op->data_event);
                if (!WinHttpQueryDataAvailable(op->request, nullptr)) {
                    const DWORD code = GetLastError();
                    if (code != ERROR_IO_PENDING) finish_error_locked(op, code, "读取 HTTP 响应失败");
                }
            } else {
                finish_success_locked(op);
            }
            break;
        }
        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
            const auto* result = static_cast<const WINHTTP_ASYNC_RESULT*>(info);
            const DWORD code = result ? result->dwError : GetLastError();
            finish_error_locked(op, code, "HTTP 请求失败");
            break;
        }
        case WINHTTP_CALLBACK_STATUS_SECURE_FAILURE: {
            finish_error_locked(op, ERROR_WINHTTP_SECURE_FAILURE, "HTTPS/TLS 安全连接失败（证书或协议不受支持）");
            break;
        }
        default:
            break;
    }
}

// 关闭 request 句柄并等待 HANDLE_CLOSING 回调，随后关闭 connect/session。
// 关键点：WinHttpCloseHandle 与回调里的 WinHttp* 调用都在同一把递归锁内串行化。
void close_request_and_wait(AsyncOp* op) {
    HINTERNET request = nullptr;
    bool wait_closing = false;
    {
        std::lock_guard<std::recursive_mutex> lock(op->mutex);
        op->closing = true;
        request = op->request;
        op->request = nullptr;
        if (request && op->callback_installed) {
            op->closing_request = request;
            if (op->closed_event) ResetEvent(op->closed_event);
            wait_closing = true;
        } else {
            op->closing_request = nullptr;
        }
        if (request) WinHttpCloseHandle(request);
    }
    if (request && wait_closing) {
        WaitForSingleObject(op->closed_event, 5000);
    }
    std::lock_guard<std::recursive_mutex> lock(op->mutex);
    op->closing_request = nullptr;
    if (op->connect) { WinHttpCloseHandle(op->connect); op->connect = nullptr; }
    if (op->session) { WinHttpCloseHandle(op->session); op->session = nullptr; }
}

std::string timeout_error_text() {
    return "请求超时";
}

} // namespace

std::string http_url_encode(const std::string& value) {
    std::string result;
    char escaped[4];
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') result.push_back(static_cast<char>(c));
        else {
            std::snprintf(escaped, sizeof(escaped), "%%%02X", c);
            result += escaped;
        }
    }
    return result;
}

bool validate_public_http_url(const std::string& url, std::string& error) {
    ParsedUrl parts;
    if (!parse_http_url(url, parts, error)) return false;
    if (!host_resolves_to_public_address(parts.host, error)) return false;
    return true;
}

HttpResult http_request(const HttpRequestOptions& options) {
    HttpResult result;
    if (cancel_requested()) {
        result.cancelled = true;
        result.error = "已取消请求。";
        return result;
    }
    ParsedUrl parts;
    if (!parse_http_url(options.url, parts, result.error)) return result;

    const std::string method = options.method.empty() ? "GET" : options.method;
    const std::wstring wide_method = wide_from_utf8(method);
    const DWORD flags = parts.secure ? WINHTTP_FLAG_SECURE : 0;

    auto op = std::make_unique<AsyncOp>();
    op->max_body_bytes = options.max_body_bytes ? options.max_body_bytes : (64 * 1024 * 1024);
    op->done_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    op->closed_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    op->data_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!op->done_event || !op->closed_event || !op->data_event) {
        result.error = windows_last_error("无法创建 HTTP 等待事件");
        return result;
    }

    const std::wstring user_agent = L"CMDAgent/" + wide_from_utf8(kAppVersion);
    op->session = WinHttpOpen(user_agent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    if (!op->session) {
        result.error = windows_last_error("无法初始化 WinHTTP");
        return result;
    }
    const int timeout_seconds = std::clamp(options.timeout_seconds, 1, 3600);
    const int timeout_ms = timeout_seconds * 1000;
    WinHttpSetTimeouts(op->session, timeout_ms, timeout_ms, timeout_ms, timeout_ms);
    op->connect = WinHttpConnect(op->session, parts.host.c_str(), parts.port, 0);
    if (!op->connect) {
        result.error = windows_last_error("无法连接服务器 " + utf8_from_wide(parts.host));
        return result;
    }
    op->request = WinHttpOpenRequest(op->connect, wide_method.c_str(), parts.path.c_str(), nullptr,
                                     WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!op->request) {
        result.error = windows_last_error("无法创建 HTTP 请求");
        return result;
    }

    DWORD_PTR context = reinterpret_cast<DWORD_PTR>(op.get());
    if (!WinHttpSetOption(op->request, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context))) {
        result.error = windows_last_error("无法设置 HTTP 请求上下文");
        return result;
    }
    if (!options.follow_redirects) {
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(op->request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
    }

    std::string header_text;
    bool has_accept_encoding = false;
    auto header_name_char = [](unsigned char c) {
        return std::isalnum(c) || c == '!' || c == '#' || c == '$' || c == '%' || c == '&' || c == '\'' ||
               c == '*' || c == '+' || c == '-' || c == '.' || c == '^' || c == '_' || c == '`' || c == '|' || c == '~';
    };
    for (const auto& [name, value] : options.headers) {
        bool valid_name = !name.empty();
        for (unsigned char c : name) if (!header_name_char(c)) { valid_name = false; break; }
        const std::string lower_name = lower_ascii(name);
        if (!valid_name || lower_name == "host" || lower_name == "content-length" || lower_name == "transfer-encoding" ||
            value.find_first_of("\r\n\0") != std::string::npos) {
            result.error = "HTTP 请求头包含非法字符或受保护头。";
            return result;
        }
        if (iequals(name, "Accept-Encoding")) has_accept_encoding = true;
        header_text += name + ": " + value + "\r\n";
    }
    if (!has_accept_encoding) header_text += "Accept-Encoding: identity\r\n";
    const std::wstring wide_headers = wide_from_utf8(header_text);

    const WINHTTP_STATUS_CALLBACK callback = WinHttpSetStatusCallback(
        op->request, http_status_callback,
        WINHTTP_CALLBACK_FLAG_ALL_NOTIFICATIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0);
    if (callback == WINHTTP_INVALID_STATUS_CALLBACK) {
        result.error = windows_last_error("无法注册 HTTP 状态回调");
        return result;
    }
    op->callback_installed = true;

    auto drain_pending = [&](bool invoke_callback) {
        std::string chunk;
        {
            std::lock_guard<std::recursive_mutex> lock(op->mutex);
            chunk.swap(op->pending);
        }
        if (chunk.empty()) return;
        result.body += chunk;
        if (invoke_callback && options.on_chunk) options.on_chunk(chunk);
    };

    if (cancel_requested()) {
        close_request_and_wait(op.get());
        result.cancelled = true;
        result.error = "已取消请求。";
        return result;
    }

    const BOOL sent = WinHttpSendRequest(
        op->request, wide_headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : wide_headers.c_str(),
        wide_headers.empty() ? 0 : static_cast<DWORD>(-1L),
        options.body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(options.body.data()),
        static_cast<DWORD>(options.body.size()), static_cast<DWORD>(options.body.size()), 0);
    if (!sent) {
        const DWORD code = GetLastError();
        if (code != ERROR_IO_PENDING) {
            close_request_and_wait(op.get());
            result.error = windows_last_error("发送 HTTP 请求失败", code);
            return result;
        }
    }

    bool cancelled = false;
    bool timed_out = false;
    // 整体 deadline：WinHttp 的接收超时按次重置，慢速服务器可长期挂起；这里用配置超时作为整体预算。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
    while (true) {
        HANDLE waits[2] = {op->data_event, op->done_event};
        const DWORD wait = WaitForMultipleObjects(2, waits, FALSE, 100);
        drain_pending(true);
        if (cancel_requested()) {
            cancelled = true;
            break;
        }
        if (wait == WAIT_OBJECT_0 + 1) break; // done
        if (wait == WAIT_FAILED) {
            result.error = windows_last_error("等待 HTTP 响应失败");
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            timed_out = true;
            break;
        }
    }

    close_request_and_wait(op.get());
    drain_pending(!cancelled);

    result.status = op->status;
    result.headers = op->headers;
    if (cancelled) {
        result.cancelled = true;
        result.error = "已取消 HTTP 请求。";
        return result;
    }
    if (timed_out) {
        result.error = timeout_error_text();
        return result;
    }
    if (op->failed) {
        result.error = op->error_code == 0 ? op->error_text : windows_last_error(op->error_text, op->error_code);
        if (op->error_code == ERROR_WINHTTP_TIMEOUT) result.error = timeout_error_text();
        return result;
    }
    if (!op->finished || !op->success) {
        result.error = op->error_text.empty() ? std::string("HTTP 请求未完成。") : op->error_text;
        return result;
    }
    result.ok = true;
    return result;
}

} // namespace cmdagent
#pragma once
#include "cmdagent/common.hpp"

namespace cmdagent {

// 可取消的 HTTP 请求参数与结果。底层使用异步 WinHTTP：
// 等待期间以 100ms 轮询 cancel_requested()，Ctrl+C 时立即关闭请求句柄，
// 不会像同步 WinHTTP 那样阻塞到超时。
struct HttpRequestOptions {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    int timeout_seconds = 30;
    std::size_t max_body_bytes = 64 * 1024 * 1024;
    // 为 false 时由调用方自行处理 3xx（web_fetch 需要记录重定向次数与最终地址）。
    bool follow_redirects = true;
    // 在主线程按到达顺序回调响应正文分片（可用于 SSE 流式解析）。
    std::function<void(const std::string&)> on_chunk;
};

struct HttpResult {
    bool ok = false;
    bool cancelled = false;
    int status = 0;
    std::string body;
    std::map<std::string, std::string> headers; // 键为小写
    std::string error;

    std::string header(const std::string& name) const {
        const auto found = headers.find(lower_ascii(name));
        return found == headers.end() ? std::string() : found->second;
    }
};

// 执行一次 HTTP/HTTPS 请求。网络/协议错误不抛异常，返回 ok=false 与 error；
// 用户取消时返回 cancelled=true（error 中也带说明）。
HttpResult http_request(const HttpRequestOptions& options);

// SSRF 防护：解析 URL 主机名（含 DNS 解析）并拒绝本机回环、内网、链路本地、组播、保留与文档地址。
// allow_private_network=true 时由调用方跳过该检查（用于测试或用户显式允许内网访问）。
bool validate_public_http_url(const std::string& url, std::string& error);

// URL 查询参数编码工具（供 API 客户端复用）。
std::string http_url_encode(const std::string& value);

} // namespace cmdagent
#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

struct SearchRequest {
    std::string query;
    std::string ori_question;
    int count = 0;              // 0 = 使用配置 search.max_results
    bool need_content = false;
    int timeout_seconds = 0;    // 0 = 使用配置 search.timeout
};

std::string search_default_endpoint(const std::string& provider);
std::string search_url_host(const std::string& url);
std::string search_resolve_api_key(const AppConfig& config);
bool search_is_configured(const AppConfig& config);

// 调用已配置的搜索 API（默认 DeepSeek Search API），兼容普通 JSON 与 SSE（text/event-stream）流式响应。
// 返回带 ok/provider/query/results/count/streamed 的结果 JSON；配置或网络错误抛出 AgentError。
json execute_web_search(const AppConfig& config, const SearchRequest& request);

} // namespace cmdagent

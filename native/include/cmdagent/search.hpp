#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

struct SearchProviderTemplate {
    std::string id;             // 规范 ID，如 deepseek
    std::string display_name;   // 显示名称，如 DeepSeek 搜索
    std::vector<std::string> aliases; // 中文/英文别名、模板检索用
    std::string endpoint;       // 默认端点（需要用户填写的模板为空）
    std::string api_key_env;    // 默认 API Key 环境变量（免 Key 模板为空）
    bool requires_key = true;
    bool requires_endpoint = false;
    bool supports_stream = false;
    std::string description;
};

struct SearchRequest {
    std::string query;
    std::string ori_question;
    int count = 0;              // 0 = 使用配置 search.max_results
    bool need_content = false;
    int timeout_seconds = 0;    // 0 = 使用配置 search.timeout
};

const std::vector<SearchProviderTemplate>& search_provider_templates();
// 按 ID、显示名、中文/英文别名解析模板（大小写与空格/连字符不敏感）；找不到返回 nullptr。
const SearchProviderTemplate* find_search_provider_template(const std::string& name);
std::string normalize_search_provider_name(const std::string& name);

std::string search_default_endpoint(const std::string& provider);
std::string search_url_host(const std::string& url);
std::string search_resolve_api_key(const AppConfig& config);
bool search_is_configured(const AppConfig& config);

// 调用已配置的搜索 API（默认 DeepSeek Search API），兼容普通 JSON 与 SSE（text/event-stream）流式响应。
// 返回带 ok/provider/query/results/count/streamed 的结果 JSON；配置或网络错误抛出 AgentError。
json execute_web_search(const AppConfig& config, const SearchRequest& request);

} // namespace cmdagent

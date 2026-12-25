#include "cmdagent/client.hpp"

#include <winhttp.h>

namespace cmdagent {
namespace {

struct HandleDeleter {
    void operator()(void* handle) const { if (handle) CloseHandle(handle); }
};
using UniqueHandle = std::unique_ptr<void, HandleDeleter>;

std::string read_response_body(HANDLE request_handle) {
    std::string result;
    DWORD available = 0;
    while (WinHttpQueryDataAvailable(request_handle, &available) && available > 0) {
        std::string chunk(available, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(request_handle, chunk.data(), available, &read) || read == 0) break;
        chunk.resize(read);
        result += chunk;
    }
    return result;
}

std::string compact_json(const json& value) { return dump_json(value).substr(0, 2000); }

std::string extract_error(const std::string& raw) {
    try {
        const json parsed = json::parse(raw);
        if (parsed.is_object()) {
            if (parsed.contains("error") && parsed.at("error").is_object() && parsed.at("error").contains("message")) {
                return parsed.at("error").at("message").get<std::string>().substr(0, 2000);
            }
            return compact_json(parsed);
        }
    } catch (...) {}
    return raw.substr(0, 2000);
}

std::tuple<std::wstring, std::wstring, INTERNET_PORT, bool> parse_url(const std::string& url) {
    const std::wstring wide = wide_from_utf8(url);
    URL_COMPONENTSW components{};
    components.dwStructSize = sizeof(components);
    components.dwSchemeLength = 1;
    components.dwHostNameLength = 1;
    components.dwUrlPathLength = 1;
    components.dwExtraInfoLength = 1;
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &components)) {
        throw OpenAIError("无效 API URL：" + url);
    }
    std::wstring scheme;
    if (components.lpszScheme && components.dwSchemeLength) scheme.assign(components.lpszScheme, components.dwSchemeLength);
    std::wstring host;
    if (components.lpszHostName && components.dwHostNameLength) host.assign(components.lpszHostName, components.dwHostNameLength);
    std::wstring path;
    if (components.lpszUrlPath && components.dwUrlPathLength) path.assign(components.lpszUrlPath, components.dwUrlPathLength);
    std::wstring query;
    if (components.lpszExtraInfo && components.dwExtraInfoLength) query.assign(components.lpszExtraInfo, components.dwExtraInfoLength);
    const bool secure = lower_ascii(utf8_from_wide(scheme)) == "https";
    return {host, path + query, components.nPort, secure};
}

} // namespace

OpenAIClient::OpenAIClient(const ApiConfig& config) : config_(config) {}

json OpenAIClient::chat(const json& messages, const json& tools) {
    if (config_.resolved_api_key().empty()) {
        throw OpenAIError("未配置 API Key。请设置环境变量 " + config_.api_key_env + "，或在配置文件的 api.api_key 中填写。");
    }
    json payload = {
        {"model", config_.model}, {"messages", messages}, {"tools", tools},
        {"tool_choice", "auto"}, {"max_tokens", config_.max_tokens}
    };
    if (config_.temperature.has_value()) payload["temperature"] = *config_.temperature;
    const json response = request_json("POST", "/chat/completions", &payload, nullptr);
    if (!response.contains("choices") || !response.at("choices").is_array() || response.at("choices").empty()) {
        throw OpenAIError("供应商响应缺少 choices[0].message：" + compact_json(response));
    }
    const json& message = response.at("choices").at(0).at("message");
    if (!message.is_object()) throw OpenAIError("供应商返回的 message 不是对象。");
    return message;
}

std::vector<ModelInfo> OpenAIClient::list_models() {
    std::vector<ModelInfo> models;
    std::set<std::string> seen;
    std::string cursor;
    for (int page = 0; page < 50; ++page) {
        std::map<std::string, std::string> query;
        if (!cursor.empty()) {
            query["after"] = cursor;
            query["limit"] = "200";
        }
        const json response = request_json("GET", "/models", nullptr, &query);
        if (!response.contains("data") || !response.at("data").is_array()) throw OpenAIError("供应商 /models 响应中的 data 不是数组。");
        const std::size_t previous = models.size();
        for (const json& item : response.at("data")) {
            if (item.is_string()) {
                ModelInfo info{item.get<std::string>(), {}};
                if (seen.insert(info.id).second) models.push_back(std::move(info));
                continue;
            }
            if (!item.is_object() || !item.contains("id")) continue;
            ModelInfo info{item.at("id").get<std::string>(), item.value("owned_by", "")};
            if (seen.insert(info.id).second) models.push_back(std::move(info));
        }
        const bool has_more = response.value("has_more", false) || response.value("has_next", false);
        std::string next = response.value("next_cursor", "");
        if (next.empty()) next = response.value("next", "");
        if (next.empty()) next = response.value("next_after", "");
        if (!has_more && next.empty()) break;
        if (next.empty() && !response.at("data").empty() && response.at("data").back().is_object() && response.at("data").back().contains("id")) {
            next = response.at("data").back().at("id").get<std::string>();
        }
        cursor = next;
        if (cursor.empty() || models.size() == previous) break;
    }
    return models;
}

std::vector<ModelInfo> OpenAIClient::search_models(const std::string& query, int limit) {
    return filter_models(list_models(), query, limit);
}

json OpenAIClient::request_json(const std::string& method, const std::string& endpoint, const json* payload, const std::map<std::string, std::string>* query) {
    std::string url = config_.base_url + endpoint;
    if (query && !query->empty()) {
        url.push_back(url.find('?') == std::string::npos ? '?' : '&');
        bool first = true;
        for (const auto& [key, value] : *query) {
            if (!first) url.push_back('&');
            first = false;
            char escaped[4];
            for (unsigned char c : key) {
                if (std::isalnum(c) || c == '-' || c == '_' || c == '.') url.push_back(static_cast<char>(c));
                else { std::snprintf(escaped, sizeof(escaped), "%%%02X", c); url += escaped; }
            }
            url.push_back('=');
            for (unsigned char c : value) {
                if (std::isalnum(c) || c == '-' || c == '_' || c == '.') url.push_back(static_cast<char>(c));
                else { std::snprintf(escaped, sizeof(escaped), "%%%02X", c); url += escaped; }
            }
        }
    }
    const auto [host, object_path, port, secure] = parse_url(url);
    UniqueHandle session(WinHttpOpen(L"CMDAgent/0.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) throw OpenAIError(windows_last_error("无法初始化 WinHTTP"));
    WinHttpSetTimeouts(session.get(), config_.timeout * 1000, config_.timeout * 1000, config_.timeout * 1000, config_.timeout * 1000);
    UniqueHandle connection(WinHttpConnect(session.get(), host.c_str(), port, 0));
    if (!connection) throw OpenAIError(redact(windows_last_error("无法连接 API 供应商")));
    const wchar_t* verb = method == "POST" ? L"POST" : method == "GET" ? L"GET" : nullptr;
    if (!verb) throw OpenAIError("不支持的 HTTP 方法：" + method);
    const DWORD request_flags = secure ? WINHTTP_FLAG_SECURE : 0;
    UniqueHandle request(WinHttpOpenRequest(connection.get(), verb, object_path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, request_flags));
    if (!request) throw OpenAIError(redact(windows_last_error("无法创建 API 请求")));

    std::string body;
    std::string headers = "Accept: application/json\r\nContent-Type: application/json\r\n";
    const std::string api_key = config_.resolved_api_key();
    if (!api_key.empty()) headers += "Authorization: Bearer " + api_key + "\r\n";
    for (const auto& [key, value] : config_.extra_headers) headers += key + ": " + value + "\r\n";
    if (payload) body = dump_json(*payload);
    const std::wstring request_headers = wide_from_utf8(headers);
    std::string last_error;
    for (int attempt = 0; attempt <= config_.max_retries; ++attempt) {
        const BOOL sent = WinHttpSendRequest(
            request.get(), request_headers.c_str(), -1,
            payload ? static_cast<LPVOID>(body.data()) : WINHTTP_NO_REQUEST_DATA,
            static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0);
        if (!sent) {
            last_error = windows_last_error("发送 API 请求失败");
        } else if (!WinHttpReceiveResponse(request.get(), nullptr)) {
            last_error = windows_last_error("接收 API 响应失败");
        } else {
            DWORD status = 0;
            DWORD status_size = sizeof(status);
            WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX);
            const std::string response_body = read_response_body(request.get());
            const bool retryable = status == 408 || status == 429 || (status >= 500 && status < 600);
            if (status >= 200 && status < 300) {
                try {
                    const json parsed = json::parse(response_body);
                    if (!parsed.is_object()) throw OpenAIError("供应商响应顶层不是 JSON 对象。");
                    return parsed;
                } catch (const json::exception& error) {
                    throw OpenAIError("供应商返回的不是有效 JSON：" + std::string(error.what()));
                }
            }
            last_error = "HTTP " + std::to_string(status) + ": " + extract_error(response_body);
            if (!retryable) break;
        }
        if (attempt < config_.max_retries) Sleep(std::min(1 << attempt, 4) * 1000);
        request.reset(WinHttpOpenRequest(connection.get(), verb, object_path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, request_flags));
        if (!request) throw OpenAIError(redact(windows_last_error("无法重建 API 请求")));
    }
    throw OpenAIError(redact("请求 " + url + " 失败：" + last_error));
}

std::string OpenAIClient::redact(const std::string& message) const {
    const std::string key = config_.resolved_api_key();
    if (key.empty()) return message;
    std::string result = message;
    std::size_t position;
    while ((position = result.find(key)) != std::string::npos) result.replace(position, key.size(), "<API_KEY>");
    return result;
}

std::vector<ModelInfo> filter_models(const std::vector<ModelInfo>& models, const std::string& query, int limit) {
    std::vector<std::string> terms;
    std::istringstream stream(query);
    std::string term;
    while (stream >> term) terms.push_back(lower_ascii(term));
    std::vector<ModelInfo> matched;
    for (const ModelInfo& model : models) {
        const std::string haystack = lower_ascii(model.id + " " + model.owned_by);
        if (std::all_of(terms.begin(), terms.end(), [&](const std::string& item) { return haystack.find(item) != std::string::npos; })) {
            matched.push_back(model);
        }
    }
    std::sort(matched.begin(), matched.end(), [](const ModelInfo& left, const ModelInfo& right) {
        const std::string left_id = lower_ascii(left.id);
        const std::string right_id = lower_ascii(right.id);
        if (left_id != right_id) return left_id < right_id;
        return lower_ascii(left.owned_by) < lower_ascii(right.owned_by);
    });
    if (limit > 0 && matched.size() > static_cast<std::size_t>(limit)) matched.resize(static_cast<std::size_t>(limit));
    return matched;
}

} // namespace cmdagent

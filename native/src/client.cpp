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
            if (parsed.contains("error") && parsed.at("error").is_string()) {
                return parsed.at("error").get<std::string>().substr(0, 2000);
            }
            return compact_json(parsed);
        }
    } catch (...) {}
    return raw.substr(0, 2000);
}

std::string build_url(const std::string& base_url, const std::string& endpoint, const std::map<std::string, std::string>* query) {
    std::string url = base_url + endpoint;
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
    return url;
}

struct URLParts {
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = 0;
    bool secure = false;
};

URLParts parse_url(const std::string& url) {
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
    URLParts parts;
    std::wstring scheme;
    if (components.lpszScheme && components.dwSchemeLength) scheme.assign(components.lpszScheme, components.dwSchemeLength);
    if (components.lpszHostName && components.dwHostNameLength) parts.host.assign(components.lpszHostName, components.dwHostNameLength);
    if (components.lpszUrlPath && components.dwUrlPathLength) parts.path.assign(components.lpszUrlPath, components.dwUrlPathLength);
    if (components.lpszExtraInfo && components.dwExtraInfoLength) parts.path.append(components.lpszExtraInfo, components.dwExtraInfoLength);
    parts.secure = lower_ascii(utf8_from_wide(scheme)) == "https";
    parts.port = components.nPort;
    return parts;
}

struct StreamAccumulator {
    std::string content;
    std::string reasoning;
    std::map<int, json> tool_calls;
    json usage;
    bool has_usage = false;
};

void absorb_stream_chunk(const json& chunk, StreamAccumulator& acc, const ChatCallbacks& callbacks) {
    if (!chunk.is_object()) return;
    if (chunk.contains("usage") && chunk.at("usage").is_object()) {
        acc.usage = chunk.at("usage");
        acc.has_usage = true;
    }
    if (!chunk.contains("choices") || !chunk.at("choices").is_array()) return;
    for (const json& choice : chunk.at("choices")) {
        if (!choice.is_object()) continue;
        if (!choice.contains("delta") || !choice.at("delta").is_object()) continue;
        const json& delta = choice.at("delta");
        if (delta.contains("content") && delta.at("content").is_string()) {
            const std::string text = delta.at("content").get<std::string>();
            if (!text.empty()) {
                acc.content += text;
                if (callbacks.on_text) callbacks.on_text(text);
            }
        }
        for (const char* key : {"reasoning", "reasoning_content"}) {
            if (delta.contains(key) && delta.at(key).is_string()) {
                const std::string text = delta.at(key).get<std::string>();
                if (!text.empty()) {
                    acc.reasoning += text;
                    if (callbacks.on_reasoning) callbacks.on_reasoning(text);
                }
            }
        }
        if (delta.contains("tool_calls") && delta.at("tool_calls").is_array()) {
            for (const json& item : delta.at("tool_calls")) {
                if (!item.is_object()) continue;
                const int index = item.value("index", 0);
                auto found = acc.tool_calls.find(index);
                if (found == acc.tool_calls.end()) {
                    json slot = {{"id", ""}, {"type", "function"}, {"function", {{"name", ""}, {"arguments", ""}}}};
                    found = acc.tool_calls.emplace(index, std::move(slot)).first;
                }
                json& slot = found->second;
                if (item.contains("id") && item.at("id").is_string()) slot["id"] = item.at("id");
                if (item.contains("type") && item.at("type").is_string()) slot["type"] = item.at("type");
                if (item.contains("function") && item.at("function").is_object()) {
                    const json& function = item.at("function");
                    if (function.contains("name") && function.at("name").is_string()) {
                        slot["function"]["name"] = slot["function"]["name"].get<std::string>() + function.at("name").get<std::string>();
                    }
                    if (function.contains("arguments")) {
                        if (function.at("arguments").is_string()) {
                            slot["function"]["arguments"] = slot["function"]["arguments"].get<std::string>() + function.at("arguments").get<std::string>();
                        } else if (!function.at("arguments").is_null()) {
                            slot["function"]["arguments"] = dump_json(function.at("arguments"));
                        }
                    }
                }
            }
        }
    }
}

json finish_stream_message(StreamAccumulator& acc) {
    json message = {{"role", "assistant"}};
    message["content"] = acc.content.empty() ? json(nullptr) : json(acc.content);
    if (!acc.tool_calls.empty()) {
        json calls = json::array();
        for (auto& [index, call] : acc.tool_calls) {
            if (call.at("id").get<std::string>().empty()) call["id"] = "call_" + std::to_string(index);
            calls.push_back(call);
        }
        message["tool_calls"] = calls;
    }
    if (acc.has_usage) message["_usage"] = acc.usage;
    return message;
}

json message_from_response(const json& response) {
    if (!response.is_object() || !response.contains("choices") || !response.at("choices").is_array() || response.at("choices").empty()) {
        throw OpenAIError("供应商响应缺少 choices[0].message：" + compact_json(response));
    }
    const json& choice = response.at("choices").at(0);
    if (!choice.is_object() || !choice.contains("message") || !choice.at("message").is_object()) {
        throw OpenAIError("供应商返回的 choice 缺少 message 对象：" + compact_json(response));
    }
    json message = choice.at("message");
    if (response.contains("usage") && response.at("usage").is_object()) message["_usage"] = response.at("usage");
    return message;
}

// 读取一个已收到响应头的 chat 响应。返回 nullopt 表示读取失败且没有任何可用输出（可重试）。
std::optional<json> read_chat_response(HANDLE request_handle, bool sse_hint, const ChatCallbacks& callbacks, std::string& last_error) {
    bool sse = sse_hint;
    bool first_chunk = true;
    std::string raw;
    std::string line_buffer;
    StreamAccumulator acc;
    while (true) {
        if (cancel_requested()) throw CancelledByUser("已取消等待模型响应。");
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request_handle, &available)) {
            last_error = windows_last_error("读取 API 响应失败");
            if (acc.content.empty() && acc.tool_calls.empty() && !acc.has_usage) return std::nullopt;
            break;
        }
        if (available == 0) break;
        std::string chunk(available, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(request_handle, chunk.data(), available, &read) || read == 0) {
            last_error = windows_last_error("读取 API 响应失败");
            if (acc.content.empty() && acc.tool_calls.empty() && !acc.has_usage) return std::nullopt;
            break;
        }
        chunk.resize(read);
        if (first_chunk) {
            first_chunk = false;
            const auto position = chunk.find_first_not_of(" \t\r\n");
            if (position != std::string::npos) {
                const char lead = chunk[position];
                if (lead == '{' || lead == '[') sse = false;
                else if (lead == 'd' || lead == 'e' || lead == ':') sse = true;
            }
        }
        if (!sse) {
            raw += chunk;
            continue;
        }
        line_buffer += chunk;
        std::size_t newline = std::string::npos;
        while ((newline = line_buffer.find('\n')) != std::string::npos) {
            std::string line = line_buffer.substr(0, newline);
            line_buffer.erase(0, newline + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line.front() == ':') continue;
            if (!line.starts_with("data:")) continue;
            const std::string data = trim(line.substr(5));
            if (data.empty() || data == "[DONE]") continue;
            try {
                absorb_stream_chunk(json::parse(data), acc, callbacks);
            } catch (const json::exception&) {
                // 单个分片解析失败时忽略，继续读取后续分片。
            }
        }
    }
    if (!sse) {
        const std::string cleaned = trim(raw);
        if (cleaned.empty()) {
            if (last_error.empty()) last_error = "供应商返回了空响应。";
            return std::nullopt;
        }
        try {
            return message_from_response(json::parse(cleaned));
        } catch (const json::exception& error) {
            throw OpenAIError("供应商返回的不是有效 JSON：" + std::string(error.what()));
        }
    }
    return finish_stream_message(acc);
}

} // namespace

OpenAIClient::OpenAIClient(const ApiConfig& config) : config_(config) {}

json OpenAIClient::chat(const json& messages, const json& tools, const ChatCallbacks& callbacks) {
    if (trim(config_.model).empty()) {
        throw OpenAIError("当前供应商 [" + config_.provider + "] 尚未指定模型。请先用 /models 或 /model 选择模型，或在 /setup 中设置模型。");
    }
    if (config_.resolved_api_key().empty()) {
        std::string hint = "未配置 API Key。";
        if (!config_.api_key_env.empty()) hint += "请设置环境变量 " + config_.api_key_env + "，或";
        else hint += "请";
        hint += "在配置文件对应供应商的 api_key 中填写，或在 REPL 输入 /setup 快速配置。";
        throw OpenAIError(hint);
    }
    json payload = {
        {"model", config_.model}, {"messages", messages},
        {"stream", true}, {"max_tokens", config_.max_tokens}, {"tool_choice", "auto"}
    };
    if (tools.is_array() && !tools.empty()) payload["tools"] = tools;
    if (config_.temperature.has_value()) payload["temperature"] = *config_.temperature;
    return request_chat(payload, callbacks);
}

json OpenAIClient::request_chat(const json& initial_payload, const ChatCallbacks& callbacks) {
    const std::string url = config_.base_url + "/chat/completions";
    const URLParts parts = parse_url(url);
    json payload = initial_payload;
    bool stream_requested = payload.contains("stream") && payload.at("stream").is_boolean() && payload.at("stream").get<bool>();
    std::string body = dump_json(payload);

    UniqueHandle session(WinHttpOpen(L"CMDAgent/0.2", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) throw OpenAIError(windows_last_error("无法初始化 WinHTTP"));
    WinHttpSetTimeouts(session.get(), config_.timeout * 1000, config_.timeout * 1000, config_.timeout * 1000, config_.timeout * 1000);
    UniqueHandle connection(WinHttpConnect(session.get(), parts.host.c_str(), parts.port, 0));
    if (!connection) throw OpenAIError(redact(windows_last_error("无法连接 API 供应商")));

    const DWORD request_flags = parts.secure ? WINHTTP_FLAG_SECURE : 0;
    auto open_request = [&]() {
        return UniqueHandle(WinHttpOpenRequest(connection.get(), L"POST", parts.path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, request_flags));
    };
    UniqueHandle request(open_request());
    if (!request) throw OpenAIError(redact(windows_last_error("无法创建 API 请求")));

    std::string headers = "Accept: text/event-stream, application/json\r\nContent-Type: application/json\r\n";
    const std::string api_key = config_.resolved_api_key();
    if (!api_key.empty()) headers += "Authorization: Bearer " + api_key + "\r\n";
    for (const auto& [key, value] : config_.extra_headers) headers += key + ": " + value + "\r\n";
    const std::wstring request_headers = wide_from_utf8(headers);

    std::string last_error;
    int attempt = 0;
    bool fallback_used = false;
    while (true) {
        if (cancel_requested()) throw CancelledByUser("已取消请求。");
        bool retryable = false;
        if (!WinHttpSendRequest(request.get(), request_headers.c_str(), -1, static_cast<LPVOID>(body.data()), static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0)) {
            last_error = windows_last_error("发送 API 请求失败");
            retryable = true;
        } else if (!WinHttpReceiveResponse(request.get(), nullptr)) {
            last_error = windows_last_error("接收 API 响应失败");
            retryable = true;
        } else {
            DWORD status = 0;
            DWORD status_size = sizeof(status);
            WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX);
            if (status >= 200 && status < 300) {
                std::string content_type;
                wchar_t type_buffer[256] = {};
                DWORD type_size = sizeof(type_buffer);
                if (WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, type_buffer, &type_size, WINHTTP_NO_HEADER_INDEX)) {
                    const std::size_t length = std::min<std::size_t>(type_size / sizeof(wchar_t), 255);
                    content_type = lower_ascii(utf8_from_wide(std::wstring(type_buffer, length)));
                }
                const bool sse_hint = content_type.empty() || content_type.find("text/event-stream") != std::string::npos;
                const std::optional<json> result = read_chat_response(request.get(), sse_hint, callbacks, last_error);
                if (result.has_value()) return *result;
                retryable = true;
            } else {
                const std::string response_body = read_response_body(request.get());
                last_error = "HTTP " + std::to_string(status) + "：" + extract_error(response_body);
                const bool stream_related = lower_ascii(response_body).find("stream") != std::string::npos;
                if (stream_requested && !fallback_used && stream_related &&
                    (status == 400 || status == 404 || status == 415 || status == 422 || status == 501)) {
                    // 少数供应商不支持流式输出：退回普通 JSON 响应重试一次。
                    fallback_used = true;
                    stream_requested = false;
                    payload.erase("stream");
                    body = dump_json(payload);
                    request.reset();
                    request = UniqueHandle(open_request());
                    if (!request) throw OpenAIError(redact(windows_last_error("无法重建 API 请求")));
                    continue;
                }
                retryable = status == 408 || status == 429 || (status >= 500 && status < 600);
            }
        }
        if (!retryable || attempt >= config_.max_retries) break;
        ++attempt;
        Sleep(std::min(1 << (attempt - 1), 4) * 1000);
        request.reset();
        request = UniqueHandle(open_request());
        if (!request) throw OpenAIError(redact(windows_last_error("无法重建 API 请求")));
    }
    throw OpenAIError(redact("请求 " + url + " 失败：" + last_error));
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
    const std::string url = build_url(config_.base_url, endpoint, query);
    const URLParts parts = parse_url(url);
    UniqueHandle session(WinHttpOpen(L"CMDAgent/0.2", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) throw OpenAIError(windows_last_error("无法初始化 WinHTTP"));
    WinHttpSetTimeouts(session.get(), config_.timeout * 1000, config_.timeout * 1000, config_.timeout * 1000, config_.timeout * 1000);
    UniqueHandle connection(WinHttpConnect(session.get(), parts.host.c_str(), parts.port, 0));
    if (!connection) throw OpenAIError(redact(windows_last_error("无法连接 API 供应商")));
    const wchar_t* verb = method == "POST" ? L"POST" : method == "GET" ? L"GET" : nullptr;
    if (!verb) throw OpenAIError("不支持的 HTTP 方法：" + method);
    const DWORD request_flags = parts.secure ? WINHTTP_FLAG_SECURE : 0;
    UniqueHandle request(WinHttpOpenRequest(connection.get(), verb, parts.path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, request_flags));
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
            last_error = "HTTP " + std::to_string(status) + "：" + extract_error(response_body);
            if (!retryable) break;
        }
        if (attempt < config_.max_retries) Sleep(std::min(1 << attempt, 4) * 1000);
        request.reset(WinHttpOpenRequest(connection.get(), verb, parts.path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, request_flags));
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
#include "cmdagent/client.hpp"

#include "cmdagent/http.hpp"

namespace cmdagent {
namespace {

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
            url += http_url_encode(key) + "=" + http_url_encode(value);
        }
    }
    return url;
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

// 逐块解析一次 chat 响应（在 http_request 的主线程 on_chunk 回调中喂入）。
struct ChatStreamReader {
    bool decided = false;
    bool sse = false;
    std::string raw;
    std::string line_buffer;
    StreamAccumulator acc;
    const ChatCallbacks& callbacks;

    explicit ChatStreamReader(const ChatCallbacks& callbacks_value) : callbacks(callbacks_value) {}

    void feed(const std::string& chunk) {
        if (chunk.empty()) return;
        if (!decided) {
            const auto position = chunk.find_first_not_of(" \t\r\n");
            if (position == std::string::npos) {
                raw += chunk;
                return;
            }
            decided = true;
            const char lead = chunk[position];
            if (lead == '{' || lead == '[') {
                sse = false;
                raw += chunk;
                return;
            }
            if (lead == 'd' || lead == 'e' || lead == ':') sse = true;
            else sse = true;
            // 跳过首个数据前的空白（有些代理会在事件流前插入换行/空格）。
            line_buffer += chunk.substr(position);
        } else if (!sse) {
            raw += chunk;
            return;
        } else {
            line_buffer += chunk;
        }
        // 首个非空白块在进入 SSE 分支前已拼入 line_buffer，这里只处理后续分片。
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

    bool empty() const { return acc.content.empty() && acc.reasoning.empty() && acc.tool_calls.empty() && !acc.has_usage; }

    json finish() {
        if (sse || !decided) {
            // 若首块全是空白导致尚未判定，按普通 JSON 处理。
            if (!decided) sse = false;
        }
        if (!sse) {
            const std::string cleaned = trim(raw);
            if (cleaned.empty()) throw OpenAIError("供应商返回了空响应。");
            try {
                return message_from_response(json::parse(cleaned));
            } catch (const json::exception& error) {
                throw OpenAIError("供应商返回的不是有效 JSON：" + std::string(error.what()));
            }
        }
        return finish_stream_message(acc);
    }
};

bool cancellable_sleep(int seconds) {
    for (int i = 0; i < seconds * 10; ++i) {
        if (cancel_requested()) return false;
        Sleep(100);
    }
    return !cancel_requested();
}

// 判断 base_url 是否指向本机回环（Ollama / LM Studio 等本地服务无需 API Key）。
bool base_url_is_loopback(const std::string& base_url) {
    std::string host = lower_ascii(trim(base_url));
    const std::size_t scheme = host.find("://");
    if (scheme != std::string::npos) host = host.substr(scheme + 3);
    const std::size_t slash = host.find('/');
    if (slash != std::string::npos) host = host.substr(0, slash);
    if (!host.empty() && host.front() == '[') {
        const std::size_t close = host.find(']');
        if (close != std::string::npos) host = host.substr(1, close - 1);
    } else {
        const std::size_t colon = host.rfind(':');
        if (colon != std::string::npos) host = host.substr(0, colon);
    }
    if (host == "localhost" || host.ends_with(".localhost") || host == "::1" || host == "0.0.0.0") return true;
    return host.starts_with("127.");
}

} // namespace

json build_chat_request_payload(const ApiConfig& config, const json& messages, const json& tools) {
    json payload = {
        {"model", config.model}, {"messages", messages},
        {"stream", true}, {"max_tokens", config.max_tokens}
    };
    // 仅在确有工具时发送 tools/tool_choice：OpenAI 等供应商在 tools 为空时收到 tool_choice 会返回 400
    // （/compact 与智能审批 judge 都用空 tools 调用）。
    if (tools.is_array() && !tools.empty()) {
        payload["tools"] = tools;
        payload["tool_choice"] = "auto";
    }
    if (config.temperature.has_value()) payload["temperature"] = *config.temperature;
    if (!trim(config.reasoning_effort).empty()) payload["reasoning_effort"] = trim(config.reasoning_effort);
    return payload;
}

OpenAIClient::OpenAIClient(const ApiConfig& config) : config_(config) {}

json OpenAIClient::chat(const json& messages, const json& tools, const ChatCallbacks& callbacks) {
    if (trim(config_.model).empty()) {
        throw OpenAIError("当前供应商 [" + config_.provider + "] 尚未指定模型。请先用 /models 或 /model 选择模型，或在 /setup 中设置模型。");
    }
    if (config_.resolved_api_key().empty() && !base_url_is_loopback(config_.base_url)) {
        std::string hint = "未配置 API Key。";
        if (!config_.api_key_env.empty()) hint += "请设置环境变量 " + config_.api_key_env + "，或";
        else hint += "请";
        hint += "在配置文件对应供应商的 api_key 中填写，或在 REPL 输入 /setup 快速配置。";
        throw OpenAIError(hint);
    }
    const json payload = build_chat_request_payload(config_, messages, tools);
    return request_chat(payload, callbacks);
}

json OpenAIClient::request_chat(const json& initial_payload, const ChatCallbacks& callbacks) {
    const std::string url = config_.base_url + "/chat/completions";
    json payload = initial_payload;
    bool stream_requested = payload.contains("stream") && payload.at("stream").is_boolean() && payload.at("stream").get<bool>();
    std::string body = dump_json(payload);
    std::string headers = "Accept: text/event-stream, application/json\r\nContent-Type: application/json\r\n";
    const std::string api_key = config_.resolved_api_key();
    if (api_key.find_first_of("\r\n") != std::string::npos) throw OpenAIError("API Key 含非法换行符，已拒绝发送。");
    if (!api_key.empty()) headers += "Authorization: Bearer " + api_key + "\r\n";
    for (const auto& [key, value] : config_.extra_headers) {
        // 防止请求头注入：跳过含 CR/LF 或冒号的头名与含 CR/LF 的头值。
        if (key.find_first_of("\r\n:") != std::string::npos || value.find_first_of("\r\n") != std::string::npos) continue;
        headers += key + ": " + value + "\r\n";
    }

    std::string last_error;
    int attempt = 0;
    bool fallback_used = false;
    bool params_fallback_used = false;
    while (true) {
        if (cancel_requested()) throw CancelledByUser("已取消请求。");
        ChatStreamReader reader(callbacks);
        HttpRequestOptions request;
        request.method = "POST";
        request.url = url;
        request.body = body;
        request.timeout_seconds = config_.timeout;
        request.max_body_bytes = 96 * 1024 * 1024;
        request.follow_redirects = false; // 认证请求不自动跟随重定向，防止 Authorization 头被转发到其他站点
        std::istringstream header_lines(headers);
        std::string line;
        while (std::getline(header_lines, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            const std::size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            request.headers.emplace_back(trim(line.substr(0, colon)), trim(line.substr(colon + 1)));
        }
        request.on_chunk = [&](const std::string& chunk) { reader.feed(chunk); };
        const HttpResult result = http_request(request);
        if (result.cancelled) throw CancelledByUser("已取消等待模型响应。");
        bool retryable = false;
        if (!result.ok) {
            last_error = result.error;
            retryable = true;
        } else if (result.status >= 200 && result.status < 300) {
            try {
                if ((reader.decided && reader.sse) && reader.empty()) throw OpenAIError("供应商返回了空响应。");
                return reader.finish();
            } catch (const OpenAIError& error) {
                const std::string message = error.what();
                if (message.find("空响应") != std::string::npos) {
                    last_error = message;
                    retryable = true;
                } else {
                    throw;
                }
            }
        } else {
            last_error = "HTTP " + std::to_string(result.status) + "：" + extract_error(result.body);
            const std::string lower_body = lower_ascii(result.body);
            const bool stream_related = lower_body.find("stream") != std::string::npos;
            if (stream_requested && !fallback_used && stream_related &&
                (result.status == 400 || result.status == 404 || result.status == 415 || result.status == 422 || result.status == 501)) {
                // 少数供应商不支持流式输出：退回普通 JSON 响应重试一次。
                fallback_used = true;
                stream_requested = false;
                payload.erase("stream");
                body = dump_json(payload);
                if (!reader.empty() && callbacks.on_text) callbacks.on_text("\n[响应中断，正在重试…]\n");
                continue;
            }
            // 参数兼容回退：o 系列 / gpt-5 等拒绝 max_tokens、temperature 或非法 reasoning_effort。
            // 命中相关 400/422 时自动改用 max_completion_tokens、去掉 temperature/reasoning_effort 重试一次。
            if (!params_fallback_used && (result.status == 400 || result.status == 422) &&
                (lower_body.find("max_tokens") != std::string::npos || lower_body.find("max_completion_tokens") != std::string::npos ||
                 lower_body.find("temperature") != std::string::npos || lower_body.find("reasoning_effort") != std::string::npos ||
                 lower_body.find("unsupported parameter") != std::string::npos)) {
                params_fallback_used = true;
                if (payload.contains("max_tokens")) {
                    payload["max_completion_tokens"] = payload["max_tokens"];
                    payload.erase("max_tokens");
                }
                if (lower_body.find("temperature") != std::string::npos) payload.erase("temperature");
                if (lower_body.find("reasoning_effort") != std::string::npos) payload.erase("reasoning_effort");
                body = dump_json(payload);
                if (!reader.empty() && callbacks.on_text) callbacks.on_text("\n[模型参数不被支持，已自动调整后重试…]\n");
                continue;
            }
            retryable = result.status == 408 || result.status == 429 || (result.status >= 500 && result.status < 600);
        }
        if (!retryable || attempt >= config_.max_retries) break;
        ++attempt;
        if (!reader.empty() && callbacks.on_text) callbacks.on_text("\n[响应中断，正在重试…]\n");
        if (!cancellable_sleep(std::min(1 << (attempt - 1), 4))) throw CancelledByUser("已取消请求。");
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
            if (!item.is_object() || !item.contains("id") || !item.at("id").is_string()) continue;
            const std::string owned_by = item.contains("owned_by") && item.at("owned_by").is_string() ? item.at("owned_by").get<std::string>() : "";
            ModelInfo info{item.at("id").get<std::string>(), owned_by};
            if (seen.insert(info.id).second) models.push_back(std::move(info));
        }
        auto json_bool = [](const json& obj, const char* key) -> bool {
            if (!obj.contains(key)) return false;
            const json& value = obj.at(key);
            if (value.is_boolean()) return value.get<bool>();
            if (value.is_string()) return iequals(value.get<std::string>(), "true");
            if (value.is_number()) return value.get<double>() != 0;
            return false;
        };
        const bool has_more = json_bool(response, "has_more") || json_bool(response, "has_next");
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
    std::string body;
    if (payload) body = dump_json(*payload);
    std::vector<std::pair<std::string, std::string>> headers = {
        {"Accept", "application/json"},
        {"Content-Type", "application/json"}
    };
    const std::string api_key = config_.resolved_api_key();
    if (api_key.find_first_of("\r\n") != std::string::npos) throw OpenAIError("API Key 含非法换行符，已拒绝发送。");
    if (!api_key.empty()) headers.emplace_back("Authorization", "Bearer " + api_key);
    for (const auto& [key, value] : config_.extra_headers) {
        if (key.find_first_of("\r\n:") != std::string::npos || value.find_first_of("\r\n") != std::string::npos) continue;
        headers.emplace_back(key, value);
    }
    std::string last_error;
    for (int attempt = 0; attempt <= config_.max_retries; ++attempt) {
        if (cancel_requested()) throw CancelledByUser("已取消请求。");
        HttpRequestOptions options;
        options.method = method;
        options.url = url;
        options.headers = headers;
        options.body = body;
        options.timeout_seconds = config_.timeout;
        options.max_body_bytes = 16 * 1024 * 1024;
        options.follow_redirects = false;
        const HttpResult result = http_request(options);
        if (result.cancelled) throw CancelledByUser("已取消请求。");
        if (!result.ok) {
            last_error = result.error;
        } else if (result.status >= 200 && result.status < 300) {
            try {
                const json parsed = json::parse(result.body);
                if (!parsed.is_object()) throw OpenAIError("供应商响应顶层不是 JSON 对象。");
                return parsed;
            } catch (const json::exception& error) {
                throw OpenAIError("供应商返回的不是有效 JSON：" + std::string(error.what()));
            }
        } else {
            last_error = "HTTP " + std::to_string(result.status) + "：" + extract_error(result.body);
            const bool retryable = result.status == 408 || result.status == 429 || (result.status >= 500 && result.status < 600);
            if (!retryable) break;
        }
        if (attempt < config_.max_retries) {
            if (!cancellable_sleep(std::min(1 << attempt, 4))) throw CancelledByUser("已取消请求。");
        }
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
    std::sort(matched.begin(), matched.end(), [&](const ModelInfo& left, const ModelInfo& right) {
        const std::string left_id = lower_ascii(left.id);
        const std::string right_id = lower_ascii(right.id);
        auto rank = [&](const std::string& id) -> int {
            if (terms.empty()) return 2;
            const bool exact = std::all_of(terms.begin(), terms.end(), [&](const std::string& t) { return id == t; });
            if (exact) return 0;
            const bool prefix = std::all_of(terms.begin(), terms.end(), [&](const std::string& t) { return id.starts_with(t); });
            return prefix ? 1 : 2;
        };
        const int left_rank = rank(left_id);
        const int right_rank = rank(right_id);
        if (left_rank != right_rank) return left_rank < right_rank;
        if (left_id.size() != right_id.size()) return left_id.size() < right_id.size();
        if (left_id != right_id) return left_id < right_id;
        return lower_ascii(left.owned_by) < lower_ascii(right.owned_by);
    });
    if (limit > 0 && matched.size() > static_cast<std::size_t>(limit)) matched.resize(static_cast<std::size_t>(limit));
    return matched;
}

} // namespace cmdagent
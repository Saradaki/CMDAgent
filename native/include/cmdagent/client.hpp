#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

struct ModelInfo {
    std::string id;
    std::string owned_by;
};

// 流式回复回调：on_text 增量正文，on_reasoning 增量思考内容（若供应商提供）。
struct ChatCallbacks {
    std::function<void(const std::string&)> on_text;
    std::function<void(const std::string&)> on_reasoning;
};

class IApiClient {
public:
    virtual ~IApiClient() = default;
    virtual json chat(const json& messages, const json& tools, const ChatCallbacks& callbacks = {}) = 0;
    virtual std::vector<ModelInfo> list_models() = 0;
    virtual std::vector<ModelInfo> search_models(const std::string& query, int limit) = 0;
};

class OpenAIClient final : public IApiClient {
public:
    explicit OpenAIClient(const ApiConfig& config);
    json chat(const json& messages, const json& tools, const ChatCallbacks& callbacks = {}) override;
    std::vector<ModelInfo> list_models() override;
    std::vector<ModelInfo> search_models(const std::string& query, int limit) override;

private:
    const ApiConfig& config_;
    json request_json(const std::string& method, const std::string& endpoint, const json* payload, const std::map<std::string, std::string>* query);
    json request_chat(const json& payload, const ChatCallbacks& callbacks);
    std::string redact(const std::string& message) const;
};

std::vector<ModelInfo> filter_models(const std::vector<ModelInfo>& models, const std::string& query, int limit);

// 构造 /chat/completions 请求体（独立出来便于测试）：仅在 config.reasoning_effort 非空时附带 reasoning_effort。
json build_chat_request_payload(const ApiConfig& config, const json& messages, const json& tools);

} // namespace cmdagent
#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

struct ModelInfo {
    std::string id;
    std::string owned_by;
};

class IApiClient {
public:
    virtual ~IApiClient() = default;
    virtual json chat(const json& messages, const json& tools) = 0;
    virtual std::vector<ModelInfo> list_models() = 0;
    virtual std::vector<ModelInfo> search_models(const std::string& query, int limit) = 0;
};

class OpenAIClient final : public IApiClient {
public:
    explicit OpenAIClient(const ApiConfig& config);
    json chat(const json& messages, const json& tools) override;
    std::vector<ModelInfo> list_models() override;
    std::vector<ModelInfo> search_models(const std::string& query, int limit) override;

private:
    const ApiConfig& config_;
    json request_json(const std::string& method, const std::string& endpoint, const json* payload, const std::map<std::string, std::string>* query);
    std::string redact(const std::string& message) const;
};

std::vector<ModelInfo> filter_models(const std::vector<ModelInfo>& models, const std::string& query, int limit);

} // namespace cmdagent

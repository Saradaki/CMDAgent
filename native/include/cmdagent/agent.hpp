#pragma once
#include "cmdagent/client.hpp"
#include "cmdagent/executor.hpp"
#include "cmdagent/permissions.hpp"
#include "cmdagent/skills.hpp"

namespace cmdagent {

using EventHandler = std::function<void(const std::string& event, const json& data)>;

class Agent {
public:
    Agent(const AppConfig& config, std::unique_ptr<IApiClient> client, const WorkspaceManager& workspace, const SkillManager& skills, Confirmer confirmer, EventHandler event_handler = {});
    void reset();
    void reload_skills();
    std::string run(const std::string& user_input, int max_iterations = 0);
    std::string call_tool(const std::string& name, const json& arguments);
    const json& messages() const { return messages_; }
    IApiClient& client() { return *client_; }

private:
    const AppConfig& config_;
    std::unique_ptr<IApiClient> client_;
    const WorkspaceManager& workspace_;
    const SkillManager& skills_;
    Confirmer confirmer_;
    EventHandler event_handler_;
    CommandExecutor executor_;
    json messages_;

    std::string system_prompt() const;
    std::string read_file(const json& arguments);
    std::string write_file(const json& arguments);
    std::string list_directory(const json& arguments);
    std::string make_directory(const json& arguments);
    void emit(const std::string& event, const json& data) const;
};

const json& tool_schemas();

} // namespace cmdagent

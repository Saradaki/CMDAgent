#pragma once
#include "cmdagent/config.hpp"
#include "cmdagent/permissions.hpp"
#include "cmdagent/safety.hpp"

namespace cmdagent {

using Confirmer = std::function<bool(const std::string& description, const std::vector<Risk>& risks)>;

struct ExecutionResult {
    std::string command;
    std::string shell;
    std::string cwd;
    int exit_code = -1;
    std::string stdout_text;
    std::string stderr_text;
    double duration_seconds = 0;
    bool timed_out = false;
    json to_json(int max_output_chars) const;
};

class CommandExecutor {
public:
    CommandExecutor(const AppConfig& config, const WorkspaceManager& workspace, Confirmer confirmer);
    ExecutionResult execute(const std::string& command, std::string shell, const std::string& cwd = {}, int timeout = 0) const;

private:
    const AppConfig& config_;
    const WorkspaceManager& workspace_;
    Confirmer confirmer_;
    CommandValidator validator_;
};

} // namespace cmdagent

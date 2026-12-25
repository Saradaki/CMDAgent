#pragma once
#include "cmdagent/config.hpp"
#include "cmdagent/permissions.hpp"
#include "cmdagent/safety.hpp"

namespace cmdagent {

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
    CommandExecutor(AppConfig& config, WorkspaceManager& workspace, PermissionManager& permissions);
    ExecutionResult execute(const std::string& command, std::string shell, const std::string& cwd = {}, int timeout = 0, bool skip_approval = false) const;

private:
    AppConfig& config_;
    WorkspaceManager& workspace_;
    PermissionManager& permissions_;
    CommandValidator validator_;
};

} // namespace cmdagent
#pragma once
#include "cmdagent/permissions.hpp"

namespace cmdagent {

struct Risk {
    std::string category;
    std::string title;
    std::string detail;
};
struct ValidationResult { std::vector<Risk> risks; };

class CommandValidator {
public:
    CommandValidator(const CommandPolicy& policy, const WorkspaceManager& workspace);
    ValidationResult validate(const std::string& command, std::string shell, const fs::path& cwd = {}) const;

private:
    const CommandPolicy& policy_;
    const WorkspaceManager& workspace_;
    std::set<std::string> allowed_;
    std::set<std::string> blocked_;

    void validate_paths(const std::string& executable, const std::vector<std::string>& tokens, const fs::path& cwd) const;
};

std::string canonical_executable(const std::string& value);
std::vector<std::string> split_command_chains(const std::string& command, const std::string& shell);
std::vector<std::string> tokenize(const std::string& segment);
std::vector<Risk> classify_risks(const std::string& executable, const std::string& segment, const std::vector<std::string>& tokens);

} // namespace cmdagent

#pragma once
#include "cmdagent/permissions.hpp"

namespace cmdagent {

// 需要用户（或智能审批）放行的一项问题：不在允许列表、嵌套 Shell、内联代码、越界路径等。
struct ValidationIssue {
    std::string kind;         // blocked_executable | nested_shell | not_allowed | inline_code | script_block | path | dynamic_path
    std::string message;
    std::string path;         // 绝对路径（kind == path）
    std::string access;       // read / write（kind == path）
    std::string rule_dir;     // 允许后写入 path 规则的目录（kind == path）
    bool root_denied = false;
    std::string matched_root;
    bool requires_approval = true; // false = 仅记录/诊断，不打断用户
};

struct ValidationResult {
    std::vector<Risk> risks;
    std::vector<ValidationIssue> issues;
    std::string primary_executable;      // 第一个命令段的可执行程序名（小写）
    bool has_unruled_segments = false;   // 是否存在未被 cmd 规则放行的命令段
};

class CommandValidator {
public:
    CommandValidator(const CommandPolicy& policy, const WorkspaceManager& workspace, const PermissionManager& permissions);
    // 只做分析：返回风险与需要授权的问题清单，不再直接抛出权限拒绝（语法错误仍抛出 PermissionDenied）。
    ValidationResult validate(const std::string& command, std::string shell, const fs::path& cwd = {}) const;

private:
    const CommandPolicy& policy_;
    const WorkspaceManager& workspace_;
    const PermissionManager& permissions_;
    std::set<std::string> allowed_;
    std::set<std::string> blocked_;

    void validate_paths(const std::string& executable, const std::vector<std::string>& tokens, const fs::path& cwd, std::vector<ValidationIssue>& issues, const std::string& shell) const;
    void validate_embedded_commands(const std::string& command, const fs::path& cwd, int depth, ValidationResult& result) const;
};

std::string canonical_executable(const std::string& value);
std::vector<std::string> split_command_chains(const std::string& command, const std::string& shell);
std::vector<std::string> tokenize(const std::string& segment, const std::string& shell = "powershell");
std::vector<Risk> classify_risks(const std::string& executable, const std::string& segment, const std::vector<std::string>& tokens);

} // namespace cmdagent
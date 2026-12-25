#include "cmdagent/safety.hpp"

#include <cwctype>
#include <regex>

namespace cmdagent {
namespace {

const std::set<std::string>& delete_commands() {
    static const std::set<std::string> values = {"del", "erase", "rd", "rmdir", "remove-item", "ri", "rm", "clear-content"};
    return values;
}
const std::set<std::string>& overwrite_commands() {
    static const std::set<std::string> values = {"copy", "copy-item", "xcopy", "robocopy", "move", "move-item", "ren", "rename", "rename-item", "set-content", "add-content", "out-file"};
    return values;
}
const std::set<std::string>& format_commands() {
    static const std::set<std::string> values = {"format", "format-volume"};
    return values;
}
const std::set<std::string>& permission_commands() {
    static const std::set<std::string> values = {"icacls", "cacls", "takeown", "set-acl"};
    return values;
}
const std::set<std::string>& system_commands() {
    static const std::set<std::string> values = {"shutdown", "restart-computer", "stop-computer", "stop-process", "kill", "taskkill", "diskpart", "bcdedit", "reg", "sc"};
    return values;
}
const std::set<std::string>& write_commands() {
    static const std::set<std::string> values = [] {
        std::set<std::string> values;
        values.insert(delete_commands().begin(), delete_commands().end());
        values.insert(overwrite_commands().begin(), overwrite_commands().end());
        values.insert(format_commands().begin(), format_commands().end());
        values.insert(permission_commands().begin(), permission_commands().end());
        values.insert({"mkdir", "md", "new-item"});
        return values;
    }();
    return values;
}
const std::set<std::string>& file_commands() {
    static const std::set<std::string> values = [] {
        std::set<std::string> values = write_commands();
        values.insert({"cd", "chdir", "dir", "type", "tree", "get-childitem", "get-content", "test-path", "resolve-path", "get-acl", "select-string"});
        return values;
    }();
    return values;
}
const std::set<std::string>& shell_executables() {
    static const std::set<std::string> values = {"cmd", "cmd.exe", "powershell", "powershell.exe", "pwsh", "pwsh.exe", "wsl", "bash", "sh"};
    return values;
}
bool contains_unquoted_brace(const std::string& command) {
    char quote = 0;
    bool escaped = false;
    for (char c : command) {
        if (escaped) { escaped = false; continue; }
        if (c == '^' || c == '`') { escaped = true; continue; }
        if (quote) {
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') quote = c;
        else if (c == '{' || c == '}') return true;
    }
    return false;
}
bool has_unresolved_dynamic_path(const std::string& token) {
    return token.find('%') != std::string::npos || lower_ascii(token).find("$env:") != std::string::npos || token.find("$(") != std::string::npos;
}
bool looks_like_path(const std::string& token, const std::string& executable, bool redirection_target) {
    if (redirection_target) return true;
    if (token.size() >= 3 && std::isalpha(static_cast<unsigned char>(token[0])) && token[1] == ':' && (token[2] == '\\' || token[2] == '/')) return true;
    if (token.starts_with("\\\\")) return true;
    if (token.starts_with("~") || token.starts_with(".\\") || token.starts_with("./") || token.starts_with("..\\") || token.starts_with("../")) return true;
    if (token.find('\\') != std::string::npos || token.find('/') != std::string::npos) return true;
    return file_commands().contains(executable) && !token.starts_with("-") && !token.starts_with("/");
}
std::string expand_path_variables(const std::string& token) {
    std::wstring wide = wide_from_utf8(token);
    std::wregex pattern(L"\\$env:([A-Za-z_][A-Za-z0-9_]*)", std::regex_constants::icase);
    std::wstring result;
    auto begin = std::wsregex_iterator(wide.begin(), wide.end(), pattern);
    auto end = std::wsregex_iterator();
    if (begin == end) {
        wchar_t buffer[32768] = {};
        const DWORD length = ExpandEnvironmentStringsW(wide.c_str(), buffer, 32768);
        if (length > 0 && length < 32768) result.assign(buffer, length - 1);
        else result = wide;
    } else {
        auto previous = begin;
        for (auto it = begin; it != end; ++it) {
            result += it->prefix().str();
            const wchar_t* value = _wgetenv(it->str(1).c_str());
            result += value ? value : it->str();
            previous = it;
        }
        result += previous->suffix().str();
        wchar_t buffer[32768] = {};
        const DWORD length = ExpandEnvironmentStringsW(result.c_str(), buffer, 32768);
        if (length > 0 && length < 32768) result.assign(buffer, length - 1);
    }
    return utf8_from_wide(result);
}
void add_risk(std::vector<Risk>& risks, const char* category, const char* title, const char* detail) {
    risks.push_back({category, title, detail});
}

} // namespace

CommandValidator::CommandValidator(const CommandPolicy& policy, const WorkspaceManager& workspace, const PermissionManager& permissions)
    : policy_(policy), workspace_(workspace), permissions_(permissions) {
    for (const std::string& item : policy.allowed_executables) allowed_.insert(lower_ascii(trim(item)));
    for (const std::string& item : policy.blocked_executables) blocked_.insert(lower_ascii(trim(item)));
}

ValidationResult CommandValidator::validate(const std::string& command, std::string shell, const fs::path& cwd) const {
    shell = lower_ascii(trim(shell));
    if (std::find(policy_.allowed_shells.begin(), policy_.allowed_shells.end(), shell) == policy_.allowed_shells.end()) {
        throw PermissionDenied("Shell [" + shell + "] 未在 allowed_shells 中启用。");
    }
    if (trim(command).empty()) throw PermissionDenied("命令不能为空。");
    ValidationResult result;
    if (permissions_.is_full()) return result;

    const bool script_block = !policy_.allow_script_blocks && contains_unquoted_brace(command);
    const std::vector<std::string> segments = split_command_chains(command, shell);
    if (segments.empty() || std::any_of(segments.begin(), segments.end(), [](const std::string& item) { return trim(item).empty(); })) {
        throw PermissionDenied("命令包含空的连接段，已拒绝执行。");
    }
    auto add_issue = [&](ValidationIssue issue) {
        for (const ValidationIssue& existing : result.issues) {
            if (existing.kind == issue.kind && existing.path == issue.path && existing.access == issue.access) return;
        }
        result.issues.push_back(std::move(issue));
    };
    bool first_segment = true;
    for (const std::string& segment : segments) {
        const std::vector<std::string> tokens = tokenize(segment);
        if (tokens.empty()) throw PermissionDenied("命令包含无法解析的片段。");
        const std::string executable = canonical_executable(tokens.front());
        if (first_segment) {
            result.primary_executable = executable;
            first_segment = false;
        }
        const bool ruled = permissions_.command_rule_matches(executable);
        if (ruled) {
            // 用户已选择「始终允许」该程序：跳过程序级检查与风险确认，但仍执行路径边界检查。
        } else {
            result.has_unruled_segments = true;
            if (script_block) {
                ValidationIssue issue;
                issue.kind = "script_block";
                issue.message = "检测到未检查的脚本块 { ... }";
                add_issue(std::move(issue));
            }
            bool program_flagged = false;
            if (blocked_.contains(executable)) {
                ValidationIssue issue;
                issue.kind = "blocked_executable";
                issue.message = "命令 [" + tokens.front() + "] 在 blocked_executables 禁止列表中";
                add_issue(std::move(issue));
                program_flagged = true;
            }
            if (shell_executables().contains(executable) && !policy_.allow_nested_shell) {
                ValidationIssue issue;
                issue.kind = "nested_shell";
                issue.message = "检测到嵌套 Shell 调用 [" + tokens.front() + "]";
                add_issue(std::move(issue));
                program_flagged = true;
            }
            if (!program_flagged && !allowed_.contains(executable)) {
                ValidationIssue issue;
                issue.kind = "not_allowed";
                issue.message = "命令 [" + tokens.front() + "] 不在 allowed_executables 允许列表中";
                add_issue(std::move(issue));
            }
            if (!policy_.allow_inline_code) {
                static const std::map<std::string, std::set<std::string>> inline_options = {
                    {"python", {"-c", "--command"}}, {"python.exe", {"-c", "--command"}}, {"py", {"-c", "--command"}},
                    {"node", {"-e", "--eval", "-p", "--print"}}, {"node.exe", {"-e", "--eval", "-p", "--print"}}
                };
                const auto found = inline_options.find(executable);
                if (found != inline_options.end() && std::any_of(tokens.begin() + 1, tokens.end(), [&](const std::string& token) { return found->second.contains(lower_ascii(token)); })) {
                    ValidationIssue issue;
                    issue.kind = "inline_code";
                    issue.message = "检测到 [" + executable + "] 内联代码参数，可能绕过路径检查";
                    add_issue(std::move(issue));
                }
            }
            const auto command_risks = classify_risks(executable, segment, tokens);
            result.risks.insert(result.risks.end(), command_risks.begin(), command_risks.end());
        }
        if (policy_.restrict_paths_to_workspace) validate_paths(executable, tokens, cwd, result.issues);
    }
    std::vector<Risk> unique;
    std::set<std::pair<std::string, std::string>> seen;
    for (Risk risk : result.risks) {
        const auto key = std::make_pair(risk.category, risk.title);
        if (seen.insert(key).second) unique.push_back(std::move(risk));
    }
    result.risks = std::move(unique);
    return result;
}

void CommandValidator::validate_paths(const std::string& executable, const std::vector<std::string>& tokens, const fs::path& cwd, std::vector<ValidationIssue>& issues) const {
    auto add_issue = [&](ValidationIssue issue) {
        for (const ValidationIssue& existing : issues) {
            if (existing.kind == issue.kind && existing.path == issue.path && existing.access == issue.access) return;
        }
        issues.push_back(std::move(issue));
    };
    std::string redirection_access;
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const std::string& token = tokens[index];
        bool redirection_target = false;
        std::string access;
        if (token == ">" || token == ">>") { redirection_access = "write"; continue; }
        if (token == "<") { redirection_access = "read"; continue; }
        if (!redirection_access.empty()) {
            redirection_target = true;
            access = redirection_access;
            redirection_access.clear();
        }
        if (index == 0) continue;
        if (token.size() >= 2 && token.front() == '&' && std::all_of(token.begin() + 1, token.end(), [](unsigned char c) { return std::isdigit(c); })) continue;
        if (!redirection_target && (token.starts_with("-") || token.starts_with("/"))) continue;
        if (token.find("://") != std::string::npos) continue;
        const std::string expanded = expand_path_variables(token);
        if (!looks_like_path(expanded, executable, redirection_target)) continue;
        if (has_unresolved_dynamic_path(expanded)) {
            ValidationIssue issue;
            issue.kind = "dynamic_path";
            issue.message = "无法静态确认动态路径 [" + token + "]";
            add_issue(std::move(issue));
            continue;
        }
        const std::string required = !access.empty() ? access : (write_commands().contains(executable) ? "write" : "read");
        const fs::path candidate = workspace_.resolve(expanded, cwd);
        const PathCheck check = workspace_.check_path(candidate, required, cwd);
        if (check.allowed || permissions_.path_allowed(candidate, required)) continue;
        fs::path rule_dir;
        if (check.root_denied && !check.matched_root.empty()) rule_dir = check.matched_root;
        else if (fs::is_directory(candidate)) rule_dir = candidate;
        else rule_dir = candidate.parent_path().empty() ? candidate : candidate.parent_path();
        ValidationIssue issue;
        issue.kind = "path";
        issue.path = path_text(candidate);
        issue.access = required;
        issue.rule_dir = path_text(rule_dir);
        issue.root_denied = check.root_denied;
        issue.matched_root = check.root_denied ? path_text(check.matched_root) : "";
        issue.message = check.root_denied
            ? "工作区 [" + path_text(check.matched_root) + "] 不允许" + access_label(required) + "：" + path_text(candidate)
            : "路径超出已授权工作区：" + path_text(candidate);
        add_issue(std::move(issue));
    }
}

std::string canonical_executable(const std::string& value) {
    std::string cleaned = trim(value);
    if (cleaned.size() >= 2 && ((cleaned.front() == '"' && cleaned.back() == '"') || (cleaned.front() == '\'' && cleaned.back() == '\''))) {
        cleaned = cleaned.substr(1, cleaned.size() - 2);
    }
    const std::size_t position = cleaned.find_last_of("\\/");
    return lower_ascii(position == std::string::npos ? cleaned : cleaned.substr(position + 1));
}

std::vector<std::string> split_command_chains(const std::string& command, const std::string& shell) {
    std::vector<std::string> segments;
    std::string current;
    char quote = 0;
    std::size_t index = 0;
    while (index < command.size()) {
        const char c = command[index];
        const char following = index + 1 < command.size() ? command[index + 1] : '\0';
        const char previous = index > 0 ? command[index - 1] : '\0';
        if (quote) {
            current.push_back(c);
            if (c == quote) quote = 0;
            ++index;
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            current.push_back(c);
            ++index;
            continue;
        }
        if ((shell == "cmd" && c == '^') || (shell == "powershell" && c == '`')) {
            current.push_back(c);
            if (following) current.push_back(following);
            index += following ? 2 : 1;
            continue;
        }
        if (c == '\r' || c == '\n') {
            segments.push_back(current);
            current.clear();
            ++index;
            continue;
        }
        const bool redirection_ampersand = c == '&' && (previous == '>' || previous == '<');
        if ((c == '&' || c == '|') && !redirection_ampersand) {
            segments.push_back(current);
            current.clear();
            index += following == c ? 2 : 1;
            continue;
        }
        if (shell == "powershell" && c == ';') {
            segments.push_back(current);
            current.clear();
            ++index;
            continue;
        }
        current.push_back(c);
        ++index;
    }
    if (quote) throw PermissionDenied("命令包含未闭合的引号。");
    segments.push_back(current);
    return segments;
}

std::vector<std::string> tokenize(const std::string& segment) {
    std::vector<std::string> tokens;
    std::string current;
    char quote = 0;
    std::size_t index = 0;
    auto flush = [&] { if (!current.empty()) { tokens.push_back(current); current.clear(); } };
    while (index < segment.size()) {
        const char c = segment[index];
        const char following = index + 1 < segment.size() ? segment[index + 1] : '\0';
        if (quote) {
            if (c == quote) quote = 0;
            else current.push_back(c);
            ++index;
            continue;
        }
        if (c == '"' || c == '\'') { quote = c; ++index; continue; }
        if (c == '^' || c == '`') {
            if (following) current.push_back(following);
            index += following ? 2 : 1;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) { flush(); ++index; continue; }
        if (c == '>' || c == '<') {
            flush();
            if (following == c) { tokens.push_back(std::string(2, c)); index += 2; }
            else { tokens.push_back(std::string(1, c)); ++index; }
            continue;
        }
        current.push_back(c);
        ++index;
    }
    flush();
    return tokens;
}

std::vector<Risk> classify_risks(const std::string& executable, const std::string& segment, const std::vector<std::string>& tokens) {
    std::vector<Risk> risks;
    const std::string lowered = lower_ascii(segment);
    if (delete_commands().contains(executable)) add_risk(risks, "delete", "删除或清空", "该命令可能永久删除文件、目录或清空内容。");
    if (overwrite_commands().contains(executable)) add_risk(risks, "overwrite", "覆盖或移动", "该命令可能覆盖、移动或重命名已有内容。");
    if (format_commands().contains(executable)) add_risk(risks, "format", "格式化", "该命令可能清除整个卷上的数据。");
    if (permission_commands().contains(executable)) add_risk(risks, "permission", "权限或所有者修改", "该命令可能改变文件 ACL 或系统权限。");
    if (system_commands().contains(executable)) add_risk(risks, "system", "系统级修改", "该命令可能修改系统状态、服务、进程或注册表。");
    if (std::any_of(tokens.begin(), tokens.end(), [](const std::string& token) { return token == ">" || token == ">>"; })) {
        add_risk(risks, "overwrite", "重定向写入", "输出重定向会创建、覆盖或追加文件。");
    }
    if (executable == "new-item" && std::any_of(tokens.begin(), tokens.end(), [](const std::string& token) { return iequals(token, "-force"); })) {
        add_risk(risks, "overwrite", "强制创建", "New-Item -Force 可能覆盖已有项目。");
    }
    if (executable == "git") {
        if (lowered.find("reset") != std::string::npos && lowered.find("--hard") != std::string::npos) add_risk(risks, "overwrite", "Git 硬重置", "git reset --hard 会丢弃工作区和暂存区修改。");
        if (lowered.find("clean") != std::string::npos && lowered.find("-f") != std::string::npos) add_risk(risks, "delete", "Git 清理", "git clean -f 可能删除未跟踪文件。");
        if ((lowered.find("checkout") != std::string::npos || lowered.find("restore") != std::string::npos) && std::find(tokens.begin(), tokens.end(), "--") != tokens.end()) add_risk(risks, "overwrite", "Git 恢复", "该命令可能丢弃工作区修改。");
        if (lowered.find("push") != std::string::npos && (lowered.find("--force") != std::string::npos || lowered.find(" -f") != std::string::npos)) add_risk(risks, "system", "Git 强制推送", "强制推送可能重写远程历史。");
    }
    return risks;
}

} // namespace cmdagent
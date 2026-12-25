#pragma once
#include "cmdagent/common.hpp"

namespace cmdagent {

enum class PermissionMode { Ask, Smart, Full };

const char* permission_mode_name(PermissionMode mode);
const char* permission_mode_label(PermissionMode mode);
std::optional<PermissionMode> parse_permission_mode(const std::string& text);

struct ApiConfig {
    std::string api_key;
    std::string api_key_env = "CMDAGENT_API_KEY";
    std::string base_url = "https://api.openai.com/v1";
    std::string model = "gpt-4o-mini";
    int timeout = 120;
    int max_tokens = 4096;
    std::optional<double> temperature = 0.2;
    int max_retries = 2;
    std::map<std::string, std::string> extra_headers;
    std::vector<std::string> recent_models;
    std::string resolved_api_key() const;
};

struct AgentConfig {
    int max_iterations = 16;
    int max_tool_output_chars = 16000;
    int max_history_chars = 200000;
};

struct WorkspaceRoot {
    std::string path;
    bool read = true;
    bool write = false;
};

struct CommandPolicy {
    std::string default_shell = "cmd";
    std::vector<std::string> allowed_shells = {"cmd", "powershell"};
    std::vector<std::string> allowed_executables;
    std::vector<std::string> blocked_executables;
    bool confirm_all_commands = false;
    int default_timeout = 60;
    int max_timeout = 600;
    bool restrict_paths_to_workspace = true;
    bool allow_nested_shell = false;
    bool allow_inline_code = false;
    bool allow_script_blocks = false;
    std::map<std::string, std::string> environment;
};

struct SafetyConfig {
    std::string confirmation_text = "YES";
    std::vector<std::string> confirm_categories = {"delete", "overwrite", "format", "permission", "system"};
};

struct PermissionConfig {
    PermissionMode mode = PermissionMode::Ask;
    std::string smart_model;
    std::vector<std::string> always_allow;
};

struct ContextConfig {
    std::vector<std::string> files = {"CMDAGENT.md", "AGENTS.md"};
    int max_file_chars = 8000;
};

struct SessionConfig {
    bool persist = true;
    std::string dir = "sessions";
};

struct SkillsConfig {
    std::vector<std::string> paths = {"skills"};
    int max_chars_per_skill = 16000;
    int max_total_chars = 40000;
};

struct AppConfig {
    fs::path path;
    json data;
    ApiConfig api;
    AgentConfig agent;
    std::vector<WorkspaceRoot> workspaces;
    CommandPolicy commands;
    SafetyConfig safety;
    PermissionConfig permissions;
    ContextConfig context;
    SessionConfig session;
    SkillsConfig skills;

    fs::path base_dir() const { return path.parent_path(); }
    fs::path resolve_path(const std::string& value) const;
    void set_model(const std::string& model);
    // 把内存中的配置写回 data 并落盘，返回是否写入成功（不抛异常）。
    bool persist();
    bool save() const;
    static AppConfig from_json(const fs::path& config_path, const json& data);
};

const std::vector<std::string>& default_allowed_executables();
const std::vector<std::string>& default_blocked_executables();
fs::path default_config_path();
json default_config_data(const fs::path& workspace, const fs::path& skill_path);
AppConfig load_config(const fs::path& path);
AppConfig create_default_config(const fs::path& path, const fs::path& workspace, const fs::path& skill_path);

// 从当前目录向上寻找项目根（.git / CMakeLists.txt / pyproject.toml 等标记），找不到时返回起始目录。
fs::path detect_project_root(const fs::path& start);

} // namespace cmdagent
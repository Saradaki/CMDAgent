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

struct UiConfig {
    // 是否在终端展示模型的思考过程（CoT / reasoning）。
    bool show_reasoning = true;
    // /model、/models 等辅助面板命令是否在独立的新窗口中打开。
    bool command_window = true;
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
    UiConfig ui;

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
// 应用主目录：优先环境变量 CMDAGENT_HOME，否则 %APPDATA%\CMDAgent（无 APPDATA 时退回可执行文件目录）。
// 用户数据（配置、会话）放在主目录下的 Data，临时文件统一放在主目录下的 Temp。
fs::path app_home_directory();
fs::path app_data_directory();
fs::path app_temp_directory();
// 在 Temp 目录中创建一个唯一的空临时文件并返回路径（目录不存在时自动创建）。
fs::path create_temp_file(const std::wstring& prefix);
// 把旧版布局（主目录下直接的 native-config.json / sessions / native-config.json.bak*）迁入 Data 目录。
// 返回是否发生了迁移；目标位置已存在时不覆盖。
bool migrate_legacy_layout(const fs::path& home);
fs::path default_config_path();
json default_config_data(const fs::path& workspace, const fs::path& skill_path);
AppConfig load_config(const fs::path& path);
AppConfig create_default_config(const fs::path& path, const fs::path& workspace, const fs::path& skill_path);

// 从当前目录向上寻找项目根（.git / CMakeLists.txt / pyproject.toml 等标记），找不到时返回起始目录。
fs::path detect_project_root(const fs::path& start);

} // namespace cmdagent
#pragma once
#include "cmdagent/common.hpp"

namespace cmdagent {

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
    std::string resolved_api_key() const;
};

struct AgentConfig { int max_iterations = 16; int max_tool_output_chars = 16000; };
struct WorkspaceRoot { std::string path; bool read = true; bool write = false; };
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
    SkillsConfig skills;

    fs::path base_dir() const { return path.parent_path(); }
    fs::path resolve_path(const std::string& value) const;
    void set_model(const std::string& model);
    void save() const;
    static AppConfig from_json(const fs::path& config_path, const json& data);
};

const std::vector<std::string>& default_allowed_executables();
const std::vector<std::string>& default_blocked_executables();
fs::path default_config_path();
json default_config_data(const fs::path& workspace, const fs::path& skill_path);
AppConfig load_config(const fs::path& path);
AppConfig create_default_config(const fs::path& path, const fs::path& workspace, const fs::path& skill_path);
} // namespace cmdagent

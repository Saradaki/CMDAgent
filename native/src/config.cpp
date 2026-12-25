#include "cmdagent/config.hpp"

namespace cmdagent {
namespace {
int positive_int(const json& object, const char* key, int fallback, const std::string& name) {
    const int value = object.value(key, fallback);
    if (value <= 0) throw ConfigError(name + " 必须大于 0。");
    return value;
}
int nonnegative_int(const json& object, const char* key, int fallback, const std::string& name) {
    const int value = object.value(key, fallback);
    if (value < 0) throw ConfigError(name + " 不能小于 0。");
    return value;
}
std::map<std::string, std::string> string_map(const json& value, const std::string& name) {
    if (!value.is_object()) throw ConfigError(name + " 必须是 JSON 对象。");
    std::map<std::string, std::string> result;
    for (auto it = value.begin(); it != value.end(); ++it) result[it.key()] = it.value().get<std::string>();
    return result;
}
const json& section(const json& data, const char* key) {
    static const json empty = json::object();
    if (!data.contains(key)) return empty;
    const auto& value = data.at(key);
    if (!value.is_object()) throw ConfigError(std::string(key) + " 必须是 JSON 对象。");
    return value;
}
}

const std::vector<std::string>& default_allowed_executables() {
    static const std::vector<std::string> values = {
        "cd", "chdir", "dir", "pwd", "echo", "type", "tree", "where", "find", "findstr",
        "mkdir", "md", "copy", "move", "ren", "rename", "del", "erase", "rd", "rmdir", "xcopy", "robocopy",
        "git", "python", "py", "pip", "pip3", "pytest", "node", "npm", "npx", "dotnet", "go", "cargo", "rustc",
        "java", "javac", "cmake", "Get-Location", "Get-ChildItem", "Get-Content", "Get-Date", "Test-Path", "Resolve-Path",
        "Write-Output", "Select-String", "New-Item", "Set-Content", "Add-Content", "Out-File", "Remove-Item", "Clear-Content",
        "Copy-Item", "Move-Item", "Rename-Item", "Get-Acl", "Set-Acl", "Select-Object", "Sort-Object", "Where-Object",
        "Measure-Object", "Compare-Object"
    };
    return values;
}
const std::vector<std::string>& default_blocked_executables() {
    static const std::vector<std::string> values = {"cmd", "cmd.exe", "powershell", "powershell.exe", "pwsh", "wsl", "bash", "sh"};
    return values;
}

std::string ApiConfig::resolved_api_key() const {
    if (!api_key_env.empty()) {
        const auto value = environment_value(api_key_env);
        if (value && !trim(*value).empty()) return trim(*value);
    }
    return trim(api_key);
}

fs::path AppConfig::resolve_path(const std::string& value) const {
    fs::path item = fs::path(wide_from_utf8(value));
    return normalized_path(item, base_dir());
}

void AppConfig::set_model(const std::string& model) {
    const std::string selected = trim(model);
    if (selected.empty()) throw ConfigError("模型 ID 不能为空。");
    api.model = selected;
    data["api"]["model"] = selected;
}

void AppConfig::save() const {
    fs::create_directories(path.parent_path());
    fs::path temporary = path;
    temporary += L".tmp";
    write_text_file(temporary, dump_json(data, 2) + "\n");
    if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw ConfigError(windows_last_error("无法保存配置"));
    }
}

AppConfig AppConfig::from_json(const fs::path& config_path, const json& input) {
    if (!input.is_object()) throw ConfigError("配置文件顶层必须是 JSON 对象。");
    AppConfig result;
    result.path = normalized_path(config_path);
    result.data = input;
    const auto& api = section(input, "api");
    result.api.api_key = api.value("api_key", "");
    result.api.api_key_env = api.value("api_key_env", "CMDAGENT_API_KEY");
    result.api.base_url = api.value("base_url", "https://api.openai.com/v1");
    while (result.api.base_url.ends_with('/')) result.api.base_url.pop_back();
    result.api.model = api.value("model", "gpt-4o-mini");
    result.api.timeout = positive_int(api, "timeout", 120, "api.timeout");
    result.api.max_tokens = positive_int(api, "max_tokens", 4096, "api.max_tokens");
    if (api.contains("temperature") && api.at("temperature").is_null()) result.api.temperature.reset();
    else result.api.temperature = api.value("temperature", 0.2);
    result.api.max_retries = nonnegative_int(api, "max_retries", 2, "api.max_retries");
    result.api.extra_headers = string_map(api.value("extra_headers", json::object()), "api.extra_headers");
    if (!result.api.base_url.starts_with("http://") && !result.api.base_url.starts_with("https://")) {
        throw ConfigError("api.base_url 必须是 http:// 或 https:// URL。");
    }
    if (trim(result.api.model).empty()) throw ConfigError("api.model 不能为空。");

    const auto& agent = section(input, "agent");
    result.agent.max_iterations = positive_int(agent, "max_iterations", 16, "agent.max_iterations");
    result.agent.max_tool_output_chars = positive_int(agent, "max_tool_output_chars", 16000, "agent.max_tool_output_chars");

    const json workspaces = input.value("workspaces", json::array({json{{"path", "."}, {"read", true}, {"write", true}}}));
    if (!workspaces.is_array() || workspaces.empty()) throw ConfigError("workspaces 必须是非空数组。");
    for (const auto& item : workspaces) {
        if (!item.is_object() || !item.contains("path") || trim(item.at("path").get<std::string>()).empty()) {
            throw ConfigError("每个 workspace 必须包含非空 path。");
        }
        result.workspaces.push_back({item.at("path"), item.value("read", true), item.value("write", false)});
    }

    const auto& commands = section(input, "commands");
    result.commands.default_shell = lower_ascii(commands.value("default_shell", "cmd"));
    result.commands.allowed_shells = commands.value("allowed_shells", std::vector<std::string>{"cmd", "powershell"});
    for (auto& shell : result.commands.allowed_shells) shell = lower_ascii(shell);
    result.commands.allowed_executables = commands.value("allowed_executables", default_allowed_executables());
    result.commands.blocked_executables = commands.value("blocked_executables", default_blocked_executables());
    result.commands.confirm_all_commands = commands.value("confirm_all_commands", false);
    result.commands.default_timeout = positive_int(commands, "default_timeout", 60, "commands.default_timeout");
    result.commands.max_timeout = positive_int(commands, "max_timeout", 600, "commands.max_timeout");
    result.commands.restrict_paths_to_workspace = commands.value("restrict_paths_to_workspace", true);
    result.commands.allow_nested_shell = commands.value("allow_nested_shell", false);
    result.commands.allow_inline_code = commands.value("allow_inline_code", false);
    result.commands.allow_script_blocks = commands.value("allow_script_blocks", false);
    result.commands.environment = string_map(commands.value("environment", json::object()), "commands.environment");
    if (result.commands.default_shell != "cmd" && result.commands.default_shell != "powershell") {
        throw ConfigError("commands.default_shell 仅支持 cmd 或 powershell。");
    }
    if (std::find(result.commands.allowed_shells.begin(), result.commands.allowed_shells.end(), result.commands.default_shell) == result.commands.allowed_shells.end()) {
        throw ConfigError("default_shell 必须包含在 allowed_shells 中。");
    }
    if (result.commands.max_timeout < result.commands.default_timeout) throw ConfigError("commands.max_timeout 不能小于 default_timeout。");

    const auto& safety = section(input, "safety");
    result.safety.confirmation_text = safety.value("confirmation_text", "YES");
    result.safety.confirm_categories = safety.value("confirm_categories", std::vector<std::string>{"delete", "overwrite", "format", "permission", "system"});
    if (result.safety.confirmation_text.empty()) throw ConfigError("safety.confirmation_text 不能为空。");

    const auto& skills = section(input, "skills");
    result.skills.paths = skills.value("paths", std::vector<std::string>{"skills"});
    result.skills.max_chars_per_skill = positive_int(skills, "max_chars_per_skill", 16000, "skills.max_chars_per_skill");
    result.skills.max_total_chars = positive_int(skills, "max_total_chars", 40000, "skills.max_total_chars");
    return result;
}

fs::path default_config_path() {
    if (const auto override = environment_value("CMDAGENT_NATIVE_CONFIG")) return normalized_path(fs::path(wide_from_utf8(*override)));
    const auto appdata = environment_value("APPDATA");
    fs::path base = appdata ? fs::path(wide_from_utf8(*appdata)) : fs::current_path();
    return normalized_path(base / L"CMDAgent" / L"native-config.json");
}

json default_config_data(const fs::path& workspace, const fs::path& skill_path) {
    return json{
        {"api", {{"api_key", ""}, {"api_key_env", "CMDAGENT_API_KEY"}, {"base_url", "https://api.openai.com/v1"},
                 {"model", "gpt-4o-mini"}, {"timeout", 120}, {"max_tokens", 4096}, {"temperature", 0.2},
                 {"max_retries", 2}, {"extra_headers", json::object()}}},
        {"agent", {{"max_iterations", 16}, {"max_tool_output_chars", 16000}}},
        {"workspaces", json::array({json{{"path", path_text(normalized_path(workspace))}, {"read", true}, {"write", true}}})},
        {"commands", {{"default_shell", "cmd"}, {"allowed_shells", {"cmd", "powershell"}},
                      {"allowed_executables", default_allowed_executables()}, {"blocked_executables", default_blocked_executables()},
                      {"confirm_all_commands", false}, {"default_timeout", 60}, {"max_timeout", 600},
                      {"restrict_paths_to_workspace", true}, {"allow_nested_shell", false}, {"allow_inline_code", false},
                      {"allow_script_blocks", false}, {"environment", json::object()}}},
        {"safety", {{"confirmation_text", "YES"}, {"confirm_categories", {"delete", "overwrite", "format", "permission", "system"}}}},
        {"skills", {{"paths", json::array({path_text(skill_path)})}, {"max_chars_per_skill", 16000}, {"max_total_chars", 40000}}}
    };
}

AppConfig load_config(const fs::path& path) {
    if (!fs::is_regular_file(path)) throw ConfigError("原生配置文件不存在：" + path_text(path));
    try {
        return AppConfig::from_json(path, json::parse(read_text_file(path)));
    } catch (const json::exception& error) {
        throw ConfigError("原生配置 JSON 无效：" + std::string(error.what()));
    }
}

AppConfig create_default_config(const fs::path& path, const fs::path& workspace, const fs::path& skill_path) {
    AppConfig config = AppConfig::from_json(path, default_config_data(workspace, skill_path));
    config.save();
    return config;
}

} // namespace cmdagent

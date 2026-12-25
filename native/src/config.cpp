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
std::vector<std::string> string_list(const json& object, const char* key, const std::vector<std::string>& fallback) {
    if (!object.contains(key)) return fallback;
    const auto& value = object.at(key);
    if (!value.is_array()) throw ConfigError(std::string(key) + " 必须是字符串数组。");
    std::vector<std::string> result;
    for (const auto& item : value) {
        if (!item.is_string()) throw ConfigError(std::string(key) + " 必须是字符串数组。");
        result.push_back(item.get<std::string>());
    }
    return result;
}
const json& section(const json& data, const char* key) {
    static const json empty = json::object();
    if (!data.contains(key)) return empty;
    const auto& value = data.at(key);
    if (!value.is_object()) throw ConfigError(std::string(key) + " 必须是 JSON 对象。");
    return value;
}

} // namespace

const char* permission_mode_name(PermissionMode mode) {
    switch (mode) {
        case PermissionMode::Smart: return "smart";
        case PermissionMode::Full: return "full";
        default: return "ask";
    }
}

const char* permission_mode_label(PermissionMode mode) {
    switch (mode) {
        case PermissionMode::Smart: return "智能审批";
        case PermissionMode::Full: return "完全权限";
        default: return "询问授权";
    }
}

std::optional<PermissionMode> parse_permission_mode(const std::string& text) {
    const std::string value = lower_ascii(trim(text));
    if (value == "ask" || value == "default" || value == "询问") return PermissionMode::Ask;
    if (value == "smart" || value == "auto" || value == "智能" || value == "智能审批") return PermissionMode::Smart;
    if (value == "full" || value == "yolo" || value == "bypass" || value == "完全" || value == "完全权限") return PermissionMode::Full;
    return std::nullopt;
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
    auto& recent = api.recent_models;
    recent.erase(std::remove_if(recent.begin(), recent.end(), [&](const std::string& item) { return iequals(item, selected); }), recent.end());
    recent.insert(recent.begin(), selected);
    if (recent.size() > 10) recent.resize(10);
    data["api"]["recent_models"] = recent;
}

bool AppConfig::save() const {
    fs::create_directories(path.parent_path());
    const fs::path temporary = create_temp_file(L"cfg");
    try {
        write_text_file(temporary, dump_json(data, 2) + "\n");
        if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH | MOVEFILE_COPY_ALLOWED)) {
            throw ConfigError(windows_last_error("无法保存配置"));
        }
    } catch (...) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw;
    }
    return true;
}

bool AppConfig::persist() {
    data["api"]["model"] = api.model;
    data["api"]["recent_models"] = api.recent_models;
    data["permissions"]["always_allow"] = permissions.always_allow;
    if (!data.contains("ui") || !data.at("ui").is_object()) data["ui"] = json::object();
    data["ui"]["show_reasoning"] = ui.show_reasoning;
    data["ui"]["command_window"] = ui.command_window;
    try {
        return save();
    } catch (const std::exception&) {
        return false;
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
    result.api.recent_models = string_list(api, "recent_models", {});
    // 规范化“最近使用”：当前模型始终排第一，去重并保留最多 10 个历史模型。
    {
        std::vector<std::string> recent;
        recent.push_back(result.api.model);
        for (const std::string& item : result.api.recent_models) {
            const std::string value = trim(item);
            if (value.empty()) continue;
            bool duplicate = false;
            for (const std::string& existing : recent) {
                if (iequals(existing, value)) { duplicate = true; break; }
            }
            if (!duplicate) recent.push_back(value);
        }
        if (recent.size() > 10) recent.resize(10);
        result.api.recent_models = std::move(recent);
    }
    if (!result.api.base_url.starts_with("http://") && !result.api.base_url.starts_with("https://")) {
        throw ConfigError("api.base_url 必须是 http:// 或 https:// URL。");
    }
    if (trim(result.api.model).empty()) throw ConfigError("api.model 不能为空。");

    const auto& agent = section(input, "agent");
    result.agent.max_iterations = positive_int(agent, "max_iterations", 16, "agent.max_iterations");
    result.agent.max_tool_output_chars = positive_int(agent, "max_tool_output_chars", 16000, "agent.max_tool_output_chars");
    result.agent.max_history_chars = nonnegative_int(agent, "max_history_chars", 200000, "agent.max_history_chars");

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

    const auto& permissions = section(input, "permissions");
    const std::string mode_text = permissions.value("mode", "ask");
    const auto parsed_mode = parse_permission_mode(mode_text);
    if (!parsed_mode.has_value()) throw ConfigError("permissions.mode 仅支持 ask、smart 或 full。");
    result.permissions.mode = *parsed_mode;
    result.permissions.smart_model = permissions.value("smart_model", "");
    result.permissions.always_allow = string_list(permissions, "always_allow", {});

    const auto& context = section(input, "context");
    result.context.files = string_list(context, "files", {"CMDAGENT.md", "AGENTS.md"});
    result.context.max_file_chars = positive_int(context, "max_file_chars", 8000, "context.max_file_chars");

    const auto& session = section(input, "session");
    result.session.persist = session.value("persist", true);
    result.session.dir = session.value("dir", "sessions");
    if (trim(result.session.dir).empty()) result.session.dir = "sessions";

    const auto& skills = section(input, "skills");
    result.skills.paths = skills.value("paths", std::vector<std::string>{"skills"});
    result.skills.max_chars_per_skill = positive_int(skills, "max_chars_per_skill", 16000, "skills.max_chars_per_skill");
    result.skills.max_total_chars = positive_int(skills, "max_total_chars", 40000, "skills.max_total_chars");

    const auto& ui = section(input, "ui");
    result.ui.show_reasoning = ui.value("show_reasoning", true);
    result.ui.command_window = ui.value("command_window", true);
    return result;
}

fs::path app_home_directory() {
    if (const auto override = environment_value("CMDAGENT_HOME")) {
        const std::string value = trim(*override);
        if (!value.empty()) return normalized_path(fs::path(wide_from_utf8(value)));
    }
    if (const auto appdata = environment_value("APPDATA")) {
        const std::string value = trim(*appdata);
        if (!value.empty()) return normalized_path(fs::path(wide_from_utf8(value)) / L"CMDAgent");
    }
    return normalized_path(current_executable_path().parent_path());
}

fs::path app_data_directory() {
    return app_home_directory() / L"Data";
}

fs::path app_temp_directory() {
    return app_home_directory() / L"Temp";
}

fs::path create_temp_file(const std::wstring& prefix) {
    const fs::path directory = app_temp_directory();
    std::error_code error;
    fs::create_directories(directory, error);
    if (error || !fs::is_directory(directory)) throw AgentError("无法创建临时目录：" + path_text(directory));
    const std::wstring safe_prefix = prefix.size() >= 3 ? prefix.substr(0, 3) : prefix + std::wstring(3 - prefix.size(), L'_');
    wchar_t buffer[MAX_PATH] = {};
    if (GetTempFileNameW(directory.c_str(), safe_prefix.c_str(), 0, buffer) == 0) {
        throw AgentError(windows_last_error("无法创建临时文件"));
    }
    return fs::path(buffer);
}

namespace {

void relocate_path(const fs::path& from, const fs::path& to, bool directory) {
    std::error_code error;
    fs::create_directories(to.parent_path(), error);
    error.clear();
    fs::rename(from, to, error);
    if (!error) return;
    error.clear();
    if (directory) fs::copy(from, to, fs::copy_options::recursive, error);
    else fs::copy_file(from, to, fs::copy_options::overwrite_existing, error);
    if (!error) {
        error.clear();
        fs::remove_all(from, error);
    }
}

} // namespace

bool migrate_legacy_layout(const fs::path& home) {
    const fs::path base = normalized_path(home);
    const fs::path data = base / L"Data";
    bool migrated = false;
    std::error_code error;
    const fs::path legacy_config = base / L"native-config.json";
    const fs::path new_config = data / L"native-config.json";
    if (fs::is_regular_file(legacy_config, error) && !fs::exists(new_config)) {
        relocate_path(legacy_config, new_config, false);
        if (!fs::exists(legacy_config)) migrated = true;
    }
    error.clear();
    const fs::path legacy_sessions = base / L"sessions";
    const fs::path new_sessions = data / L"sessions";
    if (fs::is_directory(legacy_sessions, error) && !fs::exists(new_sessions)) {
        relocate_path(legacy_sessions, new_sessions, true);
        if (!fs::exists(legacy_sessions)) migrated = true;
    }
    error.clear();
    std::vector<fs::path> backups;
    for (fs::directory_iterator it(base, error), end; !error && it != end; it.increment(error)) {
        if (!it->is_regular_file()) continue;
        const std::string name = lower_ascii(path_text(it->path().filename()));
        if (name.starts_with("native-config.json.bak")) backups.push_back(it->path());
    }
    for (const fs::path& backup : backups) {
        const fs::path target = data / backup.filename();
        if (fs::exists(target)) continue;
        relocate_path(backup, target, false);
        if (!fs::exists(backup)) migrated = true;
    }
    return migrated;
}

fs::path default_config_path() {
    if (const auto override = environment_value("CMDAGENT_NATIVE_CONFIG")) return normalized_path(fs::path(wide_from_utf8(*override)));
    return normalized_path(app_data_directory() / L"native-config.json");
}

json default_config_data(const fs::path& workspace, const fs::path& skill_path) {
    return json{
        {"api", {{"api_key", ""}, {"api_key_env", "CMDAGENT_API_KEY"}, {"base_url", "https://api.openai.com/v1"},
                 {"model", "gpt-4o-mini"}, {"recent_models", json::array()}, {"timeout", 120}, {"max_tokens", 4096}, {"temperature", 0.2},
                 {"max_retries", 2}, {"extra_headers", json::object()}}},
        {"agent", {{"max_iterations", 16}, {"max_tool_output_chars", 16000}, {"max_history_chars", 200000}}},
        {"workspaces", json::array({json{{"path", path_text(normalized_path(workspace))}, {"read", true}, {"write", true}}})},
        {"commands", {{"default_shell", "cmd"}, {"allowed_shells", {"cmd", "powershell"}},
                      {"allowed_executables", default_allowed_executables()}, {"blocked_executables", default_blocked_executables()},
                      {"confirm_all_commands", false}, {"default_timeout", 60}, {"max_timeout", 600},
                      {"restrict_paths_to_workspace", true}, {"allow_nested_shell", false}, {"allow_inline_code", false},
                      {"allow_script_blocks", false}, {"environment", json::object()}}},
        {"safety", {{"confirmation_text", "YES"}, {"confirm_categories", {"delete", "overwrite", "format", "permission", "system"}}}},
        {"permissions", {{"mode", "ask"}, {"smart_model", ""}, {"always_allow", json::array()}}},
        {"context", {{"files", {"CMDAGENT.md", "AGENTS.md"}}, {"max_file_chars", 8000}}},
        {"session", {{"persist", true}, {"dir", "sessions"}}},
        {"ui", {{"show_reasoning", true}, {"command_window", true}}},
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

fs::path detect_project_root(const fs::path& start) {
    const fs::path origin = normalized_path(start);
    fs::path current = origin;
    for (int depth = 0; depth < 5; ++depth) {
        std::error_code error;
        if (fs::exists(current / L".git", error)) return current;
        const fs::path parent = current.parent_path();
        if (parent == current) break;
        current = parent;
    }
    current = origin;
    for (int depth = 0; depth < 4; ++depth) {
        std::error_code error;
        if (fs::exists(current / L"CMakeLists.txt", error) || fs::exists(current / L"pyproject.toml", error) ||
            fs::exists(current / L"package.json", error) || fs::exists(current / L"Cargo.toml", error) ||
            fs::exists(current / L"go.mod", error)) {
            return current;
        }
        const fs::path parent = current.parent_path();
        if (parent == current) break;
        current = parent;
    }
    return origin;
}

} // namespace cmdagent
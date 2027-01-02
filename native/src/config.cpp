#include "cmdagent/config.hpp"
#include "cmdagent/mcp.hpp"
#include "cmdagent/reasoning.hpp"
#include "cmdagent/roles.hpp"
#include "cmdagent/search.hpp"
#include <ctime>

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

std::string normalize_provider_name(const std::string& raw, const std::string& context) {
    const std::string name = trim(raw);
    if (name.empty()) throw ConfigError(context + " 不能为空。");
    if (name.find('[') != std::string::npos || name.find(']') != std::string::npos) {
        throw ConfigError(context + " 不能包含方括号：" + name);
    }
    return name;
}

ModelSelection parse_recent_entry(const std::string& entry, const std::string& default_provider) {
    const std::string value = trim(entry);
    if (value.empty()) return {default_provider, ""};
    if (value.front() == '[') {
        const std::size_t close = value.find(']');
        if (close != std::string::npos) return {trim(value.substr(1, close - 1)), trim(value.substr(close + 1))};
    }
    return {default_provider, value};
}

ProviderConfig parse_provider_json(const json& item, const std::string& fallback_name) {
    if (!item.is_object()) throw ConfigError("providers 中的每一项必须是 JSON 对象。");
    auto pick = [&](std::initializer_list<const char*> keys) -> const json* {
        for (const char* key : keys) {
            if (item.contains(key) && !item.at(key).is_null()) return &item.at(key);
        }
        return nullptr;
    };
    // 每个供应商都是独立的 JSON 对象：缺少的字段使用供应商自身的默认值，
    // 不从顶层 api 段或其他供应商继承连接参数、环境变量名或模型。
    const ProviderConfig defaults;
    ProviderConfig provider;
    std::string raw_name = fallback_name;
    if (const json* value = pick({"name", "id", "provider"})) {
        if (!value->is_string()) throw ConfigError("供应商 name 必须是字符串。");
        raw_name = value->get<std::string>();
    }
    provider.name = normalize_provider_name(raw_name, "供应商名称");
    const json* base_url_value = pick({"base_url", "baseUrl"});
    if (!base_url_value || !base_url_value->is_string() || trim(base_url_value->get<std::string>()).empty()) {
        throw ConfigError("供应商 " + provider.name + " 缺少 base_url。");
    }
    provider.base_url = normalize_base_url(base_url_value->get<std::string>(), "供应商 " + provider.name + " 的 base_url");
    if (const json* value = pick({"api_key", "apiKey"})) {
        if (!value->is_string()) throw ConfigError("供应商 " + provider.name + " 的 api_key 必须是字符串。");
        provider.api_key = value->get<std::string>();
    }
    if (const json* value = pick({"api_key_env", "apiKeyEnv"})) {
        if (!value->is_string()) throw ConfigError("供应商 " + provider.name + " 的 api_key_env 必须是字符串。");
        provider.api_key_env = trim(value->get<std::string>());
    }
    const auto read_positive = [&](std::initializer_list<const char*> keys, int fallback, const std::string& label) {
        if (const json* value = pick(keys)) {
            if (!value->is_number_integer() || value->get<int>() <= 0) throw ConfigError(label + " 必须大于 0。");
            return value->get<int>();
        }
        return fallback;
    };
    provider.timeout = read_positive({"timeout"}, defaults.timeout, "供应商 " + provider.name + " 的 timeout");
    provider.max_tokens = read_positive({"max_tokens", "maxTokens"}, defaults.max_tokens, "供应商 " + provider.name + " 的 max_tokens");
    if (const json* value = pick({"temperature"})) {
        if (value->is_null()) provider.temperature.reset();
        else if (value->is_number()) provider.temperature = value->get<double>();
        else throw ConfigError("供应商 " + provider.name + " 的 temperature 必须是数字。");
    }
    if (const json* value = pick({"max_retries", "maxRetries"})) {
        if (!value->is_number_integer() || value->get<int>() < 0) throw ConfigError("供应商 " + provider.name + " 的 max_retries 不能小于 0。");
        provider.max_retries = value->get<int>();
    }
    if (const json* value = pick({"extra_headers", "extraHeaders"})) provider.extra_headers = string_map(*value, "供应商 " + provider.name + " 的 extra_headers");
    if (const json* value = pick({"models"})) {
        if (!value->is_array()) throw ConfigError("供应商 " + provider.name + " 的 models 必须是字符串数组。");
        for (const json& raw_model : *value) {
            if (!raw_model.is_string()) throw ConfigError("供应商 " + provider.name + " 的 models 必须是字符串数组。");
            const std::string model = trim(raw_model.get<std::string>());
            if (model.empty()) continue;
            bool duplicate = false;
            for (const std::string& existing : provider.models) if (iequals(existing, model)) { duplicate = true; break; }
            if (!duplicate) provider.models.push_back(model);
        }
    }
    if (const json* value = pick({"last_model", "lastModel"})) {
        if (!value->is_string()) throw ConfigError("供应商 " + provider.name + " 的 last_model 必须是字符串。");
        provider.last_model = trim(value->get<std::string>());
    }
    if (const json* value = pick({"reasoning_defaults", "reasoningDefaults"})) {
        if (!value->is_object()) throw ConfigError("供应商 " + provider.name + " 的 reasoning_defaults 必须是“模型 -> 思考强度”对象。");
        for (auto it = value->begin(); it != value->end(); ++it) {
            const std::string model = trim(it.key());
            if (model.empty()) continue;
            if (!it.value().is_string()) throw ConfigError("供应商 " + provider.name + " 的 reasoning_defaults[" + model + "] 必须是字符串。");
            const std::string raw = it.value().get<std::string>();
            const std::optional<std::string> effort = parse_reasoning_effort(raw, true);
            if (!effort.has_value()) {
                throw ConfigError("供应商 " + provider.name + " 的 reasoning_defaults[" + model + "] 思考强度无效：" + raw +
                                  "（可用 auto/minimal/low/medium/high/xhigh/max）");
            }
            if (*effort != "auto") provider.reasoning_defaults[model] = *effort;
        }
    }
    return provider;
}

json provider_to_json(const ProviderConfig& provider) {
    json object = {
        {"name", provider.name}, {"base_url", provider.base_url}, {"api_key", provider.api_key}, {"api_key_env", provider.api_key_env},
        {"timeout", provider.timeout}, {"max_tokens", provider.max_tokens}, {"max_retries", provider.max_retries},
        {"extra_headers", provider.extra_headers}, {"models", provider.models}, {"last_model", provider.last_model},
        {"reasoning_defaults", provider.reasoning_defaults}
    };
    if (provider.temperature.has_value()) object["temperature"] = *provider.temperature;
    else object["temperature"] = nullptr;
    return object;
}

std::vector<std::string> normalize_recent_models(const ApiConfig& api, const std::vector<ProviderConfig>& providers, const std::vector<std::string>& raw) {
    std::vector<ModelSelection> entries;
    // 当前供应商尚未指定模型时不生成占位条目，也不从其他供应商借用模型名。
    if (!trim(api.provider).empty() && !trim(api.model).empty()) entries.push_back({api.provider, trim(api.model)});
    const std::string default_provider = api.provider;
    for (const std::string& item : raw) {
        const std::string value = trim(item);
        if (value.empty()) continue;
        ModelSelection parsed = parse_recent_entry(value, default_provider);
        if (parsed.provider.empty() || parsed.model.empty()) continue;
        std::string canonical;
        for (const ProviderConfig& provider : providers) {
            if (iequals(provider.name, parsed.provider)) { canonical = provider.name; break; }
        }
        if (canonical.empty()) {
            if (value.front() == '[') continue;  // 指向未知供应商的条目直接丢弃
            canonical = default_provider;       // 旧版裸模型名归入当前供应商
            parsed.model = value;
        }
        bool duplicate = false;
        for (const ModelSelection& existing : entries) {
            if (iequals(existing.provider, canonical) && iequals(existing.model, parsed.model)) { duplicate = true; break; }
        }
        if (!duplicate) entries.push_back({canonical, parsed.model});
    }
    std::vector<std::string> recent;
    for (const ModelSelection& entry : entries) {
        recent.push_back(format_model_label(entry.provider, entry.model));
        if (recent.size() >= 10) break;
    }
    return recent;
}

} // namespace

std::string format_model_label(const std::string& provider, const std::string& model) {
    const std::string p = trim(provider);
    const std::string m = trim(model);
    if (p.empty()) return m;
    return "[" + p + "] " + m;
}

std::string derive_provider_name(const std::string& base_url) {
    std::string text = trim(base_url);
    const std::size_t scheme = text.find("://");
    if (scheme != std::string::npos) text = text.substr(scheme + 3);
    const std::size_t slash = text.find_first_of("/?#");
    if (slash != std::string::npos) text = text.substr(0, slash);
    const std::size_t at = text.rfind('@');
    if (at != std::string::npos) text = text.substr(at + 1);
    if (!text.empty() && text.front() != '[') {
        const std::size_t colon = text.find(':');
        if (colon != std::string::npos) text = text.substr(0, colon);
    }
    text = lower_ascii(text);
    if (text.empty() || text == "localhost" || text == "::1" || text == "[::1]" ||
        std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isdigit(c) || c == '.'; })) {
        return "local";
    }
    std::vector<std::string> labels;
    std::istringstream stream(text);
    std::string label;
    while (std::getline(stream, label, '.')) if (!label.empty()) labels.push_back(label);
    if (labels.empty()) return "default";
    std::size_t index = 0;
    while (index + 1 < labels.size() && (labels[index] == "api" || labels[index] == "www")) ++index;
    std::string result;
    for (char c : labels[index]) {
        const unsigned char ch = static_cast<unsigned char>(c);
        if (std::isalnum(ch) || c == '-' || c == '_') result.push_back(c);
    }
    return result.empty() ? "default" : result;
}

namespace {

bool is_loopback_or_private_host(const std::string& raw_host) {
    std::string host = lower_ascii(raw_host);
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (host == "localhost" || host == "::1" || host == "[::1]" || host == "0.0.0.0" || host.ends_with(".localhost")) return true;
    if (host.find_first_not_of("0123456789.") != std::string::npos) return false;
    unsigned int octets[4] = {999, 999, 999, 999};
    int count = 0;
    std::size_t start = 0;
    while (start <= host.size() && count < 4) {
        const std::size_t dot = host.find('.', start);
        const std::string part = host.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (part.empty() || part.size() > 3) return false;
        for (unsigned char c : part) if (!std::isdigit(c)) return false;
        const unsigned int value = static_cast<unsigned int>(std::stoul(part));
        if (value > 255) return false;
        octets[count++] = value;
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    if (count != 4) return false;
    return octets[0] == 10 || octets[0] == 127 || (octets[0] == 192 && octets[1] == 168) || (octets[0] == 172 && octets[1] >= 16 && octets[1] <= 31);
}

std::string authority_host(std::string authority) {
    authority = lower_ascii(authority);
    const std::size_t at = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);
    if (!authority.empty() && authority.front() == '[') {
        const std::size_t close = authority.find(']');
        return close != std::string::npos ? authority.substr(0, close + 1) : authority;
    }
    const std::size_t colon = authority.find(':');
    if (colon != std::string::npos) authority = authority.substr(0, colon);
    return authority;
}

} // namespace

std::string normalize_base_url(const std::string& raw, const std::string& context) {
    std::string value = trim(raw);
    if (value.empty()) throw ConfigError(context + " 不能为空。");
    for (unsigned char c : value) {
        if (c <= 0x20 || c == 0x7F) throw ConfigError(context + " 不能包含空白或控制字符。");
    }
    const std::string lower = lower_ascii(value);
    const std::size_t scheme_pos = value.find("://");
    if (scheme_pos == std::string::npos) {
        if ((lower.starts_with("http:/") && !lower.starts_with("http://")) ||
            (lower.starts_with("https:/") && !lower.starts_with("https://"))) {
            throw ConfigError(context + " 格式不正确，应为 http:// 或 https:// URL。");
        }
        if (lower.starts_with("//")) {
            value = "https:" + value;
        } else {
            const std::size_t slash = value.find_first_of("/?#");
            const std::string authority = value.substr(0, slash == std::string::npos ? value.size() : slash);
            const std::string host = authority_host(authority);
            value = (is_loopback_or_private_host(host) ? "http://" : "https://") + value;
        }
    } else {
        const std::string scheme = lower.substr(0, scheme_pos);
        if (scheme != "http" && scheme != "https") throw ConfigError(context + " 仅支持 http:// 或 https:// URL。");
        value = scheme + value.substr(scheme_pos);
    }
    while (!value.empty() && value.back() == '/') value.pop_back();
    const std::size_t sep = value.find("://");
    if (sep == std::string::npos) throw ConfigError(context + " 格式不正确，应为 http:// 或 https:// URL。");
    const std::string rest = value.substr(sep + 3);
    const std::size_t end = rest.find_first_of("/?#");
    const std::string authority = rest.substr(0, end == std::string::npos ? rest.size() : end);
    if (authority.empty() || authority.front() == ':') throw ConfigError(context + " 缺少主机名。");
    return value;
}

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

// 0.3.0 及更早版本写入配置文件的默认允许列表；加载时若与旧默认完全一致，自动升级为新默认，
// 不覆盖用户自定义过的 allowed_executables。
const std::vector<std::string>& legacy_default_allowed_executables() {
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

const std::vector<std::string>& default_allowed_executables() {
    static const std::vector<std::string> values = [] {
        std::vector<std::string> list = legacy_default_allowed_executables();
        // 常见只读系统信息 / 开发工具：默认直接放行，避免基础操作反复弹授权。
        const std::vector<std::string> extra = {
            "whoami", "hostname", "ver", "vol", "cls", "chcp", "title", "ipconfig", "tasklist", "systeminfo",
            "more", "sort", "fc", "comp", "curl", "tar", "rg", "make", "ninja", "gcc", "g++", "clang", "clang++",
            "zig", "msbuild", "mvn", "gradle", "gradlew", "pnpm", "yarn", "bun", "deno", "uv", "pipx",
            "mypy", "ruff", "black", "flake8", "pre-commit", "python3", "python3.exe", "py.exe", "pythonw", "pythonw.exe",
            "Get-Item", "Get-Command", "Get-Help", "Get-Member", "Get-Variable", "Get-Process", "Get-Service",
            "Get-ItemProperty", "Get-FileHash", "Get-Host", "Get-ExecutionPolicy", "Get-CimInstance", "Get-ComputerInfo",
            "Get-Culture", "Get-TimeZone", "Get-PSDrive", "Get-Error", "Get-History", "Clear-Host",
            "Join-Path", "Split-Path", "ConvertTo-Json", "ConvertFrom-Json", "ConvertTo-Csv", "ConvertFrom-Csv", "Import-Csv",
            "ForEach-Object", "Group-Object", "Format-Table", "Format-List", "Format-Wide", "Out-String", "Out-Host",
            "Write-Host", "Start-Sleep", "Get-Unique", "Set-Location", "Push-Location", "Pop-Location",
            "Expand-Archive", "Compress-Archive", "Test-Json", "Test-NetConnection", "Resolve-DnsName", "Select-Xml",
            "ConvertFrom-StringData", "Get-PSVersion"
        };
        for (const std::string& item : extra) {
            if (std::find(list.begin(), list.end(), item) == list.end()) list.push_back(item);
        }
        return list;
    }();
    return values;
}
const std::vector<std::string>& default_blocked_executables() {
    static const std::vector<std::string> values = {"cmd", "cmd.exe", "powershell", "powershell.exe", "pwsh", "wsl", "bash", "sh"};
    return values;
}

std::string ApiConfig::resolved_api_key() const {
    // 明文 API Key 优先：用户明确输入的 Key 不会被同名/默认环境变量覆盖；环境变量只在 Key 留空时兜底。
    const std::string configured = trim(api_key);
    if (!configured.empty()) return configured;
    if (!api_key_env.empty()) {
        const auto value = environment_value(api_key_env);
        if (value && !trim(*value).empty()) return trim(*value);
    }
    return "";
}

std::string ProviderConfig::resolved_api_key() const {
    const std::string configured = trim(api_key);
    if (!configured.empty()) return configured;
    if (!api_key_env.empty()) {
        const auto value = environment_value(api_key_env);
        if (value && !trim(*value).empty()) return trim(*value);
    }
    return "";
}

std::string SearchConfig::resolved_api_key() const {
    const std::string configured = trim(api_key);
    if (!configured.empty()) return configured;
    if (!trim(api_key_env).empty()) {
        const auto value = environment_value(trim(api_key_env));
        if (value && !trim(*value).empty()) return trim(*value);
    }
    return "";
}

std::string ProviderConfig::reasoning_default_for(const std::string& model) const {
    const std::string key = trim(model);
    if (key.empty()) return "";
    auto it = reasoning_defaults.find(key);
    if (it != reasoning_defaults.end()) return it->second;
    for (const auto& [name, effort] : reasoning_defaults) {
        if (iequals(name, key)) return effort;
    }
    return "";
}

void ProviderConfig::set_reasoning_default(const std::string& model, const std::string& effort_or_auto) {
    const std::string key = trim(model);
    if (key.empty()) return;
    for (auto it = reasoning_defaults.begin(); it != reasoning_defaults.end();) {
        if (iequals(it->first, key)) it = reasoning_defaults.erase(it);
        else ++it;
    }
    if (!effort_or_auto.empty() && !iequals(effort_or_auto, "auto")) reasoning_defaults[key] = lower_ascii(effort_or_auto);
}

fs::path AppConfig::resolve_path(const std::string& value) const {
    fs::path item = fs::path(wide_from_utf8(value));
    return normalized_path(item, base_dir());
}

const ProviderConfig* AppConfig::find_provider(const std::string& name) const {
    const std::string target = trim(name);
    if (target.empty()) return nullptr;
    for (const ProviderConfig& provider : providers) {
        if (iequals(provider.name, target)) return &provider;
    }
    return nullptr;
}

ProviderConfig* AppConfig::find_provider(const std::string& name) {
    const std::string target = trim(name);
    if (target.empty()) return nullptr;
    for (ProviderConfig& provider : providers) {
        if (iequals(provider.name, target)) return &provider;
    }
    return nullptr;
}

ApiConfig AppConfig::api_config_for(const ProviderConfig& provider, const std::string& model) const {
    ApiConfig result = api;
    result.provider = provider.name;
    result.base_url = provider.base_url;
    result.api_key = provider.api_key;
    result.api_key_env = provider.api_key_env;
    result.timeout = provider.timeout;
    result.max_tokens = provider.max_tokens;
    result.temperature = provider.temperature;
    result.max_retries = provider.max_retries;
    result.extra_headers = provider.extra_headers;
    std::string chosen = trim(model);
    if (chosen.empty()) {
        // 只使用该供应商自己的模型：last_model -> 自己的预置模型；当前供应商才参考自己的 api.model 快照。
        if (!provider.last_model.empty()) chosen = provider.last_model;
        else if (!provider.models.empty()) chosen = provider.models.front();
        else if (iequals(provider.name, api.provider)) chosen = trim(api.model);
    }
    result.model = chosen;
    result.reasoning_effort = provider.reasoning_default_for(chosen);
    result.recent_models.clear();
    return result;
}

std::string AppConfig::active_model_label() const {
    if (trim(api.model).empty()) {
        if (trim(api.provider).empty()) return "(未指定模型)";
        return "[" + trim(api.provider) + "] (未指定模型)";
    }
    return format_model_label(api.provider, api.model);
}

ModelSelection AppConfig::parse_model_selection(const std::string& text) const {
    const std::string value = trim(text);
    if (value.empty()) throw ConfigError("模型名称不能为空。");
    const std::string default_provider = api.provider.empty() ? (providers.empty() ? std::string("default") : providers.front().name) : api.provider;
    if (value.front() == '[') {
        const std::size_t close = value.find(']');
        if (close == std::string::npos) throw ConfigError("模型格式应为 [供应商名] 模型名。");
        const std::string provider_name = trim(value.substr(1, close - 1));
        const std::string model = trim(value.substr(close + 1));
        if (provider_name.empty() || model.empty()) throw ConfigError("模型格式应为 [供应商名] 模型名。");
        const ProviderConfig* provider = find_provider(provider_name);
        if (!provider) throw ConfigError("未知供应商：" + provider_name + "（可用 /provider 查看已配置供应商）。");
        return {provider->name, model};
    }
    // 支持“供应商:模型”写法（仅当冒号前是已配置的供应商名称时生效）。
    const std::size_t colon = value.find(':');
    if (colon != std::string::npos) {
        const std::string prefix = trim(value.substr(0, colon));
        const std::string model = trim(value.substr(colon + 1));
        if (!prefix.empty() && !model.empty()) {
            if (const ProviderConfig* provider = find_provider(prefix)) return {provider->name, model};
        }
    }
    // 裸模型名：只属于当前供应商，绝不根据其他供应商的预置或最近记录自动切换供应商。
    // 当前供应商的预置列表仅用于规范大小写；需要切换供应商必须显式写 [供应商] 模型或 供应商:模型。
    if (const ProviderConfig* current = find_provider(default_provider)) {
        for (const std::string& item : current->models) {
            if (iequals(item, value)) return {current->name, trim(item)};
        }
    }
    return {default_provider, value};
}

void AppConfig::activate_provider(const std::string& provider_name, const std::string& model) {
    ProviderConfig* provider = find_provider(provider_name);
    if (!provider) throw ConfigError("未知供应商：" + trim(provider_name) + "（可用 /provider 查看已配置供应商）。");
    const std::string selected = trim(model);
    api.provider = provider->name;
    api.model = selected;
    api.base_url = provider->base_url;
    api.api_key = provider->api_key;
    api.api_key_env = provider->api_key_env;
    api.timeout = provider->timeout;
    api.max_tokens = provider->max_tokens;
    api.temperature = provider->temperature;
    api.max_retries = provider->max_retries;
    api.extra_headers = provider->extra_headers;
    api.reasoning_effort = provider->reasoning_default_for(selected);
    if (!selected.empty()) {
        provider->last_model = selected;
        const std::string label = format_model_label(provider->name, selected);
        auto& recent = api.recent_models;
        recent.erase(std::remove_if(recent.begin(), recent.end(), [&](const std::string& item) {
            const ModelSelection parsed = parse_recent_entry(item, provider->name);
            return iequals(parsed.provider, provider->name) && iequals(parsed.model, selected);
        }), recent.end());
        recent.insert(recent.begin(), label);
        if (recent.size() > 10) recent.resize(10);
    }
    if (!data.contains("api") || !data.at("api").is_object()) data["api"] = json::object();
    data["api"]["provider"] = api.provider;
    data["api"]["model"] = api.model;
    data["api"]["recent_models"] = api.recent_models;
}

void AppConfig::select_model(const std::string& provider_name, const std::string& model) {
    const std::string selected = trim(model);
    if (selected.empty()) throw ConfigError("模型 ID 不能为空。");
    activate_provider(provider_name, selected);
}

void AppConfig::set_model(const std::string& model) {
    const ModelSelection selection = parse_model_selection(model);
    select_model(selection.provider, selection.model);
}

void AppConfig::switch_provider(const std::string& name) {
    ProviderConfig* provider = find_provider(name);
    if (!provider) throw ConfigError("未知供应商：" + trim(name) + "（可用 /provider 查看已配置供应商）。");
    // 只恢复目标供应商自己的模型，绝不借用当前/其他供应商的模型名；没有就留空，等待用户选择。
    std::string model = trim(provider->last_model);
    if (model.empty() && !provider->models.empty()) model = provider->models.front();
    activate_provider(provider->name, model);
}

void AppConfig::add_provider(ProviderConfig provider, bool make_active) {
    provider.name = normalize_provider_name(provider.name, "供应商名称");
    provider.base_url = normalize_base_url(provider.base_url, "供应商 " + provider.name + " 的 base_url");
    if (find_provider(provider.name)) throw ConfigError("供应商名称已存在：" + provider.name + "（大小写不敏感）。");
    provider.api_key = trim(provider.api_key);
    provider.api_key_env = trim(provider.api_key_env);
    // 去重预置模型并清理空白。
    std::vector<std::string> models;
    for (const std::string& raw : provider.models) {
        const std::string model = trim(raw);
        if (model.empty()) continue;
        bool duplicate = false;
        for (const std::string& existing : models) if (iequals(existing, model)) { duplicate = true; break; }
        if (!duplicate) models.push_back(model);
    }
    provider.models = std::move(models);
    provider.last_model = trim(provider.last_model);
    if (provider.last_model.empty() && !provider.models.empty()) provider.last_model = provider.models.front();
    providers.push_back(std::move(provider));
    if (make_active) {
        const ProviderConfig& added = providers.back();
        std::string model = trim(added.last_model);
        if (model.empty() && !added.models.empty()) model = added.models.front();
        // 新增供应商没填模型时留空，不沿用之前供应商的模型。
        activate_provider(added.name, model);
    }
}

void AppConfig::remove_provider(const std::string& name) {
    if (providers.size() <= 1) throw ConfigError("至少需要保留一个供应商，无法删除 [" + trim(name) + "]。");
    auto it = std::find_if(providers.begin(), providers.end(), [&](const ProviderConfig& provider) { return iequals(provider.name, trim(name)); });
    if (it == providers.end()) throw ConfigError("未知供应商：" + trim(name));
    const std::string removed_name = it->name;
    const bool was_active = iequals(api.provider, removed_name);
    providers.erase(it);
    // 清理最近模型中属于被删除供应商的条目。
    api.recent_models.erase(std::remove_if(api.recent_models.begin(), api.recent_models.end(), [&](const std::string& entry) {
        const std::string trimmed = trim(entry);
        if (!trimmed.starts_with("[")) return false;
        const std::size_t close = trimmed.find(']');
        return close != std::string::npos && iequals(trim(trimmed.substr(1, close - 1)), removed_name);
    }), api.recent_models.end());
    if (was_active) {
        const ProviderConfig& next = providers.front();
        std::string model = trim(next.last_model);
        if (model.empty() && !next.models.empty()) model = next.models.front();
        // 回退到剩余第一个供应商时只用它自己的模型，不沿用被删供应商的模型。
        activate_provider(next.name, model);
    }
    if (api.recent_models.empty() && !trim(api.model).empty()) api.recent_models.push_back(active_model_label());
}

void AppConfig::rename_provider(const std::string& old_name, const std::string& new_name) {
    ProviderConfig* provider = find_provider(old_name);
    if (!provider) throw ConfigError("未知供应商：" + trim(old_name));
    const std::string target = normalize_provider_name(new_name, "供应商名称");
    if (target == provider->name) return;
    if (ProviderConfig* existing = find_provider(target)) {
        if (existing != provider) throw ConfigError("供应商名称已存在：" + target + "（大小写不敏感）。");
    }
    const std::string previous = provider->name;
    const bool was_active = iequals(api.provider, previous);
    provider->name = target;
    if (was_active) api.provider = target;
    for (std::string& entry : api.recent_models) {
        const std::string trimmed = trim(entry);
        if (!trimmed.starts_with("[")) continue;
        const std::size_t close = trimmed.find(']');
        if (close == std::string::npos) continue;
        if (!iequals(trim(trimmed.substr(1, close - 1)), previous)) continue;
        entry = format_model_label(target, trim(trimmed.substr(close + 1)));
    }
    // 保证当前模型在最近列表中并带有新前缀。
    if (was_active && !trim(api.model).empty()) {
        const std::string label = active_model_label();
        bool found = false;
        for (const std::string& entry : api.recent_models) if (iequals(entry, label)) { found = true; break; }
        if (!found) api.recent_models.insert(api.recent_models.begin(), label);
    }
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
    // 写盘前再校验一次 Base URL：任何一步都不允许把无协议/非法地址写进配置文件。
    try {
        api.base_url = normalize_base_url(api.base_url, "api.base_url");
        for (ProviderConfig& provider : providers) {
            provider.base_url = normalize_base_url(provider.base_url, "供应商 " + provider.name + " 的 base_url");
        }
    } catch (const std::exception&) {
        return false;
    }
    if (!data.contains("api") || !data.at("api").is_object()) data["api"] = json::object();
    data["api"]["provider"] = api.provider;
    data["api"]["base_url"] = api.base_url;
    data["api"]["api_key"] = api.api_key;
    data["api"]["api_key_env"] = api.api_key_env;
    data["api"]["model"] = api.model;
    data["api"]["timeout"] = api.timeout;
    data["api"]["max_tokens"] = api.max_tokens;
    data["api"]["temperature"] = api.temperature.has_value() ? json(*api.temperature) : json(nullptr);
    data["api"]["max_retries"] = api.max_retries;
    data["api"]["extra_headers"] = api.extra_headers;
    data["api"]["recent_models"] = api.recent_models;
    json provider_array = json::array();
    for (const ProviderConfig& provider : providers) provider_array.push_back(provider_to_json(provider));
    data["providers"] = std::move(provider_array);
    if (!data.contains("safety") || !data.at("safety").is_object()) data["safety"] = json::object();
    data["safety"]["confirmation_text"] = safety.confirmation_text;
    data["safety"]["confirm_categories"] = safety.confirm_categories;
    data["safety"]["allow_private_network"] = safety.allow_private_network;
    if (!data.contains("search") || !data.at("search").is_object()) data["search"] = json::object();
    data["search"]["enabled"] = search.enabled;
    data["search"]["provider"] = search.provider;
    data["search"]["endpoint"] = search.endpoint;
    data["search"]["api_key"] = search.api_key;
    data["search"]["api_key_env"] = search.api_key_env;
    data["search"]["timeout"] = search.timeout;
    data["search"]["max_results"] = search.max_results;
    data["search"]["need_content"] = search.need_content;
    data["search"]["stream"] = search.stream;
    data["search"]["extra_headers"] = search.extra_headers;
    if (!data.contains("permissions") || !data.at("permissions").is_object()) data["permissions"] = json::object();
    data["permissions"]["mode"] = permission_mode_name(permissions.mode);
    data["permissions"]["always_allow"] = permissions.always_allow;
    data["permissions"]["confirm_overwrite"] = permissions.confirm_overwrite;
    data["permissions"]["confirm_mcp_tools"] = permissions.confirm_mcp_tools;
    if (!data.contains("commands") || !data.at("commands").is_object()) data["commands"] = json::object();
    data["commands"]["default_shell"] = commands.default_shell;
    if (!data.contains("session") || !data.at("session").is_object()) data["session"] = json::object();
    data["session"]["persist"] = session.persist;
    if (!data.contains("ui") || !data.at("ui").is_object()) data["ui"] = json::object();
    data["ui"]["show_reasoning"] = ui.show_reasoning;
    data["ui"]["command_window"] = ui.command_window;
    if (!data.contains("mcp") || !data.at("mcp").is_object()) data["mcp"] = json::object();
    json servers_json = json::array();
    for (const McpServerConfig& server : mcp.servers) {
        json item = {{"name", server.name}, {"transport", server.is_http() ? "http" : "stdio"},
                     {"command", server.command}, {"args", server.args}, {"env", server.env},
                     {"cwd", server.cwd}, {"enabled", server.enabled}, {"timeout", server.timeout}};
        if (!trim(server.url).empty()) item["url"] = server.url;
        if (!server.headers.empty()) item["headers"] = server.headers;
        servers_json.push_back(std::move(item));
    }
    data["mcp"]["servers"] = std::move(servers_json);
    if (!data.contains("skills") || !data.at("skills").is_object()) data["skills"] = json::object();
    data["skills"]["paths"] = skills.paths;
    if (!data.contains("roles") || !data.at("roles").is_object()) data["roles"] = json::object();
    data["roles"]["active"] = roles.active;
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
    try {
        result.api.base_url = normalize_base_url(result.api.base_url, "api.base_url");
    } catch (const ConfigError&) {
        // 顶层 api.base_url 在显式 providers 配置中只是旧版快照，稍后会被当前供应商覆盖；
        // 这里不因为它无效就让整个配置启动失败（没有 providers 时下面会严格校验）。
        result.api.base_url = trim(result.api.base_url);
    }
    result.api.model = api.value("model", "gpt-4o-mini");
    result.api.timeout = positive_int(api, "timeout", 120, "api.timeout");
    result.api.max_tokens = positive_int(api, "max_tokens", 4096, "api.max_tokens");
    if (api.contains("temperature") && api.at("temperature").is_null()) result.api.temperature.reset();
    else result.api.temperature = api.value("temperature", 0.2);
    result.api.max_retries = nonnegative_int(api, "max_retries", 2, "api.max_retries");
    result.api.extra_headers = string_map(api.value("extra_headers", json::object()), "api.extra_headers");
    const std::vector<std::string> raw_recent = string_list(api, "recent_models", {});

    // 解析 providers：支持对象数组、{ "名称": {...} } 映射、单个供应商对象，以及 Codex 风格的 model_providers 别名。
    bool has_explicit_providers = false;
    const json* providers_node = nullptr;
    if (input.contains("providers") && !input.at("providers").is_null()) providers_node = &input.at("providers");
    else if (input.contains("model_providers") && !input.at("model_providers").is_null()) providers_node = &input.at("model_providers");
    if (providers_node) {
        auto fallback_name_for = [](const json& item) -> std::string {
            if (!item.is_object()) return "";
            for (const char* key : {"base_url", "baseUrl"}) {
                if (item.contains(key) && item.at(key).is_string()) return derive_provider_name(item.at(key).get<std::string>());
            }
            return "";
        };
        auto append_provider = [&](ProviderConfig provider) {
            if (result.find_provider(provider.name)) throw ConfigError("供应商名称重复：" + provider.name);
            result.providers.push_back(std::move(provider));
            has_explicit_providers = true;
        };
        const json& node = *providers_node;
        if (node.is_array()) {
            for (const json& item : node) append_provider(parse_provider_json(item, fallback_name_for(item)));
        } else if (node.is_object()) {
            const bool single_provider = node.contains("base_url") || node.contains("baseUrl");
            if (single_provider) {
                append_provider(parse_provider_json(node, fallback_name_for(node)));
            } else {
                for (auto it = node.begin(); it != node.end(); ++it) {
                    append_provider(parse_provider_json(it.value(), it.key()));
                }
            }
        } else {
            throw ConfigError("providers 必须是对象数组或名称映射。");
        }
    }

    if (has_explicit_providers) {
        std::string requested_provider;
        if (api.contains("provider")) {
            if (!api.at("provider").is_string()) throw ConfigError("api.provider 必须是字符串。");
            requested_provider = trim(api.at("provider").get<std::string>());
        }
        if (requested_provider.empty() && input.contains("provider") && input.at("provider").is_string()) {
            requested_provider = trim(input.at("provider").get<std::string>());
        }
        ProviderConfig* active = nullptr;
        if (!requested_provider.empty()) active = result.find_provider(requested_provider);

        // 多供应商共存兼容：如果顶层 api 段是旧版单供应商配置（带 base_url / api_key / model 等），
        // 且它不属于 providers 里已有的供应商，则把它也并入 providers，而不是丢弃旧供应商。
        const bool top_api_present = input.contains("api") && input.at("api").is_object();
        if (!active && top_api_present) {
            const bool legacy_meaningful = api.contains("base_url") || api.contains("api_key") || api.contains("api_key_env") ||
                                           api.contains("model") || api.contains("recent_models");
            if (legacy_meaningful) {
                std::string legacy_name = requested_provider;
                if (legacy_name.empty()) legacy_name = derive_provider_name(result.api.base_url);
                legacy_name = normalize_provider_name(legacy_name, "供应商名称");
                if (ProviderConfig* existing = result.find_provider(legacy_name)) {
                    active = existing;
                } else {
                    result.api.base_url = normalize_base_url(result.api.base_url, "api.base_url");
                    if (trim(result.api.model).empty()) throw ConfigError("api.model 不能为空。");
                    ProviderConfig legacy;
                    legacy.name = legacy_name;
                    legacy.base_url = result.api.base_url;
                    legacy.api_key = result.api.api_key;
                    legacy.api_key_env = result.api.api_key_env;
                    legacy.timeout = result.api.timeout;
                    legacy.max_tokens = result.api.max_tokens;
                    legacy.temperature = result.api.temperature;
                    legacy.max_retries = result.api.max_retries;
                    legacy.extra_headers = result.api.extra_headers;
                    auto add_legacy_model = [&](const std::string& id) {
                        const std::string model = trim(id);
                        if (model.empty()) return;
                        for (const std::string& existing : legacy.models) if (iequals(existing, model)) return;
                        legacy.models.push_back(model);
                    };
                    add_legacy_model(result.api.model);
                    for (const std::string& entry : raw_recent) {
                        const ModelSelection parsed = parse_recent_entry(entry, legacy.name);
                        if (iequals(parsed.provider, legacy.name)) add_legacy_model(parsed.model);
                    }
                    legacy.last_model = trim(result.api.model);
                    result.providers.push_back(std::move(legacy));
                    active = &result.providers.back();
                }
            }
        }
        if (!active) {
            if (!requested_provider.empty()) throw ConfigError("api.provider 指向未知供应商：" + requested_provider);
            active = &result.providers.front();
        }
        // 每个供应商是独立 JSON：当前模型只从当前供应商自己的 last_model / models / 自己的 api 快照推导，
        // 不借用其他供应商或全局默认的模型名。
        std::string top_model;
        if (api.contains("model")) {
            if (!api.at("model").is_string()) throw ConfigError("api.model 必须是字符串。");
            top_model = trim(api.at("model").get<std::string>());
        }
        const bool top_api_belongs_to_active = requested_provider.empty() || iequals(requested_provider, active->name);
        std::string active_model = trim(active->last_model);
        if (active_model.empty() && top_api_belongs_to_active && !top_model.empty()) {
            bool top_model_is_own = active->models.empty();
            for (const std::string& item : active->models) {
                if (iequals(item, top_model)) { top_model_is_own = true; break; }
            }
            if (top_model_is_own) active_model = top_model;
        }
        if (active_model.empty() && !active->models.empty()) active_model = active->models.front();
        result.api.provider = active->name;
        result.api.model = active_model;
        result.api.base_url = active->base_url;
        result.api.api_key = active->api_key;
        result.api.api_key_env = active->api_key_env;
        result.api.timeout = active->timeout;
        result.api.max_tokens = active->max_tokens;
        result.api.temperature = active->temperature;
        result.api.max_retries = active->max_retries;
        result.api.extra_headers = active->extra_headers;
        result.api.reasoning_effort = active->reasoning_default_for(active_model);
        active->last_model = active_model;
        result.api.recent_models = normalize_recent_models(result.api, result.providers, raw_recent);
    } else {
        result.api.base_url = normalize_base_url(result.api.base_url, "api.base_url");
        if (trim(result.api.model).empty()) throw ConfigError("api.model 不能为空。");
        std::string legacy_name;
        if (api.contains("provider") && api.at("provider").is_string()) legacy_name = trim(api.at("provider").get<std::string>());
        if (legacy_name.empty() && input.contains("provider") && input.at("provider").is_string()) legacy_name = trim(input.at("provider").get<std::string>());
        if (legacy_name.empty()) legacy_name = derive_provider_name(result.api.base_url);
        ProviderConfig provider;
        provider.name = normalize_provider_name(legacy_name, "供应商名称");
        provider.base_url = result.api.base_url;
        provider.api_key = result.api.api_key;
        provider.api_key_env = result.api.api_key_env;
        provider.timeout = result.api.timeout;
        provider.max_tokens = result.api.max_tokens;
        provider.temperature = result.api.temperature;
        provider.max_retries = result.api.max_retries;
        provider.extra_headers = result.api.extra_headers;
        provider.models = {trim(result.api.model)};
        provider.last_model = trim(result.api.model);
        result.providers.push_back(provider);
        result.api.provider = provider.name;
        result.api.reasoning_effort = provider.reasoning_default_for(result.api.model);
        result.api.recent_models = normalize_recent_models(result.api, result.providers, raw_recent);
    }

    const auto& agent = section(input, "agent");
    const int raw_max_iterations = nonnegative_int(agent, "max_iterations", 0, "agent.max_iterations");
    // 0 = 不限制单轮步数（默认）。旧版本默认值 16 自动升级为不限，避免用户升级后仍被 16 步截断；
    // 用户显式设置的其他正数上限保持不变。
    if (raw_max_iterations == 16) {
        result.agent.max_iterations = 0;
        if (result.data.contains("agent") && result.data.at("agent").is_object()) {
            result.data["agent"]["max_iterations"] = 0;
        }
    } else {
        result.agent.max_iterations = raw_max_iterations;
    }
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
    // 旧版默认允许列表自动升级到新默认（原样未改动的配置）；用户自定义列表保持不变。
    if (result.commands.allowed_executables == legacy_default_allowed_executables()) {
        result.commands.allowed_executables = default_allowed_executables();
        if (input.contains("commands") && input.at("commands").is_object()) {
            result.data["commands"]["allowed_executables"] = result.commands.allowed_executables;
        }
    }
    result.commands.blocked_executables = commands.value("blocked_executables", default_blocked_executables());
    result.commands.confirm_all_commands = commands.value("confirm_all_commands", false);
    result.commands.default_timeout = positive_int(commands, "default_timeout", 60, "commands.default_timeout");
    result.commands.max_timeout = positive_int(commands, "max_timeout", 600, "commands.max_timeout");
    result.commands.restrict_paths_to_workspace = commands.value("restrict_paths_to_workspace", true);
    result.commands.allow_nested_shell = commands.value("allow_nested_shell", false);
    result.commands.allow_inline_code = commands.value("allow_inline_code", false);
    result.commands.allow_script_blocks = commands.value("allow_script_blocks", false);
    result.commands.environment = string_map(commands.value("environment", json::object()), "commands.environment");
    result.commands.restrict_environment = commands.value("restrict_environment", false);
    result.commands.environment_allowlist = commands.value("environment_allowlist", std::vector<std::string>{});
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
    result.safety.allow_private_network = safety.value("allow_private_network", false);
    if (result.safety.confirmation_text.empty()) throw ConfigError("safety.confirmation_text 不能为空。");

    const auto& search = section(input, "search");
    result.search.enabled = search.value("enabled", true);
    const std::string raw_search_provider = search.contains("provider") && search.at("provider").is_string()
        ? trim(search.at("provider").get<std::string>()) : std::string("deepseek");
    const SearchProviderTemplate* search_template = find_search_provider_template(raw_search_provider.empty() ? "deepseek" : raw_search_provider);
    if (!search_template) {
        std::string available;
        for (const SearchProviderTemplate& item : search_provider_templates()) {
            if (!available.empty()) available += "、";
            available += item.id;
        }
        throw ConfigError("search.provider 不支持「" + raw_search_provider + "」；可用模板：" + available + "（/search templates 查看中文名称）。");
    }
    result.search.provider = search_template->id;
    const std::string default_endpoint = search_template->endpoint;
    const std::string raw_endpoint = trim(search.value("endpoint", ""));
    if (raw_endpoint.empty()) {
        // 需要用户填写端点的模板（SearXNG / generic）允许先保存空端点，此时显示“未配置”而不是让配置无法加载。
        result.search.endpoint = default_endpoint;
    } else {
        result.search.endpoint = normalize_base_url(raw_endpoint, "search.endpoint");
        const std::size_t sep = result.search.endpoint.find("://");
        const std::size_t end = result.search.endpoint.find_first_of("/?#", sep + 3);
        const std::string authority = result.search.endpoint.substr(sep + 3, (end == std::string::npos ? result.search.endpoint.size() : end) - (sep + 3));
        if (authority.find('@') != std::string::npos) throw ConfigError("search.endpoint 不允许包含用户名或密码。");
    }
    if (search.contains("api_key")) {
        if (!search.at("api_key").is_string()) throw ConfigError("search.api_key 必须是字符串。");
        result.search.api_key = search.at("api_key").get<std::string>();
    } else {
        result.search.api_key.clear();
    }
    if (search.contains("api_key_env")) {
        if (!search.at("api_key_env").is_string()) throw ConfigError("search.api_key_env 必须是字符串。");
        result.search.api_key_env = trim(search.at("api_key_env").get<std::string>());
    } else {
        result.search.api_key_env = search_template->api_key_env;
    }
    result.search.timeout = positive_int(search, "timeout", 30, "search.timeout");
    if (result.search.timeout > 600) throw ConfigError("search.timeout 不能超过 600 秒。");
    result.search.max_results = positive_int(search, "max_results", 5, "search.max_results");
    if (result.search.max_results > 50) throw ConfigError("search.max_results 不能超过 50。");
    result.search.need_content = search.value("need_content", false);
    result.search.stream = search.value("stream", true);
    result.search.extra_headers = string_map(search.value("extra_headers", json::object()), "search.extra_headers");
    for (const auto& [name, value] : result.search.extra_headers) {
        if (trim(name).empty() || name.find_first_of("\r\n:\0") != std::string::npos || value.find_first_of("\r\n\0") != std::string::npos) {
            throw ConfigError("search.extra_headers 包含非法字符。");
        }
        const std::string lower_name = lower_ascii(trim(name));
        if (lower_name == "host" || lower_name == "content-length" || lower_name == "transfer-encoding") {
            throw ConfigError("search.extra_headers 不允许设置受保护请求头：" + name);
        }
    }

    const auto& permissions = section(input, "permissions");
    const std::string mode_text = permissions.value("mode", "ask");
    const auto parsed_mode = parse_permission_mode(mode_text);
    if (!parsed_mode.has_value()) throw ConfigError("permissions.mode 仅支持 ask、smart 或 full。");
    result.permissions.mode = *parsed_mode;
    result.permissions.smart_model = permissions.value("smart_model", "");
    result.permissions.always_allow = string_list(permissions, "always_allow", {});
    result.permissions.confirm_overwrite = permissions.value("confirm_overwrite", false);
    result.permissions.confirm_mcp_tools = permissions.value("confirm_mcp_tools", false);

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

    const auto& roles = section(input, "roles");
    if (roles.contains("active") && !roles.at("active").is_null()) {
        if (!roles.at("active").is_string()) throw ConfigError("roles.active 必须是字符串。");
        const std::string raw_active = trim(roles.at("active").get<std::string>());
        if (!raw_active.empty() && !iequals(raw_active, kDefaultRoleName)) {
            try {
                const std::string mapped_active = raw_active == kLegacyMinimalRoleName ? std::string(kMinimalRoleName) : raw_active;
                result.roles.active = normalize_role_name(mapped_active);
            } catch (const ConfigError&) {
                // 角色名无效（例如手工改坏配置）时回退默认角色，不让整个配置无法加载。
                result.roles.active.clear();
            }
        }
    }

    const auto& ui = section(input, "ui");
    result.ui.show_reasoning = ui.value("show_reasoning", true);
    result.ui.command_window = ui.value("command_window", false);

    // MCP 服务：支持 servers 数组或 { "名称": {...} } 映射。
    if (input.contains("mcp") && input.at("mcp").is_object()) {
        const json& mcp = input.at("mcp");
        if (mcp.contains("servers") && !mcp.at("servers").is_null()) {
            const json& servers = mcp.at("servers");
            auto parse_server = [](const json& item, std::string fallback_name) {
                if (!item.is_object()) throw ConfigError("mcp.servers 中的每一项必须是对象。");
                McpServerConfig server;
                server.name = trim(item.value("name", fallback_name));
                if (server.name.empty()) server.name = trim(fallback_name);
                server.transport = lower_ascii(trim(item.value("transport", item.value("type", ""))));
                server.url = trim(item.value("url", ""));
                server.command = trim(item.value("command", ""));
                if (server.name.empty()) throw ConfigError("MCP 服务缺少 name。");
                server.name = normalize_mcp_server_name(server.name);
                if (!trim(server.transport).empty() && server.transport != "stdio" && server.transport != "http" &&
                    server.transport != "https" && server.transport != "streamable-http" && server.transport != "sse") {
                    throw ConfigError("MCP 服务 " + server.name + " 的 transport 必须是 stdio 或 http。");
                }
                if (server.transport == "sse") throw ConfigError("MCP 服务 " + server.name + " 使用已废弃的旧版 HTTP+SSE 传输；请改用 Streamable HTTP（transport=http + url）。");
                const bool http_like = server.is_http() || !server.url.empty();
                if (http_like) {
                    if (server.url.empty()) throw ConfigError("MCP 服务 " + server.name + " 使用 HTTP 传输时必须提供 url。");
                    const std::string lower_url = lower_ascii(server.url);
                    if (!lower_url.starts_with("http://") && !lower_url.starts_with("https://")) {
                        throw ConfigError("MCP 服务 " + server.name + " 的 url 必须是 http:// 或 https:// 地址。");
                    }
                    server.transport = "http";
                } else {
                    if (server.command.empty()) throw ConfigError("MCP 服务 " + server.name + " 缺少 command（或改用 url 配置 HTTP 传输）。");
                    if (trim(server.transport).empty()) server.transport = "stdio";
                }
                if (item.contains("headers") && !item.at("headers").is_null()) {
                    if (!item.at("headers").is_object()) throw ConfigError("MCP 服务 " + server.name + " 的 headers 必须是对象。");
                    for (auto it = item.at("headers").begin(); it != item.at("headers").end(); ++it) {
                        const std::string key = trim(it.key());
                        if (!it.value().is_string()) throw ConfigError("MCP 服务 " + server.name + " 的 headers 值必须是字符串。");
                        const std::string value = it.value().get<std::string>();
                        try {
                            const std::string valid_key = validate_mcp_header(key, value);
                            if (!valid_key.empty()) server.headers[valid_key] = value;
                        } catch (const ConfigError& error) {
                            throw ConfigError("MCP 服务 " + server.name + " 的 " + error.what());
                        }
                    }
                }
                if (http_like) {
                    try {
                        const std::string normalized_url = normalize_base_url(server.url, "MCP 服务 " + server.name + " 的 url");
                        const std::size_t scheme_pos = normalized_url.find("://");
                        const std::string rest = scheme_pos == std::string::npos ? normalized_url : normalized_url.substr(scheme_pos + 3);
                        const std::string authority = rest.substr(0, rest.find_first_of("/?#"));
                        if (authority.find('@') != std::string::npos) {
                            throw ConfigError("MCP 服务 " + server.name + " 的 url 不允许包含用户名或密码。");
                        }
                        // 已禁用的旧服务保留地址但不发送请求；启用的非本机 http URL 必须走 https。
                        server.url = item.value("enabled", true) ? normalize_mcp_server_url(normalized_url, server.name, !server.headers.empty()) : normalized_url;
                    } catch (const ConfigError& error) {
                        throw ConfigError(error.what());
                    }
                }
                if (item.contains("args")) {
                    const json& args = item.at("args");
                    if (args.is_array()) {
                        for (const json& arg : args) {
                            if (!arg.is_string()) throw ConfigError("MCP 服务 " + server.name + " 的 args 必须是字符串数组。");
                            server.args.push_back(arg.get<std::string>());
                        }
                    } else if (args.is_string()) {
                        server.args.push_back(args.get<std::string>());
                    } else {
                        throw ConfigError("MCP 服务 " + server.name + " 的 args 必须是字符串数组。");
                    }
                }
                if (item.contains("env") && !item.at("env").is_null()) {
                    if (!item.at("env").is_object()) throw ConfigError("MCP 服务 " + server.name + " 的 env 必须是对象。");
                    for (auto it = item.at("env").begin(); it != item.at("env").end(); ++it) {
                        if (!it.value().is_string()) throw ConfigError("MCP 服务 " + server.name + " 的 env 值必须是字符串。");
                        server.env[it.key()] = it.value().get<std::string>();
                    }
                }
                server.cwd = item.value("cwd", "");
                server.enabled = item.value("enabled", true);
                const int timeout = item.value("timeout", 30);
                if (timeout <= 0) throw ConfigError("MCP 服务 " + server.name + " 的 timeout 必须大于 0。");
                server.timeout = timeout;
                return server;
            };
            if (servers.is_array()) {
                for (const json& item : servers) {
                    McpServerConfig server = parse_server(item, "");
                    if (std::any_of(result.mcp.servers.begin(), result.mcp.servers.end(), [&](const McpServerConfig& existing) { return iequals(existing.name, server.name); })) {
                        throw ConfigError("MCP 服务名称重复：" + server.name);
                    }
                    result.mcp.servers.push_back(std::move(server));
                }
            } else if (servers.is_object()) {
                for (auto it = servers.begin(); it != servers.end(); ++it) {
                    McpServerConfig server = parse_server(it.value(), it.key());
                    if (std::any_of(result.mcp.servers.begin(), result.mcp.servers.end(), [&](const McpServerConfig& existing) { return iequals(existing.name, server.name); })) {
                        throw ConfigError("MCP 服务名称重复：" + server.name);
                    }
                    result.mcp.servers.push_back(std::move(server));
                }
            } else {
                throw ConfigError("mcp.servers 必须是数组或名称映射。");
            }
        }
    }
    return result;
}

fs::path app_home_directory() {
    if (const auto override = environment_value("CMDAGENT_HOME")) {
        const std::string value = trim(*override);
        if (!value.empty()) return normalized_path(fs::path(wide_from_utf8(value)));
    }
    // 便携布局：默认把 Data 和 Temp 放在软件（可执行文件）所在目录内。
    return normalized_path(current_executable_path().parent_path());
}

fs::path app_data_directory() {
    return app_home_directory() / L"Data";
}

fs::path app_temp_directory() {
    return app_home_directory() / L"Temp";
}

fs::path user_skills_directory() {
    return app_data_directory() / L"skills";
}

fs::path bundled_python_directory() {
    // 内置 Python 随可执行文件分发，属于软件运行时而非用户数据；CMDAGENT_HOME 只改变 Data/Temp/Prompt 的位置。
    return normalized_path(current_executable_path().parent_path()) / L"Python";
}

fs::path bundled_python_executable() {
    return bundled_python_directory() / L"python.exe";
}

bool bundled_python_available() {
    std::error_code error;
    return fs::is_regular_file(bundled_python_executable(), error);
}

fs::path eula_record_path() {
    return app_data_directory() / L"eula.json";
}

std::string copyright_notice() {
    return "Copyright (c) 2026 Saradaki 版权所有 · MIT License";
}

std::string eula_text() {
    return
        "CMDAgent 最终用户许可协议（EULA 1.0）\n"
        "Copyright (c) 2026 Saradaki 版权所有。本软件以 MIT License 开源发布。\n"
        "\n"
        "欢迎使用 CMDAgent。首次使用前，请完整阅读并确认以下三项声明：\n"
        "\n"
        "1. 合法使用：我承诺使用本软件的全部用途不得违反中华人民共和国法律以及我所在地的法律法规；"
        "不得利用本软件从事危害国家安全、侵犯他人合法权益、破坏计算机信息系统或其他违法活动。\n"
        "2. 工具定位：我知道并理解 CMDAgent 是作者个人开发的开源实验性工具（“玩具”），"
        "不能替代成熟的 CLI Agent，作者不对其生产环境适用性、稳定性、准确性或特定用途作任何担保。\n"
        "3. 责任自负：我知道并理解，因我自身不当操作（包括但不限于错误指令、选择完全权限模式、"
        "文件覆盖或删除等）导致的误操作或数据损失，以及因我保管不当或第三方原因造成的 API Key 泄露、"
        "账号损失或 API 费用，均与作者 Saradaki 无关，由我自行承担责任。\n"
        "\n"
        "本软件按 MIT License “按现状（AS IS）”提供，不附带任何明示或暗示担保；完整条款见软件目录 LICENSE 文件。\n"
        "输入“同意”或“AGREE”即表示我已阅读、理解并接受上述全部条款；输入其他内容将退出。\n";
}

bool is_eula_accepted() {
    std::error_code error;
    const fs::path record_path = eula_record_path();
    if (!fs::is_regular_file(record_path, error)) return false;
    try {
        const json record = json::parse(read_text_file(record_path));
        return record.is_object() && record.value("accepted", false) && record.value("version", 0) >= kEulaVersion;
    } catch (...) {
        return false;
    }
}

bool record_eula_accepted() {
    try {
        std::error_code error;
        fs::create_directories(app_data_directory(), error);
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_s(&local, &now);
        char buffer[32] = {};
        std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &local);
        const json record = {
            {"version", kEulaVersion},
            {"accepted", true},
            {"accepted_at", buffer},
            {"license", "MIT"},
            {"copyright", "Copyright (c) 2026 Saradaki"}
        };
        write_text_file(eula_record_path(), record.dump(2) + "\n");
        return true;
    } catch (...) {
        return false;
    }
}

void clear_user_data() {
    const std::vector<fs::path> directories = {app_data_directory(), app_temp_directory()};
    for (const fs::path& directory : directories) {
        std::error_code error;
        fs::create_directories(directory, error);
        if (error || !fs::is_directory(directory)) {
            throw AgentError("无法访问用户数据目录：" + path_text(directory) + (error ? " — " + error.message() : ""));
        }
        std::vector<fs::path> entries;
        for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
            entries.push_back(it->path());
        }
        if (error) throw AgentError("无法读取用户数据目录：" + path_text(directory) + " — " + error.message());
        for (const fs::path& entry : entries) {
            std::error_code remove_error;
            fs::remove_all(entry, remove_error);
            if (remove_error) {
                throw AgentError("无法删除用户数据：" + path_text(entry) + " — " + remove_error.message());
            }
        }
    }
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
        {"agent", {{"max_iterations", 0}, {"max_tool_output_chars", 16000}, {"max_history_chars", 200000}}},
        {"workspaces", json::array({json{{"path", path_text(normalized_path(workspace))}, {"read", true}, {"write", true}}})},
        {"commands", {{"default_shell", "cmd"}, {"allowed_shells", {"cmd", "powershell"}},
                      {"allowed_executables", default_allowed_executables()}, {"blocked_executables", default_blocked_executables()},
                      {"confirm_all_commands", false}, {"default_timeout", 60}, {"max_timeout", 600},
                      {"restrict_paths_to_workspace", true}, {"allow_nested_shell", false}, {"allow_inline_code", false},
                      {"allow_script_blocks", false}, {"environment", json::object()}}},
        {"safety", {{"confirmation_text", "YES"}, {"confirm_categories", {"delete", "overwrite", "format", "permission", "system"}}, {"allow_private_network", false}}},
        {"search", {{"enabled", true}, {"provider", "deepseek"}, {"endpoint", "https://api.deepseek.com/v1/tools/search"},
                    {"api_key", ""}, {"api_key_env", "DEEPSEEK_API_KEY"}, {"timeout", 30}, {"max_results", 5},
                    {"need_content", false}, {"stream", true}, {"extra_headers", json::object()}}},
        {"permissions", {{"mode", "ask"}, {"smart_model", ""}, {"always_allow", json::array()},
                         {"confirm_overwrite", false}, {"confirm_mcp_tools", false}}},
        {"context", {{"files", {"CMDAGENT.md", "AGENTS.md"}}, {"max_file_chars", 8000}}},
        {"session", {{"persist", true}, {"dir", "sessions"}}},
        {"ui", {{"show_reasoning", true}, {"command_window", false}}},
        {"skills", {{"paths", json::array({path_text(skill_path)})}, {"max_chars_per_skill", 16000}, {"max_total_chars", 40000}}},
        {"roles", {{"active", ""}}},
        {"mcp", {{"servers", json::array()}}}
    };
}

namespace {

std::string config_short_hash(const std::string& value) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : value) {
        hash ^= static_cast<std::uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    char buffer[17] = {};
    std::snprintf(buffer, sizeof(buffer), "%08llx", static_cast<unsigned long long>(hash & 0xFFFFFFFFULL));
    return buffer;
}

std::string sanitize_config_mcp_name(const std::string& raw, const std::string& fallback) {
    std::string value = trim(raw);
    if (value.empty()) value = trim(fallback);
    if (value.empty()) value = "mcp-server";
    if (!utf8_is_valid(value) || utf8_has_forbidden_visible_chars(value)) {
        return "mcp-" + config_short_hash(value);
    }
    for (char& ch : value) {
        if (ch == '/' || ch == '\\') ch = '_';
    }
    value = trim(value);
    if (value.empty()) value = "mcp-server";
    if (value.size() > 120) {
        bool truncated = false;
        value = utf8_prefix(value, 30, truncated) + "-" + config_short_hash(raw);
    }
    return value;
}

std::string config_url_host(const std::string& url) {
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos) return "";
    std::string authority = url.substr(scheme + 3);
    const std::size_t end = authority.find_first_of("/?#");
    if (end != std::string::npos) authority = authority.substr(0, end);
    const std::size_t at = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);
    if (!authority.empty() && authority.front() == '[') {
        const std::size_t close = authority.find(']');
        return close == std::string::npos ? authority : authority.substr(0, close + 1);
    }
    const std::size_t colon = authority.find(':');
    if (colon != std::string::npos) authority = authority.substr(0, colon);
    return authority;
}

void repair_bool_field(json& object, const char* key, bool fallback, bool& changed) {
    if (!object.contains(key)) return;
    if (!object.at(key).is_boolean()) { object[key] = fallback; changed = true; }
}

void repair_int_field(json& object, const char* key, int minimum, int fallback, bool& changed) {
    if (!object.contains(key)) return;
    const json& value = object.at(key);
    if (!value.is_number_integer() || value.get<long long>() < minimum || value.get<long long>() > INT_MAX) {
        object[key] = fallback;
        changed = true;
    }
}

void repair_string_field(json& object, const char* key, const std::string& fallback, bool allow_empty, bool& changed) {
    if (!object.contains(key)) return;
    if (!object.at(key).is_string()) { object[key] = fallback; changed = true; return; }
    if (!allow_empty && trim(object.at(key).get<std::string>()).empty()) { object[key] = fallback; changed = true; }
}

void repair_string_array_field(json& object, const char* key, const std::vector<std::string>& fallback, bool& changed) {
    if (!object.contains(key)) return;
    if (!object.at(key).is_array()) { object[key] = fallback; changed = true; return; }
    json cleaned = json::array();
    bool local_changed = false;
    for (const json& item : object.at(key)) {
        if (item.is_string()) cleaned.push_back(item.get<std::string>());
        else local_changed = true;
    }
    if (local_changed) { object[key] = std::move(cleaned); changed = true; }
}

void repair_string_map_field(json& object, const char* key, bool& changed) {
    if (!object.contains(key)) return;
    if (!object.at(key).is_object()) { object[key] = json::object(); changed = true; return; }
    json cleaned = json::object();
    bool local_changed = false;
    for (auto it = object.at(key).begin(); it != object.at(key).end(); ++it) {
        if (it.value().is_string()) cleaned[it.key()] = it.value().get<std::string>();
        else local_changed = true;
    }
    if (local_changed) { object[key] = std::move(cleaned); changed = true; }
}

// 旧版（如 v0.4.3）Data 迁移兼容修复：只修复会导致当前版本拒绝加载的字段，不改动用户业务数据；原文件会先备份。
bool repair_legacy_config_data(json& data) {
    if (!data.is_object()) return false;
    const json original = data;
    bool changed = false;

    // ---- 顶层段落类型 ----
    for (const char* name : {"api", "agent", "commands", "safety", "search", "permissions", "context", "session", "ui", "skills", "roles", "mcp"}) {
        if (data.contains(name) && !data.at(name).is_object()) { data[name] = json::object(); changed = true; }
    }
    if (data.contains("providers") && !data.at("providers").is_array() && !data.at("providers").is_object()) {
        data.erase("providers");
        changed = true;
    }

    // ---- api 段 ----
    if (data.contains("api") && data.at("api").is_object()) {
        json& api = data["api"];
        repair_string_field(api, "api_key", "", true, changed);
        repair_string_field(api, "api_key_env", "CMDAGENT_API_KEY", true, changed);
        repair_string_field(api, "model", "gpt-4o-mini", false, changed);
        repair_int_field(api, "timeout", 1, 120, changed);
        repair_int_field(api, "max_tokens", 1, 4096, changed);
        repair_int_field(api, "max_retries", 0, 2, changed);
        repair_string_map_field(api, "extra_headers", changed);
        repair_string_array_field(api, "recent_models", {}, changed);
        if (api.contains("temperature") && !api.at("temperature").is_number() && !api.at("temperature").is_null()) {
            api["temperature"] = 0.2;
            changed = true;
        }
        if (!api.contains("base_url") || !api.at("base_url").is_string()) { api["base_url"] = "https://api.openai.com/v1"; changed = true; }
        try { api["base_url"] = normalize_base_url(api.at("base_url").get<std::string>(), "api.base_url"); }
        catch (const std::exception&) { api["base_url"] = "https://api.openai.com/v1"; changed = true; }
    }

    // ---- providers ----
    auto repair_provider = [&](json& item, const std::string& fallback_name) -> bool {
        if (!item.is_object()) return false;
        bool local = false;
        auto migrate_key = [&](const char* camel, const char* snake) {
            if (!item.contains(camel)) return;
            if (!item.contains(snake)) item[snake] = item[camel];
            item.erase(camel);
            local = true;
        };
        migrate_key("apiKey", "api_key");
        migrate_key("apiKeyEnv", "api_key_env");
        migrate_key("maxTokens", "max_tokens");
        migrate_key("maxRetries", "max_retries");
        migrate_key("extraHeaders", "extra_headers");
        migrate_key("lastModel", "last_model");
        migrate_key("reasoningDefaults", "reasoning_defaults");
        migrate_key("baseUrl", "base_url");
        std::string name;
        for (const char* key : {"name", "id", "provider"}) {
            if (item.contains(key) && item.at(key).is_string()) { name = trim(item.at(key).get<std::string>()); break; }
        }
        if (name.empty()) name = trim(fallback_name);
        for (char& ch : name) if (ch == '[' || ch == ']') ch = '_';
        name = trim(name);
        if (name.empty()) name = "default";
        if (!item.contains("name") || !item.at("name").is_string() || item.at("name").get<std::string>() != name) { item["name"] = name; local = true; }
        std::string raw_url;
        for (const char* key : {"base_url", "baseUrl"}) {
            if (item.contains(key) && item.at(key).is_string()) { raw_url = trim(item.at(key).get<std::string>()); break; }
        }
        try { raw_url = normalize_base_url(raw_url, "provider.base_url"); }
        catch (const std::exception&) { return false; }
        if (!item.contains("base_url") || !item.at("base_url").is_string() || item.at("base_url").get<std::string>() != raw_url) { item["base_url"] = raw_url; local = true; }
        if (item.contains("temperature") && !item.at("temperature").is_number() && !item.at("temperature").is_null()) { item["temperature"] = nullptr; local = true; }
        repair_string_field(item, "api_key", "", true, local);
        repair_string_field(item, "api_key_env", "", true, local);
        repair_string_field(item, "last_model", "", true, local);
        repair_int_field(item, "timeout", 1, 120, local);
        repair_int_field(item, "max_tokens", 1, 4096, local);
        repair_int_field(item, "max_retries", 0, 2, local);
        repair_string_map_field(item, "extra_headers", local);
        repair_string_array_field(item, "models", {}, local);
        if (item.contains("temperature") && !item.at("temperature").is_number() && !item.at("temperature").is_null()) { item["temperature"] = nullptr; local = true; }
        if (item.contains("reasoning_defaults") && !item.at("reasoning_defaults").is_object()) { item["reasoning_defaults"] = json::object(); local = true; }
        if (item.contains("reasoning_defaults") && item.at("reasoning_defaults").is_object()) {
            for (auto it = item["reasoning_defaults"].begin(); it != item["reasoning_defaults"].end();) {
                const std::optional<std::string> effort = it.value().is_string()
                    ? parse_reasoning_effort(it.value().get<std::string>(), true) : std::nullopt;
                if (!effort.has_value()) { it = item["reasoning_defaults"].erase(it); local = true; }
                else ++it;
            }
        }
        if (local) changed = true;
        return true;
    };
    auto repair_provider_container = [&](json& node, bool array_mode) {
        if (array_mode) {
            json cleaned = json::array();
            std::set<std::string> seen;
            for (json item : node) {
                if (!repair_provider(item, "")) { changed = true; continue; }
                std::string name = item.value("name", "default");
                std::string lower = lower_ascii(name);
                int suffix = 2;
                while (seen.contains(lower)) {
                    item["name"] = name + "-" + std::to_string(suffix++);
                    lower = lower_ascii(item.at("name").get<std::string>());
                    changed = true;
                }
                seen.insert(lower);
                cleaned.push_back(std::move(item));
            }
            if (cleaned.empty()) { data.erase("providers"); changed = true; }
            else if (cleaned != node) { node = std::move(cleaned); changed = true; }
            return;
        }
        const bool single = node.contains("base_url") || node.contains("baseUrl");
        if (single) {
            json item = node;
            if (!repair_provider(item, "")) { data.erase("providers"); changed = true; }
            else if (item != node) { node = std::move(item); changed = true; }
            return;
        }
        std::set<std::string> seen;
        for (auto it = node.begin(); it != node.end();) {
            json item = it.value();
            if (!repair_provider(item, it.key())) { it = node.erase(it); changed = true; continue; }
            std::string name = item.value("name", "default");
            std::string lower = lower_ascii(name);
            int suffix = 2;
            while (seen.contains(lower)) { item["name"] = name + "-" + std::to_string(suffix++); lower = lower_ascii(item.at("name").get<std::string>()); changed = true; }
            seen.insert(lower);
            if (item != it.value()) { it.value() = std::move(item); changed = true; }
            ++it;
        }
    };
    if (data.contains("providers")) {
        if (data.at("providers").is_array()) repair_provider_container(data["providers"], true);
        else if (data.at("providers").is_object()) repair_provider_container(data["providers"], false);
    }

    // ---- agent / workspaces ----
    if (data.contains("agent") && data.at("agent").is_object()) {
        json& agent = data["agent"];
        repair_int_field(agent, "max_iterations", 0, 0, changed);
        repair_int_field(agent, "max_tool_output_chars", 1, 16000, changed);
        repair_int_field(agent, "max_history_chars", 0, 200000, changed);
    }
    if (!data.contains("workspaces") || !data.at("workspaces").is_array() || data.at("workspaces").empty()) {
        data["workspaces"] = json::array({json{{"path", "."}, {"read", true}, {"write", true}}});
        changed = true;
    } else {
        json cleaned = json::array();
        for (json item : data["workspaces"]) {
            if (!item.is_object()) { changed = true; continue; }
            std::string path_text_value;
            if (item.contains("path") && item.at("path").is_string()) path_text_value = trim(item.at("path").get<std::string>());
            if (path_text_value.empty()) { changed = true; continue; }
            bool local = path_text_value != item.at("path").get<std::string>();
            item["path"] = path_text_value;
            if (item.contains("read") && !item.at("read").is_boolean()) { item["read"] = true; local = true; }
            if (item.contains("write") && !item.at("write").is_boolean()) { item["write"] = false; local = true; }
            if (local) changed = true;
            cleaned.push_back(std::move(item));
        }
        if (cleaned.empty()) { cleaned = json::array({json{{"path", "."}, {"read", true}, {"write", true}}}); changed = true; }
        data["workspaces"] = std::move(cleaned);
    }

    // ---- commands ----
    if (data.contains("commands") && data.at("commands").is_object()) {
        json& commands = data["commands"];
        repair_string_field(commands, "default_shell", "cmd", false, changed);
        if (commands.contains("default_shell") && commands.at("default_shell").is_string()) {
            std::string shell = lower_ascii(commands.at("default_shell").get<std::string>());
            if (shell != "cmd" && shell != "powershell") shell = "cmd";
            if (shell != commands.at("default_shell").get<std::string>()) { commands["default_shell"] = shell; changed = true; }
        }
        repair_string_array_field(commands, "allowed_shells", {"cmd", "powershell"}, changed);
        if (commands.contains("allowed_shells") && commands.at("allowed_shells").is_array()) {
            const std::string def = commands.value("default_shell", "cmd");
            bool has_default = false;
            for (const json& item : commands.at("allowed_shells")) if (item.is_string() && iequals(item.get<std::string>(), def)) has_default = true;
            if (!has_default) {
                commands["allowed_shells"].push_back(def);
                changed = true;
            }
        }
        repair_string_array_field(commands, "allowed_executables", default_allowed_executables(), changed);
        repair_string_array_field(commands, "blocked_executables", default_blocked_executables(), changed);
        repair_string_array_field(commands, "environment_allowlist", {}, changed);
        for (const char* key : {"confirm_all_commands", "restrict_paths_to_workspace", "allow_nested_shell", "allow_inline_code", "allow_script_blocks", "restrict_environment"}) {
            repair_bool_field(commands, key, false, changed);
        }
        repair_int_field(commands, "default_timeout", 1, 60, changed);
        repair_int_field(commands, "max_timeout", 1, 600, changed);
        if (commands.contains("max_timeout") && commands.contains("default_timeout") &&
            commands.at("max_timeout").is_number_integer() && commands.at("default_timeout").is_number_integer() &&
            commands.at("max_timeout").get<int>() < commands.at("default_timeout").get<int>()) {
            commands["max_timeout"] = std::max(600, commands.at("default_timeout").get<int>());
            changed = true;
        }
        repair_string_map_field(commands, "environment", changed);
    }

    // ---- safety ----
    if (data.contains("safety") && data.at("safety").is_object()) {
        json& safety = data["safety"];
        repair_string_field(safety, "confirmation_text", "YES", false, changed);
        repair_string_array_field(safety, "confirm_categories", {"delete", "overwrite", "format", "permission", "system"}, changed);
        repair_bool_field(safety, "allow_private_network", false, changed);
    }

    // ---- search ----
    if (data.contains("search") && data.at("search").is_object()) {
        json& search = data["search"];
        repair_bool_field(search, "enabled", true, changed);
        repair_bool_field(search, "need_content", false, changed);
        repair_bool_field(search, "stream", true, changed);
        repair_int_field(search, "timeout", 1, 30, changed);
        repair_int_field(search, "max_results", 1, 5, changed);
        if (search.contains("timeout") && search.at("timeout").is_number_integer() && search.at("timeout").get<int>() > 600) { search["timeout"] = 600; changed = true; }
        if (search.contains("max_results") && search.at("max_results").is_number_integer() && search.at("max_results").get<int>() > 50) { search["max_results"] = 50; changed = true; }
        std::string endpoint = search.contains("endpoint") && search.at("endpoint").is_string() ? trim(search.at("endpoint").get<std::string>()) : "";
        if (search.contains("endpoint") && !search.at("endpoint").is_string()) { search["endpoint"] = ""; changed = true; }
        if (!endpoint.empty()) {
            try {
                const std::string normalized = normalize_base_url(endpoint, "search.endpoint");
                if (config_url_host(normalized).empty()) throw ConfigError("bad host");
                const std::size_t scheme = normalized.find("://");
                const std::size_t stop = normalized.find_first_of("/?#", scheme + 3);
                const std::string authority = normalized.substr(scheme + 3, (stop == std::string::npos ? normalized.size() : stop) - (scheme + 3));
                if (authority.find('@') != std::string::npos) throw ConfigError("userinfo");
                if (normalized != endpoint) { search["endpoint"] = normalized; changed = true; }
            } catch (const std::exception&) { search["endpoint"] = ""; changed = true; endpoint.clear(); }
        }
        std::string raw_provider = search.contains("provider") && search.at("provider").is_string() ? trim(search.at("provider").get<std::string>()) : "deepseek";
        const SearchProviderTemplate* tpl = find_search_provider_template(raw_provider.empty() ? "deepseek" : raw_provider);
        if (!tpl) {
            // 旧配置/手写配置中未知的搜索服务商：有自定义端点则回退 generic，否则回退 deepseek，保证配置可加载。
            const std::string fallback_id = endpoint.empty() ? "deepseek" : "generic";
            search["provider"] = fallback_id;
            changed = true;
            tpl = find_search_provider_template(fallback_id);
        } else if (search.contains("provider") && search.at("provider").is_string() && search.at("provider").get<std::string>() != tpl->id) {
            search["provider"] = tpl->id;
            changed = true;
        }
        repair_string_field(search, "api_key", "", true, changed);
        if (!search.contains("api_key_env") || !search.at("api_key_env").is_string()) {
            search["api_key_env"] = tpl ? tpl->api_key_env : "";
            changed = true;
        }
        if (search.contains("extra_headers") && search.at("extra_headers").is_object()) {
            json cleaned = json::object();
            for (auto it = search.at("extra_headers").begin(); it != search.at("extra_headers").end(); ++it) {
                if (!it.value().is_string()) { changed = true; continue; }
                const std::string value = it.value().get<std::string>();
                try {
                    const std::string key = validate_mcp_header(it.key(), value);
                    if (!key.empty()) cleaned[key] = value;
                    else changed = true;
                } catch (const ConfigError&) { changed = true; }
            }
            if (cleaned != search.at("extra_headers")) { search["extra_headers"] = std::move(cleaned); changed = true; }
        } else if (search.contains("extra_headers")) {
            search["extra_headers"] = json::object();
            changed = true;
        }
    }

    // ---- permissions / context / session / ui / skills / roles ----
    if (data.contains("permissions") && data.at("permissions").is_object()) {
        json& p = data["permissions"];
        if (!p.contains("mode") || !p.at("mode").is_string() || !parse_permission_mode(p.at("mode").get<std::string>()).has_value()) {
            p["mode"] = "ask"; changed = true;
        }
        repair_string_field(p, "smart_model", "", true, changed);
        repair_string_array_field(p, "always_allow", {}, changed);
        repair_bool_field(p, "confirm_overwrite", false, changed);
        repair_bool_field(p, "confirm_mcp_tools", false, changed);
    }
    if (data.contains("context") && data.at("context").is_object()) {
        repair_string_array_field(data["context"], "files", {"CMDAGENT.md", "AGENTS.md"}, changed);
        repair_int_field(data["context"], "max_file_chars", 1, 8000, changed);
    }
    if (data.contains("session") && data.at("session").is_object()) {
        repair_bool_field(data["session"], "persist", true, changed);
        repair_string_field(data["session"], "dir", "sessions", false, changed);
    }
    if (data.contains("ui") && data.at("ui").is_object()) {
        repair_bool_field(data["ui"], "show_reasoning", true, changed);
        repair_bool_field(data["ui"], "command_window", false, changed);
    }
    if (data.contains("skills") && data.at("skills").is_object()) {
        repair_string_array_field(data["skills"], "paths", {"skills"}, changed);
        repair_int_field(data["skills"], "max_chars_per_skill", 1, 16000, changed);
        repair_int_field(data["skills"], "max_total_chars", 1, 40000, changed);
    }
    if (data.contains("roles") && data.at("roles").is_object()) {
        repair_string_field(data["roles"], "active", "", true, changed);
    }

    // ---- MCP ----
    if (data.contains("mcp") && data.at("mcp").is_object()) {
        json& mcp = data["mcp"];
        if (mcp.contains("servers") && !mcp.at("servers").is_null()) {
            json& servers = mcp["servers"];
            auto repair_server = [&](json& item, const std::string& fallback_name) -> bool {
                if (!item.is_object()) return false;
                bool local = false;
                std::string raw_name = item.contains("name") && item.at("name").is_string() ? item.at("name").get<std::string>() : fallback_name;
                std::string clean_name = sanitize_config_mcp_name(raw_name, fallback_name);
                if (!item.contains("name") || !item.at("name").is_string() || item.at("name").get<std::string>() != clean_name) { item["name"] = clean_name; local = true; }
                if (item.contains("transport") && !item.at("transport").is_string()) { item["transport"] = ""; local = true; }
                std::string transport = item.contains("transport") && item.at("transport").is_string() ? lower_ascii(trim(item.at("transport").get<std::string>())) : "";
                if (transport == "sse") {
                    if (item.contains("command") && item.at("command").is_string() && !trim(item.at("command").get<std::string>()).empty()) transport = "stdio";
                    else if (item.contains("url") && item.at("url").is_string() && !trim(item.at("url").get<std::string>()).empty()) transport = "http";
                    else return false;
                    item["transport"] = transport; local = true;
                }
                if (transport == "https" || transport == "streamable-http") { transport = "http"; item["transport"] = transport; local = true; }
                if (!transport.empty() && transport != "stdio" && transport != "http") { item["transport"] = ""; transport.clear(); local = true; }
                if (item.contains("url") && !item.at("url").is_string()) { item.erase("url"); local = true; }
                std::string url = item.contains("url") && item.at("url").is_string() ? trim(item.at("url").get<std::string>()) : "";
                std::string command = item.contains("command") && item.at("command").is_string() ? trim(item.at("command").get<std::string>()) : "";
                if (!url.empty()) {
                    const std::string lower_url = lower_ascii(url);
                    if (!lower_url.starts_with("http://") && !lower_url.starts_with("https://")) {
                        if (!command.empty()) { item.erase("url"); url.clear(); local = true; }
                        else return false;
                    } else {
                        const std::string original_url = url;
                        try {
                            const std::string normalized = normalize_base_url(url, "MCP url");
                            const std::size_t scheme = normalized.find("://");
                            const std::size_t stop = normalized.find_first_of("/?#", scheme + 3);
                            const std::string authority = normalized.substr(scheme + 3, (stop == std::string::npos ? normalized.size() : stop) - (scheme + 3));
                            if (authority.find('@') != std::string::npos) throw ConfigError("userinfo");
                            url = normalized;
                            if (url != original_url) { item["url"] = url; local = true; }
                        } catch (const std::exception&) {
                            if (!command.empty()) { item.erase("url"); url.clear(); local = true; }
                            else return false;
                        }
                    }
                }
                if (url.empty() && command.empty()) return false;
                if (!url.empty()) {
                    if (transport.empty()) { transport = "http"; item["transport"] = "http"; local = true; }
                } else {
                    if (transport == "http") { item["transport"] = "stdio"; transport = "stdio"; local = true; }
                }
                if (item.contains("headers")) {
                    if (!item.at("headers").is_object()) { item["headers"] = json::object(); local = true; }
                    else {
                        json cleaned = json::object();
                        for (auto it = item["headers"].begin(); it != item["headers"].end(); ++it) {
                            if (!it.value().is_string()) { local = true; continue; }
                            try {
                                const std::string valid_key = validate_mcp_header(it.key(), it.value().get<std::string>());
                                if (!valid_key.empty()) cleaned[valid_key] = it.value();
                                else local = true;
                            } catch (const ConfigError&) { local = true; }
                        }
                        if (cleaned != item.at("headers")) { item["headers"] = std::move(cleaned); local = true; }
                    }
                }
                if (item.contains("args")) {
                    if (!item.at("args").is_array() && !item.at("args").is_string()) { item["args"] = json::array(); local = true; }
                    else if (item.at("args").is_array()) {
                        json cleaned = json::array();
                        for (const json& arg : item.at("args")) if (arg.is_string()) cleaned.push_back(arg); else local = true;
                        if (cleaned != item.at("args")) { item["args"] = std::move(cleaned); local = true; }
                    }
                }
                if (item.contains("env")) {
                    if (!item.at("env").is_object()) { item["env"] = json::object(); local = true; }
                    else {
                        json cleaned = json::object();
                        for (auto it = item["env"].begin(); it != item["env"].end(); ++it) {
                            if (it.value().is_string()) cleaned[it.key()] = it.value(); else local = true;
                        }
                        if (cleaned != item.at("env")) { item["env"] = std::move(cleaned); local = true; }
                    }
                }
                if (item.contains("cwd") && !item.at("cwd").is_string()) { item["cwd"] = ""; local = true; }
                repair_bool_field(item, "enabled", true, local);
                repair_int_field(item, "timeout", 1, 30, local);
                // 旧配置中的远程明文 http MCP 服务：自动禁用而不是导致整个配置无法加载，同时也防止凭证明文发送。
                if (!url.empty() && lower_ascii(url).starts_with("http://") && !is_loopback_host(config_url_host(url))) {
                    if (!item.contains("enabled") || item.at("enabled").get<bool>()) { item["enabled"] = false; local = true; }
                }
                if (local) changed = true;
                return true;
            };
            if (servers.is_array()) {
                json cleaned = json::array();
                std::set<std::string> seen;
                for (json item : servers) {
                    if (!repair_server(item, "")) { changed = true; continue; }
                    std::string name = item.value("name", "mcp-server");
                    std::string lower = lower_ascii(name);
                    int suffix = 2;
                    while (seen.contains(lower)) { item["name"] = name + "-" + std::to_string(suffix++); lower = lower_ascii(item.at("name").get<std::string>()); changed = true; }
                    seen.insert(lower);
                    cleaned.push_back(std::move(item));
                }
                if (cleaned != servers) { servers = std::move(cleaned); changed = true; }
            } else if (servers.is_object()) {
                std::set<std::string> seen;
                for (auto it = servers.begin(); it != servers.end();) {
                    json item = it.value();
                    if (!repair_server(item, it.key())) { it = servers.erase(it); changed = true; continue; }
                    std::string name = item.value("name", "mcp-server");
                    std::string lower = lower_ascii(name);
                    int suffix = 2;
                    while (seen.contains(lower)) { item["name"] = name + "-" + std::to_string(suffix++); lower = lower_ascii(item.at("name").get<std::string>()); changed = true; }
                    seen.insert(lower);
                    if (item != it.value()) { it.value() = std::move(item); changed = true; }
                    ++it;
                }
            } else {
                servers = json::array();
                changed = true;
            }
        }
    }

    return changed || data != original;
}

} // namespace

AppConfig load_config(const fs::path& path) {
    if (!fs::is_regular_file(path)) throw ConfigError("原生配置文件不存在：" + path_text(path));
    std::string text;
    json data;
    try {
        text = read_text_file(path);
        data = json::parse(text);
    } catch (const json::exception& error) {
        throw ConfigError("原生配置 JSON 无效：" + std::string(error.what()));
    }
    try {
        return AppConfig::from_json(path, data);
    } catch (const std::exception& first_error) {
        json repaired = data;
        if (repair_legacy_config_data(repaired)) {
            try {
                AppConfig config = AppConfig::from_json(path, repaired);
                // 保留一份原始配置备份，避免自动兼容修复不可逆。
                const fs::path backup = fs::path(path.wstring() + L".compat-backup");
                std::error_code backup_error;
                if (!fs::exists(backup, backup_error)) {
                    try { write_text_file(backup, text); } catch (const std::exception&) {}
                }
                try { config.persist(); } catch (const std::exception&) {}
                return config;
            } catch (const std::exception& second_error) {
                // 修复后仍无法解析：同时给出原始错误与修复后错误，便于定位旧 Data 中剩余的不兼容字段。
                throw ConfigError("原生配置无法解析：" + std::string(first_error.what()) + "；兼容修复后仍失败：" + second_error.what());
            }
        }
        throw ConfigError("原生配置无法解析：" + std::string(first_error.what()));
    }
}

AppConfig create_default_config(const fs::path& path, const fs::path& workspace, const fs::path& skill_path) {
    AppConfig config = AppConfig::from_json(path, default_config_data(workspace, skill_path));
    if (!config.persist()) throw ConfigError("无法写入默认配置：" + path_text(path));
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
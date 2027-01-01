#pragma once
#include "cmdagent/common.hpp"

namespace cmdagent {

enum class PermissionMode { Ask, Smart, Full };

const char* permission_mode_name(PermissionMode mode);
const char* permission_mode_label(PermissionMode mode);
std::optional<PermissionMode> parse_permission_mode(const std::string& text);

struct ApiConfig {
    // 当前生效的供应商名称与连接参数（由当前 ProviderConfig 同步得到）。
    std::string provider;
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
    // 运行时有效思考强度（reasoning_effort）；空字符串表示不发送该字段（auto）。
    std::string reasoning_effort;
    std::string resolved_api_key() const;
};

// 一个模型供应商（OpenAI 兼容接口）。每个供应商都是独立的 JSON 配置对象：
// 连接参数（base_url、API Key / 环境变量、超时等）、预置模型与上次使用的模型都只属于它自己，
// 不从顶层 api 段或其他供应商继承，也不会借用其他供应商的模型名。
struct ProviderConfig {
    std::string name;
    std::string base_url;
    std::string api_key;
    // 仅当 api_key 为空时才读取该环境变量；显式供应商默认不绑定任何环境变量。
    std::string api_key_env;
    int timeout = 120;
    int max_tokens = 4096;
    std::optional<double> temperature = 0.2;
    int max_retries = 2;
    std::map<std::string, std::string> extra_headers;
    // 预置模型列表：配置后无需联网也能在 /models 与 /model 里看到并切换这些模型。
    std::vector<std::string> models;
    // 该供应商上次使用的模型（切换供应商时自动恢复）。
    std::string last_model;
    // 按模型配置的默认思考强度（模型 ID -> 规范强度名）；未列出的模型为 auto。
    std::map<std::string, std::string> reasoning_defaults;
    std::string resolved_api_key() const;
    std::string reasoning_default_for(const std::string& model) const;
    // 设置或清除（effort="auto"）某模型的默认思考强度（写入供应商独立配置）。
    void set_reasoning_default(const std::string& model, const std::string& effort_or_auto);
};

struct ModelSelection {
    std::string provider;
    std::string model;
};

// 统一的模型显示名：[供应商名] 模型名
std::string format_model_label(const std::string& provider, const std::string& model);
// 从 base_url 推导默认供应商名（如 https://api.openai.com/v1 -> openai）。
std::string derive_provider_name(const std::string& base_url);
// 规范化 API Base URL：去除首尾空白与末尾斜杠；忘记写协议时自动补 https://（本机/内网地址补 http://）；
// 非 http(s) 协议、空主机名或包含空白/控制字符时抛出 ConfigError。
std::string normalize_base_url(const std::string& raw, const std::string& context = "base_url");

struct AgentConfig {
    // 0 表示不限制单轮工具调用步数（默认）；用户可显式设置正数作为上限。
    int max_iterations = 0;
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
    // 子进程环境变量最小化（默认关闭，避免破坏依赖完整环境的开发工具）：
    // 开启后仅继承 environment_allowlist 列出的变量 + 运行必需项（PATH/SystemRoot/ComSpec/TEMP/TMP 等）。
    bool restrict_environment = false;
    std::vector<std::string> environment_allowlist;
};

struct SearchConfig {
    bool enabled = true;
    // deepseek | tavily | generic
    std::string provider = "deepseek";
    std::string endpoint;
    std::string api_key;
    std::string api_key_env = "DEEPSEEK_API_KEY";
    int timeout = 30;
    int max_results = 5;
    bool need_content = false;
    // 请求流式响应（SSE / text/event-stream）；不支持流式的接口会忽略该字段并返回 JSON。
    bool stream = true;
    std::map<std::string, std::string> extra_headers;
    std::string resolved_api_key() const;
};

struct SafetyConfig {
    std::string confirmation_text = "YES";
    std::vector<std::string> confirm_categories = {"delete", "overwrite", "format", "permission", "system"};
    // 安全默认：web_fetch/download_file 禁止访问本机、内网、链路本地与保留地址，防止 SSRF / 云元数据泄露。
    // 如确有内网抓取需求，可在配置中显式设置 safety.allow_private_network=true。
    bool allow_private_network = false;
};

struct PermissionConfig {
    PermissionMode mode = PermissionMode::Ask;
    std::string smart_model;
    std::vector<std::string> always_allow;
    // 默认关闭：工作区内写/覆盖文件由工作区写权限与 /undo 兜底，不再逐次确认。
    bool confirm_overwrite = false;
    // 默认关闭：用户主动添加的 MCP 服务工具默认直接调用；设为 true 才逐次/按规则审批。
    bool confirm_mcp_tools = false;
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
    bool command_window = false;
};

struct SkillsConfig {
    std::vector<std::string> paths = {"skills"};
    int max_chars_per_skill = 16000;
    int max_total_chars = 40000;
};

struct RolesConfig {
    // 当前角色目录名；空字符串（或 default）表示使用默认系统提示词、不附加语气。
    std::string active;
};

// 一个 MCP（Model Context Protocol）服务：
// - stdio：通过子进程标准输入/输出交换换行分隔的 JSON-RPC 2.0；
// - http：通过 Streamable HTTP（POST + JSON/SSE 流，支持 HTTPS、Mcp-Session-Id、MCP-Protocol-Version、自定义请求头）。
struct McpServerConfig {
    std::string name;
    std::string transport;            // 空 = 自动（有 url 用 http，否则 stdio）；"stdio" / "http"
    std::string command;              // stdio 启动命令
    std::vector<std::string> args;    // stdio 参数
    std::map<std::string, std::string> env; // stdio 环境变量
    std::string cwd;                  // stdio 工作目录
    std::string url;                  // http 端点 URL（https:// 或 http://）
    std::map<std::string, std::string> headers; // http 额外请求头（如 Authorization）
    bool enabled = true;
    int timeout = 30;

    bool is_http() const { return iequals(transport, "http") || iequals(transport, "https") || iequals(transport, "streamable-http") || (trim(transport).empty() && !trim(url).empty()); }
};

struct McpConfig {
    std::vector<McpServerConfig> servers;
};

struct AppConfig {
    fs::path path;
    json data;
    ApiConfig api;
    std::vector<ProviderConfig> providers;
    SearchConfig search;
    AgentConfig agent;
    std::vector<WorkspaceRoot> workspaces;
    CommandPolicy commands;
    SafetyConfig safety;
    PermissionConfig permissions;
    ContextConfig context;
    SessionConfig session;
    SkillsConfig skills;
    RolesConfig roles;
    UiConfig ui;
    McpConfig mcp;

    fs::path base_dir() const { return path.parent_path(); }
    fs::path resolve_path(const std::string& value) const;
    const ProviderConfig* find_provider(const std::string& name) const;
    ProviderConfig* find_provider(const std::string& name);
    // 基于指定供应商的连接参数构造一份 ApiConfig（用于访问该供应商的 /models、chat 或智能审批模型）。
    ApiConfig api_config_for(const ProviderConfig& provider, const std::string& model = "") const;
    std::string active_model_label() const;
    // 解析模型引用：支持 "[供应商] 模型"、"供应商:模型"、"模型ID"（裸模型名始终归入当前供应商，不自动切换供应商）。
    ModelSelection parse_model_selection(const std::string& text) const;
    // 切换当前供应商与模型（同步连接参数、记录最近模型与供应商 last_model）。
    void select_model(const std::string& provider, const std::string& model);
    void set_model(const std::string& model);
    // 切换当前供应商：只恢复该供应商自己的 last_model / 预置模型；都没有时模型留空，不借用其他供应商的模型。
    void switch_provider(const std::string& name);
    // 激活指定供应商并写入指定模型（model 允许为空，表示该供应商尚未指定模型）。
    void activate_provider(const std::string& provider_name, const std::string& model);
    // 新增一个供应商（校验重名/地址；make_active 时同步设为当前供应商，仅使用它自己的模型，不借用其他供应商的模型）。
    void add_provider(ProviderConfig provider, bool make_active);
    // 删除一个供应商（至少保留一个；删除当前供应商时自动切换到剩余第一个，并清理最近模型中的对应条目）。
    void remove_provider(const std::string& name);
    // 重命名供应商（校验重名/方括号，同步当前供应商名与 recent_models 的 [旧名] 前缀）。
    void rename_provider(const std::string& old_name, const std::string& new_name);
    // 把内存中的配置写回 data 并落盘，返回是否写入成功（不抛异常）。
    bool persist();
    bool save() const;
    static AppConfig from_json(const fs::path& config_path, const json& data);
};

const std::vector<std::string>& default_allowed_executables();
const std::vector<std::string>& legacy_default_allowed_executables();
const std::vector<std::string>& default_blocked_executables();
// 应用主目录（即软件目录）：优先环境变量 CMDAGENT_HOME，否则为可执行文件所在目录。
// 用户数据（配置、会话）放在主目录下的 Data，临时文件统一放在主目录下的 Temp。
fs::path app_home_directory();
fs::path app_data_directory();
fs::path app_temp_directory();
// 用户 Skill 目录（<Data>/skills）：可直接放入 <名称>/SKILL.md，也可用 /skill add 安装。
fs::path user_skills_directory();
// 随软件分发的内置 Python 3.x 目录（<软件目录>/Python）与解释器路径。
fs::path bundled_python_directory();
fs::path bundled_python_executable();
bool bundled_python_available();
// 清空所有用户数据：删除 Data 与 Temp 目录下的全部内容并重建空的 Data/Temp 目录。失败时抛出 AgentError。
void clear_user_data();
// 最终用户许可协议（EULA）与版权信息：首次运行需阅读并同意三项声明，接受记录保存在 <Data>\eula.json。
constexpr int kEulaVersion = 1;
fs::path eula_record_path();
bool is_eula_accepted();
bool record_eula_accepted();
std::string eula_text();
std::string copyright_notice();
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
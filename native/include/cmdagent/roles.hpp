#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

// 角色目录：<软件目录>/Prompt/roles/<角色名>/system.md 与 tone.md。
// - system.md：角色的系统提示词，追加到 system 角色的消息中；
// - tone.md：角色的语气要求，仅在请求时随最后一条 user 消息一并发送（不写入会话历史）。
constexpr const char* kDefaultRoleName = "default";
// 内置角色：面向本地/小参数 LLM 的 Minimal（原「极简模式」，旧目录会自动迁移），首次运行自动生成，可编辑但不可删除。
constexpr const char* kMinimalRoleName = "Minimal";
constexpr const char* kLegacyMinimalRoleName = "极简模式";

fs::path roles_directory();
std::string default_role_name();
std::string normalize_role_name(const std::string& raw);
// 在内置默认角色与已存在的角色目录中查找规范名称；找不到返回空字符串。
std::string resolve_role_name(const std::string& raw);
bool role_exists(const std::string& raw);
bool is_default_role(const std::string& raw);
bool is_minimal_role(const std::string& raw);
bool is_builtin_role(const std::string& raw);

struct RoleInfo {
    std::string name;
    bool is_default = false;
    bool builtin = false;
    bool has_system = false;
    bool has_tone = false;
    fs::path directory;
};

void ensure_role_files();
std::vector<RoleInfo> list_roles();
// 支持角色列表编号（1 起）或名称/别名；找不到返回空字符串。
std::string resolve_role_choice(const std::string& raw, const std::vector<RoleInfo>& roles);
// 创建角色模板目录与 system.md / tone.md；角色已存在或名称非法时抛出 ConfigError。
fs::path create_role_template(const std::string& raw_name);
// 删除用户角色目录；默认角色不可删除。不存在时抛出 ConfigError。
void remove_role(const std::string& raw_name);

// 读取角色文件（去掉 UTF-8 BOM）；默认角色、角色不存在或文件为空时返回空字符串。
std::string read_role_file(const std::string& raw_name, const std::string& filename);
std::string load_role_system_prompt(const std::string& raw_name, const std::map<std::string, std::string>& variables = {});
std::string load_role_tone(const std::string& raw_name);
// 把语气要求追加到用户提示词末尾；语气为空时原样返回。
std::string compose_user_prompt_with_tone(const std::string& user_input, const std::string& role_name, const std::string& tone);
std::string role_readme_text();

} // namespace cmdagent
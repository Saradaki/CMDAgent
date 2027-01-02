#include "cmdagent/roles.hpp"
#include "cmdagent/prompts.hpp"

#include <algorithm>
#include <cctype>

namespace cmdagent {
namespace {

std::string strip_utf8_bom(std::string text) {
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3);
    }
    return text;
}

bool is_reserved_windows_name(const std::string& lower_name) {
    static const char* reserved[] = {"con", "prn", "aux", "nul", "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
                                     "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    for (const char* item : reserved) {
        if (lower_name == item) return true;
    }
    return false;
}

std::string minimal_role_system_template(const std::string& name) {
    return "你正在扮演「" + name + "」。\n"
           "请在这里补充这个角色的身份、目标、行为边界与工作方式；本文件会作为系统提示词的一部分发送。\n"
           "不要覆盖基础的系统规则和工具使用约定。\n";
}

std::string minimal_role_tone_template(const std::string& name) {
    return "请使用自然、清晰、符合「" + name + "」身份的中文语气回复；保持简洁，不要堆砌口头禅。\n";
}

std::string builtin_minimal_system_prompt() {
    return
        "你正在使用「Minimal」模式——为本地部署或小参数模型优化的执行方式。请严格遵守：\n"
        "1. 先给结论或直接执行下一步，再给最少必要的说明；回答尽量不超过 5 行短句，不重复用户的问题。\n"
        "2. 不寒暄、不输出长篇解释、不主动扩展话题、不列多套备选方案；除非用户明确要求，否则不写总结。\n"
        "3. 工具调用保持最少：一次只做一个最必要的动作；读取文件先用 offset/limit 小范围读取；不要把整篇大文件、日志或网页内容复制进回复。\n"
        "4. 需要用户决定且信息不足时，调用 ask_user 只问一个最关键的问题，不要连续追问；能合理默认就先用默认值继续。\n"
        "5. 下载资料优先用 download_file 直接保存到工作区，再按需读取，避免把大段内容塞进上下文。\n"
        "6. 回复使用纯文本短句；代码只展示改动的最小片段，避免复杂 Markdown 表格和装饰。\n"
        "7. 任务较长时用一句话说明当前进度并直接继续；不要重复已完成的步骤。\n";
}

std::string builtin_minimal_tone_prompt() {
    return "极简、直接、低废话。短句，先结论后必要细节；不复述问题，不寒暄，不主动扩展。\n";
}

void write_if_missing(const fs::path& file, const std::string& content) {
    std::error_code error;
    if (fs::exists(file, error)) return;
    write_text_file(file, content);
}

// 校验可直接作为目录名的角色名称（不含内置名限制）；list_roles 用同一规则忽略手工创建的非法目录名。
bool role_storage_name_safe(const std::string& name, std::string& error) {
    if (name.empty()) { error = "角色名称不能为空。"; return false; }
    if (!utf8_is_valid(name)) { error = "角色名称不是有效的 UTF-8 文本。"; return false; }
    if (utf8_has_forbidden_visible_chars(name)) { error = "角色名称不能包含控制字符、零宽字符或双向文本控制字符。"; return false; }
    if (name.size() > 120) { error = "角色名称过长（最多 120 字节，约 40 个汉字）。"; return false; }
    if (name.front() == '.') { error = "角色名称不能以句点开头。"; return false; }
    if (name.find_first_of("/\\:*?\"<>|") != std::string::npos) {
        error = "角色名称不能包含 / \\ : * ? \" < > | 等路径字符。";
        return false;
    }
    if (name.back() == '.' || name.back() == ' ') { error = "角色名称不能以句点或空格结尾。"; return false; }
    bool all_digits = true;
    for (unsigned char c : name) {
        if (!std::isdigit(c)) { all_digits = false; break; }
    }
    if (all_digits) { error = "角色名称不能是纯数字（会与列表编号冲突）。"; return false; }
    const std::string lower_name = lower_ascii(name);
    const std::string reserved_base = lower_name.substr(0, lower_name.find('.'));
    if (is_reserved_windows_name(lower_name) || is_reserved_windows_name(reserved_base)) {
        error = "角色名称不能使用 Windows 保留名称：" + name;
        return false;
    }
    return true;
}

} // namespace

std::string default_role_name() { return kDefaultRoleName; }

fs::path roles_directory() {
    return app_prompts_directory() / L"roles";
}

bool is_default_role(const std::string& raw) {
    const std::string value = trim(raw);
    return value.empty() || iequals(value, kDefaultRoleName);
}

bool is_minimal_role(const std::string& raw) {
    return iequals(trim(raw), kMinimalRoleName);
}

bool is_builtin_role(const std::string& raw) {
    return is_default_role(raw) || is_minimal_role(raw);
}

std::string normalize_role_name(const std::string& raw) {
    const std::string name = trim(raw);
    std::string error;
    if (!role_storage_name_safe(name, error)) throw ConfigError(error);
    if (iequals(name, kDefaultRoleName)) throw ConfigError("default 是内置默认角色，不能新建或覆盖。");
    if (iequals(name, kMinimalRoleName) || name == kLegacyMinimalRoleName) {
        throw ConfigError(std::string(kMinimalRoleName) + " 是内置角色，不能新建或覆盖。");
    }
    return name;
}

void ensure_role_files() {
    std::error_code error;
    fs::create_directories(roles_directory(), error);
    if (error) return;
    try {
        const fs::path roles_readme = roles_directory() / L"README.md";
        write_if_missing(roles_readme, role_readme_text());
        if (read_text_file(roles_readme).find("（Promot\\roles）") != std::string::npos ||
            read_text_file(roles_readme).find("极简模式") != std::string::npos) {
            write_text_file(roles_readme, role_readme_text());
        }
        const fs::path minimal_directory = roles_directory() / wide_from_utf8(kMinimalRoleName);
        const fs::path legacy_directory = roles_directory() / wide_from_utf8(kLegacyMinimalRoleName);
        std::error_code exists_error;
        if (fs::is_directory(legacy_directory, exists_error) && !fs::exists(minimal_directory, exists_error)) {
            std::error_code rename_error;
            fs::rename(legacy_directory, minimal_directory, rename_error);
        }
        std::error_code mkdir_error;
        fs::create_directories(minimal_directory, mkdir_error);
        if (!mkdir_error) {
            write_if_missing(minimal_directory / L"system.md", builtin_minimal_system_prompt());
            write_if_missing(minimal_directory / L"tone.md", builtin_minimal_tone_prompt());
        }
    } catch (const std::exception&) {
        // 只读目录等情况下不影响运行，角色功能按为空处理。
    }
}

std::vector<RoleInfo> list_roles() {
    ensure_role_files();
    std::vector<RoleInfo> roles;
    RoleInfo builtin;
    builtin.name = kDefaultRoleName;
    builtin.is_default = true;
    builtin.builtin = true;
    builtin.directory = roles_directory();
    roles.push_back(builtin);
    std::error_code error;
    std::vector<std::string> names;
    for (fs::directory_iterator it(roles_directory(), error), end; !error && it != end; it.increment(error)) {
        if (!it->is_directory(error)) continue;
        const std::string name = path_text(it->path().filename());
        if (name.empty() || name.front() == '.' || iequals(name, kDefaultRoleName) || name == kLegacyMinimalRoleName) continue;
        std::string validation_error;
        if (!role_storage_name_safe(name, validation_error)) continue;
        names.push_back(name);
    }
    std::sort(names.begin(), names.end(), [](const std::string& left, const std::string& right) { return lower_ascii(left) < lower_ascii(right); });
    for (const std::string& name : names) {
        RoleInfo info;
        info.name = name;
        info.builtin = is_minimal_role(name);
        info.directory = roles_directory() / wide_from_utf8(name);
        std::error_code file_error;
        info.has_system = fs::is_regular_file(info.directory / L"system.md", file_error);
        file_error.clear();
        info.has_tone = fs::is_regular_file(info.directory / L"tone.md", file_error);
        roles.push_back(info);
    }
    return roles;
}

std::string resolve_role_name(const std::string& raw) {
    const std::string name = trim(raw);
    if (is_default_role(name)) return kDefaultRoleName;
    if (name.empty()) return "";
    if (name == kLegacyMinimalRoleName) {
        for (const RoleInfo& role : list_roles()) {
            if (!role.is_default && iequals(role.name, kMinimalRoleName)) return role.name;
        }
        return "";
    }
    for (const RoleInfo& role : list_roles()) {
        if (!role.is_default && iequals(role.name, name)) return role.name;
    }
    return "";
}

std::string resolve_role_choice(const std::string& raw, const std::vector<RoleInfo>& roles) {
    const std::string value = trim(raw);
    if (value.empty()) return "";
    bool digits = true;
    for (unsigned char c : value) if (!std::isdigit(c)) { digits = false; break; }
    if (digits) {
        try {
            const unsigned long long number = std::stoull(value);
            if (number < 1 || number > roles.size()) return "";
            return roles[static_cast<std::size_t>(number - 1)].name;
        } catch (const std::exception&) {
            return "";
        }
    }
    return resolve_role_name(value);
}

bool role_exists(const std::string& raw) {
    return !resolve_role_name(raw).empty();
}

fs::path create_role_template(const std::string& raw_name) {
    ensure_role_files();
    const std::string name = normalize_role_name(raw_name);
    if (!resolve_role_name(name).empty()) throw ConfigError("角色已存在：" + name);
    const fs::path directory = roles_directory() / wide_from_utf8(name);
    std::error_code error;
    if (fs::exists(directory, error)) throw ConfigError("角色目录已存在：" + path_text(directory));
    if (!fs::create_directories(directory, error) || error) {
        throw ConfigError("无法创建角色目录：" + path_text(directory) + (error ? "（" + error.message() + "）" : ""));
    }
    try {
        write_text_file(directory / L"system.md", minimal_role_system_template(name));
        write_text_file(directory / L"tone.md", minimal_role_tone_template(name));
    } catch (...) {
        std::error_code cleanup_error;
        fs::remove_all(directory, cleanup_error);
        throw;
    }
    return directory;
}

void remove_role(const std::string& raw_name) {
    const std::string name = trim(raw_name);
    if (is_default_role(name)) throw ConfigError("内置默认角色不可删除。");
    if (is_minimal_role(name)) throw ConfigError("内置角色 Minimal 不可删除（可以编辑其中的 system.md / tone.md）。");
    const std::string canonical = resolve_role_name(name);
    if (canonical.empty() || is_default_role(canonical)) throw ConfigError("未找到角色：" + name);
    const fs::path directory = roles_directory() / wide_from_utf8(canonical);
    std::error_code error;
    fs::remove_all(directory, error);
    if (error) throw ConfigError("删除角色失败：" + error.message());
}

std::string read_role_file(const std::string& raw_name, const std::string& filename) {
    const std::string canonical = resolve_role_name(raw_name);
    if (canonical.empty() || is_default_role(canonical)) return "";
    const fs::path file = roles_directory() / wide_from_utf8(canonical) / wide_from_utf8(filename);
    std::error_code error;
    if (!fs::is_regular_file(file, error)) return "";
    try {
        return strip_utf8_bom(read_text_file(file));
    } catch (const std::exception&) {
        return "";
    }
}

std::string load_role_system_prompt(const std::string& raw_name, const std::map<std::string, std::string>& variables) {
    const std::string text = trim(read_role_file(raw_name, "system.md"));
    if (text.empty()) return "";
    return render_prompt_variables(text, variables);
}

std::string load_role_tone(const std::string& raw_name) {
    return trim(read_role_file(raw_name, "tone.md"));
}

std::string compose_user_prompt_with_tone(const std::string& user_input, const std::string& role_name, const std::string& tone) {
    const std::string clean_tone = trim(tone);
    if (clean_tone.empty()) return user_input;
    const std::string label = is_default_role(role_name) ? std::string("当前角色") : ("角色 " + resolve_role_name(role_name));
    return user_input + "\n\n[语气要求 · " + label + "]\n" + clean_tone;
}

std::string role_readme_text() {
    return
        "# CMDAgent 角色目录（Prompt\\roles）\n\n"
        "每个角色一个子目录，包含两个可选文件：\n\n"
        "- `system.md`：角色的系统提示词。会被追加到 system 角色消息中（基础系统规则仍然保留）。\n"
        "- `tone.md`：角色的语气要求。只在发送请求时追加到当前这条 user 消息末尾，不会写入会话历史。\n\n"
        "使用方式：\n\n"
        "- `/role`：查看全部角色（带编号）与当前角色；\n"
        "- `/role <编号|名称>`：切换角色（支持输入列表数字编号）；`/role default` 或编号 1 回到默认角色（基础系统提示词，无附加语气）；\n"
        "- `/role add <名称>`：新建角色模板并立即切换；\n"
        "- `/role remove <编号|名称>`：按编号或名称删除角色；\n"
        "- `/role reload`：修改角色文件后立即刷新系统提示词（下一轮对话也会自动重新读取）。\n\n"
        "也可以手动在 `Prompt\\roles\\<名称>\\` 下创建 `system.md` 与 `tone.md`，再执行 `/role <名称>` 切换。\n"
        "`default` 是内置默认角色，对应 `Prompt\\system.md`，不能新建或删除。\n"
        "`Minimal` 是内置角色，默认内容面向本地部署 / 小参数 LLM 优化（短回答、少工具调用、小范围读取），可编辑但不可删除。\n";
}

} // namespace cmdagent
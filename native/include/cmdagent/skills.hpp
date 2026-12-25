#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

struct Skill {
    std::string name;
    std::string description;
    fs::path path;
    std::string content;
};

class SkillManager {
public:
    explicit SkillManager(const AppConfig& config);
    void reload();
    const std::vector<Skill>& skills() const { return skills_; }
    const std::vector<std::string>& warnings() const { return warnings_; }
    std::string prompt_context() const;

private:
    const AppConfig& config_;
    std::vector<Skill> skills_;
    std::vector<std::string> warnings_;

    void load_one(const fs::path& path, std::set<std::wstring>& seen);
};

std::pair<std::map<std::string, std::string>, std::string> parse_frontmatter(const std::string& content);

// 把 SKILL.md 或包含 SKILL.md 的目录安装到用户 Skill 目录（<Data>/skills/<名称>/）。
// 目标已存在且 overwrite=false 时抛出 AgentError；返回安装后的 Skill 目录。
fs::path install_user_skill(const fs::path& source, bool overwrite = false);
// 在用户 Skill 目录中创建一个 SKILL.md 模板并返回目录路径；已存在时抛出 AgentError。
fs::path create_user_skill_template(const std::string& name);
// 把 Skill 名称转换为安全的目录名。
std::string skill_directory_slug(const std::string& name);

} // namespace cmdagent

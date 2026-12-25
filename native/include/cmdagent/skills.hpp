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

} // namespace cmdagent

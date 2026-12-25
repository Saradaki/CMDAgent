#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

struct ResolvedRoot {
    fs::path path;
    bool read;
    bool write;
};

class WorkspaceManager {
public:
    explicit WorkspaceManager(const AppConfig& config);
    fs::path resolve(const std::string& value = ".", const fs::path& cwd = {}) const;
    fs::path authorize(const std::string& value, const std::string& access, const fs::path& cwd = {}) const;
    fs::path authorize_path(const fs::path& value, const std::string& access, const fs::path& cwd = {}) const;
    const ResolvedRoot& primary_root() const { return primary_root_; }
    const std::vector<ResolvedRoot>& roots() const { return roots_; }
    std::string describe() const;

private:
    const AppConfig& config_;
    std::vector<ResolvedRoot> roots_;
    ResolvedRoot primary_root_;
};

bool path_is_within(const fs::path& candidate, const fs::path& root);

} // namespace cmdagent

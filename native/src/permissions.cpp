#include "cmdagent/permissions.hpp"

#include <cwctype>

namespace cmdagent {
namespace {

bool access_allowed(const ResolvedRoot& root, const std::string& access) {
    return access == "read" ? root.read : root.write;
}

std::string access_label(const std::string& access) { return access == "read" ? "读取" : "写入"; }

} // namespace

WorkspaceManager::WorkspaceManager(const AppConfig& config) : config_(config) {
    if (config_.workspaces.empty()) throw ConfigError("至少需要配置一个工作区。");
    bool usable = false;
    for (const WorkspaceRoot& item : config_.workspaces) {
        const fs::path path = config_.resolve_path(item.path);
        if (!fs::exists(path) || !fs::is_directory(path)) throw ConfigError("工作区不存在或不是目录：" + path_text(path));
        roots_.push_back({path, item.read, item.write});
        usable = usable || item.read || item.write;
    }
    if (!usable) throw ConfigError("至少一个工作区需要启用 read 或 write。");
    auto primary = std::find_if(roots_.begin(), roots_.end(), [](const ResolvedRoot& root) { return root.read && root.write; });
    if (primary == roots_.end()) primary = roots_.begin();
    primary_root_ = *primary;
}

fs::path WorkspaceManager::resolve(const std::string& value, const fs::path& cwd) const {
    const fs::path raw = wide_from_utf8(value);
    const fs::path base = !cwd.empty() ? cwd : primary_root_.path;
    return normalized_path(raw, base);
}

fs::path WorkspaceManager::authorize(const std::string& value, const std::string& access, const fs::path& cwd) const {
    return authorize_path(resolve(value, cwd), access, cwd);
}

fs::path WorkspaceManager::authorize_path(const fs::path& value, const std::string& access, const fs::path& cwd) const {
    if (access != "read" && access != "write") throw std::invalid_argument("access 必须是 read 或 write");
    const fs::path candidate = normalized_path(value, cwd.empty() ? primary_root_.path : cwd);
    std::vector<ResolvedRoot> matches;
    for (const ResolvedRoot& root : roots_) {
        if (path_is_within(candidate, root.path)) matches.push_back(root);
    }
    std::sort(matches.begin(), matches.end(), [](const ResolvedRoot& left, const ResolvedRoot& right) {
        return left.path.wstring().size() > right.path.wstring().size();
    });
    for (const ResolvedRoot& root : matches) {
        if (access_allowed(root, access)) return candidate;
    }
    if (!matches.empty()) {
        throw PermissionDenied("工作区 [" + path_text(matches.front().path) + "] 不允许" + access_label(access) + "：" + path_text(candidate));
    }
    throw PermissionDenied("路径超出已授权工作区：" + path_text(candidate));
}

std::string WorkspaceManager::describe() const {
    std::string result;
    for (const ResolvedRoot& root : roots_) {
        std::string permissions;
        if (root.read) permissions += "读取";
        if (root.write) permissions += permissions.empty() ? "写入" : "/写入";
        if (permissions.empty()) permissions = "无权限";
        result += "- " + path_text(root.path) + " (" + permissions + ")\n";
    }
    if (!result.empty() && result.back() == '\n') result.pop_back();
    return result;
}

bool path_is_within(const fs::path& candidate, const fs::path& root) {
    auto root_item = root.begin();
    auto candidate_item = candidate.begin();
    const auto wide_lower = [](const std::wstring& value) {
        std::wstring result = value;
        std::transform(result.begin(), result.end(), result.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
        return result;
    };
    while (root_item != root.end()) {
        if (candidate_item == candidate.end()) return false;
        if (wide_lower(root_item->wstring()) != wide_lower(candidate_item->wstring())) return false;
        ++root_item;
        ++candidate_item;
    }
    return true;
}

} // namespace cmdagent

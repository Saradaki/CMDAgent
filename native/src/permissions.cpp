#include "cmdagent/permissions.hpp"

#include <cwctype>

namespace cmdagent {
namespace {

bool access_allowed(const ResolvedRoot& root, const std::string& access) {
    return access == "read" ? root.read : root.write;
}

std::wstring lower_wide(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return value;
}

std::string smart_judge_prompt() {
    return "你是 CMDAgent 的自动审批器（智能审批）。主 Agent 正在 Windows 电脑上帮用户完成任务，"
        "现在有一个操作需要授权。请判断是否可以在不打扰用户的情况下直接放行。\n"
        "放行原则：\n"
        "1. 只读查询、查看目录、读取工作区内文件、构建、测试、格式化、在已授权工作区内新建或修改普通文件 → 放行。\n"
        "2. 删除/覆盖大量文件、格式化磁盘、修改系统设置/注册表/服务/权限、关机或结束进程、下载并执行未知脚本、访问系统目录或用户敏感目录（如 C:\\Windows、凭据、密钥、浏览器数据）→ 拒绝。\n"
        "3. 访问工作区之外但风险较低的普通目录（例如其他项目目录的读取）→ 可以放行；写入工作区外目录要谨慎，明显是用户任务所需时放行。\n"
        "4. 命令与用户任务明显无关、或是为了绕过权限检查（例如嵌套 cmd/powershell 执行被禁止的操作）→ 拒绝。\n"
        "5. 无法确定时拒绝。\n"
        "只输出一个 JSON 对象，不要输出其他内容：{\"allow\": true 或 false, \"reason\": \"一句简短的中文理由\"}";
}

std::string join_text(const std::vector<std::string>& values, const std::string& separator) {
    std::string result;
    for (const std::string& value : values) {
        if (!result.empty()) result += separator;
        result += value;
    }
    return result;
}

} // namespace

std::string access_label(const std::string& access) { return access == "read" ? "读取" : "写入"; }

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

void WorkspaceManager::add_root(const fs::path& path, bool read, bool write) {
    const fs::path normalized = normalized_path(path);
    for (const ResolvedRoot& root : roots_) {
        if (iequals(path_text(root.path), path_text(normalized))) return;
    }
    roots_.push_back({normalized, read, write});
}

void WorkspaceManager::reset_to_config() {
    WorkspaceManager fresh(config_);
    roots_ = fresh.roots_;
    primary_root_ = fresh.primary_root_;
}

std::vector<fs::path> WorkspaceManager::restore_roots(const std::vector<WorkspaceRoot>& roots) {
    std::vector<ResolvedRoot> restored;
    std::vector<fs::path> missing;
    for (const WorkspaceRoot& root : roots) {
        if (trim(root.path).empty()) continue;
        const fs::path path = normalized_path(fs::path(wide_from_utf8(root.path)), config_.base_dir());
        std::error_code error;
        if (!fs::is_directory(path, error)) {
            missing.push_back(path);
            continue;
        }
        bool duplicate = false;
        for (const ResolvedRoot& existing : restored) {
            if (iequals(path_text(existing.path), path_text(path))) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) restored.push_back({path, root.read, root.write});
    }
    if (!restored.empty()) {
        roots_ = std::move(restored);
        primary_root_ = roots_.front();
    }
    return missing;
}

fs::path WorkspaceManager::resolve(const std::string& value, const fs::path& cwd) const {
    const fs::path raw = wide_from_utf8(value);
    const fs::path base = !cwd.empty() ? cwd : primary_root_.path;
    return normalized_path(raw, base);
}

fs::path WorkspaceManager::authorize(const std::string& value, const std::string& access, const fs::path& cwd) const {
    return authorize_path(resolve(value, cwd), access, cwd);
}

PathCheck WorkspaceManager::check_path(const fs::path& value, const std::string& access, const fs::path& cwd) const {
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
        if (access_allowed(root, access)) return {true, false, root.path};
    }
    if (!matches.empty()) return {false, true, matches.front().path};
    return {false, false, {}};
}

fs::path WorkspaceManager::authorize_path(const fs::path& value, const std::string& access, const fs::path& cwd) const {
    const fs::path candidate = normalized_path(value, cwd.empty() ? primary_root_.path : cwd);
    const PathCheck check = check_path(candidate, access, cwd);
    if (check.allowed) return candidate;
    if (check.root_denied) {
        throw PermissionDenied("工作区 [" + path_text(check.matched_root) + "] 不允许" + access_label(access) + "：" + path_text(candidate));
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

PermissionManager::PermissionManager(AppConfig& config, Approver approver, std::shared_ptr<IApiClient> client, PermissionNotifier notifier)
    : config_(config), approver_(std::move(approver)), notifier_(std::move(notifier)), main_client_(std::move(client)),
      mode_(config.permissions.mode), always_rules_(config.permissions.always_allow) {
    if (!trim(config_.permissions.smart_model).empty() && main_client_) {
        try {
            const ModelSelection selection = config_.parse_model_selection(config_.permissions.smart_model);
            if (const ProviderConfig* provider = config_.find_provider(selection.provider)) {
                judge_config_ = std::make_shared<ApiConfig>(config_.api_config_for(*provider, selection.model));
            }
        } catch (const std::exception&) {
            judge_config_.reset();
        }
        if (!judge_config_) {
            judge_config_ = std::make_shared<ApiConfig>(config_.api);
            judge_config_->model = trim(config_.permissions.smart_model);
        }
        judge_config_->recent_models.clear();
        judge_client_ = std::make_unique<OpenAIClient>(*judge_config_);
        judge_ = judge_client_.get();
    } else if (main_client_) {
        judge_ = main_client_.get();
    }
}

void PermissionManager::notify(const std::string& event, const json& data) const {
    if (notifier_) notifier_(event, data);
}

void PermissionManager::add_rule(std::vector<std::string>& rules, const std::string& rule) {
    if (rule.empty()) return;
    if (std::find(rules.begin(), rules.end(), rule) == rules.end()) rules.push_back(rule);
}

PermissionResult PermissionManager::request(const PermissionRequest& req) {
    if (mode_ == PermissionMode::Full) return {true, {}, false};
    std::string smart_comment;
    if (mode_ == PermissionMode::Smart && judge_) {
        notify("smart_review_start", {{"title", req.title}, {"detail", req.detail}});
        const std::optional<SmartVerdict> verdict = judge_action(req);
        if (verdict.has_value()) {
            notify("smart_approval", {{"allowed", verdict->allow}, {"reason", verdict->reason}, {"title", req.title}});
            if (verdict->allow) return {true, verdict->reason, true};
            smart_comment = "智能审批建议拒绝：" + verdict->reason;
        } else {
            notify("smart_approval", {{"allowed", false}, {"reason", "审批模型不可用或返回无法解析"}, {"title", req.title}});
            smart_comment = "智能审批不可用，已转交用户确认。";
        }
    }
    if (!approver_) return {false, "当前为非交互模式，无法确认该操作。", false};
    const ApprovalResult approval = approver_(req, smart_comment);
    if (approval.decision == ApprovalDecision::Deny) return {false, approval.comment, false};
    if (approval.decision == ApprovalDecision::AllowSession || approval.decision == ApprovalDecision::AllowAlways) {
        for (const std::string& rule : req.session_rules) add_rule(session_rules_, rule);
    }
    if (approval.decision == ApprovalDecision::AllowAlways) {
        for (const std::string& rule : req.always_rules) add_rule(always_rules_, rule);
        config_.permissions.always_allow = always_rules_;
        config_.persist();
    }
    return {true, approval.comment, false};
}

fs::path PermissionManager::authorize_path(const WorkspaceManager& workspace, const std::string& value, const std::string& access, const fs::path& cwd) {
    const fs::path candidate = workspace.resolve(value, cwd);
    if (mode_ == PermissionMode::Full) return candidate;
    const PathCheck check = workspace.check_path(candidate, access);
    if (check.allowed) return candidate;
    if (path_allowed(candidate, access)) return candidate;

    fs::path rule_dir;
    if (check.root_denied && !check.matched_root.empty()) rule_dir = check.matched_root;
    else if (fs::is_directory(candidate)) rule_dir = candidate;
    else rule_dir = candidate.parent_path().empty() ? candidate : candidate.parent_path();

    const std::string rule = "path:" + access + ":" + path_text(rule_dir);
    PermissionRequest req;
    req.kind = "path";
    req.title = access == "write" ? "写入工作区外的路径" : "读取工作区外的路径";
    req.detail = path_text(candidate);
    if (check.root_denied) req.reasons.push_back("工作区 [" + path_text(check.matched_root) + "] 不允许" + access_label(access));
    else req.reasons.push_back("路径超出已授权工作区");
    req.session_rules = {rule};
    req.always_rules = {rule};
    req.remember_label = "允许" + access_label(access) + " " + path_text(rule_dir) + " 及子目录";
    req.judge_context = "当前工作区：\n" + workspace.describe();

    const PermissionResult outcome = request(req);
    if (outcome.allowed) return candidate;
    std::string message = "用户拒绝了对该路径的访问：" + path_text(candidate);
    if (!outcome.comment.empty()) message += "（" + outcome.comment + "）";
    throw OperationCancelled(message);
}

bool PermissionManager::command_rule_matches(const std::string& executable) const {
    const std::string target = lower_ascii(trim(executable));
    if (target.empty()) return false;
    auto scan = [&](const std::vector<std::string>& rules) {
        for (const std::string& rule : rules) {
            if (!rule.starts_with("cmd:")) continue;
            if (lower_ascii(trim(rule.substr(4))) == target) return true;
        }
        return false;
    };
    return scan(session_rules_) || scan(always_rules_);
}

bool PermissionManager::path_allowed(const fs::path& candidate, const std::string& access) const {
    auto scan = [&](const std::vector<std::string>& rules) {
        for (const std::string& rule : rules) {
            if (!rule.starts_with("path:")) continue;
            const std::string rest = rule.substr(5);
            const std::size_t separator = rest.find(':');
            if (separator == std::string::npos) continue;
            const std::string rule_access = lower_ascii(trim(rest.substr(0, separator)));
            if (rule_access != "read" && rule_access != "write") continue;
            if (rule_access == "read" && access != "read") continue;
            if (rule_access == "write" && access != "read" && access != "write") continue;
            try {
                const fs::path directory = normalized_path(fs::path(wide_from_utf8(rest.substr(separator + 1))));
                if (path_is_within(candidate, directory)) return true;
            } catch (const std::exception&) {
                continue;
            }
        }
        return false;
    };
    return scan(session_rules_) || scan(always_rules_);
}

bool PermissionManager::overwrite_allowed(const fs::path& path) const {
    const std::wstring target = lower_wide(normalized_path(path).wstring());
    auto scan = [&](const std::vector<std::string>& rules) {
        for (const std::string& rule : rules) {
            if (!rule.starts_with("overwrite:")) continue;
            try {
                const std::wstring value = lower_wide(normalized_path(wide_from_utf8(rule.substr(10))).wstring());
                if (value == target) return true;
            } catch (const std::exception&) {
                continue;
            }
        }
        return false;
    };
    return scan(session_rules_) || scan(always_rules_);
}

void PermissionManager::clear_session_rules() { session_rules_.clear(); }

void PermissionManager::clear_always_rules() {
    always_rules_.clear();
    config_.permissions.always_allow.clear();
    config_.persist();
}

void PermissionManager::remove_always_rule(std::size_t index) {
    if (index >= always_rules_.size()) return;
    always_rules_.erase(always_rules_.begin() + static_cast<std::ptrdiff_t>(index));
    config_.permissions.always_allow = always_rules_;
    config_.persist();
}

std::optional<PermissionManager::SmartVerdict> PermissionManager::judge_action(const PermissionRequest& req) {
    if (!judge_) return std::nullopt;
    try {
        json risk_items = json::array();
        for (const Risk& risk : req.risks) risk_items.push_back("[" + risk.category + "] " + risk.title + "：" + risk.detail);
        json details = {
            {"操作", req.title},
            {"内容", req.detail},
            {"需要审批的原因", req.reasons},
            {"检测到的风险", risk_items}
        };
        std::string user_content = "请审查以下操作是否可以直接放行：\n" + dump_json(details, 2);
        if (!req.judge_context.empty()) user_content += "\n\n" + req.judge_context;
        json messages = json::array({
            json{{"role", "system"}, {"content", smart_judge_prompt()}},
            json{{"role", "user"}, {"content", user_content}}
        });
        const json response = judge_->chat(messages, json::array(), {});
        const std::string content = response.contains("content") && response.at("content").is_string()
            ? response.at("content").get<std::string>() : "";
        const std::size_t first = content.find('{');
        const std::size_t last = content.rfind('}');
        if (first == std::string::npos || last == std::string::npos || last <= first) return std::nullopt;
        const json parsed = json::parse(content.substr(first, last - first + 1));
        if (!parsed.is_object()) return std::nullopt;
        bool allow = false;
        if (parsed.contains("allow") && parsed.at("allow").is_boolean()) allow = parsed.at("allow").get<bool>();
        else if (parsed.contains("approved") && parsed.at("approved").is_boolean()) allow = parsed.at("approved").get<bool>();
        else return std::nullopt;
        std::string reason = parsed.contains("reason") && parsed.at("reason").is_string() ? parsed.at("reason").get<std::string>() : "";
        if (reason.size() > 300) {
            bool truncated = false;
            reason = utf8_prefix(reason, 300, truncated) + (truncated ? "…" : "");
        }
        return SmartVerdict{allow, reason};
    } catch (const CancelledByUser&) {
        throw;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

} // namespace cmdagent
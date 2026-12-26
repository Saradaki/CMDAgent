#pragma once
#include "cmdagent/client.hpp"

namespace cmdagent {

struct Risk {
    std::string category;
    std::string title;
    std::string detail;
    // 常规工作区文件写入/重定向风险：仍保留风险分类，但默认不单独弹确认，边界由路径检查把关。
    bool routine = false;
};

struct ResolvedRoot {
    fs::path path;
    bool read;
    bool write;
};

struct PathCheck {
    bool allowed = false;
    bool root_denied = false;
    fs::path matched_root;
};

class WorkspaceManager {
public:
    explicit WorkspaceManager(const AppConfig& config);
    fs::path resolve(const std::string& value = ".", const fs::path& cwd = {}) const;
    // 严格授权：不在工作区（或权限不足）时抛出 PermissionDenied。保留给不需要交互审批的场景。
    fs::path authorize(const std::string& value, const std::string& access, const fs::path& cwd = {}) const;
    fs::path authorize_path(const fs::path& value, const std::string& access, const fs::path& cwd = {}) const;
    PathCheck check_path(const fs::path& value, const std::string& access, const fs::path& cwd = {}) const;
    void add_root(const fs::path& path, bool read, bool write);
    // 恢复为配置文件中定义的工作区（开始新对话时调用）。
    void reset_to_config();
    // 用会话保存的工作区列表替换当前根目录（第一个作为主工作区，跳过已不存在的目录）。
    // 返回被跳过的目录；若没有可用目录则保持原工作区不变。
    std::vector<fs::path> restore_roots(const std::vector<WorkspaceRoot>& roots);
    const ResolvedRoot& primary_root() const { return primary_root_; }
    const std::vector<ResolvedRoot>& roots() const { return roots_; }
    std::string describe() const;

private:
    const AppConfig& config_;
    std::vector<ResolvedRoot> roots_;
    ResolvedRoot primary_root_;
};

bool path_is_within(const fs::path& candidate, const fs::path& root);

enum class ApprovalDecision { AllowOnce, AllowSession, AllowAlways, Deny };

struct ApprovalResult {
    ApprovalDecision decision = ApprovalDecision::Deny;
    std::string comment;
};

// 一次需要授权的操作（命令 / 路径访问 / 覆盖文件）。
struct PermissionRequest {
    std::string kind;                     // command | path | overwrite
    std::string title;                    // 例如「执行命令」
    std::string detail;                   // 命令文本+工作目录，或路径
    std::vector<std::string> reasons;     // 为什么需要授权
    std::vector<Risk> risks;
    std::string remember_label;           // 选 s/a 时会记住什么（人类可读）
    std::vector<std::string> session_rules; // 本会话始终允许时添加的规则
    std::vector<std::string> always_rules;  // 永久允许时添加（并写入配置）的规则
    std::string judge_context;            // 提供给智能审批模型的额外上下文
};

struct PermissionResult {
    bool allowed = false;
    std::string comment;
    bool smart_approved = false;
};

// 交互审批回调：返回决定；拒绝时可在 comment 里附带原因（会反馈给模型）。
using Approver = std::function<ApprovalResult(const PermissionRequest&, const std::string& smart_comment)>;
using PermissionNotifier = std::function<void(const std::string& event, const json& data)>;

// 权限规则语法：
//   cmd:<可执行程序名>            匹配该可执行程序开头的命令段（如 cmd:git）
//   path:<read|write>:<目录>      允许读写该目录及其子目录（write 同时包含 read）
//   overwrite:<绝对路径>          允许无确认覆盖该文件
//   mcp:<server>/<tool>           允许调用该 MCP 工具（mcp:<server> 允许该服务全部工具）
class PermissionManager {
public:
    PermissionManager(AppConfig& config, Approver approver, std::shared_ptr<IApiClient> client = nullptr, PermissionNotifier notifier = {});

    PermissionMode mode() const { return mode_; }
    void set_mode(PermissionMode mode) { mode_ = mode; }
    bool is_full() const { return mode_ == PermissionMode::Full; }

    // 权限判定；需要时（含智能审批）会调用 approver。允许后按决定记住规则。
    PermissionResult request(const PermissionRequest& request);
    // 解析路径并做工作区检查；不足时发起授权请求。拒绝时抛出 OperationCancelled。
    fs::path authorize_path(const WorkspaceManager& workspace, const std::string& value, const std::string& access, const fs::path& cwd = {});

    bool command_rule_matches(const std::string& executable) const;
    bool path_allowed(const fs::path& candidate, const std::string& access) const;
    bool overwrite_allowed(const fs::path& path) const;
    bool rule_allowed(const std::string& rule) const;

    void clear_session_rules();
    void clear_always_rules();
    void remove_always_rule(std::size_t index);
    const std::vector<std::string>& session_rules() const { return session_rules_; }
    const std::vector<std::string>& always_rules() const { return always_rules_; }

private:
    struct SmartVerdict {
        bool allow = false;
        std::string reason;
    };

    void add_rule(std::vector<std::string>& rules, const std::string& rule);
    std::optional<SmartVerdict> judge_action(const PermissionRequest& request);
    void notify(const std::string& event, const json& data) const;

    AppConfig& config_;
    Approver approver_;
    PermissionNotifier notifier_;
    std::shared_ptr<IApiClient> main_client_;
    std::shared_ptr<ApiConfig> judge_config_;
    std::unique_ptr<IApiClient> judge_client_;
    IApiClient* judge_ = nullptr;
    PermissionMode mode_ = PermissionMode::Ask;
    std::vector<std::string> session_rules_;
    std::vector<std::string> always_rules_;
};

std::string access_label(const std::string& access);

} // namespace cmdagent
#pragma once
#include "cmdagent/client.hpp"
#include "cmdagent/executor.hpp"
#include "cmdagent/mcp.hpp"
#include "cmdagent/permissions.hpp"
#include "cmdagent/skills.hpp"

namespace cmdagent {

using EventHandler = std::function<void(const std::string& event, const json& data)>;
// ask_user 工具的交互回调：传入问题与可选选项，返回用户回答；返回 std::nullopt 表示取消/不可用。
using QuestionHandler = std::function<std::optional<std::string>(const std::string& question, const std::vector<std::string>& options)>;

struct UsageStats {
    long long prompt_tokens = 0;
    long long completion_tokens = 0;
    long long cached_prompt_tokens = 0;
    long long reasoning_tokens = 0;
    int requests = 0;
};

class Agent {
public:
    Agent(AppConfig& config, std::shared_ptr<IApiClient> client, WorkspaceManager& workspace, SkillManager& skills,
          PermissionManager& permissions, EventHandler event_handler = {}, McpManager* mcp = nullptr,
          QuestionHandler question_handler = {});
    void reset();
    void reload_skills();
    // 只刷新系统提示（例如 MCP 连接或权限变化后），不重新扫描 Skill。
    void refresh_system_prompt();
    // max_iterations: -1 = 使用配置（默认 0 不限）；0 = 显式不限；正数 = 单轮最大步数。
    std::string run(const std::string& user_input, int max_iterations = -1);
    // 把当前对话压缩成摘要，替换历史（类似 /compact）。
    std::string compact(const std::string& instructions = "");
    std::string call_tool(const std::string& name, const json& arguments);
    // 载入历史消息（会话恢复）：替换系统提示为当前版本，其余消息保留。
    void set_messages(json messages);
    const json& messages() const { return messages_; }
    IApiClient& client() { return *client_; }
    const UsageStats& usage() const { return usage_; }
    void reset_usage() { usage_ = {}; }
    WorkspaceManager& workspace() { return workspace_; }
    // 当前加载的项目上下文文件名（如 CMDAGENT.md）；未加载时为空。
    const std::string& project_context_source() const;
    // 当前系统提示文本（用于 /context 统计上下文占用）。
    std::string system_prompt() const;
    // 文件修改回退：撤销最近一轮对话中对文件所做的创建、覆盖、追加与编辑。
    bool has_undo() const { return !checkpoints_.empty(); }
    std::vector<std::string> undo_last_turn();

private:
    struct FileCheckpoint {
        fs::path path;
        bool existed = false;
        std::string old_content;
    };
    void record_checkpoint(const fs::path& path);

    const AppConfig& config_;
    std::shared_ptr<IApiClient> client_;
    WorkspaceManager& workspace_;
    SkillManager& skills_;
    PermissionManager& permissions_;
    McpManager* mcp_ = nullptr;
    QuestionHandler question_handler_;
    EventHandler event_handler_;
    CommandExecutor executor_;
    json messages_;
    UsageStats usage_;
    std::vector<FileCheckpoint> checkpoints_;
    mutable std::string project_context_cache_;
    mutable std::string project_context_source_;
    mutable bool project_context_loaded_ = false;

    const std::string& project_context() const;
    fs::path authorize_path(const std::string& value, const std::string& access, const fs::path& cwd = {});
    std::string read_file(const json& arguments);
    std::string write_file(const json& arguments);
    std::string edit_file(const json& arguments);
    std::string list_directory(const json& arguments);
    std::string make_directory(const json& arguments);
    std::string glob_files(const json& arguments);
    std::string grep_files(const json& arguments);
    std::string ask_user(const json& arguments);
    std::string download_file(const json& arguments);
    std::string web_fetch(const json& arguments);
    std::string web_search(const json& arguments);
    void trim_history();
    void record_usage(const json& message);
    void emit(const std::string& event, const json& data) const;
};

const json& tool_schemas();

} // namespace cmdagent
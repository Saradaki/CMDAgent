#include "cmdagent/agent.hpp"
#include "cmdagent/client.hpp"
#include "cmdagent/config.hpp"
#include "cmdagent/executor.hpp"
#include "cmdagent/permissions.hpp"
#include "cmdagent/safety.hpp"
#include "cmdagent/session.hpp"
#include "cmdagent/skills.hpp"

#include <iostream>
#include <random>

namespace cmdagent {
namespace {

int failures = 0;

void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << "\n";
        ++failures;
    } else {
        std::cout << "PASS: " << message << "\n";
    }
}

template<typename Function>
void run_test(const std::string& name, const Function& function) {
    std::cout << "== " << name << " ==\n";
    try {
        function();
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << name << " threw: " << error.what() << "\n";
        ++failures;
    }
}

fs::path temporary_directory() {
    static std::random_device device;
    static int counter = 0;
    const fs::path base = fs::temp_directory_path() / (L"cmdagent-native-tests-" + std::to_wstring(device()) + L"-" + std::to_wstring(++counter));
    fs::create_directories(base);
    return base;
}

AppConfig test_config(const fs::path& base, const fs::path& workspace) {
    return AppConfig::from_json(base / L"config.json", default_config_data(workspace, workspace / L"skills"));
}

class FakeClient final : public IApiClient {
public:
    std::vector<json> responses;
    int calls = 0;
    json last_messages;
    json last_tools;
    bool stream_via_callbacks = false;

    json chat(const json& messages, const json& tools, const ChatCallbacks& callbacks) override {
        ++calls;
        last_messages = messages;
        last_tools = tools;
        if (responses.empty()) throw OpenAIError("没有模拟响应");
        json response = responses.front();
        responses.erase(responses.begin());
        if (stream_via_callbacks && callbacks.on_text && response.contains("content") && response.at("content").is_string()) {
            callbacks.on_text(response.at("content").get<std::string>());
        }
        return response;
    }
    std::vector<ModelInfo> list_models() override { return {{"gpt-4o-mini", "vendor"}, {"vendor/model-a", "vendor"}, {"claude-sonnet", "vendor"}}; }
    std::vector<ModelInfo> search_models(const std::string& query, int limit) override { return filter_models(list_models(), query, limit); }
};

struct ApprovalScript {
    std::vector<ApprovalResult> answers;
    std::vector<PermissionRequest> requests;
    std::vector<std::string> smart_comments;

    Approver approver() {
        return [this](const PermissionRequest& request, const std::string& smart_comment) -> ApprovalResult {
            requests.push_back(request);
            smart_comments.push_back(smart_comment);
            if (answers.empty()) return {ApprovalDecision::Deny, "测试脚本默认拒绝"};
            ApprovalResult result = answers.front();
            answers.erase(answers.begin());
            return result;
        };
    }
};

bool has_issue(const ValidationResult& result, const std::string& kind) {
    return std::any_of(result.issues.begin(), result.issues.end(), [&](const ValidationIssue& issue) { return issue.kind == kind; });
}

bool has_risk(const ValidationResult& result, const std::string& category) {
    return std::any_of(result.risks.begin(), result.risks.end(), [&](const Risk& risk) { return risk.category == category; });
}

// ---------------------------------------------------------------------------

void test_config_defaults(const fs::path& base, const fs::path& workspace) {
    const fs::path path = base / L"config.json";
    AppConfig config = AppConfig::from_json(path, default_config_data(workspace, workspace / L"skills"));
    check(std::string(permission_mode_name(config.permissions.mode)) == "ask", "默认权限模式为 ask");
    check(config.agent.max_history_chars == 200000, "默认历史长度上限");
    check(config.context.files.size() == 2 && config.context.files.front() == "CMDAGENT.md", "默认上下文文件列表");
    check(config.session.persist && config.session.dir == "sessions", "默认会话持久化配置");
    check(config.ui.show_reasoning, "默认展示思考过程（CoT）");
    check(config.ui.command_window, "默认辅助命令在新窗口打开");
    check(parse_permission_mode("ask") == PermissionMode::Ask && parse_permission_mode("smart") == PermissionMode::Smart &&
          parse_permission_mode("auto") == PermissionMode::Smart && parse_permission_mode("yolo") == PermissionMode::Full &&
          parse_permission_mode("完全") == PermissionMode::Full && parse_permission_mode("智能") == PermissionMode::Smart &&
          !parse_permission_mode("bogus").has_value(), "权限模式解析支持别名");

    config.set_model("vendor/model-a");
    config.set_model("vendor/model-b");
    config.set_model("vendor/model-a");
    check(config.api.recent_models.size() == 3 && config.api.recent_models[0] == "[openai] vendor/model-a" &&
          config.api.recent_models[1] == "[openai] vendor/model-b" && config.api.recent_models[2] == "[openai] gpt-4o-mini",
          "最近模型去重并前插，初始模型保留在历史中（统一 [供应商] 模型 格式）");
    config.permissions.always_allow = {"cmd:whoami"};
    config.ui.show_reasoning = false;
    config.ui.command_window = false;
    check(config.persist(), "persist 写盘成功");
    AppConfig reloaded = load_config(config.path);
    check(reloaded.api.model == "vendor/model-a" && reloaded.api.recent_models.size() == 3 &&
          reloaded.api.recent_models.front() == "[openai] vendor/model-a" && reloaded.active_model_label() == "[openai] vendor/model-a",
          "模型与最近模型持久化");
    check(reloaded.permissions.always_allow.size() == 1 && reloaded.permissions.always_allow.front() == "cmd:whoami", "永久允许规则持久化");
    check(reloaded.agent.max_iterations == 16, "保存时保留其他配置");
    check(!reloaded.ui.show_reasoning, "思考过程显示开关持久化");
    check(!reloaded.ui.command_window, "新窗口面板开关持久化");

    json legacy = default_config_data(workspace, workspace / L"skills");
    legacy.erase("permissions");
    legacy.erase("context");
    legacy.erase("session");
    legacy.erase("ui");
    legacy["agent"].erase("max_history_chars");
    legacy["api"].erase("recent_models");
    AppConfig parsed = AppConfig::from_json(base / L"legacy.json", legacy);
    check(parsed.permissions.mode == PermissionMode::Ask && parsed.agent.max_history_chars == 200000 &&
          parsed.context.files.size() == 2 && parsed.session.persist && parsed.ui.show_reasoning && parsed.ui.command_window,
          "不含新配置段的旧配置保持兼容");
    check(parsed.api.recent_models.size() == 1 && parsed.api.recent_models.front() == "[openai] " + parsed.api.model,
          "旧配置缺少 recent_models 时补入当前模型（[供应商] 模型 格式）");

    // 旧版 recent_models 可能不含当前模型或含重复/空项：加载时规范化为当前模型置顶、去重、非空。
    json messy = default_config_data(workspace, workspace / L"skills");
    messy["api"]["model"] = "vendor/model-c";
    messy["api"]["recent_models"] = json::array({"vendor/model-a", "vendor/model-b", "vendor/model-a", ""});
    AppConfig normalized = AppConfig::from_json(base / L"messy.json", messy);
    check(normalized.api.recent_models.size() == 3 && normalized.api.recent_models[0] == "[openai] vendor/model-c" &&
          normalized.api.recent_models[1] == "[openai] vendor/model-a" && normalized.api.recent_models[2] == "[openai] vendor/model-b",
          "加载配置时规范化 recent_models：当前模型置顶、保留历史并去重");
    json current_first = default_config_data(workspace, workspace / L"skills");
    current_first["api"]["model"] = "vendor/model-a";
    current_first["api"]["recent_models"] = json::array({"vendor/model-a", "vendor/model-b"});
    AppConfig kept = AppConfig::from_json(base / L"kept.json", current_first);
    check(kept.api.recent_models.size() == 2 && kept.api.recent_models[0] == "[openai] vendor/model-a" && kept.api.recent_models[1] == "[openai] vendor/model-b",
          "当前模型已在首位时保留其余最近模型");

    const std::vector<ModelInfo> matched = filter_models({
        {"other-gpt-4o", "vendor"}, {"gpt-4o-mini", "vendor"}, {"claude-sonnet", "vendor"}
    }, "GPT 4o", 50);
    check(matched.size() == 2, "模型搜索匹配多个关键词");
    check(matched.front().id == "gpt-4o-mini", "模型搜索结果排序稳定");
}

void test_workspace_and_validator(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    WorkspaceManager manager(config);
    const fs::path inside = manager.resolve("folder/file.txt");
    check(manager.check_path(inside, "write").allowed, "工作区内路径允许写入");
    bool strict_denied = false;
    try { manager.authorize_path(base / L"outside.txt", "read"); } catch (const PermissionDenied&) { strict_denied = true; }
    check(strict_denied, "严格授权接口仍拒绝工作区外路径");
    const PathCheck outside = manager.check_path(base / L"outside.txt", "read");
    check(!outside.allowed && !outside.root_denied, "工作区外路径标记为 outside");

    PermissionManager permissions(config, Approver{});
    CommandValidator validator(config.commands, manager, permissions);

    ValidationResult result = validator.validate("dir", "cmd");
    check(result.issues.empty() && result.risks.empty() && result.primary_executable == "dir", "安全 CMD 命令无问题");
    result = validator.validate("Get-ChildItem | Select-Object Name", "powershell");
    check(result.issues.empty() && result.risks.empty(), "安全 PowerShell 管道无问题");
    result = validator.validate("del /q sample.txt", "cmd");
    check(has_risk(result, "delete"), "删除命令标记为高危");
    result = validator.validate("Set-Content -Path note.txt -Value changed", "powershell");
    check(has_risk(result, "overwrite"), "覆盖命令标记为高危");
    result = validator.validate("echo changed > note.txt", "cmd");
    check(has_risk(result, "overwrite"), "重定向写入标记为高危");

    result = validator.validate("dir & calc", "cmd");
    check(has_issue(result, "not_allowed") && result.primary_executable == "dir", "未知程序段产生 not_allowed 问题");
    result = validator.validate("cmd /c dir", "cmd");
    check(has_issue(result, "blocked_executable") && has_issue(result, "nested_shell"), "嵌套 Shell 产生 blocked + nested 问题");
    result = validator.validate("python -c \"print(1)\"", "cmd");
    check(has_issue(result, "inline_code"), "Python 内联代码产生 inline_code 问题");

    const fs::path outside_file = base / L"outside.txt";
    write_text_file(outside_file, "secret");
    result = validator.validate("type \"" + path_text(outside_file) + "\"", "cmd");
    const auto path_issue = std::find_if(result.issues.begin(), result.issues.end(), [](const ValidationIssue& issue) { return issue.kind == "path"; });
    check(path_issue != result.issues.end(), "越界路径产生 path 问题");
    if (path_issue != result.issues.end()) {
        check(iequals(path_issue->rule_dir, path_text(base)) && path_issue->access == "read" && !path_issue->root_denied, "越界路径问题带规则目录与访问类型");
    }
    result = validator.validate("type %CMDAGENT_SURELY_UNDEFINED_VAR_XYZ%\\secret.txt", "cmd");
    check(has_issue(result, "dynamic_path"), "无法静态解析的动态路径产生 dynamic_path 问题");

    // 只读根：写入被标记为 root_denied
    const fs::path readonly_root = base / L"readonly";
    fs::create_directories(readonly_root);
    write_text_file(workspace / L"a.txt", "a");
    json data = default_config_data(workspace, workspace / L"skills");
    data["workspaces"].push_back({{"path", path_text(readonly_root)}, {"read", true}, {"write", false}});
    AppConfig readonly_config = AppConfig::from_json(base / L"config-ro.json", data);
    WorkspaceManager readonly_manager(readonly_config);
    PermissionManager readonly_permissions(readonly_config, Approver{});
    CommandValidator readonly_validator(readonly_config.commands, readonly_manager, readonly_permissions);
    result = readonly_validator.validate("copy a.txt \"" + path_text(readonly_root / L"b.txt") + "\"", "cmd");
    const auto denied_issue = std::find_if(result.issues.begin(), result.issues.end(), [](const ValidationIssue& issue) { return issue.kind == "path" && issue.root_denied; });
    check(denied_issue != result.issues.end() && iequals(denied_issue->matched_root, path_text(readonly_root)), "只读工作区写入被标记为 root_denied");

    // 会话规则放行命令
    ApprovalScript script;
    script.answers.push_back({ApprovalDecision::AllowSession, ""});
    PermissionManager ruled_permissions(config, script.approver(), nullptr);
    PermissionRequest request;
    request.kind = "command";
    request.title = "执行命令";
    request.session_rules = {"cmd:calc"};
    request.always_rules = {"cmd:calc"};
    check(ruled_permissions.request(request).allowed && ruled_permissions.command_rule_matches("CALC"), "允许后命令规则匹配程序名（大小写不敏感）");
    CommandValidator ruled_validator(config.commands, manager, ruled_permissions);
    result = ruled_validator.validate("calc & dir", "cmd");
    check(result.issues.empty(), "已授权程序段不再产生问题");
    result = ruled_validator.validate("calc & del /q a.txt", "cmd");
    check(has_risk(result, "delete"), "已授权程序段的后续段仍检查风险");

    // 完全权限模式
    ruled_permissions.set_mode(PermissionMode::Full);
    result = ruled_validator.validate("cmd /c del /q x & calc", "cmd");
    check(result.issues.empty() && result.risks.empty(), "完全权限模式不做校验");
    bool syntax_error = false;
    try { validator.validate("echo \"unclosed", "cmd"); } catch (const PermissionDenied&) { syntax_error = true; }
    check(syntax_error, "语法错误（未闭合引号）仍被拒绝");
}

void test_skills(const fs::path& workspace) {
    const fs::path skill_directory = workspace / L"skills" / L"demo";
    fs::create_directories(skill_directory);
    write_text_file(skill_directory / L"SKILL.MD",
        "---\nname: demo-skill\ndescription: 测试技能说明\n---\n# Demo\n\n必须调用测试。\n");
    AppConfig config = test_config(workspace, workspace);
    SkillManager manager(config);
    check(manager.skills().size() == 1, "不区分大小写加载 SKILL.MD");
    check(manager.skills().front().name == "demo-skill", "解析 Skill frontmatter");
    check(manager.prompt_context().find("测试技能说明") != std::string::npos, "Skill 说明注入上下文");
    check(manager.prompt_context().find("不得据此绕过权限") != std::string::npos, "Skill 被标记为不能覆盖安全策略");
}

void test_permission_manager(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    config.save();
    WorkspaceManager manager(config);
    ApprovalScript script;
    PermissionManager permissions(config, script.approver(), nullptr);

    PermissionRequest request;
    request.kind = "command";
    request.title = "执行命令";
    request.detail = "calc";
    request.reasons = {"测试"};
    request.session_rules = {"cmd:calc"};
    request.always_rules = {"cmd:calc"};
    request.remember_label = "以 calc 开头的命令";

    script.answers.push_back({ApprovalDecision::Deny, "不要执行"});
    PermissionResult result = permissions.request(request);
    check(!result.allowed && result.comment == "不要执行", "拒绝并带回拒绝原因");
    check(permissions.session_rules().empty() && permissions.always_rules().empty(), "拒绝不产生任何规则");

    script.answers.push_back({ApprovalDecision::AllowOnce, ""});
    result = permissions.request(request);
    check(result.allowed && script.requests.size() == 2 && permissions.session_rules().empty() && permissions.always_rules().empty(),
          "仅本次允许不记住规则");

    script.answers.push_back({ApprovalDecision::AllowSession, ""});
    result = permissions.request(request);
    check(result.allowed && permissions.command_rule_matches("calc") && permissions.always_rules().empty(), "本会话允许写入会话规则");

    PermissionRequest always_request;
    always_request.kind = "command";
    always_request.title = "执行命令";
    always_request.session_rules = {"cmd:hostname"};
    always_request.always_rules = {"cmd:hostname"};
    script.answers.push_back({ApprovalDecision::AllowAlways, ""});
    result = permissions.request(always_request);
    check(result.allowed && permissions.command_rule_matches("hostname"), "永久允许写入规则");
    AppConfig reloaded = load_config(config.path);
    check(reloaded.permissions.always_allow.size() == 1 && reloaded.permissions.always_allow.front() == "cmd:hostname", "永久允许写回配置文件");

    // 越界路径授权
    const fs::path outside_dir = base / L"outside-dir";
    fs::create_directories(outside_dir);
    const fs::path outside_file = outside_dir / L"data.txt";
    write_text_file(outside_file, "data");
    PermissionManager path_permissions(config, script.approver(), nullptr);
    script.answers.push_back({ApprovalDecision::Deny, "不给你读"});
    bool cancelled = false;
    try {
        path_permissions.authorize_path(manager, path_text(outside_file), "read");
    } catch (const OperationCancelled& error) {
        cancelled = std::string(error.what()).find("不给你读") != std::string::npos;
    }
    check(cancelled, "拒绝越界路径抛出 OperationCancelled 并带原因");
    check(script.requests.back().kind == "path" && script.requests.back().remember_label.find(path_text(outside_dir)) != std::string::npos,
          "路径授权请求包含记住的目录");

    script.answers.push_back({ApprovalDecision::AllowSession, ""});
    const fs::path allowed_path = path_permissions.authorize_path(manager, path_text(outside_file), "read");
    check(iequals(path_text(allowed_path), path_text(outside_file)), "允许后返回越界路径");
    check(path_permissions.path_allowed(outside_file, "read") && !path_permissions.path_allowed(outside_file, "write"),
          "path:read 规则允许读取但不允许写入");
    const fs::path nested_outside = base / L"outside-other" / L"sub" / L"x.txt";
    check(!path_permissions.path_allowed(nested_outside, "read"), "path 规则不匹配其他目录");

    PermissionRequest overwrite_request;
    overwrite_request.kind = "overwrite";
    overwrite_request.title = "覆盖已有文件";
    overwrite_request.session_rules = {"overwrite:" + path_text(outside_file)};
    overwrite_request.always_rules = overwrite_request.session_rules;
    script.answers.push_back({ApprovalDecision::AllowOnce, ""});
    check(path_permissions.request(overwrite_request).allowed && !path_permissions.overwrite_allowed(outside_file), "仅本次允许覆盖不记住文件规则");
    script.answers.push_back({ApprovalDecision::AllowSession, ""});
    check(path_permissions.request(overwrite_request).allowed && path_permissions.overwrite_allowed(outside_file), "本会话允许后覆盖规则精确匹配文件");
    check(!path_permissions.overwrite_allowed(outside_dir / L"other.txt"), "覆盖规则不匹配其他文件");

    path_permissions.clear_session_rules();
    check(path_permissions.session_rules().empty() && !path_permissions.overwrite_allowed(outside_file), "清除会话规则生效");
    check(path_permissions.command_rule_matches("hostname"), "清除会话规则不影响永久规则");
    path_permissions.remove_always_rule(0);
    check(!path_permissions.command_rule_matches("hostname") && load_config(config.path).permissions.always_allow.empty(),
          "删除永久规则并写回配置");

    // 非交互（无审批回调）自动拒绝
    PermissionManager unattended(config, Approver{}, nullptr);
    result = unattended.request(request);
    check(!result.allowed, "没有审批回调时默认拒绝");
}

void test_smart_approval(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    config.permissions.mode = PermissionMode::Smart;
    auto client = std::make_shared<FakeClient>();
    ApprovalScript script;
    std::vector<std::string> events;
    PermissionManager permissions(config, script.approver(), client, [&](const std::string& event, const json&) { events.push_back(event); });
    PermissionRequest request;
    request.kind = "command";
    request.title = "执行命令";
    request.detail = "[cmd] del /q x";
    request.risks = {Risk{"delete", "删除或清空", "可能删除文件"}};
    request.session_rules = {"cmd:del"};

    client->responses.push_back(json{{"role", "assistant"}, {"content", "{\"allow\": true, \"reason\": \"只读查询\"}"}});
    PermissionResult result = permissions.request(request);
    check(result.allowed && result.smart_approved && script.requests.empty(), "智能审批允许时直接放行，不打扰用户");
    check(events.size() == 2 && events.front() == "smart_review_start" && events[1] == "smart_approval", "智能审批发出开始与结果事件");
    check(client->calls == 1 && client->last_tools.is_array() && client->last_tools.empty(), "智能审批请求不携带工具定义");

    client->responses.push_back(json{{"role", "assistant"}, {"content", "{\"allow\": false, \"reason\": \"删除文件风险过高\"}"}});
    script.answers.push_back({ApprovalDecision::AllowOnce, ""});
    result = permissions.request(request);
    check(result.allowed && !result.smart_approved && script.requests.size() == 1, "智能审批拒绝时转交用户确认");
    check(script.smart_comments.back().find("删除文件风险过高") != std::string::npos, "用户看到智能审批的拒绝理由");

    client->responses.push_back(json{{"role", "assistant"}, {"content", "这不是 JSON"}});
    script.answers.push_back({ApprovalDecision::Deny, "算了"});
    result = permissions.request(request);
    check(!result.allowed && script.smart_comments.back().find("不可用") != std::string::npos, "审批结果无法解析时回退到用户确认");

    client->responses.clear();
    script.answers.push_back({ApprovalDecision::Deny, ""});
    result = permissions.request(request);
    check(!result.allowed && script.smart_comments.back().find("不可用") != std::string::npos, "审批模型异常时回退到用户确认");

    permissions.set_mode(PermissionMode::Full);
    const int calls_before = client->calls;
    result = permissions.request(request);
    check(result.allowed && client->calls == calls_before, "完全权限模式不询问也不调用审批模型");
}

void test_agent_loop(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    fs::create_directories(workspace / L"folder");
    write_text_file(workspace / L"folder" / L"note.txt", "hello native agent");
    WorkspaceManager manager(config);
    SkillManager skills(config);
    ApprovalScript script;
    PermissionManager permissions(config, script.approver(), nullptr);
    auto client = std::make_shared<FakeClient>();
    FakeClient* raw = client.get();
    raw->responses = {
        json{{"role", "assistant"}, {"content", nullptr}, {"tool_calls", json::array({json{
            {"id", "call-1"}, {"type", "function"}, {"function", {{"name", "read_file"}, {"arguments", "{\"path\":\"folder/note.txt\"}"}}}
        }})}},
        json{{"role", "assistant"}, {"content", "读取完成。"}, {"_usage", {{"prompt_tokens", 12}, {"completion_tokens", 5}}}}
    };
    std::vector<std::string> events;
    Agent agent(config, client, manager, skills, permissions, [&](const std::string& event, const json&) { events.push_back(event); });
    const std::string result = agent.run("读取 note.txt", 4);
    check(result == "读取完成。", "Agent 使用工具结果继续下一轮");
    check(raw->calls == 2, "Agent 发起两轮模型请求");
    check(agent.messages().size() == 5, "保留 system/user/assistant/tool 消息");
    check(agent.messages().at(3).at("content").get<std::string>().find("hello native agent") != std::string::npos, "工具消息包含文件内容");
    check(agent.messages().at(2).at("content").is_null() && agent.messages().at(2).contains("tool_calls"), "工具调用轮次保留 null content 与 tool_calls");
    check(std::count(events.begin(), events.end(), "tool_call") == 1 && std::count(events.begin(), events.end(), "tool_result") == 1, "发出工具调用与结果事件");
    check(std::count(events.begin(), events.end(), "iteration") == 2 && std::count(events.begin(), events.end(), "assistant_delta") >= 1, "发出迭代与文本事件");
    check(agent.usage().requests == 2 && agent.usage().prompt_tokens == 12 && agent.usage().completion_tokens == 5, "统计 token 用量");
    check(!agent.messages().at(4).contains("_usage") && !agent.messages().at(2).contains("_usage"), "用量字段不留在历史消息中");
    check(!raw->last_tools.empty() && raw->last_tools.is_array(), "模型请求携带工具定义");
    bool stopped = false;
    try { agent.run("继续", -1); } catch (const ConfigError&) { stopped = true; }
    check(stopped, "非正迭代上限被拒绝");

    write_text_file(workspace / L"CMDAGENT.md", "项目说明：测试专用标记 XYZ");
    agent.reload_skills();
    const std::string system_content = agent.messages().at(0).at("content").get<std::string>();
    check(agent.project_context_source() == "CMDAGENT.md" && system_content.find("XYZ") != std::string::npos, "项目上下文文件注入系统提示");
    check(system_content.find("edit_file") != std::string::npos && system_content.find("glob") != std::string::npos &&
          system_content.find("grep") != std::string::npos, "系统提示列出新增工具");

    // 流式回调：内容只应输出一次
    auto streaming_client = std::make_shared<FakeClient>();
    streaming_client->stream_via_callbacks = true;
    streaming_client->responses.push_back(json{{"role", "assistant"}, {"content", "流式回答"}});
    int delta_count = 0;
    std::string streamed;
    Agent streaming_agent(config, streaming_client, manager, skills, permissions, [&](const std::string& event, const json& data) {
        if (event == "assistant_delta") {
            ++delta_count;
            streamed += data.value("text", "");
        }
    });
    check(streaming_agent.run("你好", 2) == "流式回答" && delta_count == 1 && streamed == "流式回答", "流式回调只输出一次且内容一致");
}

void test_file_tools(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    WorkspaceManager manager(config);
    SkillManager skills(config);
    ApprovalScript script;
    PermissionManager permissions(config, script.approver(), nullptr);
    auto client = std::make_shared<FakeClient>();
    Agent agent(config, client, manager, skills, permissions);

    write_text_file(workspace / L"lines.txt", "line1\nline2\nline3\nline4\nline5\n");
    json result = json::parse(agent.call_tool("read_file", {{"path", "lines.txt"}, {"offset", 2}, {"limit", 2}}));
    check(result.value("start_line", 0) == 2 && result.value("end_line", 0) == 3 && result.value("total_lines", 0) == 5, "read_file 返回行号分页");
    check(result.value("content", "").find("line2") != std::string::npos && result.value("content", "").find("line3") != std::string::npos &&
          result.value("content", "").find("line1") == std::string::npos, "read_file offset/limit 选取正确行");
    result = json::parse(agent.call_tool("read_file", {{"path", "lines.txt"}, {"max_chars", 3}}));
    check(result.value("truncated", false) && result.value("content", "").size() <= 3, "read_file max_chars 截断标记");

    result = json::parse(agent.call_tool("write_file", {{"path", "new/created.txt"}, {"content", "alpha\nbeta\nalpha\n"}}));
    check(fs::exists(workspace / L"new" / L"created.txt") && script.requests.empty(), "新建文件无需审批");
    script.answers.push_back({ApprovalDecision::Deny, ""});
    result = json::parse(agent.call_tool("write_file", {{"path", "new/created.txt"}, {"content", "changed"}}));
    check(result.value("type", "") == "cancelled" && read_text_file(workspace / L"new" / L"created.txt").find("alpha") != std::string::npos,
          "拒绝覆盖不修改原文件");
    check(script.requests.size() == 1 && script.requests.back().kind == "overwrite" &&
          script.requests.back().remember_label.find("created.txt") != std::string::npos, "覆盖已有文件发起 overwrite 审批");
    script.answers.push_back({ApprovalDecision::AllowOnce, ""});
    result = json::parse(agent.call_tool("write_file", {{"path", "new/created.txt"}, {"content", "alpha\nbeta\nalpha\n"}}));
    check(result.value("overwritten", false) && script.requests.size() == 2, "允许后覆盖写入");

    result = json::parse(agent.call_tool("edit_file", {{"path", "new/created.txt"}, {"old_string", "beta"}, {"new_string", "BETA"}}));
    check(result.value("replaced", 0) == 1 && read_text_file(workspace / L"new" / L"created.txt").find("BETA") != std::string::npos, "edit_file 精确替换");
    result = json::parse(agent.call_tool("edit_file", {{"path", "new/created.txt"}, {"old_string", "alpha"}, {"new_string", "x"}}));
    check(result.value("type", "") == "tool_error" && result.value("error", "").find("2 处") != std::string::npos, "edit_file 多处匹配时报错");
    result = json::parse(agent.call_tool("edit_file", {{"path", "new/created.txt"}, {"old_string", "nope"}, {"new_string", "x"}}));
    check(result.value("type", "") == "tool_error", "edit_file 未找到时报错");
    result = json::parse(agent.call_tool("edit_file", {{"path", "new/created.txt"}, {"old_string", "alpha"}, {"new_string", "x"}, {"replace_all", true}}));
    check(result.value("replaced", 0) == 2 && read_text_file(workspace / L"new" / L"created.txt").find("alpha") == std::string::npos, "edit_file replace_all 全部替换");

    fs::create_directories(workspace / L"sub" / L"deep");
    write_text_file(workspace / L"sub" / L"deep" / L"item.txt", "nothing\nneedle here\n");
    write_text_file(workspace / L"sub" / L"skip.md", "needle in md\n");
    result = json::parse(agent.call_tool("glob", {{"pattern", "**/*.txt"}}));
    bool has_deep = false;
    for (const json& item : result.at("matches")) if (item.is_string() && item.get<std::string>() == "sub/deep/item.txt") has_deep = true;
    check(result.value("count", 0) == 3 && has_deep, "glob 递归匹配并返回相对路径");
    result = json::parse(agent.call_tool("glob", {{"pattern", "*.txt"}}));
    check(result.value("count", 0) == 1 && result.at("matches").front().get<std::string>() == "lines.txt", "glob 单星号不跨目录");
    result = json::parse(agent.call_tool("grep", {{"pattern", "needle"}, {"path", "sub"}, {"include", "*.txt"}}));
    check(result.value("count", 0) == 1 && result.at("matches").at(0).value("file", "") == "deep/item.txt" &&
          result.at("matches").at(0).value("line", 0) == 2, "grep 按 include 过滤并返回行号");
    result = json::parse(agent.call_tool("grep", {{"pattern", "NEEDLE"}, {"path", "sub"}, {"include", "*.md"}, {"ignore_case", true}}));
    check(result.value("count", 0) == 1 && result.at("matches").at(0).value("file", "") == "skip.md", "grep ignore_case 生效");
}

void test_agent_undo(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    WorkspaceManager manager(config);
    SkillManager skills(config);
    ApprovalScript script;
    PermissionManager permissions(config, script.approver(), nullptr);
    auto client = std::make_shared<FakeClient>();
    Agent agent(config, client, manager, skills, permissions);
    check(!agent.has_undo(), "初始没有可撤销修改");

    agent.call_tool("write_file", {{"path", "undo-new.txt"}, {"content", "created"}});
    check(fs::exists(workspace / L"undo-new.txt") && agent.has_undo(), "写文件后记录检查点");
    std::vector<std::string> restored = agent.undo_last_turn();
    check(restored.size() == 1 && !fs::exists(workspace / L"undo-new.txt") && !agent.has_undo(), "撤销新建文件会删除该文件");

    write_text_file(workspace / L"undo-edit.txt", "original\n");
    json edited = json::parse(agent.call_tool("edit_file", {{"path", "undo-edit.txt"}, {"old_string", "original"}, {"new_string", "changed"}}));
    check(edited.value("replaced", 0) == 1 && read_text_file(workspace / L"undo-edit.txt") == "changed\n", "edit_file 修改已有文件");
    restored = agent.undo_last_turn();
    check(restored.size() == 1 && read_text_file(workspace / L"undo-edit.txt") == "original\n", "撤销编辑恢复旧内容");

    write_text_file(workspace / L"undo-cover.txt", "before");
    script.answers.push_back({ApprovalDecision::AllowOnce, ""});
    agent.call_tool("write_file", {{"path", "undo-cover.txt"}, {"content", "after"}});
    check(read_text_file(workspace / L"undo-cover.txt") == "after", "覆盖已有文件生效");
    restored = agent.undo_last_turn();
    check(restored.size() == 1 && read_text_file(workspace / L"undo-cover.txt") == "before", "撤销覆盖恢复旧内容");

    // 同一轮多次修改同一文件只记录轮首状态
    agent.call_tool("write_file", {{"path", "undo-multi.txt"}, {"content", "first"}});
    script.answers.push_back({ApprovalDecision::AllowOnce, ""});
    agent.call_tool("write_file", {{"path", "undo-multi.txt"}, {"content", "second"}});
    check(read_text_file(workspace / L"undo-multi.txt") == "second", "同一轮多次写入生效");
    restored = agent.undo_last_turn();
    check(restored.size() == 1 && !fs::exists(workspace / L"undo-multi.txt"), "同一轮多次修改按轮首状态回退");

    agent.call_tool("write_file", {{"path", "undo-reset.txt"}, {"content", "temp"}});
    agent.reset();
    check(!agent.has_undo(), "reset 清空撤销检查点");
}

void test_trim_and_compact(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    config.agent.max_history_chars = 400;
    WorkspaceManager manager(config);
    SkillManager skills(config);
    PermissionManager permissions(config, Approver{});
    auto client = std::make_shared<FakeClient>();
    client->responses = {json{{"role", "assistant"}, {"content", "ok"}}};
    Agent agent(config, client, manager, skills, permissions);
    check(agent.compact().find("太短") != std::string::npos, "会话太短时 compact 直接返回提示");
    const std::string big(2000, 'x');
    agent.set_messages(json::array({
        json{{"role", "system"}, {"content", "旧系统提示"}},
        json{{"role", "user"}, {"content", big}},
        json{{"role", "assistant"}, {"content", big}},
        json{{"role", "user"}, {"content", "第二个问题"}}
    }));
    check(agent.messages().size() == 4 && agent.messages().at(0).at("content").get<std::string>() != "旧系统提示", "set_messages 忽略旧系统提示并重建");
    const std::string result = agent.run("第三个问题", 2);
    check(result == "ok", "裁剪历史后继续对话");
    const std::string first_user = agent.messages().at(1).at("content").get<std::string>();
    check(first_user.starts_with("（更早的") && first_user.find("第三个问题") != std::string::npos, "超出长度限制时丢弃最早轮次并加省略前缀");
    check(agent.messages().size() == 3, "裁剪后仅保留系统提示与最新一轮");

    client->responses.push_back(json{{"role", "assistant"}, {"content", "这是摘要内容"}});
    const std::string summary = agent.compact("保留文件路径");
    check(summary == "这是摘要内容" && agent.messages().size() == 3, "compact 用摘要替换历史");
    check(agent.messages().at(1).at("content").get<std::string>().find("这是摘要内容") != std::string::npos &&
          agent.messages().at(1).at("content").get<std::string>().find("以下是此前对话的压缩摘要") != std::string::npos, "压缩后的历史包含摘要");
    bool transcript_ok = false;
    if (client->last_messages.is_array() && client->last_messages.size() == 2) {
        const std::string content = client->last_messages.at(1).value("content", "");
        transcript_ok = content.find("第三个问题") != std::string::npos && content.find("保留文件路径") != std::string::npos;
    }
    check(transcript_ok, "compact 请求包含历史记录与额外要求");
    check(client->calls == 2, "compact 发起一次摘要请求");

    // 历史里没有工具调用也能正常载入
    agent.set_messages(agent.messages());
    check(agent.messages().size() == 3 && agent.messages().at(0).value("role", "") == "system", "set_messages 重新载入保留消息");
}

void test_command_executor(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    config.save();
    WorkspaceManager manager(config);
    SkillManager skills(config);
    ApprovalScript script;
    PermissionManager permissions(config, script.approver(), nullptr);
    auto client = std::make_shared<FakeClient>();
    Agent agent(config, client, manager, skills, permissions);

    {
        CommandExecutor direct_executor(config, manager, permissions);
        const ExecutionResult direct = direct_executor.execute("whoami", "cmd", {}, 0, true);
        check(direct.exit_code == 0 && !direct.stdout_text.empty() && script.requests.empty(), "skip_approval 直接执行命令且不触发审批");
    }

    script.answers.push_back({ApprovalDecision::Deny, "不要写文件"});
    json declined = json::parse(agent.call_tool("run_command", {{"command", "echo forbidden > should-not-exist.txt"}, {"shell", "cmd"}}));
    check(declined.value("type", "") == "cancelled" && !fs::exists(workspace / L"should-not-exist.txt"), "拒绝高危重定向时不启动命令");
    check(script.requests.size() == 1 && script.requests.back().kind == "command" &&
          script.requests.back().remember_label.find("echo") != std::string::npos, "命令审批附带记住的规则说明");
    check(declined.value("error", "").find("不要写文件") != std::string::npos, "命令被拒绝时带回拒绝原因");

    const json cmd_result = json::parse(agent.call_tool("run_command", {{"command", "echo hello"}, {"shell", "cmd"}}));
    check(cmd_result.value("exit_code", -1) == 0 && cmd_result.value("stdout", "").find("hello") != std::string::npos, "CMD 命令执行成功并捕获 stdout");
    check(script.requests.size() == 1, "允许列表内的普通命令无需审批");
    const json powershell_result = json::parse(agent.call_tool("run_command", {{"command", "Write-Output hello"}, {"shell", "powershell"}}));
    check(powershell_result.value("exit_code", -1) == 0 && powershell_result.value("stdout", "").find("hello") != std::string::npos,
          "PowerShell 命令执行成功并捕获 stdout");

    script.answers.push_back({ApprovalDecision::AllowOnce, ""});
    const json allowed = json::parse(agent.call_tool("run_command", {{"command", "whoami"}, {"shell", "cmd"}}));
    check(allowed.value("exit_code", -1) == 0 && !allowed.value("stdout", "").empty(), "不在允许列表的命令经单次授权后执行");
    check(script.requests.size() == 2 && script.requests.back().remember_label.find("whoami") != std::string::npos, "发送 whoami 审批请求");

    script.answers.push_back({ApprovalDecision::AllowSession, ""});
    agent.call_tool("run_command", {{"command", "whoami"}, {"shell", "cmd"}});
    check(permissions.command_rule_matches("whoami") && script.requests.size() == 3, "本会话允许后写入 cmd 规则");
    script.answers.clear();
    const json again = json::parse(agent.call_tool("run_command", {{"command", "whoami"}, {"shell", "cmd"}}));
    check(again.value("exit_code", -1) == 0 && script.requests.size() == 3, "本会话允许后同程序不再询问");

    const fs::path outside_dir = base / L"outside-cwd";
    fs::create_directories(outside_dir);
    script.answers.push_back({ApprovalDecision::Deny, ""});
    const json cwd_result = json::parse(agent.call_tool("run_command", {{"command", "dir"}, {"shell", "cmd"}, {"cwd", path_text(outside_dir)}}));
    check(cwd_result.value("type", "") == "cancelled", "越界工作目录需要授权，拒绝后不执行");

    permissions.set_mode(PermissionMode::Full);
    const int requests_before = static_cast<int>(script.requests.size());
    const json full_result = json::parse(agent.call_tool("run_command", {{"command", "whoami"}, {"shell", "cmd"}}));
    check(full_result.value("exit_code", -1) == 0 && static_cast<int>(script.requests.size()) == requests_before, "完全权限模式直接执行命令且不再询问");
    const json nested = json::parse(agent.call_tool("run_command", {{"command", "cmd /c echo nested-ok"}, {"shell", "cmd"}}));
    check(nested.value("exit_code", -1) == 0 && nested.value("stdout", "").find("nested-ok") != std::string::npos, "完全权限模式允许嵌套 cmd");

    permissions.set_mode(PermissionMode::Ask);
    script.answers.push_back({ApprovalDecision::Deny, ""});
    const json ask_again = json::parse(agent.call_tool("run_command", {{"command", "cmd /c echo x"}, {"shell", "cmd"}}));
    check(ask_again.value("type", "") == "cancelled", "切回 ask 模式后嵌套 Shell 重新需要授权");
}

void test_session_store(const fs::path& base, const fs::path& workspace) {
    const fs::path directory = base / L"sessions";
    SessionStore store(directory);
    const json messages = json::array({
        json{{"role", "system"}, {"content", "sys"}},
        json{{"role", "user"}, {"content", "第一个会话的问题\n换行"}},
        json{{"role", "assistant"}, {"content", "回答"}}
    });
    check(store.save("s1", messages, "model-a", workspace), "保存会话");
    check(store.save("s2", json::array({json{{"role", "system"}, {"content", "sys"}}, json{{"role", "user"}, {"content", "第二个会话"}}}),
                     "model-b", base / L"other"), "保存第二个会话");
    const std::vector<SessionInfo> sessions = store.list();
    check(sessions.size() == 2 && sessions.front().id == "s2", "会话按更新时间/id 倒序");
    check(sessions.back().title == "第一个会话的问题 换行" && sessions.back().message_count == 3, "会话标题折叠空白并记录消息数");
    const auto loaded = store.load("s1");
    check(loaded.has_value() && loaded->at("messages").size() == 3 && loaded->value("model", "") == "model-a", "载入会话内容");
    check(!store.load("nope").has_value(), "不存在的会话返回空");

    const auto by_index = store.find("1");
    const auto by_id = store.find("s1");
    check(by_index.has_value() && by_index->id == "s2" && by_id.has_value() && by_id->id == "s1", "按序号或 ID 查找会话");
    check(!store.find("s").has_value(), "前缀不唯一时查找失败");
    const auto latest_same_cwd = store.latest(workspace);
    const auto latest_other = store.latest(base / L"nowhere");
    check(latest_same_cwd.has_value() && latest_same_cwd->id == "s1", "latest 优先返回同工作目录的会话");
    check(latest_other.has_value() && latest_other->id == "s2", "没有同目录会话时 latest 返回最新会话");

    const json before = *store.load("s1");
    store.save("s1", messages, "model-c", workspace);
    const json after = *store.load("s1");
    check(after.value("title", "") == before.value("title", "") && after.value("created_at", "") == before.value("created_at", "") &&
          after.value("model", "") == "model-c", "更新会话保留标题与创建时间");
    check(SessionStore::title_from_messages(json::array({json{{"role", "user"}, {"content", "  "}}})) == "空会话", "空消息标题回退");
    check(!store.save("", messages, "model", workspace), "空 ID 不保存");

    // 工作区列表随会话保存，并可在恢复会话时还原；/clear 时回到配置默认工作区。
    const fs::path added = base / L"added-workspace";
    fs::create_directories(added);
    const json saved_workspaces = json::array({
        json{{"path", path_text(workspace)}, {"read", true}, {"write", true}},
        json{{"path", path_text(added)}, {"read", true}, {"write", true}}
    });
    check(store.save("s3", messages, "model-w", workspace, saved_workspaces), "保存会话同时记录工作区列表");
    const auto with_workspaces = store.load("s3");
    check(with_workspaces.has_value() && with_workspaces->contains("workspaces") && with_workspaces->at("workspaces").size() == 2,
          "会话记录包含工作区列表");
    AppConfig session_config = test_config(base, workspace);
    WorkspaceManager manager(session_config);
    const std::vector<WorkspaceRoot> roots = {{path_text(workspace), true, true}, {path_text(added), true, true}};
    check(manager.restore_roots(roots).empty() && manager.roots().size() == 2 &&
          iequals(path_text(manager.primary_root().path), path_text(workspace)), "恢复会话工作区列表");
    const fs::path vanished = base / L"vanished-workspace";
    const std::vector<WorkspaceRoot> mixed = {{path_text(workspace), true, true}, {path_text(vanished), true, true}};
    const std::vector<fs::path> missing = manager.restore_roots(mixed);
    check(missing.size() == 1 && iequals(path_text(missing.front()), path_text(vanished)) && manager.roots().size() == 1,
          "恢复会话工作区时跳过已不存在的目录");
    manager.add_root(added, true, true);
    manager.reset_to_config();
    check(manager.roots().size() == 1 && iequals(path_text(manager.primary_root().path), path_text(workspace)),
          "新对话可重置为配置默认工作区");
}

struct TestEnv {
    fs::path base;
    fs::path workspace;
};

int count_files(const fs::path& directory) {
    std::error_code error;
    int count = 0;
    if (!fs::is_directory(directory, error)) return 0;
    for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
        if (it->is_regular_file()) ++count;
    }
    return count;
}

std::wstring get_env(const wchar_t* name) {
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (size == 0) return L"";
    std::wstring buffer(size, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, buffer.data(), size);
    buffer.resize(written);
    return buffer;
}

void set_env(const wchar_t* name, const std::wstring& value) {
    SetEnvironmentVariableW(name, value.empty() ? nullptr : value.c_str());
}

void test_app_layout(const fs::path& base) {
    const fs::path home = base / L"home";
    fs::create_directories(home);
    const std::wstring previous_home = get_env(L"CMDAGENT_HOME");
    const std::wstring previous_config = get_env(L"CMDAGENT_NATIVE_CONFIG");
    set_env(L"CMDAGENT_NATIVE_CONFIG", L"");
    set_env(L"CMDAGENT_HOME", L"");
    const fs::path software_dir = normalized_path(current_executable_path().parent_path());
    check(iequals(path_text(app_home_directory()), path_text(software_dir)) &&
          iequals(path_text(app_data_directory()), path_text(software_dir / L"Data")) &&
          iequals(path_text(app_temp_directory()), path_text(software_dir / L"Temp")),
          "未设置 CMDAGENT_HOME 时应用主目录为软件所在目录，Data 与 Temp 位于软件目录内");
    set_env(L"CMDAGENT_HOME", home.wstring());

    check(iequals(path_text(app_home_directory()), path_text(normalized_path(home))), "CMDAGENT_HOME 决定应用主目录");
    check(iequals(path_text(app_data_directory()), path_text(app_home_directory() / L"Data")) &&
          iequals(path_text(app_temp_directory()), path_text(app_home_directory() / L"Temp")), "用户数据目录为 Data，临时目录为 Temp");
    check(iequals(path_text(default_config_path()), path_text(app_data_directory() / L"native-config.json")),
          "默认配置路径位于 Data\\native-config.json");

    const fs::path workspace = base / L"workspace";
    fs::create_directories(workspace);
    AppConfig config = AppConfig::from_json(default_config_path(), default_config_data(workspace, workspace / L"skills"));
    check(config.save(), "配置保存到 Data 目录");
    check(fs::is_regular_file(app_data_directory() / L"native-config.json"), "配置文件生成在 Data 目录");
    check(fs::is_directory(app_temp_directory()) && count_files(app_temp_directory()) == 0, "保存配置使用 Temp 暂存并清理临时文件");
    check(count_files(app_data_directory()) == 1, "Data 目录中不残留 .tmp 文件");

    SessionStore store(config.base_dir() / L"sessions");
    const json messages = json::array({json{{"role", "user"}, {"content", "布局测试"}}});
    check(store.save("layout-1", messages, "model-a", workspace), "会话保存到 Data\\sessions");
    check(fs::is_regular_file(app_data_directory() / L"sessions" / L"layout-1.json"), "会话文件位于 Data\\sessions");
    check(count_files(app_temp_directory()) == 0, "保存会话后 Temp 不残留临时文件");

    WorkspaceManager manager(config);
    SkillManager skills(config);
    ApprovalScript script;
    PermissionManager permissions(config, script.approver(), nullptr);
    auto client = std::make_shared<FakeClient>();
    Agent agent(config, client, manager, skills, permissions);
    const json written = json::parse(agent.call_tool("write_file", {{"path", "layout.txt"}, {"content", "one"}}));
    check(written.value("type", "") != "tool_error" && read_text_file(workspace / L"layout.txt") == "one", "write_file 经由 Temp 暂存写入工作区");
    script.answers.push_back({ApprovalDecision::AllowOnce, ""});
    const json edited = json::parse(agent.call_tool("edit_file", {{"path", "layout.txt"}, {"old_string", "one"}, {"new_string", "two"}}));
    check(edited.value("replaced", 0) == 1 && read_text_file(workspace / L"layout.txt") == "two", "edit_file 经由 Temp 暂存替换文件");
    check(count_files(app_temp_directory()) == 0 && !fs::exists(workspace / L"layout.txt.tmp"), "写入工作区后不残留临时文件");

    const fs::path legacy = base / L"legacy-home";
    fs::create_directories(legacy / L"sessions");
    write_text_file(legacy / L"native-config.json", "{}");
    write_text_file(legacy / L"sessions" / L"old.json", "{}");
    write_text_file(legacy / L"native-config.json.bak-20260101", "{}");
    check(migrate_legacy_layout(legacy), "检测到旧版布局并迁移");
    check(!fs::exists(legacy / L"native-config.json") && fs::is_regular_file(legacy / L"Data" / L"native-config.json"), "旧配置迁入 Data 目录");
    check(fs::is_regular_file(legacy / L"Data" / L"sessions" / L"old.json") && !fs::exists(legacy / L"sessions"), "旧会话目录迁入 Data 目录");
    check(fs::is_regular_file(legacy / L"Data" / L"native-config.json.bak-20260101"), "旧配置备份一并迁入 Data 目录");
    check(!migrate_legacy_layout(legacy), "没有旧版文件时迁移为空操作");

    const fs::path legacy2 = base / L"legacy-home-2";
    fs::create_directories(legacy2 / L"Data");
    write_text_file(legacy2 / L"native-config.json", "old");
    write_text_file(legacy2 / L"Data" / L"native-config.json", "new");
    migrate_legacy_layout(legacy2);
    check(read_text_file(legacy2 / L"Data" / L"native-config.json") == "new", "迁移不覆盖 Data 中已有的新配置");

    // 清空用户数据：删除 Data 与 Temp 中的全部内容和子目录，并保留空的 Data/Temp 目录。
    const fs::path probe = create_temp_file(L"wipe");
    write_text_file(probe, "temporary");
    check(fs::is_regular_file(app_data_directory() / L"native-config.json") && fs::exists(app_data_directory() / L"sessions") &&
          fs::is_regular_file(probe), "清空用户数据前 Data 与 Temp 中均有内容");
    clear_user_data();
    check(fs::is_directory(app_data_directory()) && count_files(app_data_directory()) == 0 &&
          !fs::exists(app_data_directory() / L"sessions") && !fs::exists(app_data_directory() / L"native-config.json") &&
          fs::is_directory(app_temp_directory()) && count_files(app_temp_directory()) == 0,
          "clear_user_data 清空 Data 与 Temp 全部内容并保留空目录");

    set_env(L"CMDAGENT_HOME", previous_home);
    set_env(L"CMDAGENT_NATIVE_CONFIG", previous_config);
}

void test_multi_provider(const fs::path& base, const fs::path& workspace) {
    auto throws_config_error = [](const std::function<void()>& action) {
        try { action(); } catch (const ConfigError&) { return true; } catch (...) { return false; }
        return false;
    };

    json data = default_config_data(workspace, workspace / L"skills");
    data["api"]["provider"] = "openai";
    data["api"]["model"] = "gpt-4o-mini";
    data["api"]["timeout"] = 77;
    data["api"]["recent_models"] = json::array({"[ghost] ghost-model", "deepseek-chat", "gpt-4o-mini", "[openai] gpt-4o-mini"});
    data["providers"] = json::array({
        {{"name", "openai"}, {"base_url", "https://api.openai.com/v1"}, {"api_key", "sk-openai"}, {"api_key_env", "TEST_OPENAI_KEY"},
         {"models", {"gpt-4o-mini", "gpt-4o"}}},
        {{"name", "deepseek"}, {"base_url", "https://api.deepseek.com/v1/"}, {"api_key", "sk-deepseek"}, {"api_key_env", "TEST_DEEPSEEK_KEY"},
         {"models", {"deepseek-chat", "deepseek-reasoner"}}},
        {{"name", "local"}, {"base_url", "http://127.0.0.1:11434/v1"}, {"models", {"qwen2.5"}}}
    });
    AppConfig config = AppConfig::from_json(base / L"multi.json", data);
    check(config.providers.size() == 3 && config.api.provider == "openai" && config.active_model_label() == "[openai] gpt-4o-mini",
          "多供应商加载并统一显示为 [供应商名] 模型名");
    check(config.api.api_key == "sk-openai" && config.api.api_key_env == "TEST_OPENAI_KEY" && config.api.timeout == 120,
          "当前供应商连接参数同步到 api（timeout 使用该供应商自己的默认值，不继承顶层 api.timeout）");
    check(config.providers[1].base_url == "https://api.deepseek.com/v1", "供应商 base_url 末尾斜杠被规范化");
    check(config.providers[2].api_key.empty() && config.providers[2].api_key_env.empty(),
          "显式供应商不继承顶层 api_key / api_key_env，Key 与环境变量只属于供应商自己");
    check(config.providers[2].timeout == 120, "显式供应商使用独立默认 timeout，不继承顶层 api.timeout");
    check(config.api.recent_models.size() == 2 && config.api.recent_models[0] == "[openai] gpt-4o-mini" &&
          config.api.recent_models[1] == "[openai] deepseek-chat",
          "recent_models 规范化：丢弃未知供应商、旧裸模型名归入当前供应商、去重并带供应商前缀");

    const ModelSelection by_label = config.parse_model_selection("[deepseek] deepseek-reasoner");
    check(by_label.provider == "deepseek" && by_label.model == "deepseek-reasoner", "模型解析支持 [供应商] 模型名");
    const ModelSelection by_case_label = config.parse_model_selection("[DeepSeek] deepseek-chat");
    check(by_case_label.provider == "deepseek" && by_case_label.model == "deepseek-chat", "模型解析的供应商名称大小写不敏感并规范化为配置名称");
    const ModelSelection by_colon = config.parse_model_selection("local: qwen2.5");
    check(by_colon.provider == "local" && by_colon.model == "qwen2.5", "模型解析支持 供应商:模型名");
    const ModelSelection bare_unique = config.parse_model_selection("deepseek-chat");
    check(bare_unique.provider == "deepseek" && bare_unique.model == "deepseek-chat", "裸模型名匹配其他供应商预置模型（唯一命中）");
    const ModelSelection bare_current = config.parse_model_selection("gpt-4o");
    check(bare_current.provider == "openai" && bare_current.model == "gpt-4o", "裸模型名优先匹配当前供应商预置模型");
    const ModelSelection bare_fallback = config.parse_model_selection("brand-new-model");
    check(bare_fallback.provider == "openai" && bare_fallback.model == "brand-new-model", "未知裸模型名归入当前供应商");
    check(throws_config_error([&]() { config.parse_model_selection("[missing] foo"); }) &&
          throws_config_error([&]() { config.parse_model_selection("[openai]"); }) &&
          throws_config_error([&]() { config.parse_model_selection("   "); }),
          "非法 [供应商] 模型名抛出 ConfigError");

    config.select_model("deepseek", "deepseek-chat");
    check(config.api.provider == "deepseek" && config.api.model == "deepseek-chat" && config.api.base_url == "https://api.deepseek.com/v1" &&
          config.api.api_key == "sk-deepseek" && config.api.api_key_env == "TEST_DEEPSEEK_KEY" && config.active_model_label() == "[deepseek] deepseek-chat",
          "select_model 切换供应商并同步连接参数与显示标签");
    check(config.providers[0].last_model == "gpt-4o-mini" && config.providers[1].last_model == "deepseek-chat", "select_model 记录各供应商 last_model");
    check(config.api.recent_models.front() == "[deepseek] deepseek-chat" && config.api.recent_models[1] == "[openai] gpt-4o-mini",
          "select_model 以 [供应商] 模型 格式写入最近模型并去重");

    config.set_model("qwen2.5");
    check(config.api.provider == "local" && config.api.model == "qwen2.5" && config.api.base_url == "http://127.0.0.1:11434/v1" && config.api.api_key.empty(),
          "set_model 裸模型名自动切换到唯一匹配的供应商");
    config.set_model("[openai] gpt-4o");
    check(config.api.provider == "openai" && config.api.model == "gpt-4o", "set_model 支持 [供应商] 模型名");
    config.set_model("deepseek:deepseek-reasoner");
    check(config.api.provider == "deepseek" && config.api.model == "deepseek-reasoner", "set_model 支持 供应商:模型名");

    config.switch_provider("openai");
    check(config.api.provider == "openai" && config.api.model == "gpt-4o", "switch_provider 恢复目标供应商上次使用的模型");
    config.switch_provider("deepseek");
    check(config.api.provider == "deepseek" && config.api.model == "deepseek-reasoner", "switch_provider 恢复 deepseek 的 last_model");
    config.switch_provider("LOCAL");
    check(config.api.provider == "local" && config.api.model == "qwen2.5", "switch_provider 名称大小写不敏感并恢复 local 模型");
    check(throws_config_error([&]() { config.switch_provider("nope"); }), "switch_provider 未知供应商抛出 ConfigError");

    const ApiConfig local_api = config.api_config_for(*config.find_provider("local"), "qwen2.5-max");
    check(local_api.provider == "local" && local_api.base_url == "http://127.0.0.1:11434/v1" && local_api.model == "qwen2.5-max" &&
          local_api.api_key.empty() && local_api.timeout == 120 && local_api.recent_models.empty(),
          "api_config_for 为各供应商构造独立连接参数（不继承顶层 api.timeout）");
    const ApiConfig deepseek_api = config.api_config_for(*config.find_provider("deepseek"));
    check(deepseek_api.provider == "deepseek" && deepseek_api.model == "deepseek-reasoner" && deepseek_api.api_key == "sk-deepseek" &&
          deepseek_api.base_url == "https://api.deepseek.com/v1", "api_config_for 默认使用供应商 last_model");

    // 每个供应商的 API Key 独立：填写了 api_key 就优先用它，环境变量只在 api_key 为空时兜底。
    set_env(L"TEST_OPENAI_KEY", L"env-key-should-not-win");
    set_env(L"TEST_ENV_ONLY_KEY", L"env-only-key");
    const ApiConfig openai_api = config.api_config_for(*config.find_provider("openai"));
    check(config.find_provider("openai")->resolved_api_key() == "sk-openai" && openai_api.resolved_api_key() == "sk-openai",
          "供应商填写了 API Key 时优先使用该 Key，不被同名环境变量覆盖");
    ProviderConfig env_only;
    env_only.name = "envonly";
    env_only.base_url = "https://envonly.example/v1";
    env_only.api_key_env = "TEST_ENV_ONLY_KEY";
    config.add_provider(env_only, false);
    check(config.find_provider("envonly")->resolved_api_key() == "env-only-key",
          "供应商 api_key 留空时才从自己的 api_key_env 环境变量读取 Key");
    set_env(L"TEST_OPENAI_KEY", L"");
    set_env(L"TEST_ENV_ONLY_KEY", L"");
    config.remove_provider("envonly");

    config.permissions.mode = PermissionMode::Smart;
    config.permissions.smart_model = "[deepseek] deepseek-reasoner";
    bool smart_ok = true;
    try { PermissionManager permissions(config, Approver{}); } catch (...) { smart_ok = false; }
    check(smart_ok, "智能审批 smart_model 支持 [供应商] 模型名");

    check(config.persist(), "多供应商配置持久化成功");
    AppConfig reloaded = load_config(config.path);
    check(reloaded.providers.size() == 3 && reloaded.active_model_label() == "[local] qwen2.5" &&
          reloaded.api.base_url == "http://127.0.0.1:11434/v1" && reloaded.api.api_key.empty(),
          "多供应商配置持久化并重新加载保真");
    check(reloaded.find_provider("deepseek") != nullptr && reloaded.find_provider("deepseek")->last_model == "deepseek-reasoner" &&
          reloaded.find_provider("openai")->last_model == "gpt-4o" && reloaded.find_provider("openai")->api_key == "sk-openai",
          "重新加载后各供应商独立保留密钥与 last_model");
    check(reloaded.api.recent_models.size() >= 4 && reloaded.api.recent_models.front() == "[local] qwen2.5" &&
          reloaded.api.recent_models[1] == "[deepseek] deepseek-reasoner" && reloaded.api.recent_models[2] == "[openai] gpt-4o",
          "重新加载后 recent_models 保留各供应商历史并以当前模型置顶");

    // 名称映射写法 + 顶层 api 缺省继承。
    json mapped = default_config_data(workspace, workspace / L"skills");
    mapped["api"]["provider"] = "deepseek";
    mapped["api"]["model"] = "deepseek-chat";
    mapped["api"]["recent_models"] = json::array({"[deepseek] deepseek-chat"});
    mapped["providers"] = json{
        {"DeepSeek", {{"base_url", "https://api.deepseek.com/v1"}, {"api_key", "map-deepseek"}}},
        {"OpenAI", {{"base_url", "https://api.openai.com/v1"}, {"api_key", "map-openai"}}}
    };
    AppConfig map_config = AppConfig::from_json(base / L"mapped.json", mapped);
    check(map_config.providers.size() == 2 && map_config.api.provider == "DeepSeek" && map_config.active_model_label() == "[DeepSeek] deepseek-chat" &&
          map_config.providers[0].api_key == "map-deepseek" && map_config.providers[1].api_key == "map-openai",
          "providers 支持 { 名称: {...} } 映射写法并规范化当前供应商名称");

    // 顶层 api（旧版单供应商配置）与 providers 中新增供应商共存：不能丢掉原来的供应商。
    json mixed = default_config_data(workspace, workspace / L"skills");
    mixed["api"]["provider"] = "openai";
    mixed["api"]["base_url"] = "https://api.openai.com/v1";
    mixed["api"]["api_key"] = "sk-legacy-openai";
    mixed["api"]["api_key_env"] = "LEGACY_OPENAI_KEY";
    mixed["api"]["model"] = "gpt-4o-mini";
    mixed["api"]["recent_models"] = json::array({"gpt-4o-mini", "gpt-4o"});
    mixed["providers"] = json::array({
        {{"name", "deepseek"}, {"base_url", "https://api.deepseek.com/v1"}, {"api_key", "sk-deepseek"}, {"models", {"deepseek-chat"}}}
    });
    AppConfig mixed_config = AppConfig::from_json(base / L"mixed.json", mixed);
    check(mixed_config.providers.size() == 2 && mixed_config.find_provider("openai") != nullptr && mixed_config.find_provider("deepseek") != nullptr,
          "顶层旧版 api 与 providers 中新增供应商共存，不丢失任一供应商");
    check(mixed_config.api.provider == "openai" && mixed_config.api.model == "gpt-4o-mini" && mixed_config.api.api_key == "sk-legacy-openai" &&
          mixed_config.active_model_label() == "[openai] gpt-4o-mini" && mixed_config.find_provider("openai")->models.size() == 2,
          "共存合并后仍以旧版 api 为当前供应商并保留其连接参数与最近模型");
    check(mixed_config.api.recent_models.size() == 2 && mixed_config.api.recent_models[0] == "[openai] gpt-4o-mini" &&
          mixed_config.api.recent_models[1] == "[openai] gpt-4o", "共存合并后最近模型带供应商前缀");
    check(mixed_config.persist(), "共存配置持久化成功");
    AppConfig mixed_reloaded = load_config(mixed_config.path);
    check(mixed_reloaded.providers.size() == 2 && mixed_reloaded.find_provider("openai") != nullptr && mixed_reloaded.find_provider("deepseek") != nullptr &&
          mixed_reloaded.api.provider == "openai" && mixed_reloaded.find_provider("openai")->base_url == "https://api.openai.com/v1",
          "共存配置持久化后重新加载不重复、不丢失");
    mixed_reloaded.switch_provider("deepseek");
    check(mixed_reloaded.api.provider == "deepseek" && mixed_reloaded.api.base_url == "https://api.deepseek.com/v1" &&
          mixed_reloaded.active_model_label() == "[deepseek] deepseek-chat", "共存的两个供应商可相互切换并各自保留连接参数");

    // providers 支持单个供应商对象与 camelCase 字段别名。
    json single_obj = default_config_data(workspace, workspace / L"skills");
    single_obj.erase("api");
    single_obj["providers"] = json{
        {"name", "deepseek"}, {"baseUrl", "https://api.deepseek.com/v1/"}, {"apiKey", "sk-ds"}, {"apiKeyEnv", "DS_KEY"},
        {"models", {"deepseek-chat", "deepseek-reasoner"}}, {"lastModel", "deepseek-reasoner"}
    };
    AppConfig single_config = AppConfig::from_json(base / L"single-provider.json", single_obj);
    check(single_config.providers.size() == 1 && single_config.api.provider == "deepseek" && single_config.api.model == "deepseek-reasoner" &&
          single_config.api.api_key == "sk-ds" && single_config.api.api_key_env == "DS_KEY" && single_config.api.base_url == "https://api.deepseek.com/v1" &&
          single_config.active_model_label() == "[deepseek] deepseek-reasoner",
          "providers 支持单个供应商对象与 camelCase 字段别名");
    json alias_config = default_config_data(workspace, workspace / L"skills");
    alias_config.erase("api");
    alias_config["model_providers"] = json::array({
        {{"name", "openai"}, {"baseUrl", "https://api.openai.com/v1"}, {"apiKey", "sk-o"}},
        {{"name", "deepseek"}, {"baseUrl", "https://api.deepseek.com/v1"}, {"apiKey", "sk-d"}}
    });
    AppConfig alias_loaded = AppConfig::from_json(base / L"model-providers.json", alias_config);
    check(alias_loaded.providers.size() == 2 && alias_loaded.api.provider == "openai" && alias_loaded.find_provider("deepseek") != nullptr,
          "支持 model_providers 别名并保留全部供应商");
    check(alias_loaded.api.model.empty() && alias_loaded.active_model_label() == "[openai] (未指定模型)",
          "providers 全部未指定模型时保持空模型，不回退到全局默认 gpt-4o-mini");

    // 新增供应商时没有填写模型：当前模型必须留空，不能借用之前供应商的模型。
    AppConfig no_model = AppConfig::from_json(base / L"no-model.json", data);
    ProviderConfig empty_model;
    empty_model.name = "bare";
    empty_model.base_url = "https://bare.example/v1";
    empty_model.api_key = "sk-bare";
    no_model.add_provider(empty_model, true);
    check(no_model.api.provider == "bare" && no_model.api.model.empty() && no_model.active_model_label() == "[bare] (未指定模型)" &&
          no_model.find_provider("bare")->last_model.empty() && no_model.find_provider("bare")->models.empty(),
          "新增供应商未填写模型时当前模型留空，不借用其他供应商的模型");
    check(no_model.api.api_key == "sk-bare" && no_model.api.api_key_env.empty(),
          "新增供应商只使用自己的 API Key 字段，不带入其他供应商的环境变量");
    check(no_model.api_config_for(*no_model.find_provider("bare")).model.empty(),
          "api_config_for 对未指定模型的供应商返回空模型");
    bool bare_in_recent = false;
    for (const std::string& entry : no_model.api.recent_models) if (entry.starts_with("[bare] ")) bare_in_recent = true;
    check(!bare_in_recent, "未指定模型的供应商不会写入错误的最近模型");
    check(no_model.persist(), "未指定模型的供应商配置可持久化");
    AppConfig no_model_reloaded = load_config(no_model.path);
    check(no_model_reloaded.providers.size() == 4 && no_model_reloaded.api.provider == "bare" && no_model_reloaded.api.model.empty() &&
          no_model_reloaded.active_model_label() == "[bare] (未指定模型)" && !no_model_reloaded.api.recent_models.empty() &&
          no_model_reloaded.api.recent_models.front() != "[bare] (未指定模型)",
          "重新加载后未指定模型的供应商仍保持空模型，不回退到其他供应商模型");
    no_model_reloaded.switch_provider("openai");
    check(no_model_reloaded.api.provider == "openai" && no_model_reloaded.api.model == "gpt-4o-mini",
          "从空模型供应商切回有模型的供应商正常恢复其自己的模型");

    // 在应用内新增、删除、重命名供应商。
    AppConfig manage = AppConfig::from_json(base / L"manage.json", data);
    ProviderConfig added;
    added.name = "openrouter";
    added.base_url = "https://openrouter.ai/api/v1/";
    added.api_key = "sk-or";
    added.api_key_env = "OPENROUTER_API_KEY";
    added.models = {"openai/gpt-4o", "anthropic/claude-3.5"};
    manage.add_provider(added, true);
    check(manage.providers.size() == 4 && manage.find_provider("openai") != nullptr && manage.find_provider("deepseek") != nullptr &&
          manage.find_provider("local") != nullptr && manage.api.provider == "openrouter" && manage.api.model == "openai/gpt-4o" &&
          manage.api.base_url == "https://openrouter.ai/api/v1" && manage.api.api_key == "sk-or" && manage.api.api_key_env == "OPENROUTER_API_KEY" &&
          manage.active_model_label() == "[openrouter] openai/gpt-4o",
          "add_provider 新增供应商并设为当前，已有供应商全部保留");
    check(throws_config_error([&]() { manage.add_provider(added, false); }), "add_provider 重名（大小写不敏感）时抛出 ConfigError");
    ProviderConfig bad_provider;
    bad_provider.name = "bad-url";
    bad_provider.base_url = "ftp://example.com";
    check(throws_config_error([&]() { manage.add_provider(bad_provider, true); }), "add_provider 拒绝非 http(s) 的 base_url");
    manage.remove_provider("OPENROUTER");
    bool openrouter_left = false;
    for (const std::string& entry : manage.api.recent_models) if (entry.starts_with("[openrouter] ")) openrouter_left = true;
    check(manage.providers.size() == 3 && manage.find_provider("openrouter") == nullptr && manage.api.provider == "openai" &&
          manage.api.model == "gpt-4o-mini" && !openrouter_left, "remove_provider 删除当前供应商后自动回退并清理 recent_models");
    manage.select_model("deepseek", "deepseek-chat");
    manage.rename_provider("deepseek", "ds2");
    check(manage.find_provider("deepseek") == nullptr && manage.find_provider("ds2") != nullptr && manage.api.provider == "ds2" &&
          manage.active_model_label() == "[ds2] deepseek-chat" && manage.api.recent_models.front() == "[ds2] deepseek-chat",
          "rename_provider 重命名当前供应商并同步 recent_models 前缀");
    bool old_prefix_left = false;
    for (const std::string& entry : manage.api.recent_models) if (entry.starts_with("[deepseek] ")) old_prefix_left = true;
    check(!old_prefix_left, "rename_provider 不残留旧的 [供应商] 前缀");
    manage.rename_provider("openai", "OpenAI-Pro");
    check(manage.find_provider("OpenAI-Pro") != nullptr && manage.api.provider == "ds2" && manage.find_provider("deepseek") == nullptr,
          "rename_provider 可重命名非当前供应商且不影响当前供应商");
    check(throws_config_error([&]() { manage.rename_provider("local", "DS2"); }), "rename_provider 重名（大小写不敏感）时抛出 ConfigError");
    check(throws_config_error([&]() { manage.rename_provider("local", "bad[name]"); }), "rename_provider 拒绝方括号名称");
    manage.remove_provider("OpenAI-Pro");
    manage.remove_provider("local");
    check(manage.providers.size() == 1 && manage.api.provider == "ds2" && manage.active_model_label() == "[ds2] deepseek-chat",
          "删除非当前供应商不影响当前供应商");
    check(throws_config_error([&]() { manage.remove_provider("ds2"); }), "remove_provider 至少保留一个供应商");

    json unknown_active;
    unknown_active["providers"] = data["providers"];
    unknown_active["api"] = json{{"provider", "ghost"}};
    check(throws_config_error([&]() { AppConfig::from_json(base / L"bad-active.json", unknown_active); }),
          "api.provider 指向未知供应商且无可合并的旧版 api 配置时抛出 ConfigError");
    json duplicated = data;
    duplicated["providers"].push_back({{"name", "OPENAI"}, {"base_url", "https://api.openai.com/v1"}});
    check(throws_config_error([&]() { AppConfig::from_json(base / L"bad-dup.json", duplicated); }),
          "供应商名称重复（大小写不敏感）时抛出 ConfigError");
    json no_url = data;
    no_url["providers"][0].erase("base_url");
    check(throws_config_error([&]() { AppConfig::from_json(base / L"bad-url.json", no_url); }), "供应商缺少 base_url 时抛出 ConfigError");
    json bad_name = data;
    bad_name["providers"][0]["name"] = "[openai]";
    check(throws_config_error([&]() { AppConfig::from_json(base / L"bad-name.json", bad_name); }), "供应商名称包含方括号时抛出 ConfigError");

    // 空 providers 数组回退为顶层 api 合成的单一供应商。
    json empty_providers = default_config_data(workspace, workspace / L"skills");
    empty_providers["providers"] = json::array();
    AppConfig fallback = AppConfig::from_json(base / L"empty-providers.json", empty_providers);
    check(fallback.providers.size() == 1 && fallback.api.provider == "openai" && fallback.active_model_label() == "[openai] gpt-4o-mini",
          "providers 为空时回退为顶层 api 的单一供应商");
}

TestEnv make_env() {
    TestEnv env;
    env.base = temporary_directory();
    env.workspace = env.base / L"workspace";
    fs::create_directories(env.workspace);
    return env;
}

} // namespace
} // namespace cmdagent

int main() {
    const cmdagent::fs::path base = cmdagent::temporary_directory();
    const cmdagent::fs::path workspace = base / L"workspace";
    cmdagent::fs::create_directories(workspace);
    // 单元测试的主目录隔离到测试临时目录，避免触碰真实的 Data / Temp。
    cmdagent::set_env(L"CMDAGENT_HOME", (base / L"app-home").wstring());
    cmdagent::run_test("config defaults", [&] { cmdagent::test_config_defaults(base, workspace); });
    cmdagent::run_test("workspace and validator", [&] {
        const auto env = cmdagent::make_env();
        cmdagent::test_workspace_and_validator(env.base, env.workspace);
    });
    cmdagent::run_test("skills", [&] { cmdagent::test_skills(base / L"skills-workspace"); });
    cmdagent::run_test("permission manager", [&] {
        const auto env = cmdagent::make_env();
        cmdagent::test_permission_manager(env.base, env.workspace);
    });
    cmdagent::run_test("smart approval", [&] {
        const auto env = cmdagent::make_env();
        cmdagent::test_smart_approval(env.base, env.workspace);
    });
    cmdagent::run_test("agent loop", [&] {
        const auto env = cmdagent::make_env();
        cmdagent::test_agent_loop(env.base, env.workspace);
    });
    cmdagent::run_test("file tools", [&] {
        const auto env = cmdagent::make_env();
        cmdagent::test_file_tools(env.base, env.workspace);
    });
    cmdagent::run_test("agent undo", [&] {
        const auto env = cmdagent::make_env();
        cmdagent::test_agent_undo(env.base, env.workspace);
    });
    cmdagent::run_test("trim and compact", [&] {
        const auto env = cmdagent::make_env();
        cmdagent::test_trim_and_compact(env.base, env.workspace);
    });
    cmdagent::run_test("command executor", [&] {
        const auto env = cmdagent::make_env();
        cmdagent::test_command_executor(env.base, env.workspace);
    });
    cmdagent::run_test("session store", [&] {
        const auto env = cmdagent::make_env();
        cmdagent::test_session_store(env.base, env.workspace);
    });
    cmdagent::run_test("data and temp layout", [&] {
        const auto env = cmdagent::make_env();
        cmdagent::test_app_layout(env.base);
    });
    cmdagent::run_test("multi provider", [&] {
        const auto env = cmdagent::make_env();
        cmdagent::test_multi_provider(env.base, env.workspace);
    });
    std::error_code ignored;
    cmdagent::fs::remove_all(base, ignored);
    if (cmdagent::failures != 0) {
        std::cerr << "测试失败数：" << cmdagent::failures << "\n";
        return 1;
    }
    std::cout << "全部原生测试通过。\n";
    return 0;
}
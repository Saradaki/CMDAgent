#include "cmdagent/agent.hpp"
#include "cmdagent/client.hpp"
#include "cmdagent/config.hpp"
#include "cmdagent/executor.hpp"
#include "cmdagent/permissions.hpp"
#include "cmdagent/safety.hpp"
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
    const fs::path base = fs::temp_directory_path() / (L"cmdagent-native-tests-" + std::to_wstring(device()));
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

    json chat(const json&, const json&) override {
        ++calls;
        if (responses.empty()) throw OpenAIError("没有模拟响应");
        json response = responses.front();
        responses.erase(responses.begin());
        return response;
    }
    std::vector<ModelInfo> list_models() override { return {{"gpt-4o-mini", "vendor"}, {"claude-sonnet", "vendor"}}; }
    std::vector<ModelInfo> search_models(const std::string& query, int limit) override { return filter_models(list_models(), query, limit); }
};

void test_config_and_model_filter(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    check(config.api.base_url == "https://api.openai.com/v1", "配置默认 Base URL 保持一致");
    check(config.commands.default_shell == "cmd", "配置默认 Shell 保持一致");
    config.set_model("vendor/model-a");
    config.save();
    AppConfig reloaded = load_config(config.path);
    check(reloaded.api.model == "vendor/model-a", "模型选择会持久化");
    check(reloaded.agent.max_iterations == 16, "保存模型时不丢失其他配置");
    const std::vector<ModelInfo> matched = filter_models({
        {"other-gpt-4o", "vendor"}, {"gpt-4o-mini", "vendor"}, {"claude-sonnet", "vendor"}
    }, "GPT 4o", 50);
    check(matched.size() == 2, "模型搜索匹配多个关键词");
    check(matched.front().id == "gpt-4o-mini", "模型搜索结果排序稳定");
}

void test_workspace_and_safety(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    WorkspaceManager manager(config);
    const fs::path inside = manager.authorize_path("folder/file.txt", "write");
    check(path_is_within(inside, workspace), "工作区内路径允许写入");
    bool denied = false;
    try {
        manager.authorize_path(base / L"outside.txt", "read");
    } catch (const PermissionDenied&) {
        denied = true;
    }
    check(denied, "工作区外路径被拒绝");
    CommandValidator validator(config.commands, manager);
    check(validator.validate("dir", "cmd").risks.empty(), "安全 CMD 命令无风险");
    check(validator.validate("Get-ChildItem | Select-Object Name", "powershell").risks.empty(), "安全 PowerShell 命令无风险");
    check(validator.validate("del /q sample.txt", "cmd").risks.front().category == "delete", "删除命令标记为高危");
    check(validator.validate("Set-Content -Path note.txt -Value changed", "powershell").risks.front().category == "overwrite", "覆盖命令标记为高危");
    check(validator.validate("echo changed > note.txt", "cmd").risks.front().category == "overwrite", "重定向写入标记为高危");
    denied = false;
    try { validator.validate("dir & calc", "cmd"); } catch (const PermissionDenied&) { denied = true; }
    check(denied, "链式命令逐段检查并拒绝");
    denied = false;
    try { validator.validate("cmd /c dir", "cmd"); } catch (const PermissionDenied&) { denied = true; }
    check(denied, "嵌套 Shell 被拒绝");
    denied = false;
    try { validator.validate("python -c \"print(1)\"", "cmd"); } catch (const PermissionDenied&) { denied = true; }
    check(denied, "Python 内联代码被拒绝");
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

void test_agent_loop(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    fs::create_directories(workspace / L"folder");
    write_text_file(workspace / L"folder" / L"note.txt", "hello native agent");
    WorkspaceManager manager(config);
    SkillManager skills(config);
    FakeClient* raw = new FakeClient();
    raw->responses = {
        json{{"role", "assistant"}, {"content", nullptr}, {"tool_calls", json::array({json{
            {"id", "call-1"}, {"type", "function"}, {"function", {{"name", "read_file"}, {"arguments", "{\"path\":\"folder/note.txt\"}"}}
        }}})}},
        json{{"role", "assistant"}, {"content", "读取完成。"}}
    };
    std::unique_ptr<IApiClient> client(raw);
    Agent agent(config, std::move(client), manager, skills, [](const std::string&, const std::vector<Risk>&) { return false; });
    const std::string result = agent.run("读取 note.txt", 4);
    check(result == "读取完成。", "Agent 使用工具结果继续下一轮");
    check(raw->calls == 2, "Agent 发起两轮模型请求");
    check(agent.messages().size() == 5, "保留 system/user/assistant/tool 消息");
    check(agent.messages().at(3).at("content").get<std::string>().find("hello native agent") != std::string::npos, "工具消息包含文件内容");
    bool stopped = false;
    try { agent.run("继续", -1); } catch (const ConfigError&) { stopped = true; }
    check(stopped, "非正迭代上限被拒绝");
}

void test_declined_file_overwrite(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    WorkspaceManager manager(config);
    SkillManager skills(config);
    FakeClient client;
    const fs::path target = workspace / L"existing.txt";
    write_text_file(target, "original");
    Agent agent(config, std::make_unique<FakeClient>(), manager, skills, [](const std::string&, const std::vector<Risk>&) { return false; });
    const json result = json::parse(agent.call_tool("write_file", {{"path", "existing.txt"}, {"content", "changed"}}));
    check(result.value("type", "") == "cancelled", "拒绝覆盖时返回取消错误");
    check(read_text_file(target) == "original", "拒绝覆盖不修改原文件");
}

void test_command_executor(const fs::path& base, const fs::path& workspace) {
    AppConfig config = test_config(base, workspace);
    WorkspaceManager manager(config);
    SkillManager skills(config);
    Agent agent(config, std::make_unique<FakeClient>(), manager, skills, [](const std::string&, const std::vector<Risk>&) { return false; });
    const json declined = json::parse(agent.call_tool("run_command", {{"command", "echo forbidden > should-not-exist.txt"}, {"shell", "cmd"}}));
    check(declined.value("type", "") == "cancelled", "拒绝高危重定向时不启动命令");
    check(!fs::exists(workspace / L"should-not-exist.txt"), "拒绝高危重定向后文件不存在");
    const json cmd_result = json::parse(agent.call_tool("run_command", {{"command", "echo hello"}, {"shell", "cmd"}}));
    check(cmd_result.value("exit_code", -1) == 0, "CMD 命令执行成功");
    check(cmd_result.value("stdout", "").find("hello") != std::string::npos, "捕获 CMD stdout");
    const json powershell_result = json::parse(agent.call_tool("run_command", {{"command", "Write-Output hello"}, {"shell", "powershell"}}));
    check(powershell_result.value("exit_code", -1) == 0, "PowerShell 命令执行成功");
    check(powershell_result.value("stdout", "").find("hello") != std::string::npos, "捕获 PowerShell stdout");
}

} // namespace
} // namespace cmdagent

int main() {
    const cmdagent::fs::path base = cmdagent::temporary_directory();
    const cmdagent::fs::path workspace = base / L"workspace";
    cmdagent::fs::create_directories(workspace);
    cmdagent::run_test("config and model filter", [&] { cmdagent::test_config_and_model_filter(base, workspace); });
    cmdagent::run_test("workspace and safety", [&] { cmdagent::test_workspace_and_safety(base, workspace); });
    cmdagent::run_test("skills", [&] { cmdagent::test_skills(workspace); });
    cmdagent::run_test("agent loop", [&] { cmdagent::test_agent_loop(base, workspace); });
    cmdagent::run_test("declined file overwrite", [&] { cmdagent::test_declined_file_overwrite(base, workspace); });
    cmdagent::run_test("command executor", [&] { cmdagent::test_command_executor(base, workspace); });
    std::error_code ignored;
    cmdagent::fs::remove_all(base, ignored);
    if (cmdagent::failures != 0) {
        std::cerr << "测试失败数：" << cmdagent::failures << "\n";
        return 1;
    }
    std::cout << "全部原生测试通过。\n";
    return 0;
}

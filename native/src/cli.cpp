#include "cmdagent/cli.hpp"

#include <conio.h>
#include "cmdagent/agent.hpp"
#include "cmdagent/skills.hpp"

namespace cmdagent {
namespace {

void print(const std::string& text) { std::cout << text << std::flush; }
void print_error(const std::string& text) { std::cerr << text << std::flush; }
std::string input_line(const std::string& prompt) {
    print(prompt);
    std::string line;
    std::getline(std::cin, line);
    return trim(line);
}

struct Options {
    fs::path config_path = default_config_path();
    std::string command;
    std::vector<std::string> positional;
    bool version = false;
    bool no_bootstrap = false;
    bool force = false;
    bool select = false;
    bool non_interactive = false;
    int limit = 50;
    int max_iterations = 0;
    std::string workspace = ".";
    std::string base_url = "https://api.openai.com/v1";
    std::string model = "gpt-4o-mini";
    std::string api_key;
};

Options parse_options(const std::vector<std::string>& arguments) {
    Options options;
    auto next = [&](std::size_t& index, const char* name) -> std::string {
        if (index + 1 >= arguments.size()) throw ConfigError(std::string(name) + " 缺少参数值。");
        return arguments[++index];
    };
    std::size_t index = 0;
    while (index < arguments.size()) {
        const std::string& item = arguments[index];
        if (item == "--version") options.version = true;
        else if (item == "--no-bootstrap") options.no_bootstrap = true;
        else if (item == "--config") options.config_path = normalized_path(fs::path(wide_from_utf8(next(index, "--config"))));
        else if (item == "init" || item == "run" || item == "models" || item == "skills" || item == "check" || item == "window") {
            if (options.command.empty()) options.command = item;
            else options.positional.push_back(item);
        } else if (item == "--force") options.force = true;
        else if (item == "--select") options.select = true;
        else if (item == "--non-interactive") options.non_interactive = true;
        else if (item == "--workspace") options.workspace = next(index, "--workspace");
        else if (item == "--base-url") options.base_url = next(index, "--base-url");
        else if (item == "--model") options.model = next(index, "--model");
        else if (item == "--api-key") options.api_key = next(index, "--api-key");
        else if (item == "--limit") options.limit = std::stoi(next(index, "--limit"));
        else if (item == "--max-iterations") options.max_iterations = std::stoi(next(index, "--max-iterations"));
        else options.positional.push_back(item);
        ++index;
    }
    return options;
}

fs::path discover_skill_path(const fs::path& workspace) {
    fs::path executable_directory = current_executable_path().parent_path();
    fs::path candidate = executable_directory / L"skills";
    if (fs::is_directory(candidate)) return candidate;
    for (int depth = 1; depth <= 3; ++depth) {
        fs::path parent = executable_directory;
        for (int step = 0; step < depth; ++step) parent = parent.parent_path();
        candidate = parent / L"skills";
        if (fs::is_directory(candidate)) return candidate;
    }
    candidate = workspace / L"skills";
    if (fs::is_directory(candidate)) return candidate;
    return executable_directory / L"skills";
}

AppConfig load_or_create_config(const fs::path& path) {
    if (fs::is_regular_file(path)) return load_config(path);
    const fs::path workspace = normalized_path(fs::current_path());
    const fs::path skills = discover_skill_path(workspace);
    AppConfig config = create_default_config(path, workspace, skills);
    print("已自动创建原生客户端配置：" + path_text(config.path) + "\n主工作区：" + path_text(workspace) + "\n");
    return config;
}

void print_skills(AppConfig& config) {
    SkillManager manager(config);
    if (manager.skills().empty()) print("未加载到 Skill。\n");
    for (const Skill& skill : manager.skills()) {
        print("- " + skill.name + ": " + skill.description + "\n  " + path_text(skill.path) + "\n");
    }
    for (const std::string& warning : manager.warnings()) print_error("警告：" + warning + "\n");
    print("共 " + std::to_string(manager.skills().size()) + " 个 Skill。\n");
}

void print_check(AppConfig& config) {
    WorkspaceManager workspace(config);
    SkillManager skills(config);
    std::string key_source = "未配置";
    if (environment_value(config.api.api_key_env) && !trim(*environment_value(config.api.api_key_env)).empty()) key_source = "环境变量 " + config.api.api_key_env;
    else if (!config.api.api_key.empty()) key_source = "配置文件";
    print("配置文件：" + path_text(config.path) + "\nBase URL：" + config.api.base_url + "\n模型：" + config.api.model + "\nAPI Key：" + key_source + "\n");
    print("默认 Shell：" + config.commands.default_shell + "\n最大迭代：" + std::to_string(config.agent.max_iterations) + "\n工作区：\n" + workspace.describe() + "\n");
    print("允许命令数：" + std::to_string(config.commands.allowed_executables.size()) + "\nSkill 数：" + std::to_string(skills.skills().size()) + "\n");
    for (const std::string& warning : skills.warnings()) print("Skill 警告：" + warning + "\n");
    print("配置检查通过；未发起网络请求。\n");
}

void print_models(AppConfig& config, const std::string& query, int limit, bool select) {
    OpenAIClient client(config.api);
    const std::vector<ModelInfo> models = client.search_models(query, limit);
    if (models.empty()) {
        print("未找到匹配模型：" + (query.empty() ? "(全部)" : query) + "\n");
        return;
    }
    print("供应商模型（" + std::to_string(models.size()) + " 条结果，当前模型：" + config.api.model + "）：\n");
    for (std::size_t index = 0; index < models.size(); ++index) {
        const std::string number = index + 1 < 10 ? "  " + std::to_string(index + 1) : index + 1 < 100 ? " " + std::to_string(index + 1) : std::to_string(index + 1);
        print(number + ". " + models[index].id + (models[index].owned_by.empty() ? "" : "  [" + models[index].owned_by + "]") + "\n");
    }
    if (!select) return;
    const std::string answer = input_line("输入序号保存为当前模型（留空取消）：");
    if (answer.empty()) {
        print("已取消，配置未修改。\n");
        return;
    }
    int selected = 0;
    try {
        selected = std::stoi(answer);
    } catch (...) {
        throw ConfigError("无效的模型序号。");
    }
    if (selected < 1 || static_cast<std::size_t>(selected) > models.size()) throw ConfigError("无效的模型序号。");
    config.set_model(models[static_cast<std::size_t>(selected) - 1].id);
    config.save();
    print("已保存当前模型：" + models[static_cast<std::size_t>(selected) - 1].id + "\n");
}

Confirmer console_confirmer(AppConfig& config, bool non_interactive) {
    return [&config, non_interactive](const std::string& description, const std::vector<Risk>& risks) {
        print("\n================================================================\n需要用户确认的操作\n" + description + "\n");
        if (!risks.empty()) {
            print("风险：\n");
            for (const Risk& risk : risks) print("- [" + risk.category + "] " + risk.title + "：" + risk.detail + "\n");
        } else {
            print("策略 confirm_all_commands 已启用，该普通命令也需要确认。\n");
        }
        if (non_interactive) {
            print("非交互模式：已自动拒绝。\n");
            return false;
        }
        const std::string answer = input_line("输入 " + config.safety.confirmation_text + " 继续，其他输入拒绝：");
        return iequals(answer, config.safety.confirmation_text);
    };
}

void print_agent_event(const std::string& event, const json& data) {
    if (event == "iteration") {
        print("\n[Agent 第 " + std::to_string(data.at("current").get<int>()) + "/" + std::to_string(data.at("maximum").get<int>()) + " 轮]\n");
    } else if (event == "assistant_comment") {
        print("[模型说明] " + data.at("content").get<std::string>() + "\n");
    } else if (event == "tool_call") {
        std::string arguments = data.at("arguments").is_string() ? data.at("arguments").get<std::string>() : dump_json(data.at("arguments"));
        if (arguments.size() > 800) arguments = arguments.substr(0, 800) + "...[参数截断]";
        print("[调用工具] " + data.at("name").get<std::string>() + " " + arguments + "\n");
    } else if (event == "tool_result") {
        std::string result = data.at("result").is_string() ? data.at("result").get<std::string>() : dump_json(data.at("result"));
        std::string output;
        try {
            const json payload = json::parse(result);
            if (payload.contains("exit_code")) {
                output = "[命令结果] exit_code=" + std::to_string(payload.at("exit_code").get<int>()) + ", timed_out=" + (payload.value("timed_out", false) ? "true" : "false") + "\n";
                output += payload.value("stdout", "");
                if (output.empty()) output = payload.value("stderr", "");
            } else if (payload.contains("error")) {
                output = payload.value("type", "tool_error") + ": " + payload.at("error").get<std::string>() + "\n";
            } else {
                output = result;
            }
        } catch (...) {
            output = result;
        }
        if (output.size() > 1500) output = output.substr(0, 1500) + "...[显示截断]";
        if (!output.empty()) print(output + "\n");
    } else if (event == "stopped") {
        print("[停止] " + data.at("reason").get<std::string>() + "\n");
    }
}

void interactive_setup(AppConfig& config) {
    print("首次运行快速设置（直接回车保留当前值）\n");
    const std::string base_url = input_line("API Base URL [" + config.api.base_url + "]：");
    const std::string api_key = input_line("API Key（输入可见；留空继续使用环境变量）：");
    const std::string model = input_line("模型 [" + config.api.model + "]：");
    if (!base_url.empty()) config.api.base_url = base_url;
    if (!api_key.empty()) config.api.api_key = api_key;
    if (!model.empty()) config.set_model(model);
    if (!base_url.empty()) config.data["api"]["base_url"] = base_url;
    if (!api_key.empty()) config.data["api"]["api_key"] = api_key;
    config.save();
    print("配置已保存：" + path_text(config.path) + "\n");
}

const char* repl_help() {
    return "可用命令：\n  /help              显示帮助\n  /setup             快速设置 API 地址、Key 和模型\n"
        "  /reset             清空对话历史\n  /skills            列出 Skill\n  /reload            重新扫描 SKILL.md\n"
        "  /models [关键词]    搜索供应商模型\n  /model             查看当前模型\n  /model <模型ID>     保存当前模型\n"
        "  /window            在独立 PowerShell 窗口中启动另一个 CMDAgent\n  /exit              退出\n";
}

int repl(AppConfig& config) {
    SkillManager skills(config);
    WorkspaceManager workspace(config);
    auto client = std::make_unique<OpenAIClient>(config.api);
    Agent agent(config, std::move(client), workspace, skills, console_confirmer(config, false), print_agent_event);
    print("CMDAgent Native 0.1.0 | 模型：" + config.api.model + " | Skill：" + std::to_string(skills.skills().size()) + "\n");
    if (config.api.resolved_api_key().empty()) print("提示：尚未配置 API Key。输入 /setup 完成快速设置，或设置 CMDAGENT_API_KEY。\n");
    print("输入任务开始；/help 查看命令，/exit 退出。\n");
    while (true) {
        const std::string user_input = input_line("\nCMDAgent> ");
        if (user_input.empty()) continue;
        try {
            if (user_input == "/exit" || user_input == "/quit") break;
            if (user_input == "/help") print(repl_help());
            else if (user_input == "/reset") { agent.reset(); print("对话历史已清空，Skill 上下文已保留。\n"); }
            else if (user_input == "/skills") print_skills(config);
            else if (user_input == "/reload") { agent.reload_skills(); print("已重新加载 Skill 能力上下文。\n"); }
            else if (user_input == "/setup") { interactive_setup(config); agent.reload_skills(); }
            else if (user_input == "/window") launch_client_in_new_shell(current_executable_path(), config.path, WorkspaceManager(config).primary_root().path, true);
            else if (user_input == "/model") print(config.api.model + "\n");
            else if (user_input.starts_with("/model ")) { const std::string model = trim(user_input.substr(7)); config.set_model(model); config.save(); print("已保存当前模型：" + model + "\n"); }
            else if (user_input == "/models" || user_input.starts_with("/models ")) {
                const std::string query = user_input.starts_with("/models ") ? trim(user_input.substr(8)) : "";
                OpenAIClient client(config.api);
                for (const ModelInfo& model : client.search_models(query, 30)) print("- " + model.id + (model.owned_by.empty() ? "" : " [" + model.owned_by + "]") + "\n");
                print("使用 /model <完整模型ID> 保存选择。\n");
            } else if (user_input.starts_with("/")) print("未知命令；输入 /help 查看可用命令。\n");
            else print("\n" + agent.run(user_input) + "\n");
        } catch (const AgentError& error) {
            print_error(std::string("错误：") + error.what() + "\n");
        } catch (const std::exception& error) {
            print_error(std::string("错误：") + error.what() + "\n");
        }
    }
    return 0;
}

int run_command(const Options& options) {
    AppConfig config = load_config(options.config_path);
    SkillManager skills(config);
    std::string task;
    for (std::size_t index = 0; index < options.positional.size(); ++index) {
        if (index) task.push_back(' ');
        task += options.positional[index];
    }
    auto client = std::make_unique<OpenAIClient>(config.api);
    WorkspaceManager workspace(config);
    Agent agent(config, std::move(client), workspace, skills, console_confirmer(config, options.non_interactive), print_agent_event);
    print("\n" + agent.run(task, options.max_iterations) + "\n");
    return 0;
}

int init_command(const Options& options) {
    const fs::path workspace = normalized_path(fs::path(wide_from_utf8(options.workspace)));
    if (!fs::is_directory(workspace)) throw ConfigError("工作区不存在或不是目录：" + path_text(workspace));
    if (fs::is_regular_file(options.config_path) && !options.force) {
        print("配置文件已存在：" + path_text(options.config_path) + "\n");
        const std::string answer = input_line("输入 YES 覆盖配置，其他输入取消：");
        if (!iequals(answer, "YES")) {
            print("已取消。\n");
            return 1;
        }
    }
    json data = default_config_data(workspace, workspace / L"skills");
    data["api"]["base_url"] = options.base_url;
    data["api"]["model"] = options.model;
    data["api"]["api_key"] = options.api_key;
    AppConfig config = AppConfig::from_json(options.config_path, data);
    config.save();
    print("已创建配置：" + path_text(config.path) + "\n主工作区：" + path_text(workspace) + "\n");
    print("请设置 CMDAGENT_API_KEY，或使用 models 命令搜索供应商模型，例如：\n");
    print("  CMDAgent.exe --config \"" + path_text(config.path) + "\" models gpt --select\n");
    return 0;
}

} // namespace

int run_cli(const std::vector<std::string>& arguments) {
    const Options options = parse_options(arguments);
    if (options.version) {
        print("CMDAgent Native 0.1.0\n");
        return 0;
    }
    if (options.command == "init") return init_command(options);
    AppConfig config = load_or_create_config(options.config_path);
    if (options.command == "models") {
        const std::string query = options.positional.empty() ? "" : options.positional.front();
        print_models(config, query, options.limit, options.select);
        return 0;
    }
    if (options.command == "skills") { print_skills(config); return 0; }
    if (options.command == "check") { print_check(config); return 0; }
    if (options.command == "window") { launch_client_in_new_shell(current_executable_path(), config.path, WorkspaceManager(config).primary_root().path, true); return 0; }
    if (options.command == "run") return run_command(options);
    return repl(config);
}

} // namespace cmdagent

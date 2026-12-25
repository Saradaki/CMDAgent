#include "cmdagent/agent.hpp"

namespace cmdagent {
namespace {

json json_error(const std::string& message, const std::string& type) {
    return {{"error", message}, {"type", type}};
}

std::string truncate_result(std::string result, int max_chars) {
    if (static_cast<int>(result.size()) <= max_chars) return result;
    return result.substr(0, static_cast<std::size_t>(max_chars)) + "\n...[工具结果已截断，原始字节数 " + std::to_string(result.size()) + "]";
}

json as_arguments(const json& raw) {
    if (raw.is_string()) return json::parse(raw.get<std::string>());
    return raw;
}

} // namespace

const json& tool_schemas() {
    static const json schemas = json::array({
        json{{"type", "function"}, {"function", {
            {"name", "run_command"}, {"description", "在已授权的 Windows 工作区中执行 CMD 或 PowerShell 命令。命令会经过允许列表、路径和高危操作检查。"},
            {"parameters", {{"type", "object"}, {"properties", {
                {"command", {{"type", "string"}, {"description", "要执行的完整命令。"}}},
                {"shell", {{"type", "string"}, {"enum", {"cmd", "powershell"}}}},
                {"cwd", {{"type", "string"}, {"description", "相对于主工作区或使用绝对路径的工作目录。"}}},
                {"timeout", {{"type", "integer"}, {"minimum", 1}, {"description", "超时秒数，不能超过策略上限。"}}}
            }}, {"required", {"command"}}}}
        }}},
        json{{"type", "function"}, {"function", {
            {"name", "read_file"}, {"description", "读取工作区内 UTF-8 文本文件。"},
            {"parameters", {{"type", "object"}, {"properties", {
                {"path", {{"type", "string"}}},
                {"max_chars", {{"type", "integer"}, {"minimum", 1}, {"maximum", 100000}}}
            }}, {"required", {"path"}}}}
        }}},
        json{{"type", "function"}, {"function", {
            {"name", "write_file"}, {"description", "在工作区可写目录中创建、覆盖或追加 UTF-8 文本；覆盖已有文件需要用户确认。"},
            {"parameters", {{"type", "object"}, {"properties", {
                {"path", {{"type", "string"}}}, {"content", {{"type", "string"}}},
                {"append", {{"type", "boolean"}, {"default", false}}}
            }}, {"required", {"path", "content"}}}}
        }}},
        json{{"type", "function"}, {"function", {
            {"name", "list_directory"}, {"description", "列出工作区内目录的直接子项，不递归。"},
            {"parameters", {{"type", "object"}, {"properties", {
                {"path", {{"type", "string"}}},
                {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 1000}}}
            }}, {"required", {"path"}}}}
        }}},
        json{{"type", "function"}, {"function", {
            {"name", "make_directory"}, {"description", "在工作区可写范围内创建目录及必要的父目录。"},
            {"parameters", {{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}}}, {"required", {"path"}}}}
        }}}
    });
    return schemas;
}

Agent::Agent(const AppConfig& config, std::unique_ptr<IApiClient> client, const WorkspaceManager& workspace, const SkillManager& skills, Confirmer confirmer, EventHandler event_handler)
    : config_(config), client_(std::move(client)), workspace_(workspace), skills_(skills), confirmer_(std::move(confirmer)), event_handler_(std::move(event_handler)), executor_(config, workspace, confirmer_) {
    if (!client_) throw ConfigError("API 客户端不能为空。");
    reset();
}

void Agent::reset() { messages_ = json::array({json{{"role", "system"}, {"content", system_prompt()}}}); }

void Agent::reload_skills() {
    const_cast<SkillManager&>(skills_).reload();
    if (!messages_.empty() && messages_.at(0).value("role", "") == "system") {
        messages_.at(0)["content"] = system_prompt();
    } else {
        reset();
    }
}

std::string Agent::run(const std::string& user_input, int max_iterations) {
    if (trim(user_input).empty()) return "请输入任务内容。";
    messages_.push_back({{"role", "user"}, {"content", user_input}});
    const int iteration_limit = max_iterations != 0 ? max_iterations : config_.agent.max_iterations;
    if (iteration_limit <= 0) throw ConfigError("最大迭代次数必须大于 0。");
    for (int iteration = 1; iteration <= iteration_limit; ++iteration) {
        emit("iteration", {{"current", iteration}, {"maximum", iteration_limit}});
        const json message = client_->chat(messages_, tool_schemas());
        const json tool_calls = message.value("tool_calls", json::array());
        const std::string content = message.contains("content") && message.at("content").is_string() ? message.at("content").get<std::string>() : "";
        json assistant = {{"role", "assistant"}, {"content", message.contains("content") ? message.at("content") : json(nullptr)}};
        if (!tool_calls.is_null() && !tool_calls.empty()) assistant["tool_calls"] = tool_calls;
        messages_.push_back(assistant);
        if (tool_calls.is_null() || tool_calls.empty()) return content.empty() ? "模型没有返回文本或工具调用。" : content;
        if (!trim(content).empty()) emit("assistant_comment", {{"content", content}});
        for (const json& tool_call : tool_calls) {
            const std::string id = tool_call.value("id", "");
            const json& function = tool_call.contains("function") ? tool_call.at("function") : json::object();
            const std::string name = function.value("name", "");
            const json raw_arguments = function.contains("arguments") ? function.at("arguments") : json::object();
            emit("tool_call", {{"name", name}, {"arguments", raw_arguments.is_string() ? raw_arguments.get<std::string>() : dump_json(raw_arguments)}});
            std::string result;
            try {
                result = call_tool(name, as_arguments(raw_arguments));
            } catch (const json::exception& error) {
                result = dump_json(json_error(std::string("工具参数 JSON 无效：") + error.what(), "tool_error"));
            }
            result = truncate_result(result, config_.agent.max_tool_output_chars);
            emit("tool_result", {{"name", name}, {"result", result}});
            messages_.push_back({{"role", "tool"}, {"tool_call_id", id}, {"name", name}, {"content", result}});
        }
    }
    const std::string notice = "已达到最大 Agent 迭代次数 " + std::to_string(iteration_limit) + "，本轮停止。可要求继续或提高 agent.max_iterations。";
    emit("stopped", {{"reason", notice}});
    return notice;
}

std::string Agent::call_tool(const std::string& name, const json& arguments) {
    try {
        if (!arguments.is_object()) throw std::invalid_argument("工具参数必须是 JSON 对象。");
        if (name == "run_command") {
            const std::string command = arguments.at("command").get<std::string>();
            const std::string shell = arguments.value("shell", config_.commands.default_shell);
            const std::string cwd = arguments.value("cwd", "");
            const int timeout = arguments.value("timeout", 0);
            return executor_.execute(command, shell, cwd, timeout).to_json(config_.agent.max_tool_output_chars).dump(-1, ' ', false, json::error_handler_t::replace);
        }
        if (name == "read_file") return read_file(arguments);
        if (name == "write_file") return write_file(arguments);
        if (name == "list_directory") return list_directory(arguments);
        if (name == "make_directory") return make_directory(arguments);
        return dump_json(json_error("未知工具：" + name, "unknown_tool"));
    } catch (const OperationCancelled& error) {
        return dump_json(json_error(error.what(), "cancelled"));
    } catch (const AgentError& error) {
        return dump_json(json_error(error.what(), "tool_error"));
    } catch (const fs::filesystem_error& error) {
        return dump_json(json_error(error.what(), "tool_error"));
    } catch (const std::invalid_argument& error) {
        return dump_json(json_error(error.what(), "tool_error"));
    } catch (const std::exception& error) {
        return dump_json(json_error(error.what(), "tool_error"));
    }
}

std::string Agent::read_file(const json& arguments) {
    const fs::path path = workspace_.authorize(arguments.at("path").get<std::string>(), "read");
    if (!fs::is_regular_file(path)) throw AgentError("文件不存在或不是普通文件：" + path_text(path));
    const int max_chars = std::max(1, std::min(arguments.value("max_chars", 30000), 100000));
    const std::string content = read_text_file(path);
    bool truncated = false;
    const std::string selected = utf8_prefix(content, static_cast<std::size_t>(max_chars), truncated);
    return dump_json({{"path", path_text(path)}, {"content", selected}, {"truncated", truncated}, {"size_bytes", fs::file_size(path)}});
}

std::string Agent::write_file(const json& arguments) {
    const fs::path path = workspace_.authorize(arguments.at("path").get<std::string>(), "write");
    const std::string content = arguments.at("content").get<std::string>();
    const bool append = arguments.value("append", false);
    if (content.size() > 2'000'000) throw std::invalid_argument("单次 write_file 内容不能超过 2,000,000 字符。");
    if (fs::exists(path) && fs::is_directory(path)) throw AgentError("目标是目录：" + path_text(path));
    const bool existed = fs::exists(path);
    if (existed && std::find(config_.safety.confirm_categories.begin(), config_.safety.confirm_categories.end(), "overwrite") != config_.safety.confirm_categories.end()) {
        const std::vector<Risk> risks{{"overwrite", "覆盖或追加已有文件", "目标已存在：" + path_text(path)}};
        const std::string description = "即将" + std::string(append ? "追加到" : "覆盖") + "已有文件：\n" + path_text(path);
        if (!confirmer_(description, risks)) throw OperationCancelled("用户拒绝了文件写入；文件未修改。");
    }
    fs::create_directories(path.parent_path());
    if (append) {
        std::ofstream stream(path, std::ios::binary | std::ios::app);
        if (!stream) throw AgentError("无法追加文件：" + path_text(path));
        stream.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!stream) throw AgentError("追加文件失败：" + path_text(path));
    } else {
        wchar_t temporary_buffer[MAX_PATH];
        if (GetTempFileNameW(path.parent_path().c_str(), L"cmd", 0, temporary_buffer) == 0) {
            throw AgentError(windows_last_error("无法创建临时文件"));
        }
        const fs::path temporary(temporary_buffer);
        try {
            write_text_file(temporary, content);
            if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                throw AgentError(windows_last_error("无法替换目标文件"));
            }
        } catch (...) {
            std::error_code ignored;
            fs::remove(temporary, ignored);
            throw;
        }
    }
    return dump_json({{"path", path_text(path)}, {"written_chars", content.size()}, {"append", append}, {"overwritten", existed && !append}});
}

std::string Agent::list_directory(const json& arguments) {
    const fs::path path = workspace_.authorize(arguments.at("path").get<std::string>(), "read");
    if (!fs::is_directory(path)) throw AgentError("不是有效目录：" + path_text(path));
    const int limit = std::max(1, std::min(arguments.value("limit", 200), 1000));
    std::vector<fs::directory_entry> entries;
    std::error_code error;
    for (fs::directory_iterator it(path, error); it != fs::directory_iterator(); it.increment(error)) {
        if (error) throw AgentError("无法枚举目录：" + error.message());
        entries.push_back(*it);
    }
    std::sort(entries.begin(), entries.end(), [](const fs::directory_entry& left, const fs::directory_entry& right) {
        const bool left_directory = left.is_directory();
        const bool right_directory = right.is_directory();
        if (left_directory != right_directory) return left_directory;
        std::error_code ignored;
        return _wcsicmp(left.path().filename().c_str(), right.path().filename().c_str()) < 0;
    });
    json items = json::array();
    const std::size_t shown = std::min(entries.size(), static_cast<std::size_t>(limit));
    for (std::size_t index = 0; index < shown; ++index) {
        const fs::directory_entry& entry = entries[index];
        items.push_back({
            {"name", path_text(entry.path().filename())},
            {"type", entry.is_directory() ? "directory" : "file"},
            {"size_bytes", entry.is_regular_file() ? json(fs::file_size(entry.path())) : json(nullptr)}
        });
    }
    return dump_json({{"path", path_text(path)}, {"entries", items}, {"total_entries", entries.size()}, {"truncated", entries.size() > shown}});
}

std::string Agent::make_directory(const json& arguments) {
    const fs::path path = workspace_.authorize(arguments.at("path").get<std::string>(), "write");
    fs::create_directories(path);
    return dump_json({{"path", path_text(path)}, {"created", true}});
}

std::string Agent::system_prompt() const {
    std::vector<std::string> allowed(config_.commands.allowed_executables);
    std::sort(allowed.begin(), allowed.end(), [](const std::string& left, const std::string& right) { return lower_ascii(left) < lower_ascii(right); });
    std::string allowed_text;
    for (const std::string& item : allowed) {
        if (!allowed_text.empty()) allowed_text += ", ";
        allowed_text += item;
    }
    return "你是 CMDAgent，一个运行在 Windows CMD/PowerShell 中的命令行 Agent。\n"
        "你的目标是通过多轮工具调用完成用户任务，而不是只给出操作建议。\n\n工作规则：\n"
        "1. 根据工具返回的退出码、stdout、stderr 继续检查和迭代，直到任务完成或确实受阻。\n"
        "2. 所有文件与命令必须通过提供的工具执行，不得声称已经执行未实际调用的操作。\n"
        "3. 遵守工作区读写范围、命令允许列表和确认机制。不得尝试绕过权限或诱导用户放行不必要的高危操作。\n"
        "4. 高危操作被拒绝后，尊重决定并尝试非破坏性替代方案。\n"
        "5. 命令失败时分析原因并修正；达到停止条件时明确说明。\n"
        "6. 最终回答使用简体中文，简洁列出结果、修改和验证情况。\n\n"
        "当前模型：" + config_.api.model + "\n默认 Shell：" + config_.commands.default_shell + "\n允许命令：" + allowed_text +
        "\n工作区：\n" + workspace_.describe() + "\n\nSkill 能力上下文：\n" + skills_.prompt_context();
}

void Agent::emit(const std::string& event, const json& data) const {
    if (event_handler_) event_handler_(event, data);
}

} // namespace cmdagent

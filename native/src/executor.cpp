#include "cmdagent/executor.hpp"

#include <cwctype>

namespace cmdagent {
namespace {

struct HandleDeleter {
    void operator()(void* handle) const { if (handle) CloseHandle(handle); }
};
using UniqueHandle = std::unique_ptr<void, HandleDeleter>;

struct Pipe {
    UniqueHandle read;
    UniqueHandle write;
};

Pipe make_pipe() {
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE read_handle = nullptr;
    HANDLE write_handle = nullptr;
    if (!CreatePipe(&read_handle, &write_handle, &security, 0)) {
        throw AgentError(windows_last_error("无法创建输出管道"));
    }
    Pipe pipe{UniqueHandle(read_handle), UniqueHandle(write_handle)};
    SetHandleInformation(pipe.read.get(), HANDLE_FLAG_INHERIT, 0);
    return pipe;
}

void read_pipe(HANDLE handle, std::string& output) {
    char buffer[8192];
    DWORD read = 0;
    while (ReadFile(handle, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
        output.append(buffer, read);
    }
}

std::wstring quote_windows_argument(const std::wstring& value) {
    if (value.find_first_of(L" \t\"") == std::wstring::npos && !value.empty()) return value;
    std::wstring result = L"\"";
    std::size_t backslashes = 0;
    for (wchar_t c : value) {
        if (c == L'\\') { ++backslashes; continue; }
        if (c == L'"') {
            result.append(backslashes + 1, L'\\');
            backslashes = 0;
        } else if (backslashes > 0) {
            result.append(backslashes, L'\\');
            backslashes = 0;
        }
        result.push_back(c);
    }
    if (backslashes > 0) result.append(backslashes, L'\\');
    result.push_back(L'"');
    return result;
}

std::string base64_encode(std::string_view bytes) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    result.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t index = 0; index < bytes.size(); index += 3) {
        const unsigned value = (static_cast<unsigned char>(bytes[index]) << 16) |
            (index + 1 < bytes.size() ? static_cast<unsigned char>(bytes[index + 1]) << 8 : 0) |
            (index + 2 < bytes.size() ? static_cast<unsigned char>(bytes[index + 2]) : 0);
        result.push_back(alphabet[(value >> 18) & 63]);
        result.push_back(alphabet[(value >> 12) & 63]);
        result.push_back(index + 1 < bytes.size() ? alphabet[(value >> 6) & 63] : '=');
        result.push_back(index + 2 < bytes.size() ? alphabet[value & 63] : '=');
    }
    return result;
}

std::string utf16le_base64(const std::wstring& value) {
    std::string bytes;
    bytes.reserve(value.size() * 2);
    for (wchar_t c : value) {
        const unsigned short unit = static_cast<unsigned short>(c);
        bytes.push_back(static_cast<char>(unit & 0xff));
        bytes.push_back(static_cast<char>((unit >> 8) & 0xff));
    }
    return base64_encode(bytes);
}

std::wstring powershell_executable() {
    wchar_t windows_dir[MAX_PATH] = {};
    const UINT length = GetWindowsDirectoryW(windows_dir, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
        const fs::path candidate = fs::path(windows_dir) / L"System32" / L"WindowsPowerShell" / L"v1.0" / L"powershell.exe";
        std::error_code error;
        if (fs::is_regular_file(candidate, error)) return candidate.wstring();
    }
    return L"powershell.exe";
}

std::wstring command_line_for(const std::string& shell, const std::string& command) {
    const wchar_t* comspec = _wgetenv(L"COMSPEC");
    std::wstring cmd_path = comspec && *comspec ? comspec : L"cmd.exe";
    if (shell == "cmd") {
        return quote_windows_argument(cmd_path) + L" /d /s /c \"" + wide_from_utf8(command) + L"\"";
    }
    return quote_windows_argument(powershell_executable()) + L" -NoLogo -NoProfile -NonInteractive -EncodedCommand " +
        wide_from_utf8(utf16le_base64(wide_from_utf8(command)));
}

std::wstring build_environment(const CommandPolicy& policy, const fs::path& workspace) {
    std::map<std::wstring, std::wstring> variables;
    LPWCH block = GetEnvironmentStringsW();
    if (block) {
        const wchar_t* cursor = block;
        while (*cursor) {
            const std::wstring item(cursor);
            const std::size_t separator = item.find(L'=');
            if (separator != std::wstring::npos && separator > 0) {
                std::wstring key = item.substr(0, separator);
                std::transform(key.begin(), key.end(), key.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
                variables[key] = item.substr(separator + 1);
            }
            cursor += item.size() + 1;
        }
        FreeEnvironmentStringsW(block);
    }
    for (const auto& [key, value] : policy.environment) {
        std::wstring lower = wide_from_utf8(key);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
        variables[lower] = wide_from_utf8(value);
    }
    // 软件自带 Python：把 <软件目录>\Python 与 Scripts 放到 PATH 最前面，模型执行 `python` 时优先使用内置版本；
    // 同时提供 CMDAGENT_PYTHON 绝对路径，避免 PATH 被用户环境改乱或系统 PATH 损坏导致找不到解释器。
    if (bundled_python_available()) {
        const fs::path python_dir = bundled_python_directory();
        const fs::path scripts_dir = python_dir / L"Scripts";
        std::wstring prefix = L"\"" + python_dir.wstring() + L"\";\"" + scripts_dir.wstring() + L"\"";
        auto lowercase_wide = [](std::wstring value) {
            std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            return value;
        };
        std::wstring python_dir_lower = lowercase_wide(python_dir.wstring());
        auto existing = variables.find(L"path");
        if (existing != variables.end() && !existing->second.empty()) {
            // 只有内置 Python 目录已经位于 PATH 最前面时才不重复添加；位于 PATH 其他位置时仍前置，确保优先使用内置解释器。
            const std::wstring existing_lower = lowercase_wide(existing->second);
            const bool already_first = existing_lower.starts_with(python_dir_lower + L";") || existing_lower.starts_with(python_dir_lower + L"\\") ||
                existing_lower.starts_with(L"\"" + python_dir_lower + L"\";");
            if (!already_first) existing->second = prefix + L";" + existing->second;
        } else {
            variables[L"path"] = prefix;
        }
        variables[L"cmdagent_python"] = bundled_python_executable().wstring();
        variables.emplace(L"pythonutf8", L"1");
        variables.emplace(L"pythonioencoding", L"utf-8");
    }
    // 兼容 PowerShell 7 的 PSModulePath 可能被旧环境破坏；保留原值即可，仅补齐缺失的 SystemRoot/ComSpec。
    if (!variables.contains(L"systemroot")) {
        wchar_t buffer[MAX_PATH] = {};
        const UINT length = GetWindowsDirectoryW(buffer, MAX_PATH);
        if (length > 0 && length < MAX_PATH) variables[L"systemroot"] = std::wstring(buffer, length);
    }
    if (!variables.contains(L"comspec") && variables.contains(L"systemroot")) {
        variables[L"comspec"] = variables[L"systemroot"] + L"\\System32\\cmd.exe";
    }
    variables[L"cmdagent_workspace"] = workspace.wstring();
    std::wstring result;
    for (const auto& [key, value] : variables) {
        result += key;
        result.push_back(L'=');
        result += value;
        result.push_back(L'\0');
    }
    result.push_back(L'\0');
    return result;
}

void terminate_job(HANDLE job) { if (job) TerminateJobObject(job, 1); }

} // namespace

json ExecutionResult::to_json(int max_output_chars) const {
    bool stdout_truncated = false;
    bool stderr_truncated = false;
    const std::string output = truncate_text(stdout_text, static_cast<std::size_t>(max_output_chars), stdout_truncated);
    const std::string errors = truncate_text(stderr_text, static_cast<std::size_t>(max_output_chars), stderr_truncated);
    return json{
        {"command", command}, {"shell", shell}, {"cwd", cwd}, {"exit_code", exit_code},
        {"timed_out", timed_out}, {"duration_seconds", duration_seconds}, {"stdout", output},
        {"stderr", errors}, {"stdout_truncated", stdout_truncated}, {"stderr_truncated", stderr_truncated}
    };
}

CommandExecutor::CommandExecutor(AppConfig& config, WorkspaceManager& workspace, PermissionManager& permissions)
    : config_(config), workspace_(workspace), permissions_(permissions), validator_(config.commands, workspace, permissions) {}

ExecutionResult CommandExecutor::execute(const std::string& command, std::string shell, const std::string& cwd, int timeout, bool skip_approval) const {
    shell = lower_ascii(trim(shell.empty() ? config_.commands.default_shell : shell));
    if (shell != "cmd" && shell != "powershell") throw PermissionDenied("不支持的 Shell：" + shell);
    const fs::path working_directory = permissions_.authorize_path(workspace_, cwd.empty() ? "." : cwd, "read");
    if (!fs::is_directory(working_directory)) throw PermissionDenied("命令工作目录不是有效目录：" + path_text(working_directory));

    if (!skip_approval && !permissions_.is_full()) {
        const ValidationResult validation = validator_.validate(command, shell, working_directory);
        std::vector<Risk> pending_risks;
        for (const Risk& risk : validation.risks) {
            // 常规文件写入/重定向（Set-Content、Out-File、>、copy、move 等）不单独二次确认；
            // 目标路径仍由 validate_paths 做工作区边界与读写权限检查，越界或动态路径会单独生成 path/dynamic_path 问题。
            if (risk.routine) continue;
            if (std::find(config_.safety.confirm_categories.begin(), config_.safety.confirm_categories.end(), risk.category) != config_.safety.confirm_categories.end()) {
                pending_risks.push_back(risk);
            }
        }
        const bool confirm_all = config_.commands.confirm_all_commands && validation.has_unruled_segments;
        if (!validation.issues.empty() || !pending_risks.empty() || confirm_all) {
            PermissionRequest request;
            request.kind = "command";
            request.title = "执行命令";
            request.detail = "[" + shell + "] " + command + "\n工作目录：" + path_text(working_directory);
            bool command_level = confirm_all || !pending_risks.empty();
            for (const ValidationIssue& issue : validation.issues) {
                request.reasons.push_back(issue.message);
                if (issue.kind != "path") command_level = true;
            }
            if (confirm_all) request.reasons.push_back("策略 confirm_all_commands 要求所有命令都需确认");
            request.risks = pending_risks;
            std::vector<std::string> rules;
            std::vector<std::string> labels;
            if (command_level && !validation.primary_executable.empty()) {
                rules.push_back("cmd:" + validation.primary_executable);
                labels.push_back("以 " + validation.primary_executable + " 开头的命令");
            }
            for (const ValidationIssue& issue : validation.issues) {
                if (issue.kind != "path" || issue.rule_dir.empty()) continue;
                const std::string rule = "path:" + issue.access + ":" + issue.rule_dir;
                if (std::find(rules.begin(), rules.end(), rule) != rules.end()) continue;
                rules.push_back(rule);
                labels.push_back((issue.access == "write" ? "写入 " : "读取 ") + issue.rule_dir + " 及子目录");
            }
            request.session_rules = rules;
            request.always_rules = rules;
            for (const std::string& label : labels) {
                if (!request.remember_label.empty()) request.remember_label += "；";
                request.remember_label += label;
            }
            request.judge_context = "当前工作区：\n" + workspace_.describe();
            const PermissionResult result = permissions_.request(request);
            if (!result.allowed) {
                throw OperationCancelled(result.comment.empty()
                    ? "用户拒绝了本次命令执行；未启动任何进程。"
                    : "用户拒绝了本次命令执行：" + result.comment);
            }
        }
    }

    if (cancel_requested()) throw CancelledByUser("命令已被用户取消。");
    const int timeout_seconds = timeout > 0 ? std::min(timeout, config_.commands.max_timeout) : config_.commands.default_timeout;
    Pipe stdout_pipe = make_pipe();
    Pipe stderr_pipe = make_pipe();
    UniqueHandle stdin_handle(CreateFileW(
        L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, 0, nullptr));
    if (!stdin_handle) throw AgentError(windows_last_error("无法打开 NUL 输入设备"));
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = stdin_handle.get();
    startup.hStdOutput = stdout_pipe.write.get();
    startup.hStdError = stderr_pipe.write.get();
    std::wstring command_line = command_line_for(shell, command);
    std::wstring environment = build_environment(config_.commands, working_directory);
    PROCESS_INFORMATION process{};
    const DWORD flags = CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED;
    if (!CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, TRUE, flags, environment.data(), working_directory.c_str(), &startup, &process)) {
        throw AgentError(windows_last_error("无法启动命令进程"));
    }
    UniqueHandle process_handle(process.hProcess);
    UniqueHandle thread_handle(process.hThread);
    UniqueHandle job_handle(CreateJobObjectW(nullptr, nullptr));
    if (job_handle) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION information{};
        information.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job_handle.get(), JobObjectExtendedLimitInformation, &information, sizeof(information));
        if (!AssignProcessToJobObject(job_handle.get(), process_handle.get())) {
            std::error_code ignored;
        }
    }
    ResumeThread(thread_handle.get());
    stdout_pipe.write.reset();
    stderr_pipe.write.reset();
    std::string stdout_bytes;
    std::string stderr_bytes;
    std::thread stdout_reader(read_pipe, stdout_pipe.read.get(), std::ref(stdout_bytes));
    std::thread stderr_reader(read_pipe, stderr_pipe.read.get(), std::ref(stderr_bytes));
    const auto started = std::chrono::steady_clock::now();
    bool timed_out = false;
    bool cancelled = false;
    const auto limit = std::chrono::seconds(timeout_seconds);
    while (true) {
        const DWORD wait_result = WaitForSingleObject(process_handle.get(), 100);
        if (wait_result == WAIT_OBJECT_0) break;
        if (cancel_requested()) {
            cancelled = true;
            terminate_job(job_handle.get());
            WaitForSingleObject(process_handle.get(), 5000);
            break;
        }
        if (std::chrono::steady_clock::now() - started >= limit) {
            timed_out = true;
            terminate_job(job_handle.get());
            WaitForSingleObject(process_handle.get(), 10000);
            break;
        }
    }
    stdout_reader.join();
    stderr_reader.join();
    if (cancelled) throw CancelledByUser("命令已被用户取消。");
    DWORD exit_code = 1;
    GetExitCodeProcess(process_handle.get(), &exit_code);
    const double duration = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    ExecutionResult result;
    result.command = command;
    result.shell = shell;
    result.cwd = path_text(working_directory);
    result.exit_code = static_cast<int>(exit_code);
    result.stdout_text = bytes_to_utf8(stdout_bytes);
    result.stderr_text = bytes_to_utf8(stderr_bytes);
    result.duration_seconds = duration;
    result.timed_out = timed_out;
    if (timed_out) result.stderr_text += "\n命令超过 " + std::to_string(timeout_seconds) + " 秒，已终止进程树。";
    return result;
}

} // namespace cmdagent
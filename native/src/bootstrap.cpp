#include "cmdagent/cli.hpp"

namespace cmdagent {
namespace {

struct HandleDeleter {
    void operator()(void* handle) const { if (handle) CloseHandle(handle); }
};
using UniqueHandle = std::unique_ptr<void, HandleDeleter>;

std::wstring single_quoted_powershell(const fs::path& path) {
    std::wstring value = path.wstring();
    std::wstring result;
    for (wchar_t c : value) {
        if (c == L'\'') result += L"''";
        else result.push_back(c);
    }
    return L"'" + result + L"'";
}

std::wstring quote_windows_path(const fs::path& path) {
    std::wstring value = path.wstring();
    std::wstring result = L"\"";
    std::size_t backslashes = 0;
    for (wchar_t c : value) {
        if (c == L'\\') { ++backslashes; continue; }
        if (c == L'"') { result.append(backslashes + 1, L'\\'); backslashes = 0; }
        else if (backslashes > 0) { result.append(backslashes, L'\\'); backslashes = 0; }
        result.push_back(c);
    }
    if (backslashes > 0) result.append(backslashes, L'\\');
    result.push_back(L'"');
    return result;
}

bool start_process(const std::wstring& command_line, const fs::path& working_directory) {
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const DWORD flags = CREATE_NEW_CONSOLE | CREATE_UNICODE_ENVIRONMENT;
    std::wstring mutable_command_line = command_line;
    const BOOL created = CreateProcessW(nullptr, mutable_command_line.data(), nullptr, nullptr, FALSE, flags, nullptr, working_directory.c_str(), &startup, &process);
    if (!created) return false;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

std::wstring find_executable(const wchar_t* name) {
    wchar_t buffer[MAX_PATH] = {};
    if (SearchPathW(nullptr, name, L".exe", MAX_PATH, buffer, nullptr) > 0) return buffer;
    return {};
}

} // namespace

bool launch_client_in_new_shell(const fs::path& executable, const fs::path& config_path, const fs::path& working_directory, bool force_new_window) {
    (void)force_new_window;
    const fs::path start_directory = working_directory.empty() ? normalized_path(fs::current_path()) : normalized_path(working_directory);
    const std::wstring exe = single_quoted_powershell(executable);
    const std::wstring config = single_quoted_powershell(config_path);
    const std::wstring powershell = find_executable(L"powershell");
    if (!powershell.empty()) {
        const std::wstring command = quote_windows_path(powershell) +
            L" -NoLogo -NoExit -Command \"& " + exe + L" --no-bootstrap --config " + config + L"\"";
        if (start_process(command, start_directory)) return true;
    }
    const std::wstring powershell_core = find_executable(L"pwsh");
    if (!powershell_core.empty()) {
        const std::wstring command = quote_windows_path(powershell_core) +
            L" -NoLogo -NoExit -Command \"& " + exe + L" --no-bootstrap --config " + config + L"\"";
        if (start_process(command, start_directory)) return true;
    }
    const wchar_t* comspec = _wgetenv(L"COMSPEC");
    const std::wstring cmd = comspec && *comspec ? comspec : L"cmd.exe";
    const std::wstring command = quote_windows_path(cmd) + L" /d /k " + quote_windows_path(executable) +
        L" --no-bootstrap --config " + quote_windows_path(config_path);
    return start_process(command, start_directory);
}

bool run_in_new_window(const std::wstring& command_line, const fs::path& working_directory, DWORD& exit_code) {
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const DWORD flags = CREATE_NEW_CONSOLE | CREATE_UNICODE_ENVIRONMENT;
    const fs::path directory = working_directory.empty() ? normalized_path(fs::current_path()) : normalized_path(working_directory);
    std::wstring mutable_command_line = command_line;
    if (!CreateProcessW(nullptr, mutable_command_line.data(), nullptr, nullptr, FALSE, flags, nullptr, directory.c_str(), &startup, &process)) return false;
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    exit_code = code;
    return true;
}

int bootstrap_if_direct_launch(bool no_bootstrap) {
    if (no_bootstrap || environment_value("CMDAGENT_NO_BOOTSTRAP")) return -1;
    DWORD process_ids[64] = {};
    const DWORD count = GetConsoleProcessList(process_ids, 64);
    if (count > 1) return -1;
    const fs::path executable = current_executable_path();
    fs::path config_path = default_config_path();
    if (!launch_client_in_new_shell(executable, config_path, normalized_path(fs::current_path()), false)) {
        std::cerr << "无法启动 PowerShell 或 CMD，将在当前控制台继续运行客户端。\n";
        return -1;
    }
    return 0;
}

} // namespace cmdagent

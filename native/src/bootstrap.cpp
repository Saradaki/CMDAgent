#include "cmdagent/cli.hpp"

#include <cstdint>
#include <vector>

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
    if (backslashes > 0) result.append(backslashes * 2, L'\\'); // 尾部反斜杠加倍，防止转义闭合引号
    result.push_back(L'"');
    return result;
}

std::wstring base64_encode_utf16le(const std::wstring& text) {
    std::vector<unsigned char> bytes;
    bytes.reserve(text.size() * 2);
    for (wchar_t ch : text) {
        const unsigned int value = static_cast<unsigned int>(static_cast<std::uint16_t>(ch));
        bytes.push_back(static_cast<unsigned char>(value & 0xFFu));
        bytes.push_back(static_cast<unsigned char>((value >> 8) & 0xFFu));
    }
    static const wchar_t* table = L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::wstring output;
    output.reserve(((bytes.size() + 2) / 3) * 4);
    for (std::size_t index = 0; index < bytes.size(); index += 3) {
        const unsigned int a = bytes[index];
        const unsigned int b = index + 1 < bytes.size() ? bytes[index + 1] : 0;
        const unsigned int c = index + 2 < bytes.size() ? bytes[index + 2] : 0;
        const unsigned int triple = (a << 16) | (b << 8) | c;
        output.push_back(table[(triple >> 18) & 0x3F]);
        output.push_back(table[(triple >> 12) & 0x3F]);
        output.push_back(index + 1 < bytes.size() ? table[(triple >> 6) & 0x3F] : L'=');
        output.push_back(index + 2 < bytes.size() ? table[triple & 0x3F] : L'=');
    }
    return output;
}

std::wstring find_executable(const wchar_t* name) {
    // 显式按 系统目录 → Windows 目录 → PATH 顺序查找，不使用 SearchPathW(nullptr,…)（其会先搜当前目录，存在 DLL/EXE 劫持风险）。
    const std::wstring filename = std::wstring(name) + L".exe";
    std::vector<fs::path> dirs;
    wchar_t system_dir[MAX_PATH] = {};
    if (GetSystemDirectoryW(system_dir, MAX_PATH) > 0) {
        dirs.emplace_back(system_dir);
        dirs.emplace_back(fs::path(system_dir) / L"WindowsPowerShell" / L"v1.0");
    }
    wchar_t windows_dir[MAX_PATH] = {};
    if (GetWindowsDirectoryW(windows_dir, MAX_PATH) > 0) dirs.emplace_back(windows_dir);
    if (const auto path_env = environment_value("PATH")) {
        const std::wstring wide = wide_from_utf8(*path_env);
        std::size_t start = 0;
        while (start <= wide.size()) {
            const std::size_t sep = wide.find(L';', start);
            std::wstring entry = wide.substr(start, sep == std::wstring::npos ? std::wstring::npos : sep - start);
            if (!entry.empty() && entry.front() == L'"') entry.erase(0, 1);
            if (!entry.empty() && entry.back() == L'"') entry.pop_back();
            if (!entry.empty()) dirs.emplace_back(entry);
            if (sep == std::wstring::npos) break;
            start = sep + 1;
        }
    }
    for (const fs::path& dir : dirs) {
        std::error_code error;
        const fs::path candidate = dir / filename;
        if (fs::is_regular_file(candidate, error)) return candidate.wstring();
    }
    return {};
}

std::wstring find_windows_terminal() {
    std::wstring wt = find_executable(L"wt");
    if (!wt.empty()) return wt;
    const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
    if (local && *local) {
        const fs::path alias = fs::path(local) / L"Microsoft" / L"WindowsApps" / L"wt.exe";
        std::error_code ec;
        if (fs::exists(alias, ec) && !ec) return alias.wstring();
    }
    return {};
}

bool start_process(const std::wstring& command_line, const fs::path& working_directory, DWORD creation_flags = CREATE_NEW_CONSOLE | CREATE_UNICODE_ENVIRONMENT) {
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    std::wstring mutable_command_line = command_line;
    const BOOL created = CreateProcessW(nullptr, mutable_command_line.data(), nullptr, nullptr, FALSE, creation_flags, nullptr, working_directory.c_str(), &startup, &process);
    if (!created) return false;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

} // namespace

std::wstring build_windows_terminal_command_line(const fs::path& terminal, const fs::path& shell, const fs::path& executable,
                                                 const fs::path& config_path, const fs::path& working_directory,
                                                 const fs::path& app_home) {
    // 用 -EncodedCommand 传脚本：路径里有空格、引号、分号或中文都不会被 wt 的命令行解析器拆坏。
    const std::wstring script = L"$env:CMDAGENT_HOME = " + single_quoted_powershell(app_home) +
                                L"; Set-Location -LiteralPath " + single_quoted_powershell(working_directory) +
                                L"; & " + single_quoted_powershell(executable) + L" --no-bootstrap --config " +
                                single_quoted_powershell(config_path);
    return quote_windows_path(terminal) + L" -w new new-tab --title CMDAgent " + quote_windows_path(shell) +
           L" -NoLogo -NoExit -EncodedCommand " + base64_encode_utf16le(script);
}

bool launch_client_in_new_shell(const fs::path& executable, const fs::path& config_path, const fs::path& working_directory, bool force_new_window) {
    (void)force_new_window;
    const fs::path start_directory = working_directory.empty() ? normalized_path(fs::current_path()) : normalized_path(working_directory);
    const std::wstring exe = single_quoted_powershell(executable);
    const std::wstring config = single_quoted_powershell(config_path);
    const std::wstring powershell = find_executable(L"powershell");
    const std::wstring powershell_core = find_executable(L"pwsh");

    // 双击 / 直接启动时优先由 Windows Terminal 承载，而不是弹出一个独立的 Windows PowerShell 控制台窗口（conhost）。
    const std::wstring terminal = find_windows_terminal();
    const fs::path preferred_shell = !powershell.empty() ? fs::path(powershell) : fs::path(powershell_core);
    if (!terminal.empty() && !preferred_shell.empty()) {
        const std::wstring command = build_windows_terminal_command_line(fs::path(terminal), preferred_shell, executable, config_path,
                                                                         start_directory, app_home_directory());
        if (start_process(command, start_directory, CREATE_UNICODE_ENVIRONMENT)) return true;
    }

    if (!powershell.empty()) {
        const std::wstring command = quote_windows_path(powershell) +
            L" -NoLogo -NoExit -Command \"& " + exe + L" --no-bootstrap --config " + config + L"\"";
        if (start_process(command, start_directory)) return true;
    }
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
    // 可中断等待：Ctrl+C 置位 cancel_requested 后立即返回主会话，辅助窗口继续独立运行（不再 INFINITE 卡死）。
    while (true) {
        const DWORD wait = WaitForSingleObject(process.hProcess, 100);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED) break;
        if (cancel_requested()) break;
    }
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

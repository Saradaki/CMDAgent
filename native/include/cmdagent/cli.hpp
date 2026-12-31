#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

// 交互输入行的多行排版结果（测试与 read_repl_input 共用）。
struct ReplInputLayout {
    std::string text;      // 含 ANSI 提示词与显式换行的待输出文本
    int cursor_row = 0;    // 光标相对本次绘制起点的行号（0 起）
    int cursor_col = 0;    // 光标所在显示列
    int end_row = 0;       // 本次绘制最后一行的行号
    bool trailing_newline = false; // 文本末尾是否已带 \r\n（输入恰好填满整行时）
};
ReplInputLayout layout_repl_input(const std::string& prompt, const std::wstring& buffer, std::size_t cursor, int width);

int run_cli(const std::vector<std::string>& arguments);
int bootstrap_if_direct_launch(bool no_bootstrap);
bool launch_client_in_new_shell(const fs::path& executable, const fs::path& config_path, const fs::path& working_directory, bool force_new_window);
// 构造通过 Windows Terminal（wt.exe）新窗口启动客户端的命令行；脚本用 -EncodedCommand 传递以兼容特殊字符路径。
std::wstring build_windows_terminal_command_line(const fs::path& terminal, const fs::path& shell, const fs::path& executable,
                                                 const fs::path& config_path, const fs::path& working_directory,
                                                 const fs::path& app_home);
// 在独立的新控制台窗口中运行命令行并等待其结束；exit_code 返回子进程退出码。
bool run_in_new_window(const std::wstring& command_line, const fs::path& working_directory, DWORD& exit_code);

} // namespace cmdagent

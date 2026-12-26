#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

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

#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

int run_cli(const std::vector<std::string>& arguments);
int bootstrap_if_direct_launch(bool no_bootstrap);
bool launch_client_in_new_shell(const fs::path& executable, const fs::path& config_path, const fs::path& working_directory, bool force_new_window);
// 在独立的新控制台窗口中运行命令行并等待其结束；exit_code 返回子进程退出码。
bool run_in_new_window(const std::wstring& command_line, const fs::path& working_directory, DWORD& exit_code);

} // namespace cmdagent

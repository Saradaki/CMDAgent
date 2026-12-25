#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

int run_cli(const std::vector<std::string>& arguments);
int bootstrap_if_direct_launch(bool no_bootstrap);
bool launch_client_in_new_shell(const fs::path& executable, const fs::path& config_path, const fs::path& working_directory, bool force_new_window);

} // namespace cmdagent

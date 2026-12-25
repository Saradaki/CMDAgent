#include "cmdagent/cli.hpp"
#include "cmdagent/common.hpp"

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    std::vector<std::string> arguments;
    arguments.reserve(static_cast<std::size_t>(argc));
    for (int index = 1; index < argc; ++index) {
        try {
            arguments.push_back(cmdagent::utf8_from_wide(argv[index]));
        } catch (...) {
            arguments.emplace_back();
        }
    }
    try {
        const bool no_bootstrap = std::any_of(arguments.begin(), arguments.end(), [](const std::string& item) { return item == "--no-bootstrap"; });
        const int bootstrap = cmdagent::bootstrap_if_direct_launch(no_bootstrap);
        if (bootstrap >= 0) return bootstrap;
        return cmdagent::run_cli(arguments);
    } catch (const cmdagent::AgentError& error) {
        std::cerr << "错误：" << error.what() << "\n";
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "错误：" << error.what() << "\n";
        return 2;
    }
}

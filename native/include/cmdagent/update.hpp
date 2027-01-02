#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

struct UpdateReleaseInfo {
    std::string tag;
    std::string name;
    std::string asset_name;
    std::string asset_url;
    std::string asset_api_url;
    long long asset_size = 0;
    std::string published_at;
};

// 读取 GitHub Release 列表并选出最新一个带 Windows x64 zip 安装包的已发布 Release（含 prerelease）。
// 可用环境变量 CMDAGENT_UPDATE_FEED 覆盖 feed 地址（仅用于测试，非回环地址仍强制 HTTPS）。
UpdateReleaseInfo fetch_latest_github_release();

// 在独立更新窗口中运行（CMDAgent --no-bootstrap --config <cfg> panel update [--force] [--check]）。
// 返回进程退出码：0 成功/已是最新，1 失败，2 已取消。
int run_update_panel(AppConfig& config, const std::vector<std::string>& args);

} // namespace cmdagent

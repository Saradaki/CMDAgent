#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

struct SessionInfo {
    std::string id;
    std::string title;
    std::string created_at;
    std::string updated_at;
    std::string cwd;
    std::string model;
    int message_count = 0;
    fs::path file;
};

// 会话历史持久化：每个会话保存为 <sessions 目录>/<id>.json。
class SessionStore {
public:
    explicit SessionStore(fs::path directory) : directory_(std::move(directory)) {}

    const fs::path& directory() const { return directory_; }
    static std::string new_id();
    static std::string title_from_messages(const json& messages);

    std::vector<SessionInfo> list() const;
    std::optional<json> load(const std::string& id) const;
    std::optional<SessionInfo> find(const std::string& id_or_index) const;
    std::optional<SessionInfo> latest(const fs::path& cwd) const;
    bool save(const std::string& id, const json& messages, const std::string& model, const fs::path& cwd,
              const json& workspaces = json(), const std::string& reasoning_effort = "") const;

private:
    fs::path directory_;
};

} // namespace cmdagent
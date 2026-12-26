#include "cmdagent/session.hpp"

#include <cctype>

namespace cmdagent {
namespace {

std::string now_text() { return local_time_string("%Y-%m-%d %H:%M:%S"); }

SessionInfo info_from_record(const json& record, const fs::path& file) {
    SessionInfo info;
    info.id = record.value("id", path_text(file.stem()));
    info.title = record.value("title", "未命名会话");
    info.created_at = record.value("created_at", "");
    info.updated_at = record.value("updated_at", "");
    info.cwd = record.value("cwd", "");
    info.model = record.value("model", "");
    if (record.contains("messages") && record.at("messages").is_array()) info.message_count = static_cast<int>(record.at("messages").size());
    info.file = file;
    return info;
}

} // namespace

std::string SessionStore::new_id() {
    return local_time_string("%Y%m%d-%H%M%S");
}

std::string SessionStore::title_from_messages(const json& messages) {
    if (!messages.is_array()) return "空会话";
    for (const json& message : messages) {
        if (!message.is_object()) continue;
        if (message.value("role", "") != "user") continue;
        if (!message.contains("content") || !message.at("content").is_string()) continue;
        std::string text = message.at("content").get<std::string>();
        std::string collapsed;
        bool space = false;
        for (char c : text) {
            if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
                space = !collapsed.empty();
                continue;
            }
            if (space) { collapsed.push_back(' '); space = false; }
            collapsed.push_back(c);
        }
        if (collapsed.empty()) continue;
        bool truncated = false;
        return utf8_prefix(collapsed, 40, truncated) + (truncated ? "…" : "");
    }
    return "空会话";
}

std::vector<SessionInfo> SessionStore::list() const {
    std::vector<SessionInfo> sessions;
    std::error_code error;
    if (!fs::is_directory(directory_, error)) return sessions;
    for (fs::directory_iterator it(directory_, error); !error && it != fs::directory_iterator(); it.increment(error)) {
        const fs::path file = it->path();
        if (!it->is_regular_file() || !iequals(path_text(file.extension()), ".json")) continue;
        try {
            const json record = json::parse(read_text_file(file));
            if (!record.is_object()) continue;
            sessions.push_back(info_from_record(record, file));
        } catch (const std::exception&) {
            continue;
        }
    }
    std::sort(sessions.begin(), sessions.end(), [](const SessionInfo& left, const SessionInfo& right) {
        if (left.updated_at != right.updated_at) return left.updated_at > right.updated_at;
        return left.id > right.id;
    });
    return sessions;
}

std::optional<json> SessionStore::load(const std::string& id) const {
    const fs::path file = directory_ / (wide_from_utf8(id) + L".json");
    std::error_code error;
    if (!fs::is_regular_file(file, error)) return std::nullopt;
    try {
        const json record = json::parse(read_text_file(file));
        if (!record.is_object()) return std::nullopt;
        return record;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<SessionInfo> SessionStore::find(const std::string& id_or_index) const {
    const std::string key = trim(id_or_index);
    if (key.empty()) return std::nullopt;
    const std::vector<SessionInfo> sessions = list();
    if (std::all_of(key.begin(), key.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
        try {
            const std::size_t index = static_cast<std::size_t>(std::stoul(key));
            if (index >= 1 && index <= sessions.size()) return sessions[index - 1];
        } catch (const std::exception&) {
        }
        return std::nullopt;
    }
    for (const SessionInfo& session : sessions) {
        if (iequals(session.id, key)) return session;
    }
    std::vector<SessionInfo> prefix;
    for (const SessionInfo& session : sessions) {
        if (lower_ascii(session.id).starts_with(lower_ascii(key))) prefix.push_back(session);
    }
    if (prefix.size() == 1) return prefix.front();
    return std::nullopt;
}

std::optional<SessionInfo> SessionStore::latest(const fs::path& cwd) const {
    const std::vector<SessionInfo> sessions = list();
    if (sessions.empty()) return std::nullopt;
    if (!cwd.empty()) {
        for (const SessionInfo& session : sessions) {
            if (!session.cwd.empty() && iequals(session.cwd, path_text(cwd))) return session;
        }
    }
    return sessions.front();
}

bool SessionStore::save(const std::string& id, const json& messages, const std::string& model, const fs::path& cwd,
                        const json& workspaces, const std::string& reasoning_effort) const {
    if (id.empty() || !messages.is_array()) return false;
    std::error_code error;
    fs::create_directories(directory_, error);
    if (error) return false;
    json record = json::object();
    const fs::path file = directory_ / (wide_from_utf8(id) + L".json");
    if (fs::is_regular_file(file, error)) {
        try {
            const json existing = json::parse(read_text_file(file));
            if (existing.is_object()) record = existing;
        } catch (const std::exception&) {
        }
    }
    record["id"] = id;
    if (!record.contains("title") || record.at("title").get<std::string>().empty()) record["title"] = title_from_messages(messages);
    if (!record.contains("created_at") || record.at("created_at").get<std::string>().empty()) record["created_at"] = now_text();
    record["updated_at"] = now_text();
    record["cwd"] = path_text(cwd);
    record["model"] = model;
    if (workspaces.is_array() && !workspaces.empty()) record["workspaces"] = workspaces;
    // 会话级思考强度覆盖（-强度 或 /effort 设置）；为空表示跟随模型默认，不写入记录。
    const std::string effort = trim(reasoning_effort);
    if (!effort.empty() && !iequals(effort, "auto")) record["reasoning_effort"] = effort;
    else record.erase("reasoning_effort");
    record["messages"] = messages;
    fs::path temporary;
    try {
        temporary = create_temp_file(L"ses");
        write_text_file(temporary, dump_json(record, 2) + "\n");
        if (!MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH | MOVEFILE_COPY_ALLOWED)) {
            fs::remove(temporary, error);
            return false;
        }
    } catch (const std::exception&) {
        if (!temporary.empty()) fs::remove(temporary, error);
        return false;
    }
    return true;
}

} // namespace cmdagent
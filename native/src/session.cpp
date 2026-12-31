#include "cmdagent/session.hpp"

#include <atomic>
#include <cctype>
#include <random>

namespace cmdagent {
namespace {

std::string now_text() { return local_time_string("%Y-%m-%d %H:%M:%S"); }

// 会话 id 只允许字母/数字/-_.，禁止路径分隔符与 ..，防止 load/save 拼路径时穿越目录。
bool valid_session_id(const std::string& id) {
    if (id.empty() || id.size() > 128 || id == "." || id == "..") return false;
    if (id.find("..") != std::string::npos) return false;
    for (unsigned char c : id) {
        if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.')) return false;
    }
    return true;
}

// 容错读取字符串字段：字段缺失或类型不符（数字/null/对象）时返回空串，避免 save 抛异常中断。
std::string json_str(const json& obj, const char* key) {
    return obj.contains(key) && obj.at(key).is_string() ? obj.at(key).get<std::string>() : "";
}

SessionInfo info_from_record(const json& record, const fs::path& file) {
    SessionInfo info;
    info.id = record.contains("id") && record.at("id").is_string() ? record.at("id").get<std::string>() : path_text(file.stem());
    info.title = json_str(record, "title").empty() ? "未命名会话" : json_str(record, "title");
    info.created_at = json_str(record, "created_at");
    info.updated_at = json_str(record, "updated_at");
    info.cwd = json_str(record, "cwd");
    info.model = json_str(record, "model");
    if (record.contains("messages") && record.at("messages").is_array()) info.message_count = static_cast<int>(record.at("messages").size());
    info.file = file;
    return info;
}

} // namespace

std::string SessionStore::new_id() {
    static const char* hex = "0123456789abcdef";
    // 进程内单调序号保证同一秒内大量创建也不碰撞；8 位随机 hex + 时间戳降低跨进程碰撞概率。
    static std::atomic<unsigned long long> sequence{0};
    std::random_device rd;
    std::string suffix;
    for (int i = 0; i < 8; ++i) suffix.push_back(hex[rd() & 0xF]);
    const unsigned long long seq = sequence.fetch_add(1, std::memory_order_relaxed);
    return local_time_string("%Y%m%d-%H%M%S") + "-" + suffix + "-" + std::to_string(seq);
}

std::string SessionStore::title_from_messages(const json& messages) {
    if (!messages.is_array()) return "空会话";
    for (const json& message : messages) {
        if (!message.is_object()) continue;
        if (json_str(message, "role") != "user") continue;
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
    if (!valid_session_id(id)) return std::nullopt;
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
    if (id.empty() || !valid_session_id(id) || !messages.is_array()) return false;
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
    if (json_str(record, "title").empty()) record["title"] = title_from_messages(messages);
    if (json_str(record, "created_at").empty()) record["created_at"] = now_text();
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
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace cmdagent {
namespace fs = std::filesystem;
using json = nlohmann::json;

// 仅支持 64 位：彻底舍弃 32 位构建（无论用何种构建系统都在编译期强制）。
static_assert(sizeof(void*) == 8, "CMDAgent 仅支持 64 位（x64）构建，已彻底舍弃 32 位。");

// 全局版本号：HTTP User-Agent、MCP clientInfo、CLI 横幅等统一引用，避免多处硬编码不一致。
inline constexpr const char* kAppVersion = "0.5.1-Pre2";

class AgentError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
class ConfigError : public AgentError { public: using AgentError::AgentError; };
class PermissionDenied : public AgentError { public: using AgentError::AgentError; };
class OperationCancelled : public AgentError { public: using AgentError::AgentError; };
class CancelledByUser : public AgentError { public: using AgentError::AgentError; };
class OpenAIError : public AgentError { public: using AgentError::AgentError; };

// 进程级取消标志：Ctrl+C 处理函数置位，Agent / 客户端 / 命令执行在检查点抛出 CancelledByUser。
bool cancel_requested();
void set_cancel_requested(bool value);

bool stdin_is_console();
bool stdout_is_console();
std::string local_time_string(const char* format = "%Y-%m-%d %H:%M:%S");

std::string utf8_from_wide(std::wstring_view value);
std::wstring wide_from_utf8(std::string_view value);
std::string bytes_to_utf8(std::string_view value);
std::string lower_ascii(std::string value);
std::string trim(std::string value);
bool iequals(std::string_view left, std::string_view right);
std::optional<std::string> environment_value(const std::string& name);
fs::path normalized_path(const fs::path& path, const fs::path& base = {});
std::string read_text_file(const fs::path& path);
void write_text_file(const fs::path& path, std::string_view content);
std::string dump_json(const json& value, int indent = -1);
std::string utf8_prefix(std::string_view value, std::size_t max_characters, bool& truncated);
std::string truncate_text(std::string_view value, std::size_t max_bytes, bool& truncated);
// 严格校验 UTF-8；并检测 C0/C1 控制字符、双向文本控制、零宽字符等不适合出现在名称/终端输出中的字符。
bool utf8_is_valid(std::string_view value);
bool utf8_has_forbidden_visible_chars(std::string_view value);
// 严格判断主机名是否为回环地址：localhost/*.localhost/::1/127.0.0.0/8 纯 IPv4 字面量；
// 不会把 "127.0.0.1.evil.com" 之类域名误判为 loopback。
bool is_loopback_host(std::string host);
// 将文本/JSON 中出现的敏感值（API Key、认证请求头取值等）替换为占位符，防止服务端回显进入终端/模型上下文/会话。
std::string redact_secrets_text(std::string text, const std::vector<std::string>& secrets);
void redact_secrets_json(json& value, const std::vector<std::string>& secrets);
std::string path_text(const fs::path& path);
fs::path current_executable_path();
std::string windows_last_error(const std::string& prefix, DWORD error = GetLastError());
} // namespace cmdagent

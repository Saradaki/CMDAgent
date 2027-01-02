#include "cmdagent/common.hpp"

#include <cctype>
#include <cstdint>
#include <cwctype>
#include <ctime>

namespace cmdagent {

namespace {
std::atomic<bool> g_cancel_requested{false};

bool handle_is_console(DWORD which) {
    HANDLE handle = GetStdHandle(which);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) return false;
    DWORD mode = 0;
    return GetConsoleMode(handle, &mode) != 0;
}
} // namespace

bool cancel_requested() { return g_cancel_requested.load(); }
void set_cancel_requested(bool value) { g_cancel_requested.store(value); }
bool stdin_is_console() { return handle_is_console(STD_INPUT_HANDLE); }
bool stdout_is_console() { return handle_is_console(STD_OUTPUT_HANDLE); }

std::string local_time_string(const char* format) {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    char buffer[64] = {};
    std::strftime(buffer, sizeof(buffer), format ? format : "%Y-%m-%d %H:%M:%S", &local);
    return buffer;
}

std::string utf8_from_wide(std::wstring_view value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) throw AgentError(windows_last_error("UTF-16 转 UTF-8 失败"));
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring wide_from_utf8(std::string_view value) {
    if (value.empty()) return {};
    int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    UINT code_page = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (size <= 0) {
        code_page = CP_ACP;
        flags = 0;
        size = MultiByteToWideChar(code_page, flags, value.data(), static_cast<int>(value.size()), nullptr, 0);
    }
    if (size <= 0) throw AgentError(windows_last_error("文本转 UTF-16 失败"));
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(code_page, flags, value.data(), static_cast<int>(value.size()), result.data(), size);
    return result;
}

std::string bytes_to_utf8(std::string_view value) {
    if (value.empty()) return {};
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0) > 0) {
        return std::string(value);
    }
    const int size = MultiByteToWideChar(CP_ACP, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (size <= 0) return std::string(value);
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_ACP, 0, value.data(), static_cast<int>(value.size()), wide.data(), size);
    return utf8_from_wide(wide);
}

std::string lower_ascii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string trim(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

bool iequals(std::string_view left, std::string_view right) {
    return lower_ascii(std::string(left)) == lower_ascii(std::string(right));
}

std::optional<std::string> environment_value(const std::string& name) {
    const std::wstring wide_name = wide_from_utf8(name);
    const DWORD needed = GetEnvironmentVariableW(wide_name.c_str(), nullptr, 0);
    if (needed == 0) return std::nullopt;
    std::wstring value(static_cast<std::size_t>(needed), L'\0');
    GetEnvironmentVariableW(wide_name.c_str(), value.data(), needed);
    value.resize(needed - 1);
    return utf8_from_wide(value);
}

fs::path normalized_path(const fs::path& path, const fs::path& base) {
    fs::path combined = path;
    if (combined.is_relative()) combined = (base.empty() ? fs::current_path() : base) / combined;
    std::error_code error;
    fs::path result = fs::weakly_canonical(combined, error);
    return error ? fs::absolute(combined).lexically_normal() : result;
}

std::string read_text_file(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw AgentError("无法读取文件：" + path_text(path));
    std::string content((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (content.starts_with("\xEF\xBB\xBF")) content.erase(0, 3);
    return content;
}

void write_text_file(const fs::path& path, std::string_view content) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream) throw AgentError("无法写入文件：" + path_text(path));
    stream.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!stream) throw AgentError("写入文件失败：" + path_text(path));
}

std::string dump_json(const json& value, int indent) {
    return value.dump(indent, ' ', false, json::error_handler_t::replace);
}

std::string utf8_prefix(std::string_view value, std::size_t max_characters, bool& truncated) {
    std::size_t index = 0;
    std::size_t count = 0;
    while (index < value.size() && count < max_characters) {
        const unsigned char c = static_cast<unsigned char>(value[index]);
        std::size_t length = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (index + length > value.size()) length = 1;
        index += length;
        ++count;
    }
    truncated = index < value.size();
    return std::string(value.substr(0, index));
}

std::string truncate_text(std::string_view value, std::size_t max_bytes, bool& truncated) {
    truncated = value.size() > max_bytes;
    if (!truncated) return std::string(value);
    // 按完整 UTF-8 字符累计，避免把多字节字符切成半个（产生乱码/丢字）。
    std::size_t index = 0;
    while (index < value.size()) {
        const unsigned char c = static_cast<unsigned char>(value[index]);
        std::size_t length = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (index + length > value.size()) length = value.size() - index;
        if (index + length > max_bytes) break;
        index += length;
    }
    return std::string(value.substr(0, index)) + "\n...[输出已截断，原始字节数 " + std::to_string(value.size()) + "]";
}

namespace {
bool decode_utf8_codepoint(std::string_view value, std::size_t& index, std::uint32_t& codepoint) {
    if (index >= value.size()) return false;
    const unsigned char first = static_cast<unsigned char>(value[index]);
    if (first < 0x80) { codepoint = first; ++index; return true; }
    int extra = 0;
    std::uint32_t result = 0;
    if ((first & 0xE0) == 0xC0) { extra = 1; result = first & 0x1F; }
    else if ((first & 0xF0) == 0xE0) { extra = 2; result = first & 0x0F; }
    else if ((first & 0xF8) == 0xF0) { extra = 3; result = first & 0x07; }
    else return false;
    if (index + static_cast<std::size_t>(extra) >= value.size()) return false;
    for (int offset = 1; offset <= extra; ++offset) {
        const unsigned char next = static_cast<unsigned char>(value[index + static_cast<std::size_t>(offset)]);
        if ((next & 0xC0) != 0x80) return false;
        result = (result << 6) | (next & 0x3F);
    }
    if ((extra == 1 && result < 0x80) || (extra == 2 && result < 0x800) || (extra == 3 && result < 0x10000)) return false;
    if (result > 0x10FFFF || (result >= 0xD800 && result <= 0xDFFF)) return false;
    codepoint = result;
    index += static_cast<std::size_t>(extra + 1);
    return true;
}

bool forbidden_visible_codepoint(std::uint32_t cp) {
    if (cp <= 0x1F || (cp >= 0x7F && cp <= 0x9F)) return true;
    if (cp == 0x00AD) return true;
    if (cp >= 0x200B && cp <= 0x200F) return true;
    if (cp >= 0x2028 && cp <= 0x202E) return true;
    if (cp >= 0x2060 && cp <= 0x206F) return true;
    if (cp == 0xFEFF) return true;
    if (cp >= 0xFFF9 && cp <= 0xFFFB) return true;
    if (cp >= 0x1D173 && cp <= 0x1D17A) return true;
    if (cp >= 0xE0000 && cp <= 0xE007F) return true;
    return false;
}
} // namespace

bool utf8_is_valid(std::string_view value) {
    std::size_t index = 0;
    while (index < value.size()) {
        std::uint32_t cp = 0;
        if (!decode_utf8_codepoint(value, index, cp)) return false;
    }
    return true;
}

bool utf8_has_forbidden_visible_chars(std::string_view value) {
    std::size_t index = 0;
    while (index < value.size()) {
        std::uint32_t cp = 0;
        if (!decode_utf8_codepoint(value, index, cp)) return true;
        if (forbidden_visible_codepoint(cp)) return true;
    }
    return false;
}

bool is_loopback_host(std::string host) {
    host = lower_ascii(trim(host));
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (host.empty()) return false;
    if (!host.empty() && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    if (host == "localhost" || host.ends_with(".localhost") || host == "::1") return true;
    // 仅接受完整的 127.x.x.x IPv4 字面量，防止 127.0.0.1.evil.com 这类域名绕过。
    unsigned int octets[4] = {0, 0, 0, 0};
    std::size_t start = 0;
    for (int index = 0; index < 4; ++index) {
        const std::size_t dot = host.find('.', start);
        if (index < 3 && dot == std::string::npos) return false;
        if (index == 3 && dot != std::string::npos) return false;
        const std::string part = host.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (part.empty() || part.size() > 3) return false;
        for (unsigned char c : part) if (!std::isdigit(c)) return false;
        const unsigned int value = static_cast<unsigned int>(std::stoul(part));
        if (value > 255) return false;
        octets[index] = value;
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return octets[0] == 127;
}

std::string redact_secrets_text(std::string text, const std::vector<std::string>& secrets) {
    std::vector<std::string> values;
    for (const std::string& raw : secrets) {
        const std::string value = trim(raw);
        if (value.size() >= 4) values.push_back(value);
    }
    std::sort(values.begin(), values.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    values.erase(std::unique(values.begin(), values.end()), values.end());
    for (const std::string& secret : values) {
        if (secret.empty()) continue;
        std::size_t position = 0;
        while ((position = text.find(secret, position)) != std::string::npos) {
            const std::string replacement = "[REDACTED]";
            text.replace(position, secret.size(), replacement);
            position += replacement.size();
        }
    }
    return text;
}

void redact_secrets_json(json& value, const std::vector<std::string>& secrets) {
    if (value.is_string()) {
        value = redact_secrets_text(value.get<std::string>(), secrets);
    } else if (value.is_array()) {
        for (json& item : value) redact_secrets_json(item, secrets);
    } else if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it) redact_secrets_json(it.value(), secrets);
    }
}

std::string path_text(const fs::path& path) { return utf8_from_wide(path.wstring()); }

fs::path current_executable_path() {
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0) throw AgentError(windows_last_error("无法获取程序路径"));
    buffer.resize(length);
    return fs::path(buffer);
}

std::string windows_last_error(const std::string& prefix, DWORD error) {
    wchar_t* message = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, error, 0, reinterpret_cast<wchar_t*>(&message), 0, nullptr);
    std::wstring text = length && message ? std::wstring(message, length) : L"未知错误";
    if (message) LocalFree(message);
    return prefix + " (Win32 " + std::to_string(error) + "): " + trim(utf8_from_wide(text));
}

} // namespace cmdagent

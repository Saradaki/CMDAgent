#include "cmdagent/update.hpp"
#include "cmdagent/http.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>

namespace cmdagent {
namespace {

constexpr const char* kDefaultUpdateFeed = "https://api.github.com/repos/Saradaki/CMDAgent/releases?per_page=20";

struct TempDirGuard {
    fs::path path;
    ~TempDirGuard() {
        if (!path.empty()) {
            std::error_code error;
            fs::remove_all(path, error);
        }
    }
};

void out_line(const std::string& text) { std::cout << text << "\n"; }
std::string bold(const std::string& text) { return text; }
std::string dim(const std::string& text) { return text; }
std::string red(const std::string& text) { return text; }
std::string green(const std::string& text) { return text; }
std::string yellow(const std::string& text) { return text; }

struct MutexGuard {
    HANDLE handle = nullptr;
    ~MutexGuard() {
        if (handle) {
            ReleaseMutex(handle);
            CloseHandle(handle);
        }
    }
};

std::wstring quote_windows_arg(const std::wstring& value) {
    if (!value.empty() && value.find_first_of(L" \t\n\v\"") == std::wstring::npos) return value;
    std::wstring result = L"\"";
    std::size_t backslashes = 0;
    for (wchar_t c : value) {
        if (c == L'\\') { ++backslashes; continue; }
        if (c == L'"') {
            result.append(backslashes * 2 + 1, L'\\');
            backslashes = 0;
            result.push_back(L'"');
            continue;
        }
        if (backslashes > 0) { result.append(backslashes, L'\\'); backslashes = 0; }
        result.push_back(c);
    }
    if (backslashes > 0) result.append(backslashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

std::string normalize_tag(const std::string& tag) {
    std::string value = trim(tag);
    if (!value.empty() && (value.front() == 'v' || value.front() == 'V')) value.erase(value.begin());
    return value;
}

bool json_nesting_safe(const std::string& text, int max_depth = 128) {
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (char c : text) {
        if (in_string) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_string = false;
            continue;
        }
        if (c == '"') { in_string = true; continue; }
        if (c == '{' || c == '[') {
            if (++depth > max_depth) return false;
        } else if (c == '}' || c == ']') {
            if (depth > 0) --depth;
        }
    }
    return true;
}

std::string url_host(const std::string& url) {
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos) return "";
    std::string authority = url.substr(scheme + 3);
    const std::size_t end = authority.find_first_of("/?#");
    if (end != std::string::npos) authority = authority.substr(0, end);
    if (!authority.empty() && authority.front() == '[') {
        const std::size_t close = authority.find(']');
        return close == std::string::npos ? authority : authority.substr(0, close + 1);
    }
    const std::size_t colon = authority.find(':');
    if (colon != std::string::npos) authority = authority.substr(0, colon);
    return lower_ascii(authority);
}

bool allowed_update_url(const std::string& url) {
    const std::string lower = lower_ascii(url);
    if (lower.starts_with("https://")) return true;
    if (lower.starts_with("http://") && is_loopback_host(url_host(url))) return true;
    return false;
}

std::string update_feed_url() {
    if (const auto override_value = environment_value("CMDAGENT_UPDATE_FEED")) {
        const std::string value = trim(*override_value);
        if (!value.empty()) return value;
    }
    return kDefaultUpdateFeed;
}

bool read_file_head(const fs::path& path, std::uint64_t offset, void* buffer, std::size_t bytes) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return false;
    stream.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    stream.read(static_cast<char*>(buffer), static_cast<std::streamsize>(bytes));
    return stream.gcount() == static_cast<std::streamsize>(bytes);
}

bool is_x64_pe(const fs::path& path) {
    char mz[2] = {};
    if (!read_file_head(path, 0, mz, 2) || mz[0] != 'M' || mz[1] != 'Z') return false;
    std::uint32_t pe_offset = 0;
    if (!read_file_head(path, 0x3C, &pe_offset, sizeof(pe_offset))) return false;
    if (pe_offset < 0x40 || pe_offset > 16ull * 1024 * 1024) return false;
    char signature[4] = {};
    if (!read_file_head(path, pe_offset, signature, 4) || std::memcmp(signature, "PE\0\0", 4) != 0) return false;
    std::uint16_t machine = 0;
    if (!read_file_head(path, static_cast<std::uint64_t>(pe_offset) + 4, &machine, sizeof(machine))) return false;
    return machine == 0x8664;
}

bool run_process_wait(const std::wstring& command_line, const fs::path& working_directory, DWORD& exit_code, int timeout_ms, std::string* captured_output = nullptr) {
    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(SECURITY_ATTRIBUTES);
    security.bInheritHandle = TRUE;
    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (captured_output) {
        if (!CreatePipe(&read_pipe, &write_pipe, &security, 0)) return false;
        SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
    }
    HANDLE null_input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    startup.hStdInput = null_input != INVALID_HANDLE_VALUE ? null_input : GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = write_pipe ? write_pipe : GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = write_pipe ? write_pipe : GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION process{};
    std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
    mutable_command.push_back(L'\0');
    const BOOL created = CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr,
                                        working_directory.c_str(), &startup, &process);
    if (write_pipe) CloseHandle(write_pipe);
    if (null_input != INVALID_HANDLE_VALUE) CloseHandle(null_input);
    if (!created) {
        if (read_pipe) CloseHandle(read_pipe);
        return false;
    }
    const DWORD wait = WaitForSingleObject(process.hProcess, timeout_ms > 0 ? static_cast<DWORD>(timeout_ms) : INFINITE);
    if (wait == WAIT_TIMEOUT) {
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 1000);
    }
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    exit_code = code;
    if (captured_output && read_pipe) {
        char buffer[2048];
        DWORD got = 0;
        while (ReadFile(read_pipe, buffer, sizeof(buffer), &got, nullptr) && got > 0) {
            if (captured_output->size() < 64 * 1024) captured_output->append(buffer, got);
        }
    }
    if (read_pipe) CloseHandle(read_pipe);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

std::string base64_encode_utf16le(const std::wstring& text);

fs::path find_python_for_update() {
    const fs::path bundled = bundled_python_executable();
    std::error_code error;
    if (fs::is_regular_file(bundled, error)) return bundled;
    if (const auto path_env = environment_value("PATH")) {
        const std::wstring wide = wide_from_utf8(*path_env);
        std::size_t start = 0;
        while (start <= wide.size()) {
            const std::size_t sep = wide.find(L';', start);
            std::wstring entry = wide.substr(start, sep == std::wstring::npos ? std::wstring::npos : sep - start);
            if (!entry.empty() && entry.front() == L'"') entry.erase(0, 1);
            if (!entry.empty() && entry.back() == L'"') entry.pop_back();
            if (!entry.empty()) {
                std::error_code inner;
                const fs::path candidate = fs::path(entry) / L"python.exe";
                if (fs::is_regular_file(candidate, inner)) return candidate;
            }
            if (sep == std::wstring::npos) break;
            start = sep + 1;
        }
    }
    return {};
}

std::string base64_encode_utf16le(const std::wstring& text) {
    std::vector<unsigned char> bytes;
    bytes.reserve(text.size() * 2);
    for (wchar_t ch : text) {
        const unsigned int value = static_cast<unsigned int>(static_cast<std::uint16_t>(ch));
        bytes.push_back(static_cast<unsigned char>(value & 0xFFu));
        bytes.push_back(static_cast<unsigned char>((value >> 8) & 0xFFu));
    }
    static const wchar_t* table = L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::wstring output;
    output.reserve(((bytes.size() + 2) / 3) * 4);
    for (std::size_t index = 0; index < bytes.size(); index += 3) {
        const unsigned int a = bytes[index];
        const unsigned int b = index + 1 < bytes.size() ? bytes[index + 1] : 0;
        const unsigned int c = index + 2 < bytes.size() ? bytes[index + 2] : 0;
        const unsigned int triple = (a << 16) | (b << 8) | c;
        output.push_back(table[(triple >> 18) & 0x3F]);
        output.push_back(table[(triple >> 12) & 0x3F]);
        output.push_back(index + 1 < bytes.size() ? table[(triple >> 6) & 0x3F] : L'=');
        output.push_back(index + 2 < bytes.size() ? table[triple & 0x3F] : L'=');
    }
    return utf8_from_wide(output);
}

std::string single_quoted_powershell(const fs::path& path) {
    std::wstring value = path.wstring();
    std::wstring result;
    for (wchar_t c : value) {
        if (c == L'\'') result += L"''";
        else result.push_back(c);
    }
    return utf8_from_wide(L"'" + result + L"'");
}

bool extract_zip_package(const fs::path& zip_path, const fs::path& destination, const fs::path& work_dir, std::string& error) {
    std::error_code fs_error;
    fs::create_directories(destination, fs_error);
    if (fs_error) { error = "无法创建解压目录：" + fs_error.message(); return false; }
    const fs::path script_path = work_dir / L"extract_update.py";
    static const char* script =
        "import os, sys, zipfile, shutil, stat\n"
        "if len(sys.argv) != 3:\n"
        "    sys.exit(2)\n"
        "zip_path, dest = sys.argv[1], sys.argv[2]\n"
        "base = os.path.realpath(dest)\n"
        "os.makedirs(base, exist_ok=True)\n"
        "count = 0\n"
        "total = 0\n"
        "with zipfile.ZipFile(zip_path) as z:\n"
        "    for info in z.infolist():\n"
        "        name = info.filename.replace('\\\\', '/')\n"
        "        if name.startswith('/') or (len(name) > 1 and name[1] == ':'):\n"
        "            sys.exit(3)\n"
        "        parts = [p for p in name.split('/') if p not in ('', '.')]\n"
        "        if any(p == '..' for p in parts):\n"
        "            sys.exit(3)\n"
        "        target = os.path.realpath(os.path.join(base, *parts)) if parts else base\n"
        "        if not (target == base or target.startswith(base + os.sep)):\n"
        "            sys.exit(3)\n"
        "        mode = (info.external_attr >> 16) & 0o170000\n"
        "        if mode == stat.S_IFLNK:\n"
        "            sys.exit(3)\n"
        "        if info.is_dir():\n"
        "            os.makedirs(target, exist_ok=True)\n"
        "            continue\n"
        "        count += 1\n"
        "        total += info.file_size\n"
        "        if count > 20000 or total > 512 * 1024 * 1024:\n"
        "            sys.exit(4)\n"
        "        os.makedirs(os.path.dirname(target), exist_ok=True)\n"
        "        with z.open(info) as src, open(target, 'wb') as dst:\n"
        "            shutil.copyfileobj(src, dst, 1024 * 1024)\n";
    try {
        write_text_file(script_path, script);
    } catch (const std::exception& exception) {
        error = std::string("无法写入解压脚本：") + exception.what();
        return false;
    }
    const fs::path python = find_python_for_update();
    DWORD exit_code = 1;
    if (!python.empty()) {
        const std::wstring command = quote_windows_arg(python.wstring()) + L" -I " + quote_windows_arg(script_path.wstring()) + L" " +
                                     quote_windows_arg(zip_path.wstring()) + L" " + quote_windows_arg(destination.wstring());
        if (!run_process_wait(command, work_dir, exit_code, 180000) || exit_code != 0) {
            error = "解压更新包失败（Python 退出码 " + std::to_string(exit_code) + "）。";
            return false;
        }
        return true;
    }
    // 兜底：无内置/系统 Python 时使用 Windows PowerShell Expand-Archive（仍会在后续流程校验路径）。
    const std::wstring script_text = L"$ErrorActionPreference='Stop'; Expand-Archive -LiteralPath " +
        wide_from_utf8(single_quoted_powershell(zip_path)) + L" -DestinationPath " +
        wide_from_utf8(single_quoted_powershell(destination)) + L" -Force";
    const std::wstring command = L"powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand " +
                                 wide_from_utf8(base64_encode_utf16le(script_text));
    if (!run_process_wait(command, work_dir, exit_code, 180000) || exit_code != 0) {
        error = "解压更新包失败（PowerShell 退出码 " + std::to_string(exit_code) + "）。";
        return false;
    }
    return true;
}

fs::path find_extracted_root(const fs::path& extracted) {
    std::error_code error;
    if (fs::is_regular_file(extracted / L"CMDAgent.exe", error)) return extracted;
    for (fs::directory_iterator it(extracted, error), end; !error && it != end; it.increment(error)) {
        if (!it->is_directory(error)) continue;
        if (fs::is_regular_file(it->path() / L"CMDAgent.exe", error)) return it->path();
    }
    return {};
}

void copy_update_tree(const fs::path& source_root, const fs::path& target_home) {
    std::error_code error;
    fs::recursive_directory_iterator it(source_root, fs::directory_options::skip_permission_denied, error), end;
    for (; !error && it != end; it.increment(error)) {
        const fs::path relative = fs::relative(it->path(), source_root, error);
        if (error) break;
        const std::string rel_text = path_text(relative);
        const std::string rel_lower = lower_ascii(rel_text);
        const std::string first_component = rel_lower.substr(0, rel_lower.find_first_of("/\\"));
        if (first_component == "data" || first_component == "temp" || first_component == "prompt") {
            if (it->is_directory(error)) it.disable_recursion_pending();
            continue;
        }
        if (iequals(rel_text, "CMDAgent.exe")) continue; // 主程序最后单独替换
        const fs::path destination = target_home / relative;
        if (it->is_directory(error)) {
            std::error_code mkdir_error;
            fs::create_directories(destination, mkdir_error);
            continue;
        }
        if (!it->is_regular_file(error) || fs::is_symlink(it->path(), error)) continue;
        std::error_code create_error;
        fs::create_directories(destination.parent_path(), create_error);
        std::error_code copy_error;
        fs::copy_file(it->path(), destination, fs::copy_options::overwrite_existing, copy_error);
        if (copy_error) {
            throw AgentError("复制更新文件失败：" + path_text(relative) + " — " + copy_error.message());
        }
    }
    if (error) throw AgentError("遍历更新包文件失败：" + error.message());
}

std::string resolve_relative_location(const std::string& base_url, const std::string& location) {
    const std::string trimmed = trim(location);
    const std::string lower = lower_ascii(trimmed);
    if (lower.starts_with("https://") || lower.starts_with("http://")) return trimmed;
    const std::size_t scheme = base_url.find("://");
    if (scheme == std::string::npos) return "";
    if (trimmed.starts_with("//")) return base_url.substr(0, scheme + 1) + trimmed;
    const std::size_t authority_end = base_url.find_first_of("/?#", scheme + 3);
    const std::string origin = base_url.substr(0, authority_end == std::string::npos ? base_url.size() : authority_end);
    if (trimmed.starts_with("/")) return origin + trimmed;
    const std::size_t slash = base_url.rfind('/', base_url.find_first_of("?#", scheme + 3) == std::string::npos ? base_url.size() : base_url.find_first_of("?#", scheme + 3));
    const std::string dir = slash != std::string::npos && slash >= scheme + 3 ? base_url.substr(0, slash + 1) : origin + "/";
    return dir + trimmed;
}

// GitHub API 资产地址（api.github.com/.../releases/assets/<id>）用 Accept: application/octet-stream
// 返回 302 到签名下载地址；先解析该地址，再直连签名地址分块下载，可避开 github.com 主站超时。
bool resolve_github_asset_location(const std::string& api_url, std::string& location, std::string& error) {
    HttpRequestOptions probe;
    probe.method = "GET";
    probe.url = api_url;
    probe.timeout_seconds = 30;
    probe.max_body_bytes = 8 * 1024;
    probe.follow_redirects = false;
    probe.headers = {
        {"Accept", "application/octet-stream"},
        {"User-Agent", "CMDAgent/" + std::string(kAppVersion)}
    };
    const HttpResult result = http_request(probe);
    if (result.cancelled || cancel_requested()) { error = "已取消更新下载。"; return false; }
    if (!result.ok) { error = result.error.empty() ? "资产地址探测失败" : result.error; return false; }
    if (result.status >= 300 && result.status < 400) {
        const std::string raw_location = result.header("Location");
        if (!trim(raw_location).empty()) {
            const std::string resolved = resolve_relative_location(api_url, raw_location);
            if (!resolved.empty() && allowed_update_url(resolved)) { location = resolved; return true; }
        }
    }
    // 某些代理/测试服务可能直接返回 200（小文件或重定向已被处理），让调用方回退到完整下载。
    error = "资产地址未返回可用的 HTTPS 重定向（HTTP " + std::to_string(result.status) + "）。";
    return false;
}

bool download_package_direct(const std::string& url, std::string& body, std::string& error) {
    HttpRequestOptions request;
    request.method = "GET";
    request.url = url;
    request.timeout_seconds = 900;
    request.max_body_bytes = 256ull * 1024 * 1024;
    request.follow_redirects = true;
    request.headers = {
        {"Accept", "application/octet-stream"},
        {"User-Agent", "CMDAgent/" + std::string(kAppVersion)}
    };
    std::mutex log_mutex;
    int last_percent = -1;
    request.on_chunk = [&](const std::string& chunk) {
        (void)chunk;
        // 完整下载在 http_request 返回后统一汇报；这里只保持接口兼容，不频繁刷屏。
    };
    const HttpResult result = http_request(request);
    if (result.cancelled || cancel_requested()) { error = "已取消更新下载。"; return false; }
    if (!result.ok) { error = result.error.empty() ? "网络错误" : result.error; return false; }
    if (result.status != 200) {
        std::string detail = trim(result.body.substr(0, 200));
        for (char& ch : detail) if (ch == '\r' || ch == '\n') ch = ' ';
        error = "HTTP " + std::to_string(result.status) + (detail.empty() ? "" : " · " + detail);
        return false;
    }
    (void)last_percent;
    (void)log_mutex;
    body = result.body;
    return true;
}

bool download_package_with_ranges(const std::string& signed_url, long long total_size, const fs::path& zip_path, std::string& error) {
    if (total_size <= 0 || total_size < 1024 * 1024 || total_size > 128ll * 1024 * 1024) return false;
    const int chunk_count = total_size >= 8ll * 1024 * 1024 ? 12 : 8;
    struct Chunk {
        std::size_t start = 0;
        std::size_t end = 0;
        std::string body;
        std::string error;
        bool ok = false;
    };
    std::vector<Chunk> chunks(static_cast<std::size_t>(chunk_count));
    for (int i = 0; i < chunk_count; ++i) {
        const long long begin = total_size * i / chunk_count;
        const long long finish = total_size * (i + 1) / chunk_count;
        chunks[static_cast<std::size_t>(i)].start = static_cast<std::size_t>(begin);
        chunks[static_cast<std::size_t>(i)].end = static_cast<std::size_t>(finish - 1);
    }
    std::atomic<long long> downloaded{0};
    std::atomic<bool> failed{false};
    std::mutex state_mutex;
    std::mutex log_mutex;
    int last_percent = -1;
    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(chunk_count));
    for (int i = 0; i < chunk_count; ++i) {
        workers.emplace_back([&, i]() {
            Chunk& chunk = chunks[static_cast<std::size_t>(i)];
            if (failed.load()) return;
            HttpRequestOptions request;
            request.method = "GET";
            request.url = signed_url;
            request.timeout_seconds = 600;
            const long long expected = static_cast<long long>(chunk.end - chunk.start + 1);
            request.max_body_bytes = static_cast<std::size_t>(expected + 64 * 1024);
            request.follow_redirects = false;
            request.headers = {
                {"Accept", "application/octet-stream"},
                {"Range", "bytes=" + std::to_string(chunk.start) + "-" + std::to_string(chunk.end)},
                {"User-Agent", "CMDAgent/" + std::string(kAppVersion)}
            };
            request.on_chunk = [&](const std::string& piece) {
                const long long now = downloaded.fetch_add(static_cast<long long>(piece.size())) + static_cast<long long>(piece.size());
                const int percent = static_cast<int>(std::min<long long>(100, now * 100 / total_size));
                std::lock_guard<std::mutex> lock(log_mutex);
                if (percent >= last_percent + 10) {
                    last_percent = percent;
                    out_line(dim("  已下载 " + std::to_string(percent) + "%（" + std::to_string(now / 1024) + " KB）"));
                }
            };
            HttpResult result = http_request(request);
            if (result.cancelled || cancel_requested()) {
                std::lock_guard<std::mutex> lock(state_mutex);
                chunk.error = "已取消更新下载。";
                failed.store(true);
                return;
            }
            if (!result.ok) {
                std::lock_guard<std::mutex> lock(state_mutex);
                chunk.error = result.error.empty() ? "网络错误" : result.error;
                failed.store(true);
                return;
            }
            if (result.status != 206) {
                std::lock_guard<std::mutex> lock(state_mutex);
                chunk.error = "分块下载未返回 HTTP 206（HTTP " + std::to_string(result.status) + "）";
                failed.store(true);
                return;
            }
            if (result.body.size() != static_cast<std::size_t>(expected)) {
                std::lock_guard<std::mutex> lock(state_mutex);
                chunk.error = "分块大小不匹配";
                failed.store(true);
                return;
            }
            chunk.body = std::move(result.body);
            chunk.ok = true;
        });
    }
    for (std::thread& worker : workers) worker.join();
    if (failed.load()) {
        std::lock_guard<std::mutex> lock(state_mutex);
        for (const Chunk& chunk : chunks) {
            if (!chunk.ok && !chunk.error.empty()) { error = chunk.error; break; }
        }
        if (error.empty()) error = "分块下载失败。";
        return false;
    }
    std::ofstream stream(zip_path, std::ios::binary | std::ios::trunc);
    if (!stream) { error = "无法写入临时文件：" + path_text(zip_path); return false; }
    long long written = 0;
    for (const Chunk& chunk : chunks) {
        if (!chunk.ok) { error = "分块下载不完整。"; return false; }
        stream.write(chunk.body.data(), static_cast<std::streamsize>(chunk.body.size()));
        written += static_cast<long long>(chunk.body.size());
    }
    if (!stream || written != total_size) { error = "写入更新包失败：" + path_text(zip_path); return false; }
    return true;
}

} // namespace

UpdateReleaseInfo fetch_latest_github_release() {
    const std::string feed = update_feed_url();
    if (!allowed_update_url(feed)) throw AgentError("更新接口地址必须使用 https://（本机测试地址除外）。");
    HttpRequestOptions request;
    request.method = "GET";
    request.url = feed;
    request.timeout_seconds = 30;
    request.max_body_bytes = 4 * 1024 * 1024;
    request.follow_redirects = false;
    request.headers = {
        {"Accept", "application/vnd.github+json"},
        {"X-GitHub-Api-Version", "2022-11-28"},
        {"User-Agent", "CMDAgent/" + std::string(kAppVersion)}
    };
    const HttpResult result = http_request(request);
    if (result.cancelled || cancel_requested()) throw CancelledByUser("已取消检查更新。");
    if (!result.ok) throw AgentError("检查更新失败：" + (result.error.empty() ? "网络错误" : result.error));
    if (result.status >= 300 && result.status < 400) throw AgentError("更新接口返回重定向（HTTP " + std::to_string(result.status) + "），已拒绝跟随。");
    if (result.status < 200 || result.status >= 300) {
        std::string detail = trim(result.body.substr(0, 300));
        for (char& ch : detail) if (ch == '\r' || ch == '\n') ch = ' ';
        throw AgentError("检查更新失败：HTTP " + std::to_string(result.status) + (detail.empty() ? "" : " · " + detail));
    }
    if (!json_nesting_safe(result.body)) throw AgentError("更新接口返回的 JSON 嵌套过深。");
    json parsed;
    try {
        parsed = json::parse(result.body);
    } catch (const json::exception& exception) {
        throw AgentError(std::string("更新接口返回了无法解析的 JSON：") + exception.what());
    }
    json releases = json::array();
    if (parsed.is_array()) releases = std::move(parsed);
    else if (parsed.is_object()) releases.push_back(std::move(parsed));
    else throw AgentError("更新接口返回格式不是 Release 列表。");
    for (const json& release : releases) {
        if (!release.is_object()) continue;
        if (release.contains("draft") && release.at("draft").is_boolean() && release.at("draft").get<bool>()) continue;
        const std::string tag = trim(release.value("tag_name", ""));
        if (tag.empty()) continue;
        if (!release.contains("assets") || !release.at("assets").is_array()) continue;
        const std::string release_name = release.value("name", tag);
        const std::string published = release.value("published_at", "");
        int best_score = -1;
        UpdateReleaseInfo best;
        for (const json& asset : release.at("assets")) {
            if (!asset.is_object()) continue;
            const std::string asset_name = trim(asset.value("name", ""));
            const std::string lower_name = lower_ascii(asset_name);
            if (asset_name.empty() || !lower_name.ends_with(".zip")) continue;
            if (lower_name.find("source") != std::string::npos) continue;
            const std::string url = trim(asset.value("browser_download_url", ""));
            if (url.empty() || !allowed_update_url(url)) continue;
            int score = 0;
            if (lower_name.find("win64") != std::string::npos || lower_name.find("x64") != std::string::npos) score += 100;
            if (lower_name.find("cmdagent") != std::string::npos) score += 20;
            if (lower_name.find("windows") != std::string::npos) score += 10;
            if (score > best_score) {
                best_score = score;
                best.tag = tag;
                best.name = release_name;
                best.asset_name = asset_name;
                best.asset_url = url;
                const std::string api_url = trim(asset.value("url", ""));
                if (!api_url.empty() && allowed_update_url(api_url)) best.asset_api_url = api_url;
                if (asset.contains("size") && asset.at("size").is_number()) best.asset_size = asset.at("size").get<long long>();
                best.published_at = published;
            }
        }
        if (best_score >= 0) return best;
    }
    throw AgentError("未找到带 Windows x64 zip 安装包的最新 GitHub Release。");
}

int run_update_panel(AppConfig& config, const std::vector<std::string>& args) {
    (void)config;
    bool force = false;
    bool check_only = false;
    for (const std::string& arg : args) {
        if (iequals(arg, "--force") || iequals(arg, "-f")) force = true;
        else if (iequals(arg, "--check") || iequals(arg, "-c")) check_only = true;
        else {
            out_line(red("未知更新参数：") + arg + dim("（可用 --check、--force）"));
            return 1;
        }
    }
    MutexGuard mutex;
    mutex.handle = CreateMutexW(nullptr, TRUE, L"Local\\CMDAgentUpdater");
    if (!mutex.handle) {
        out_line(red("无法创建更新互斥锁。"));
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        out_line(yellow("已有另一个 CMDAgent 更新任务正在运行，请等待该窗口完成。"));
        return 1;
    }
    out_line(bold("CMDAgent 更新程序") + dim(" · 当前版本 " + std::string(kAppVersion)));
    UpdateReleaseInfo release;
    try {
        out_line(dim("正在检查 GitHub Release 最新版本…"));
        release = fetch_latest_github_release();
    } catch (const CancelledByUser&) {
        out_line(yellow("已取消检查更新。"));
        return 2;
    } catch (const std::exception& error) {
        out_line(red("检查更新失败：") + error.what());
        return 1;
    }
    out_line(dim("最新 Release：") + bold(release.tag) + dim(" · " + release.name));
    out_line(dim("安装包：") + release.asset_name + dim(" · " + std::to_string(release.asset_size) + " 字节"));
    const bool same_version = iequals(normalize_tag(release.tag), normalize_tag(kAppVersion));
    if (same_version && !force) {
        out_line(green("✓ ") + "当前已是最新版本（" + std::string(kAppVersion) + "）。");
        return 0;
    }
    if (check_only) {
        out_line(yellow("发现可用更新：") + std::string(kAppVersion) + " → " + release.tag + dim("（未执行下载；去掉 --check 即可更新）"));
        return 0;
    }
    if (!release.asset_size) out_line(dim("Release 未提供附件大小，将下载后校验压缩包。"));
    if (!stdin_is_console()) out_line(dim("非交互窗口：直接执行更新。"));
    out_line(dim("开始下载更新包（独立更新窗口，不会改动 Data / Temp / Prompt）…"));

    TempDirGuard temp;
    temp.path = app_temp_directory() / (L"update-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(static_cast<long long>(GetTickCount64())));
    std::error_code fs_error;
    fs::create_directories(temp.path, fs_error);
    if (fs_error) {
        out_line(red("无法创建更新临时目录：") + fs_error.message());
        return 1;
    }
    const fs::path zip_path = temp.path / L"package.zip";
    std::string download_error;
    bool package_written = false;
    // 优先使用 GitHub API 资产地址：api.github.com 在部分网络可达，而 github.com 主站可能超时；
    // 解析签名地址后并发分块下载，适配慢速跨境网络。
    if (!release.asset_api_url.empty()) {
        std::string signed_url;
        std::string probe_error;
        if (resolve_github_asset_location(release.asset_api_url, signed_url, probe_error)) {
            out_line(dim("已解析 GitHub 资产签名地址，开始分块下载…"));
            package_written = download_package_with_ranges(signed_url, release.asset_size, zip_path, download_error);
            if (cancel_requested()) {
                out_line(yellow("已取消下载更新包。"));
                return 2;
            }
        } else {
            download_error = probe_error;
        }
        if (!package_written && !cancel_requested()) {
            out_line(dim("分块下载不可用（" + download_error + "），尝试完整下载 GitHub API 资产…"));
            std::string body;
            std::string direct_error;
            if (download_package_direct(release.asset_api_url, body, direct_error)) {
                try {
                    std::ofstream stream(zip_path, std::ios::binary | std::ios::trunc);
                    if (!stream) throw AgentError("无法写入临时文件：" + path_text(zip_path));
                    stream.write(body.data(), static_cast<std::streamsize>(body.size()));
                    if (!stream) throw AgentError("写入更新包失败：" + path_text(zip_path));
                    package_written = true;
                    download_error.clear();
                } catch (const std::exception& error) {
                    download_error = error.what();
                }
            } else {
                download_error = direct_error;
            }
        }
    }
    if (!package_written && !cancel_requested() && !release.asset_url.empty()) {
        if (!release.asset_api_url.empty()) out_line(dim("尝试从 GitHub Release 下载地址获取更新包…"));
        std::string body;
        std::string direct_error;
        if (download_package_direct(release.asset_url, body, direct_error)) {
            try {
                std::ofstream stream(zip_path, std::ios::binary | std::ios::trunc);
                if (!stream) throw AgentError("无法写入临时文件：" + path_text(zip_path));
                stream.write(body.data(), static_cast<std::streamsize>(body.size()));
                if (!stream) throw AgentError("写入更新包失败：" + path_text(zip_path));
                package_written = true;
                download_error.clear();
            } catch (const std::exception& error) {
                download_error = error.what();
            }
        } else {
            download_error = direct_error;
        }
    }
    if (cancel_requested()) {
        out_line(yellow("已取消下载更新包。"));
        return 2;
    }
    if (!package_written) {
        out_line(red("下载更新包失败：" + (download_error.empty() ? "网络错误" : download_error)));
        return 1;
    }
    std::error_code temp_error;
    const long long downloaded_size = fs::exists(zip_path) ? static_cast<long long>(fs::file_size(zip_path, temp_error)) : 0;
    if (temp_error) { out_line(red("读取更新包大小失败：" + temp_error.message())); return 1; }
    if (release.asset_size > 0 && downloaded_size != release.asset_size) {
        out_line(red("下载更新包大小不匹配：预期 " + std::to_string(release.asset_size) + "，实际 " + std::to_string(downloaded_size) + "。"));
        return 1;
    }
    if (downloaded_size <= 0) {
        out_line(red("下载更新包失败：响应内容为空。"));
        return 1;
    }
    out_line(green("✓ ") + "下载完成（" + std::to_string(downloaded_size) + " 字节），正在解压校验…");
    const fs::path extracted = temp.path / L"extracted";
    std::string extract_error;
    if (!extract_zip_package(zip_path, extracted, temp.path, extract_error)) {
        out_line(red(extract_error));
        return 1;
    }
    const fs::path source_root = find_extracted_root(extracted);
    if (source_root.empty()) {
        out_line(red("更新包内未找到 CMDAgent.exe。"));
        return 1;
    }
    const fs::path source_exe = source_root / L"CMDAgent.exe";
    if (!is_x64_pe(source_exe)) {
        out_line(red("更新包内的 CMDAgent.exe 不是有效的 Windows x64 可执行文件，已拒绝安装。"));
        return 1;
    }
    const fs::path target_exe = current_executable_path();
    const fs::path target_home = target_exe.parent_path();
    try {
        // 清理历史遗留的 .old-* 备份（如果旧进程已退出则可删除）。
        std::error_code scan_error;
        const std::string exe_name = path_text(target_exe.filename());
        for (fs::directory_iterator it(target_home, scan_error), end; !scan_error && it != end; it.increment(scan_error)) {
            if (!it->is_regular_file(scan_error)) continue;
            const std::string name = path_text(it->path().filename());
            if (name.rfind(exe_name + ".old-", 0) == 0) {
                std::error_code remove_error;
                fs::remove(it->path(), remove_error);
            }
        }
        out_line(dim("正在安装到：" + path_text(target_home) + "（保留 Data / Temp / Prompt）…"));
        copy_update_tree(source_root, target_home);
        const fs::path backup = target_home / wide_from_utf8(exe_name + ".old-" + std::to_string(GetCurrentProcessId()));
        std::error_code remove_error;
        fs::remove(backup, remove_error);
        std::error_code rename_error;
        fs::rename(target_exe, backup, rename_error);
        if (rename_error) {
            throw AgentError("无法替换正在运行的 CMDAgent.exe（重命名旧文件失败：" + rename_error.message() + "）。请关闭其他 CMDAgent 窗口后重试。");
        }
        if (!CopyFileW(source_exe.c_str(), target_exe.c_str(), FALSE)) {
            const DWORD copy_error = GetLastError();
            std::error_code restore_error;
            fs::rename(backup, target_exe, restore_error);
            throw AgentError("写入新版本 CMDAgent.exe 失败：" + windows_last_error("", copy_error));
        }
        // 自检新程序可运行并输出 CMDAgent Native。
        DWORD verify_code = 1;
        std::string verify_output;
        const std::wstring verify_command = quote_windows_arg(target_exe.wstring()) + L" --no-bootstrap --version";
        const bool verify_ran = run_process_wait(verify_command, target_home, verify_code, 10000, &verify_output);
        if (!verify_ran || verify_code != 0 || verify_output.find("CMDAgent Native") == std::string::npos) {
            std::error_code remove_new_error;
            fs::remove(target_exe, remove_new_error);
            std::error_code restore_error;
            fs::rename(backup, target_exe, restore_error);
            throw AgentError("新版本自检失败，已回滚旧版本。" + (restore_error ? ("（回滚失败：" + restore_error.message() + "）") : ""));
        }
        out_line(green("✓ ") + "更新完成：" + std::string(kAppVersion) + " → " + release.tag);
        out_line(dim("旧版本备份：" + path_text(backup) + "（当前窗口退出后，下次更新会自动清理）"));
        out_line(yellow("请关闭当前旧窗口并重新启动 CMDAgent，以使用新版本。"));
        return 0;
    } catch (const std::exception& error) {
        out_line(red("安装更新失败：") + error.what());
        return 1;
    }
}

} // namespace cmdagent

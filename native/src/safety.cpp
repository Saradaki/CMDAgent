#include "cmdagent/safety.hpp"

#include <cwctype>
#include <regex>

namespace cmdagent {
namespace {

const std::set<std::string>& delete_commands() {
    static const std::set<std::string> values = {"del", "erase", "rd", "rmdir", "remove-item", "ri", "rm", "clear-content"};
    return values;
}
const std::set<std::string>& overwrite_commands() {
    static const std::set<std::string> values = {"copy", "copy-item", "xcopy", "robocopy", "move", "move-item", "ren", "rename", "rename-item", "set-content", "add-content", "out-file"};
    return values;
}
const std::set<std::string>& format_commands() {
    static const std::set<std::string> values = {"format", "format-volume"};
    return values;
}
const std::set<std::string>& permission_commands() {
    static const std::set<std::string> values = {"icacls", "cacls", "takeown", "set-acl"};
    return values;
}
const std::set<std::string>& system_commands() {
    static const std::set<std::string> values = {
        "shutdown", "restart-computer", "stop-computer",
        "diskpart", "bcdedit", "vssadmin", "wbadmin", "cipher", "fsutil", "schtasks",
        "setx", "setx.exe",
        "set-itemproperty", "new-itemproperty", "remove-itemproperty", "clear-itemproperty"
    };
    return values;
}
const std::set<std::string>& write_commands() {
    static const std::set<std::string> values = [] {
        std::set<std::string> values;
        values.insert(delete_commands().begin(), delete_commands().end());
        values.insert(overwrite_commands().begin(), overwrite_commands().end());
        values.insert(format_commands().begin(), format_commands().end());
        values.insert(permission_commands().begin(), permission_commands().end());
        values.insert({"mkdir", "md", "new-item"});
        return values;
    }();
    return values;
}
const std::set<std::string>& file_commands() {
    static const std::set<std::string> values = [] {
        std::set<std::string> values = write_commands();
        values.insert({"cd", "chdir", "dir", "type", "tree", "get-childitem", "get-content", "test-path", "resolve-path", "get-acl", "select-string"});
        return values;
    }();
    return values;
}
const std::set<std::string>& shell_executables() {
    static const std::set<std::string> values = {"cmd", "cmd.exe", "powershell", "powershell.exe", "pwsh", "pwsh.exe", "wsl", "bash", "sh"};
    return values;
}

struct NestedShellInvocation {
    bool recognized = false; // 识别为可静态检查的嵌套 Shell 调用（cmd /c、powershell -Command、powershell -File 等）
    bool has_command = false; // 需要递归校验的内部命令
    std::string shell;
    std::string command;
};

std::string join_tokens_from(const std::vector<std::string>& tokens, std::size_t start) {
    std::string result;
    for (std::size_t index = start; index < tokens.size(); ++index) {
        if (!result.empty()) result += " ";
        result += tokens[index];
    }
    return result;
}

NestedShellInvocation extract_nested_shell_invocation(const std::string& executable, const std::vector<std::string>& tokens) {
    NestedShellInvocation result;
    if (executable == "cmd") {
        for (std::size_t index = 1; index < tokens.size(); ++index) {
            if (iequals(tokens[index], "/c") || iequals(tokens[index], "/k")) {
                const std::string nested_command = join_tokens_from(tokens, index + 1);
                if (trim(nested_command).empty()) return result;
                result.recognized = true;
                result.shell = "cmd";
                result.command = nested_command;
                result.has_command = true;
                return result;
            }
        }
        return result;
    }
    if (executable == "powershell" || executable == "pwsh") {
        for (std::size_t index = 1; index < tokens.size(); ++index) {
            const std::string lower = lower_ascii(tokens[index]);
            if (lower == "-command" || lower == "-c" || lower.starts_with("-command:") || lower.starts_with("-c:")) {
                std::string nested_command;
                if (lower.starts_with("-command:") || lower.starts_with("-c:")) {
                    const std::size_t colon = tokens[index].find(':');
                    nested_command = tokens[index].substr(colon + 1);
                    const std::string rest = join_tokens_from(tokens, index + 1);
                    if (!rest.empty()) nested_command += (nested_command.empty() ? "" : " ") + rest;
                } else {
                    nested_command = join_tokens_from(tokens, index + 1);
                }
                if (trim(nested_command).empty()) return result;
                result.recognized = true;
                result.shell = "powershell";
                result.command = nested_command;
                result.has_command = true;
                return result;
            }
            if (lower == "-file" || lower == "-f") {
                // 运行工作区/本地脚本文件属于常见开发流程，不再因为嵌套 Shell 单独弹审批；
                // 脚本内部若执行高危命令由用户代码自行负责，与直接在终端执行脚本一致。
                result.recognized = true;
                result.shell = "powershell";
                result.has_command = false;
                return result;
            }
        }
        return result;
    }
    return result;
}
bool has_unresolved_dynamic_path(const std::string& token) {
    const std::string lower = lower_ascii(token);
    return token.find('%') != std::string::npos || lower.find("$env:") != std::string::npos ||
        lower.find("${env:") != std::string::npos || token.find("$(") != std::string::npos ||
        token.find('$') != std::string::npos || token.find('`') != std::string::npos;
}

// 检查 PowerShell 脚本块 { ... } 是否只包含安全表达式（属性访问、算术、比较、格式化）。
// 例：ForEach-Object { $_.Name } 直接放行；块内出现管道/分号/重定向/赋值或危险方法/命令时仍要求审批。
bool contains_risky_script_block(const std::string& command) {
    static const std::set<std::string> risky_identifiers = {
        "delete", "deletefile", "removedirectory", "movedirectory", "copy", "copydirectory",
        "writealltext", "writeallbytes", "appendalltext", "createtext", "openwrite", "openread",
        "start", "stop", "kill", "invoke", "downloadfile", "uploadfile", "iex", "cmd", "powershell",
        "pwsh", "python", "python3", "node",
        "move", "moveto", "appendtext", "copyfile", "deletedirectory", "readalltext", "readallbytes",
        "readalllines", "write", "writeline", "getresponse", "getresponsestream", "getrequeststream",
        "readtoend", "downloadstring", "downloaddata", "uploaddata", "uploadstring", "createinstance",
        "getmethod", "getfield", "getproperty", "loadfrom", "loadfile", "begininvoke", "dynamicinvoke",
        "setattributes", "setcreationtime", "setlastwritetime", "encrypt", "decrypt", "open", "create"
    };
    // 危险 .NET 类型的静态方法调用（[IO.File]::Delete、[IO.Directory]::Move、[Net.WebRequest]::Create 等）一律审批；
    // 不限脚本块内外，避免直接写 [Environment]::SetEnvironmentVariable / [IO.File]::Delete 绕过。
    static const std::vector<std::string> risky_static_types = {
        "io.file]::delete", "io.file]::write", "io.file]::append", "io.file]::create", "io.file]::move",
        "io.file]::copy", "io.file]::open",
        "io.directory]::delete", "io.directory]::move", "io.directory]::create",
        "io.filestream]::", "io.streamreader]::", "io.streamwriter]::",
        "net.webclient]::", "net.webrequest]::", "net.httpwebrequest]::", "net.sockets.",
        "diagnostics.process]::start", "diagnostics.process]::kill", "reflection.assembly]::", "activator]::",
        "environment]::setenvironmentvariable", "io.compression.zipfile]::", "net.mail.smtpclient"
    };
    const std::string lower_command = lower_ascii(command);
    for (const std::string& type : risky_static_types) {
        if (lower_command.find(type) != std::string::npos) return true;
    }
    char quote = 0;
    bool escaped = false;
    for (std::size_t index = 0; index < command.size(); ++index) {
        const char c = command[index];
        if (escaped) { escaped = false; continue; }
        if (c == '^' || c == '`') { escaped = true; continue; }
        if (quote) {
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') { quote = c; continue; }
        if (c != '{') continue;
        // 找到匹配的右花括号（支持嵌套）；嵌套块也按内容统一检查。
        int depth = 0;
        std::string block;
        std::size_t cursor = index;
        bool closed = false;
        char inner_quote = 0;
        for (; cursor < command.size(); ++cursor) {
            const char ch = command[cursor];
            if (inner_quote) {
                block.push_back(ch);
                if (ch == inner_quote) inner_quote = 0;
                continue;
            }
            if (ch == '"' || ch == '\'') { inner_quote = ch; block.push_back(ch); continue; }
            if (ch == '{') { ++depth; if (depth > 1) block.push_back(ch); continue; }
            if (ch == '}') {
                --depth;
                if (depth == 0) { closed = true; break; }
                block.push_back(ch);
                continue;
            }
            block.push_back(ch);
        }
        if (!closed) return true;
        index = cursor;
        const std::string trimmed = trim(block);
        if (trimmed.empty()) continue;
        std::string code_only;
        code_only.reserve(trimmed.size());
        char string_quote = 0;
        for (char ch : trimmed) {
            if (string_quote) {
                if (ch == string_quote) string_quote = 0;
                code_only.push_back(' ');
            } else if (ch == '"' || ch == '\'') {
                string_quote = ch;
                code_only.push_back(' ');
            } else {
                code_only.push_back(ch);
            }
        }
        const std::string code = trim(code_only);
        if (code.empty()) continue;
        if (code.find_first_of(";|&<>\n\r=`") != std::string::npos || code.find("$(") != std::string::npos) return true;
        // `=` 赋值在脚本块内一律谨慎处理；比较运算符是 -eq/-ne/-gt 等，不包含 `=`。
        if (code.find('=') != std::string::npos) return true;
        const std::string lower = lower_ascii(code);
        // 标识符/命令名检查（同时识别带连字符的 cmdlet，例如 remove-item）。
        for (std::size_t pos = 0; pos < lower.size();) {
            const unsigned char ch = static_cast<unsigned char>(lower[pos]);
            if (std::isalnum(ch) || ch == '_' || ch == '-') {
                const std::size_t start = pos;
                while (pos < lower.size()) {
                    const unsigned char next = static_cast<unsigned char>(lower[pos]);
                    if (!std::isalnum(next) && next != '_' && next != '-') break;
                    ++pos;
                }
                const std::string token = lower.substr(start, pos - start);
                if (risky_identifiers.contains(token) || token.starts_with("remove-") || token.starts_with("set-") ||
                    token.starts_with("out-") || token.starts_with("add-") || token.starts_with("clear-") ||
                    token.starts_with("copy-") || token.starts_with("move-") || token.starts_with("rename-") ||
                    token.starts_with("new-") || token.starts_with("invoke-") || token.starts_with("start-") ||
                    token.starts_with("stop-")) {
                    return true;
                }
            } else {
                ++pos;
            }
        }
    }
    return false;
}
bool looks_like_path_shape(const std::string& token) {
    if (token.empty()) return false;
    if (token == "." || token == "..") return true;
    if (token.size() >= 3 && std::isalpha(static_cast<unsigned char>(token[0])) && token[1] == ':' && (token[2] == '\\' || token[2] == '/')) return true;
    if (token.starts_with("\\\\")) return true;
    if (token.starts_with("~") || token.starts_with(".\\") || token.starts_with("./") || token.starts_with("..\\") || token.starts_with("../")) return true;
    if (token.find('\\') != std::string::npos || token.find('/') != std::string::npos) return true;
    return false;
}
bool looks_like_path(const std::string& token, const std::string& executable, bool redirection_target) {
    if (redirection_target) return true;
    if (looks_like_path_shape(token)) return true;
    return file_commands().contains(executable) && !token.starts_with("-") && !token.starts_with("/");
}
bool option_suggests_path(const std::string& flag) {
    const std::string lower = lower_ascii(flag);
    if (lower == "-o" || lower == "--out") return true;
    static const std::vector<std::string> keywords = {
        "path", "file", "output", "outfile", "destination", "directory", "source", "target", "dest", "data"
    };
    for (const std::string& keyword : keywords) {
        if (lower.find(keyword) != std::string::npos) return true;
    }
    return false;
}
std::string option_flag_access(const std::string& executable, const std::string& flag) {
    const std::string lower = lower_ascii(flag);
    if (lower.empty()) return "";
    if (executable == "tar" || executable == "tar.exe" || executable == "bsdtar" || executable == "bsdtar.exe") {
        if (flag == "-C" || lower == "--directory") return "write";
    }
    if (lower.find("output") != std::string::npos || lower.find("outfile") != std::string::npos ||
        lower.find("destination") != std::string::npos || lower == "-o" ||
        lower.find("directory") != std::string::npos) {
        return "write";
    }
    if (lower == "-d" || lower.find("--data") == 0 || lower == "-f" || lower == "--form" || lower == "--form-string") return "read";
    return "";
}
enum class ProviderKind { none, environment, other };
ProviderKind provider_kind(const std::string& value) {
    const std::string lower = lower_ascii(trim(value));
    static const std::vector<std::string> env_prefixes = {"env:", "environment:"};
    for (const std::string& prefix : env_prefixes) {
        if (lower.starts_with(prefix)) return ProviderKind::environment;
    }
    static const std::vector<std::string> other_prefixes = {
        "hklm:", "hkcu:", "hkcr:", "hku:", "hkcc:", "registry::", "cert:", "wsman:", "variable:",
        "function:", "alias:", "filesystem::"
    };
    for (const std::string& prefix : other_prefixes) {
        if (lower.starts_with(prefix)) return ProviderKind::other;
    }
    return ProviderKind::none;
}
std::string expand_path_variables(const std::string& token) {
    std::wstring wide = wide_from_utf8(token);
    const wchar_t* user_profile = _wgetenv(L"USERPROFILE");
    const std::wstring home = user_profile ? std::wstring(user_profile) : std::wstring();
    auto replace_environment_pattern = [](const std::wstring& input, const std::wregex& pattern) {
        std::wstring result;
        auto begin = std::wsregex_iterator(input.begin(), input.end(), pattern);
        auto end = std::wsregex_iterator();
        if (begin == end) return input;
        auto previous = begin;
        for (auto it = begin; it != end; ++it) {
            result += it->prefix().str();
            const wchar_t* value = _wgetenv((*it)[1].str().c_str());
            result += value ? value : it->str();
            previous = it;
        }
        result += previous->suffix().str();
        return result;
    };
    const auto flags = std::regex_constants::icase;
    wide = replace_environment_pattern(wide, std::wregex(L"\\$\\{env:([A-Za-z_][A-Za-z0-9_]*)\\}", flags));
    wide = replace_environment_pattern(wide, std::wregex(L"\\$env:([A-Za-z_][A-Za-z0-9_]*)", flags));
    wide = std::regex_replace(wide, std::wregex(L"\\$\\{PWD\\}", flags), L".");
    wide = std::regex_replace(wide, std::wregex(L"\\$PWD(?![A-Za-z0-9_])", flags), L".");
    if (!home.empty()) {
        wide = std::regex_replace(wide, std::wregex(L"\\$\\{HOME\\}", flags), home);
        wide = std::regex_replace(wide, std::wregex(L"\\$HOME(?![A-Za-z0-9_])", flags), home);
        if (!wide.empty() && wide[0] == L'~' && (wide.size() == 1 || wide[1] == L'\\' || wide[1] == L'/')) {
            wide = home + wide.substr(1);
        }
    }
    wchar_t buffer[32768] = {};
    const DWORD length = ExpandEnvironmentStringsW(wide.c_str(), buffer, 32768);
    std::wstring result = (length > 0 && length < 32768) ? std::wstring(buffer, length - 1) : wide;
    return utf8_from_wide(result);
}
void add_risk(std::vector<Risk>& risks, const char* category, const char* title, const char* detail, bool routine = false) {
    risks.push_back({category, title, detail, routine});
}

bool is_python_executable(const std::string& executable) {
    return executable == "python" || executable == "python.exe" || executable == "py" || executable == "py.exe" ||
        executable == "python3" || executable == "python3.exe" || executable == "pythonw" || executable == "pythonw.exe";
}

std::string extract_inline_code(const std::vector<std::string>& tokens, const std::set<std::string>& options) {
    for (std::size_t index = 1; index < tokens.size(); ++index) {
        const std::string flag = lower_ascii(tokens[index]);
        if (options.contains(flag)) {
            std::string code;
            for (std::size_t rest = index + 1; rest < tokens.size(); ++rest) {
                if (!code.empty()) code += " ";
                code += tokens[rest];
            }
            return code;
        }
        for (const std::string& option : options) {
            if (option.size() > 1 && flag.starts_with(option) && flag.size() > option.size()) {
                return tokens[index].substr(option.size());
            }
        }
    }
    return "";
}

// 判断 Python 内联代码是否属于“无害计算/打印”：不访问文件、网络、进程、系统 API，只允许安全标准库与纯计算。
// 判断采取保守白名单：命中任何危险标识符、非白名单导入或双下划线属性都返回 false，交由原有权限流程确认。
bool is_harmless_python_inline(const std::string& raw_code) {
    const std::string original = trim(raw_code);
    if (original.empty() || original.size() > 16000) return false;

    // 去掉普通字符串字面量与注释后再扫描标识符/import，避免 print('os') 这类文本被误判；
    // f-string 可在 {} 中执行表达式，无法静态保证安全，直接交给审批。
    std::string code;
    code.reserve(original.size());
    for (std::size_t index = 0; index < original.size();) {
        const char ch = original[index];
        if (ch == '#') break;
        if (ch == '\'' || ch == '"') {
            // 检查字符串前缀（f/F 表示 f-string；r/u/b 可组合）。
            char prefix[2] = {0, 0};
            std::size_t back = index;
            int count = 0;
            while (back > 0 && count < 2 && std::isalpha(static_cast<unsigned char>(original[back - 1]))) {
                prefix[count++] = original[--back];
            }
            for (int i = 0; i < count; ++i) {
                if (prefix[i] == 'f' || prefix[i] == 'F') return false;
            }
            const bool triple = index + 2 < original.size() && original[index + 1] == ch && original[index + 2] == ch;
            index += triple ? 3 : 1;
            while (index < original.size()) {
                if (original[index] == '\\' && index + 1 < original.size()) { index += 2; continue; }
                if (triple) {
                    if (index + 2 < original.size() && original[index] == ch && original[index + 1] == ch && original[index + 2] == ch) { index += 3; break; }
                    ++index;
                } else {
                    if (original[index] == ch) { ++index; break; }
                    if (original[index] == '\n') return false;
                    ++index;
                }
            }
            code.push_back(' ');
            continue;
        }
        code.push_back(ch);
        ++index;
    }
    code = trim(code);
    if (code.empty()) return true;

    static const std::set<std::string> banned_identifiers = {
        "os", "sys", "pathlib", "shutil", "subprocess", "socket", "ssl", "urllib", "http", "requests", "httpx",
        "ftplib", "smtplib", "poplib", "imaplib", "ctypes", "winreg", "win32", "win32api", "win32con",
        "msvcrt", "multiprocessing", "threading", "asyncio", "psutil", "pip", "ensurepip", "venv",
        "virtualenv", "tempfile", "glob", "pickle", "marshal", "shelve", "dbm", "sqlite3", "webbrowser",
        "tkinter", "pty", "fcntl", "signal", "resource", "mmap", "builtins", "importlib", "runpy",
        "compileall", "dis", "inspect", "gc", "atexit", "open", "eval", "exec", "compile", "getattr",
        "setattr", "delattr", "globals", "locals", "vars", "input", "breakpoint", "execfile", "system",
        "popen", "spawn", "fork", "rmtree", "write_text", "write_bytes", "symlink", "link",
        "attrgetter", "methodcaller", "fileio", "format", "format_map"
    };
    static const std::set<std::string> allowed_modules = {
        "math", "cmath", "statistics", "decimal", "fractions", "random", "itertools", "functools",
        "collections", "heapq", "bisect", "array", "datetime", "time", "zoneinfo", "calendar", "re", "json",
        "csv", "unicodedata", "base64", "binascii", "hashlib", "hmac", "secrets",
        "uuid", "struct", "enum", "dataclasses", "typing", "copy", "pprint", "difflib", "numbers"
    };

    // 扫描标识符：禁止危险模块名/内建函数与任何下划线开头的内部属性（避免 __import__ 以及 _os/_sys 等别名绕过）。
    for (std::size_t index = 0; index < code.size();) {
        const unsigned char ch = static_cast<unsigned char>(code[index]);
        if (std::isalpha(ch) || ch == '_') {
            const std::size_t start = index;
            while (index < code.size()) {
                const unsigned char next = static_cast<unsigned char>(code[index]);
                if (!std::isalnum(next) && next != '_') break;
                ++index;
            }
            const std::string lower = lower_ascii(code.substr(start, index - start));
            if (lower.starts_with("_") || banned_identifiers.contains(lower)) return false;
        } else {
            ++index;
        }
    }

    // 逐条检查 import / from：只允许安全标准库模块；出现无法解析的 import 一律不放行。
    std::size_t statement_start = 0;
    while (statement_start <= code.size()) {
        std::size_t end = code.find_first_of(";\n", statement_start);
        if (end == std::string::npos) end = code.size();
        const std::string statement = trim(code.substr(statement_start, end - statement_start));
        statement_start = end + 1;
        if (statement.empty()) continue;
        auto check_module = [&](std::string module) -> bool {
            module = lower_ascii(trim(module));
            if (module.empty()) return false;
            if (const std::size_t dot = module.find('.'); dot != std::string::npos) module = module.substr(0, dot);
            if (module.empty()) return false;
            for (char c : module) {
                if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') return false;
            }
            return allowed_modules.contains(module);
        };
        if (statement.starts_with("import ")) {
            const std::string rest = trim(statement.substr(7));
            std::size_t part_start = 0;
            while (part_start <= rest.size()) {
                std::size_t comma = rest.find(',', part_start);
                if (comma == std::string::npos) comma = rest.size();
                std::string part = trim(rest.substr(part_start, comma - part_start));
                part_start = comma + 1;
                if (part.empty()) return false;
                const std::size_t as_pos = lower_ascii(part).find(" as ");
                if (as_pos != std::string::npos) part = trim(part.substr(0, as_pos));
                if (!check_module(part)) return false;
            }
        } else if (statement.starts_with("from ")) {
            const std::string rest = trim(statement.substr(5));
            const std::size_t space = rest.find_first_of(" \t");
            if (space == std::string::npos) return false;
            if (!check_module(rest.substr(0, space))) return false;
        } else {
            // 非语句开头的 import（例如 if/try 中动态导入）不可静态判断，保守交给审批。
            const std::string lower = lower_ascii(statement);
            const std::size_t import_pos = lower.find("import");
            if (import_pos != std::string::npos) {
                bool token_import = false;
                if (import_pos > 0 && (std::isalnum(static_cast<unsigned char>(lower[import_pos - 1])) || lower[import_pos - 1] == '_')) token_import = true;
                const std::size_t after = import_pos + 6;
                if (after < lower.size() && (std::isalnum(static_cast<unsigned char>(lower[after])) || lower[after] == '_')) token_import = true;
                if (!token_import) return false;
            }
        }
    }
    return true;
}

void append_issue(std::vector<ValidationIssue>& issues, ValidationIssue issue) {
    for (const ValidationIssue& existing : issues) {
        if (existing.kind == issue.kind && existing.path == issue.path && existing.access == issue.access) return;
    }
    issues.push_back(std::move(issue));
}

bool inline_code_high_risk(const std::string& raw_code) {
    const std::string lower = lower_ascii(raw_code);
    static const std::vector<std::string> patterns = {
        "rmtree", "removedirs", "os.remove", "os.unlink", "os.rmdir", "os.system", "os.popen",
        "shutil.move", "shutil.rmtree", "subprocess", "child_process", "execsync", "spawnsync",
        "process.kill", "taskkill", "stop-process", "stop-computer", "restart-computer",
        "setx", "setenvironmentvariable", "winreg", "reg add", "reg delete", "reg import",
        "reg restore", "reg load", "reg unload", "reg copy", "shutdown", "diskpart", "bcdedit",
        "format-volume", "format c:", "invoke-expression", "downloadstring", "downloadfile",
        "webclient", "httpwebrequest", "ctypes", "fs.rm(", "fs.rmdir(", "fs.unlink(",
        "fs.rmsync", "fs.rmdirsync", "fs.unlinksync"
    };
    for (const std::string& pattern : patterns) {
        if (lower.find(pattern) != std::string::npos) return true;
    }
    return false;
}

void append_inline_code_issues(const std::string& executable, const std::vector<std::string>& tokens, bool allow_inline_code, std::vector<ValidationIssue>& issues) {
    if (allow_inline_code) return;
    // 默认与商业 Agent 一致：普通内联脚本直接放行；只有出现批量删除、系统/环境变量修改、
    // 子进程启动或下载执行等高风险特征时才要求确认。
    if (is_python_executable(executable)) {
        const std::string code = extract_inline_code(tokens, {"-c", "--command"});
        if (!code.empty() && !inline_code_high_risk(code)) return;
    }
    static const std::map<std::string, std::set<std::string>> inline_options = {
        {"python", {"-c", "--command"}}, {"python.exe", {"-c", "--command"}}, {"py", {"-c", "--command"}},
        {"py.exe", {"-c", "--command"}}, {"python3", {"-c", "--command"}}, {"python3.exe", {"-c", "--command"}},
        {"pythonw", {"-c", "--command"}}, {"pythonw.exe", {"-c", "--command"}},
        {"node", {"-e", "--eval", "-p", "--print"}}, {"node.exe", {"-e", "--eval", "-p", "--print"}}
    };
    const auto found = inline_options.find(executable);
    if (found == inline_options.end()) return;
    std::string inline_code;
    for (std::size_t index = 1; index < tokens.size(); ++index) {
        const std::string lowered = lower_ascii(tokens[index]);
        bool matched = false;
        for (const std::string& option : found->second) {
            if (lowered == option) {
                for (std::size_t rest = index + 1; rest < tokens.size(); ++rest) {
                    if (!inline_code.empty()) inline_code += " ";
                    inline_code += tokens[rest];
                }
                matched = true;
                break;
            }
            if (option.size() > 1 && lowered.starts_with(option) && lowered.size() > option.size()) {
                inline_code = tokens[index].substr(option.size());
                matched = true;
                break;
            }
        }
        if (matched) break;
    }
    if (inline_code.empty()) return;
    if (inline_code_high_risk(inline_code)) {
        ValidationIssue issue;
        issue.kind = "inline_code";
        issue.message = "检测到 [" + executable + "] 内联代码包含批量删除/系统修改/子进程/下载执行等高风险操作，需要确认";
        append_issue(issues, std::move(issue));
    }
}

void scan_environment_access(const std::string& command, const std::string& shell, std::vector<ValidationIssue>& issues) {
    auto add = [&](const std::string& message) {
        ValidationIssue issue;
        issue.kind = "environment_access";
        issue.message = message;
        issue.requires_approval = false; // 只记录环境变量读取；持久化修改由 setx / SetEnvironmentVariable / 注册表规则防护
        append_issue(issues, std::move(issue));
    };
    if (shell == "powershell") {
        std::string masked = command;
        bool in_single = false;
        bool in_double = false;
        for (std::size_t index = 0; index < command.size(); ++index) {
            const char c = command[index];
            if (in_single) {
                masked[index] = ' ';
                if (c == '\'') {
                    if (index + 1 < command.size() && command[index + 1] == '\'') {
                        masked[++index] = ' ';
                    } else {
                        in_single = false;
                    }
                }
                continue;
            }
            if (c == '`' && index + 1 < command.size()) {
                masked[index] = ' ';
                masked[++index] = ' ';
                continue;
            }
            if (!in_double && c == '\'') {
                in_single = true;
                masked[index] = ' ';
                continue;
            }
            if (c == '"') in_double = !in_double;
        }
        const std::string lower = lower_ascii(masked);
        if (lower.find("$env:") != std::string::npos || lower.find("${env:") != std::string::npos) {
            add("检测到读取 PowerShell 环境变量（$env:），需要确认");
        }
        if (lower.find("getenvironmentvariable") != std::string::npos) {
            add("检测到读取 .NET 环境变量 API，需要确认");
        }
    } else if (shell == "cmd") {
        for (std::size_t index = 0; index < command.size(); ++index) {
            if (command[index] != '%') continue;
            std::size_t cursor = index + 1;
            if (cursor >= command.size()) break;
            const unsigned char first = static_cast<unsigned char>(command[cursor]);
            if (!std::isalpha(first) && command[cursor] != '_') continue;
            ++cursor;
            while (cursor < command.size()) {
                const unsigned char next = static_cast<unsigned char>(command[cursor]);
                if (!std::isalnum(next) && command[cursor] != '_') break;
                ++cursor;
            }
            if (cursor < command.size() && command[cursor] == '%' && cursor > index + 1) {
                add("检测到读取 CMD 环境变量（%VAR%），需要确认");
                break;
            }
        }
    }
}

struct EmbeddedGroup {
    std::string body;
    bool strict = false;
};

std::size_t find_matching_paren(const std::string& text, std::size_t open_index) {
    int depth = 0;
    char quote = 0;
    bool escaped = false;
    for (std::size_t index = open_index; index < text.size(); ++index) {
        const char c = text[index];
        if (escaped) { escaped = false; continue; }
        if (quote) {
            if (c == quote) {
                if (quote == '\'' && index + 1 < text.size() && text[index + 1] == '\'') {
                    ++index;
                    continue;
                }
                quote = 0;
            } else if (c == '`' && quote == '"') {
                escaped = true;
            }
            continue;
        }
        if (c == '\'' || c == '"') { quote = c; continue; }
        if (c == '(') ++depth;
        else if (c == ')') {
            --depth;
            if (depth == 0) return index;
        }
    }
    return std::string::npos;
}

bool starts_with_dangerous_command(const std::string& body) {
    const std::vector<std::string> tokens = tokenize(trim(body));
    if (tokens.empty()) return false;
    std::size_t head = 0;
    if (tokens.size() >= 3 && tokens[1] == "=" && tokens[0].starts_with("$")) head = 2;
    const std::string executable = canonical_executable(tokens[head]);
    return write_commands().contains(executable) || system_commands().contains(executable) || shell_executables().contains(executable);
}

std::vector<EmbeddedGroup> extract_powershell_embedded(const std::string& command) {
    std::vector<EmbeddedGroup> groups;
    bool in_single = false;
    bool in_double = false;
    for (std::size_t index = 0; index < command.size(); ++index) {
        const char c = command[index];
        if (in_single) {
            if (c == '\'') {
                if (index + 1 < command.size() && command[index + 1] == '\'') ++index;
                else in_single = false;
            }
            continue;
        }
        if (c == '`' && index + 1 < command.size()) {
            ++index;
            continue;
        }
        if (!in_double && c == '\'') {
            in_single = true;
            continue;
        }
        if (c == '"') {
            in_double = !in_double;
            continue;
        }
        if (c == '$' && index + 1 < command.size() && command[index + 1] == '(') {
            const std::size_t close = find_matching_paren(command, index + 1);
            if (close == std::string::npos) {
                groups.push_back({command.substr(index + 2), true});
                break;
            }
            groups.push_back({command.substr(index + 2, close - (index + 2)), true});
            index = close;
            continue;
        }
        if (c == '(' && !in_double) {
            const std::size_t close = find_matching_paren(command, index);
            if (close != std::string::npos) {
                const std::string body = command.substr(index + 1, close - index - 1);
                if (starts_with_dangerous_command(body)) groups.push_back({body, false});
                index = close;
                continue;
            }
        }
    }
    return groups;
}

// 只有真正可能造成批量破坏的删除才打断用户：
// 递归删除、通配符删除、多目标删除，以及管道输入（没有显式单个目标）的删除。
// 工作区内的单文件/空目录删除默认放行，越界写删仍由路径规则拦截。
bool is_bulk_delete(const std::string& /*executable*/, const std::vector<std::string>& tokens) {
    std::size_t head = 0;
    if (tokens.size() >= 3 && tokens[1] == "=" && tokens[0].starts_with("$")) head = 2;
    bool recursive = false;
    bool wildcard = false;
    std::size_t targets = 0;
    for (std::size_t index = head + 1; index < tokens.size(); ++index) {
        const std::string& token = tokens[index];
        const std::string lower = lower_ascii(token);
        if (lower == "-recurse" || lower == "-r" || lower == "-rf" || lower == "-fr" || lower == "--recursive" ||
            lower == "/s" || lower == "-recurse:true") {
            recursive = true;
        }
        if (token.find('*') != std::string::npos || token.find('?') != std::string::npos || token.find(',') != std::string::npos) {
            wildcard = true;
        }
        if (token.starts_with("-") || (token.starts_with("/") && token.size() <= 4)) continue;
        ++targets;
    }
    return recursive || wildcard || targets == 0 || targets >= 2;
}

bool system_modification_command(const std::string& executable, const std::vector<std::string>& tokens) {
    if (system_commands().contains(executable)) {
        if (executable == "schtasks") {
            // schtasks /query 只读；创建/修改/删除/运行计划任务是系统持久化操作。
            for (std::size_t index = 1; index < tokens.size(); ++index) {
                const std::string action = lower_ascii(tokens[index]);
                if (action == "/query" || action == "/?" || action == "-query") return false;
            }
        }
        return true;
    }
    if (executable == "net") {
        std::string action;
        for (std::size_t index = 1; index < tokens.size(); ++index) {
            const std::string lower = lower_ascii(tokens[index]);
            if (!lower.empty() && !lower.starts_with("-") && !lower.starts_with("/")) { action = lower; break; }
        }
        const std::string all = lower_ascii(join_tokens_from(tokens, 1));
        if (action == "user" || action == "localgroup" || action == "group") {
            if (all.find(" /add") != std::string::npos || all.find(" /delete") != std::string::npos ||
                all.find(" /active:") != std::string::npos || all.find(" /password") != std::string::npos) return true;
        }
        if ((action == "start" || action == "stop" || action == "pause" || action == "continue") ||
            action == "share" || action == "use" || action == "accounts") return true;
        return false;
    }
    if (executable == "reg") {
        for (std::size_t index = 1; index < tokens.size(); ++index) {
            const std::string action = lower_ascii(tokens[index]);
            if (action == "query" || action == "export") return false;
            if (action == "add" || action == "delete" || action == "import" || action == "copy" ||
                action == "restore" || action == "load" || action == "unload" || action == "save") return true;
        }
        return false;
    }
    if (executable == "sc") {
        for (std::size_t index = 1; index < tokens.size(); ++index) {
            const std::string action = lower_ascii(tokens[index]);
            if (action == "query" || action == "queryex" || action == "qc" || action == "queryfailure" ||
                action == "getdisplayname" || action == "getkeyname" || action == "enumdepend") return false;
            if (!action.empty() && !action.starts_with("-") && !action.starts_with("/")) return true;
        }
        return false;
    }
    if (executable == "taskkill" || executable == "stop-process" || executable == "kill") {
        static const std::set<std::string> critical = {
            "lsass", "csrss", "wininit", "winlogon", "services", "smss", "registry", "dwm", "fontdrvhost"
        };
        for (const std::string& token : tokens) {
            if (critical.contains(canonical_executable(token))) return true;
        }
        return false;
    }
    return false;
}

} // namespace

CommandValidator::CommandValidator(const CommandPolicy& policy, const WorkspaceManager& workspace, const PermissionManager& permissions)
    : policy_(policy), workspace_(workspace), permissions_(permissions) {
    for (const std::string& item : policy.allowed_executables) allowed_.insert(canonical_executable(item));
    for (const std::string& item : policy.blocked_executables) blocked_.insert(canonical_executable(item));
}

ValidationResult CommandValidator::validate(const std::string& command, std::string shell, const fs::path& cwd) const {
    shell = lower_ascii(trim(shell));
    if (std::find(policy_.allowed_shells.begin(), policy_.allowed_shells.end(), shell) == policy_.allowed_shells.end()) {
        throw PermissionDenied("Shell [" + shell + "] 未在 allowed_shells 中启用。");
    }
    if (trim(command).empty()) throw PermissionDenied("命令不能为空。");
    ValidationResult result;
    if (permissions_.is_full()) return result;

    scan_environment_access(command, shell, result.issues);
    const bool script_block = !policy_.allow_script_blocks && contains_risky_script_block(command);
    const std::vector<std::string> segments = split_command_chains(command, shell);
    if (segments.empty() || std::any_of(segments.begin(), segments.end(), [](const std::string& item) { return trim(item).empty(); })) {
        throw PermissionDenied("命令包含空的连接段，已拒绝执行。");
    }
    auto add_issue = [&](ValidationIssue issue) { append_issue(result.issues, std::move(issue)); };
    static thread_local int nested_validation_depth = 0;
    bool first_segment = true;
    for (const std::string& segment : segments) {
        const std::vector<std::string> tokens = tokenize(segment, shell);
        if (tokens.empty()) throw PermissionDenied("命令包含无法解析的片段。");
        // PowerShell 常见写法：$files = Get-ChildItem ...；按赋值右侧的命令检查（$x = Remove-Item ... 仍会命中风险规则）。
        std::size_t head = 0;
        if (tokens.size() >= 3 && tokens[1] == "=" && tokens[0].starts_with("$")) head = 2;
        const std::string executable = canonical_executable(tokens[head]);
        if (first_segment) {
            result.primary_executable = executable;
            first_segment = false;
        }
        bool nested_handled = false;
        if (shell_executables().contains(executable)) {
            const NestedShellInvocation nested = extract_nested_shell_invocation(executable, tokens);
            if (nested.recognized) {
                nested_handled = true;
                if (nested.has_command) {
                    if (nested_validation_depth >= 4) {
                        ValidationIssue issue;
                        issue.kind = "nested_shell";
                        issue.message = "嵌套 Shell 层数过深，无法完成静态检查，需要确认";
                        add_issue(std::move(issue));
                    } else {
                        ++nested_validation_depth;
                        bool inner_ok = true;
                        ValidationResult inner;
                        try {
                            inner = validate(nested.command, nested.shell, cwd);
                        } catch (const PermissionDenied& error) {
                            inner_ok = false;
                            --nested_validation_depth;
                            ValidationIssue issue;
                            issue.kind = "nested_shell";
                            issue.message = "无法解析嵌套 Shell 命令：" + std::string(error.what());
                            add_issue(std::move(issue));
                        } catch (...) {
                            --nested_validation_depth;
                            throw;
                        }
                        if (inner_ok) {
                            --nested_validation_depth;
                            for (const ValidationIssue& issue : inner.issues) append_issue(result.issues, issue);
                            result.risks.insert(result.risks.end(), inner.risks.begin(), inner.risks.end());
                        }
                    }
                }
            }
        }
        const bool ruled = permissions_.command_rule_matches(executable);
        if (ruled) {
            // 用户已选择「始终允许」该程序：跳过程序级白名单检查，但仍执行高风险分类、路径与环境变量边界检查。
        } else {
            result.has_unruled_segments = true;
            if (script_block && !nested_handled) {
                ValidationIssue issue;
                issue.kind = "script_block";
                issue.message = "检测到未检查的脚本块或高风险 .NET 静态调用";
                add_issue(std::move(issue));
            }
            bool program_flagged = false;
            if (!nested_handled) {
                if (blocked_.contains(executable)) {
                    ValidationIssue issue;
                    issue.kind = "blocked_executable";
                    issue.message = "命令 [" + tokens.front() + "] 在 blocked_executables 禁止列表中";
                    add_issue(std::move(issue));
                    program_flagged = true;
                }
                if (shell_executables().contains(executable) && !policy_.allow_nested_shell) {
                    ValidationIssue issue;
                    issue.kind = "nested_shell";
                    issue.message = "检测到嵌套 Shell 调用 [" + tokens.front() + "]";
                    add_issue(std::move(issue));
                    program_flagged = true;
                }
                if (!program_flagged && !allowed_.contains(executable)) {
                    ValidationIssue issue;
                    issue.kind = "not_allowed";
                    issue.message = "命令 [" + tokens[head] + "] 不在 allowed_executables 允许列表中";
                    issue.requires_approval = false; // 默认 ask 模式按风险审批，不再按白名单逐条拦截普通程序
                    add_issue(std::move(issue));
                }
            }
            append_inline_code_issues(executable, tokens, policy_.allow_inline_code, result.issues);
        }
        const auto command_risks = classify_risks(executable, segment, tokens);
        result.risks.insert(result.risks.end(), command_risks.begin(), command_risks.end());
        if (policy_.restrict_paths_to_workspace && !nested_handled) validate_paths(executable, tokens, cwd, result.issues, shell);
    }
    if (shell == "powershell") validate_embedded_commands(command, cwd, 1, result);
    std::vector<Risk> unique;
    std::set<std::pair<std::string, std::string>> seen;
    for (Risk risk : result.risks) {
        const auto key = std::make_pair(risk.category, risk.title);
        if (seen.insert(key).second) unique.push_back(std::move(risk));
    }
    result.risks = std::move(unique);
    return result;
}

void CommandValidator::validate_paths(const std::string& executable, const std::vector<std::string>& tokens, const fs::path& cwd, std::vector<ValidationIssue>& issues, const std::string& shell) const {
    auto add_issue = [&](ValidationIssue issue) { append_issue(issues, std::move(issue)); };
    struct PathCandidate {
        std::string value;
        std::string access;
        bool check_as_path = false;
    };
    auto check_candidate = [&](const std::string& raw_token, const PathCandidate& candidate_in) {
        PathCandidate candidate = candidate_in;
        if (candidate.value.empty()) return;
        const ProviderKind provider = provider_kind(candidate.value);
        if (provider == ProviderKind::environment) {
            ValidationIssue issue;
            issue.kind = "environment_access";
            issue.message = "检测到读取环境变量 [" + raw_token + "]";
            issue.requires_approval = false; // 读取环境变量不打断；只拦持久化修改
            add_issue(std::move(issue));
            return;
        }
        if (provider == ProviderKind::other) {
            const std::string lower_exec = lower_ascii(executable);
            const bool mutating = write_commands().contains(executable) || system_commands().contains(executable) ||
                lower_exec.starts_with("set-") || lower_exec.starts_with("new-") || lower_exec.starts_with("remove-") ||
                lower_exec.starts_with("clear-") || lower_exec.starts_with("add-");
            ValidationIssue issue;
            issue.kind = "provider_path";
            issue.message = "检测到 PowerShell Provider 路径 [" + raw_token + "]";
            issue.requires_approval = mutating;
            add_issue(std::move(issue));
            return;
        }
        if (!candidate.check_as_path) return;
        const std::size_t scheme_pos = candidate.value.find("://");
        if (scheme_pos != std::string::npos) {
            const std::string scheme = lower_ascii(candidate.value.substr(0, scheme_pos));
            if (scheme == "http" || scheme == "https") return;
            if (scheme == "file") {
                // file:// 指向本地文件，转成真实路径后走工作区边界检查（curl/git 等默认允许程序借此读任意文件）。
                std::string local = candidate.value.substr(scheme_pos + 3);
                if (local.size() >= 3 && local[0] == '/' && std::isalpha(static_cast<unsigned char>(local[1])) && local[2] == ':') {
                    local.erase(0, 1); // file:///C:/path → C:/path
                } else {
                    while (!local.empty() && local.front() == '/') local.erase(0, 1);
                    local = "\\\\" + local; // file://server/share → \\server\share
                }
                std::replace(local.begin(), local.end(), '/', '\\');
                candidate.value = local;
                candidate.check_as_path = true;
                if (candidate.access.empty()) candidate.access = "read";
            } else {
                ValidationIssue issue;
                issue.kind = "url_protocol";
                issue.message = "检测到非 HTTP(S) 协议 URL [" + scheme + "://]，可能读取本地文件或探测内网，需要确认";
                add_issue(std::move(issue));
                return;
            }
        }
        const std::string expanded = expand_path_variables(candidate.value);
        const std::string required = !candidate.access.empty()
            ? candidate.access
            : (write_commands().contains(executable) ? "write" : "read");
        if (has_unresolved_dynamic_path(expanded)) {
            ValidationIssue issue;
            issue.kind = "dynamic_path";
            issue.message = "无法静态确认动态路径 [" + raw_token + "]";
            issue.requires_approval = required == "write";
            add_issue(std::move(issue));
            return;
        }
        const fs::path resolved = workspace_.resolve(expanded, cwd);
        const PathCheck check = workspace_.check_path(resolved, required, cwd);
        if (check.allowed || permissions_.path_allowed(resolved, required)) return;
        fs::path rule_dir;
        if (check.root_denied && !check.matched_root.empty()) rule_dir = check.matched_root;
        else if (fs::is_directory(resolved)) rule_dir = resolved;
        else rule_dir = resolved.parent_path().empty() ? resolved : resolved.parent_path();
        ValidationIssue issue;
        issue.kind = "path";
        issue.path = path_text(resolved);
        issue.access = required;
        issue.rule_dir = path_text(rule_dir);
        issue.root_denied = check.root_denied;
        issue.matched_root = check.root_denied ? path_text(check.matched_root) : "";
        issue.message = check.root_denied
            ? "工作区 [" + path_text(check.matched_root) + "] 不允许" + access_label(required) + "：" + path_text(resolved)
            : "路径超出已授权工作区：" + path_text(resolved);
        issue.requires_approval = required == "write"; // 读取任意路径默认放行；越界写入仍确认
        add_issue(std::move(issue));
    };

    std::string redirection_access;
    std::string pending_access;
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const std::string& token = tokens[index];
        bool redirection_target = false;
        std::string access;
        if (token == ">" || token == ">>") { redirection_access = "write"; continue; }
        if (token == "<") { redirection_access = "read"; continue; }
        if (!redirection_access.empty()) {
            redirection_target = true;
            access = redirection_access;
            redirection_access.clear();
        }
        if (index == 0) continue;
        if (token.size() >= 2 && token.front() == '&' && std::all_of(token.begin() + 1, token.end(), [](unsigned char c) { return std::isdigit(c); })) continue;

        if (redirection_target) {
            check_candidate(token, {token, access, true});
            continue;
        }
        if (token.starts_with("-")) {
            const std::size_t separator = token.find_first_of("=:");
            if (separator != std::string::npos && separator + 1 < token.size()) {
                const std::string flag = token.substr(0, separator);
                std::string value = token.substr(separator + 1);
                std::string hint = option_flag_access(executable, flag);
                if (value.starts_with("@")) {
                    value.erase(0, 1);
                    if (hint.empty()) hint = "read";
                }
                const bool check_as_path = looks_like_path_shape(value) || option_suggests_path(flag) || !value.empty() && value.find("://") == std::string::npos && !value.empty() && token.find("=@") != std::string::npos;
                check_candidate(token, {value, hint, check_as_path});
            } else {
                const std::string hint = option_flag_access(executable, token);
                if (!hint.empty()) pending_access = hint;
            }
            continue;
        }
        if (token.starts_with("/")) {
            // PowerShell 用 '-' 作开关，'/xxx' 是当前盘根相对路径，必须按路径检查。
            // CMD 中 '/s' '/MIR' 这类短开关跳过；但 '/Windows/win.ini' '/Windows' 等根相对路径仍要检查。
            const bool cmd_switch = shell == "cmd" && token.size() <= 4 &&
                std::all_of(token.begin() + 1, token.end(), [](unsigned char c) { return std::isalnum(c) || c == '?'; });
            if (cmd_switch) continue;
        }

        std::string value = token;
        std::string hint = pending_access;
        const bool had_pending = !pending_access.empty();
        pending_access.clear();
        bool check_as_path = false;
        bool force_path = had_pending;
        const std::size_t equals = value.find('=');
        if (equals != std::string::npos && equals > 0 && equals + 1 < value.size()) {
            const std::string left = lower_ascii(value.substr(0, equals));
            std::string right = value.substr(equals + 1);
            const bool right_at = right.starts_with("@");
            if (right_at) right.erase(0, 1);
            const bool left_path_key = option_suggests_path(left) || left == "file" || left == "filename";
            const bool right_shape = looks_like_path_shape(right);
            if (left_path_key || right_at || right_shape) {
                value = right;
                check_as_path = true;
                if (right_at || left_path_key) force_path = true;
                if (right_at && hint.empty()) hint = "read";
            } else {
                check_as_path = looks_like_path(value, executable, false);
            }
        } else if (value.starts_with("@")) {
            value.erase(0, 1);
            check_as_path = true;
            force_path = true;
            if (hint.empty()) hint = "read";
        } else {
            check_as_path = looks_like_path(value, executable, false);
        }
        if (had_pending) check_as_path = true;
        check_candidate(token, {value, hint, check_as_path || force_path});
    }
}

void CommandValidator::validate_embedded_commands(const std::string& command, const fs::path& cwd, int depth, ValidationResult& result) const {
    auto add_issue = [&](ValidationIssue issue) { append_issue(result.issues, std::move(issue)); };
    if (depth > 4) {
        ValidationIssue issue;
        issue.kind = "subexpression";
        issue.message = "检测到嵌套过深的 PowerShell 子表达式，需要确认";
        add_issue(std::move(issue));
        return;
    }
    const std::vector<EmbeddedGroup> groups = extract_powershell_embedded(command);
    for (const EmbeddedGroup& group : groups) {
        if (trim(group.body).empty()) continue;
        std::vector<std::string> segments;
        try {
            segments = split_command_chains(group.body, "powershell");
        } catch (const PermissionDenied&) {
            ValidationIssue issue;
            issue.kind = "subexpression";
            issue.message = "无法解析 PowerShell 子表达式，需要确认";
            add_issue(std::move(issue));
            continue;
        }
        for (const std::string& segment : segments) {
            const std::string trimmed = trim(segment);
            if (trimmed.empty()) continue;
            const std::vector<std::string> tokens = tokenize(trimmed);
            if (tokens.empty()) continue;
            std::size_t head = 0;
            if (tokens.size() >= 3 && tokens[1] == "=" && tokens[0].starts_with("$")) head = 2;
            const std::string executable = canonical_executable(tokens[head]);
            const unsigned char first = static_cast<unsigned char>(trimmed.front());
            const bool command_like = head == 2 || std::isalpha(first) || first == '_' || first == '\\' || first == '/' || first == '.';
            if (shell_executables().contains(executable) && !policy_.allow_nested_shell) {
                ValidationIssue issue;
                issue.kind = "nested_shell";
                issue.message = "子表达式中检测到嵌套 Shell 调用 [" + tokens[head] + "]";
                add_issue(std::move(issue));
            }
            if (blocked_.contains(executable)) {
                ValidationIssue issue;
                issue.kind = "blocked_executable";
                issue.message = "子表达式中的命令 [" + tokens[head] + "] 在禁止列表中";
                add_issue(std::move(issue));
            } else if (group.strict && command_like && !allowed_.contains(executable)) {
                ValidationIssue issue;
                issue.kind = "not_allowed";
                issue.message = "子表达式中的命令 [" + tokens[head] + "] 不在 allowed_executables 允许列表中";
                issue.requires_approval = false;
                add_issue(std::move(issue));
            }
            append_inline_code_issues(executable, tokens, policy_.allow_inline_code, result.issues);
            const auto risks = classify_risks(executable, segment, tokens);
            bool high_risk = false;
            for (const Risk& risk : risks) {
                if (!risk.routine) high_risk = true;
                result.risks.push_back(risk);
            }
            if (high_risk) {
                ValidationIssue issue;
                issue.kind = "subexpression";
                issue.message = "PowerShell 子表达式包含高风险操作 [" + tokens[head] + "]，需要确认";
                add_issue(std::move(issue));
            }
            if (policy_.restrict_paths_to_workspace) validate_paths(executable, tokens, cwd, result.issues, "powershell");
            if (depth < 4) validate_embedded_commands(segment, cwd, depth + 1, result);
        }
    }
}

std::string canonical_executable(const std::string& value) {
    std::string cleaned = trim(value);
    if (cleaned.size() >= 2 && ((cleaned.front() == '"' && cleaned.back() == '"') || (cleaned.front() == '\'' && cleaned.back() == '\''))) {
        cleaned = cleaned.substr(1, cleaned.size() - 2);
    }
    const std::size_t position = cleaned.find_last_of("\\/");
    std::string name = lower_ascii(position == std::string::npos ? cleaned : cleaned.substr(position + 1));
    // Windows 可执行文件常带 .exe / .cmd / .bat 后缀；统一成无后缀的命令名，
    // 避免 curl.exe 与 curl、powershell.exe 与 powershell 被当成两个程序而触发误拦截/规则失效。
    static const std::vector<std::string> suffixes = {".exe", ".cmd", ".bat", ".com"};
    for (const std::string& suffix : suffixes) {
        if (name.size() > suffix.size() && name.ends_with(suffix)) {
            name.resize(name.size() - suffix.size());
            break;
        }
    }
    return name;
}

std::vector<std::string> split_command_chains(const std::string& command, const std::string& shell) {
    std::vector<std::string> segments;
    std::string current;
    char quote = 0;
    std::size_t index = 0;
    while (index < command.size()) {
        const char c = command[index];
        const char following = index + 1 < command.size() ? command[index + 1] : '\0';
        const char previous = index > 0 ? command[index - 1] : '\0';
        if (quote) {
            current.push_back(c);
            if (c == quote) quote = 0;
            ++index;
            continue;
        }
        // CMD 中单引号是普通字符（不是引号）；只有 PowerShell 把 ' 当字符串引号。
        if (c == '"' || (shell != "cmd" && c == '\'')) {
            quote = c;
            current.push_back(c);
            ++index;
            continue;
        }
        if ((shell == "cmd" && c == '^') || (shell == "powershell" && c == '`')) {
            current.push_back(c);
            if (following) current.push_back(following);
            index += following ? 2 : 1;
            continue;
        }
        if (c == '\r' || c == '\n') {
            segments.push_back(current);
            current.clear();
            ++index;
            continue;
        }
        const bool redirection_ampersand = c == '&' && (previous == '>' || previous == '<');
        if ((c == '&' || c == '|') && !redirection_ampersand) {
            segments.push_back(current);
            current.clear();
            index += following == c ? 2 : 1;
            continue;
        }
        if (shell == "powershell" && c == ';') {
            segments.push_back(current);
            current.clear();
            ++index;
            continue;
        }
        current.push_back(c);
        ++index;
    }
    if (quote) throw PermissionDenied("命令包含未闭合的引号。");
    segments.push_back(current);
    return segments;
}

std::vector<std::string> tokenize(const std::string& segment, const std::string& shell) {
    std::vector<std::string> tokens;
    std::string current;
    char quote = 0;
    std::size_t index = 0;
    auto flush = [&] { if (!current.empty()) { tokens.push_back(current); current.clear(); } };
    while (index < segment.size()) {
        const char c = segment[index];
        const char following = index + 1 < segment.size() ? segment[index + 1] : '\0';
        if (quote) {
            if (c == quote) quote = 0;
            else current.push_back(c);
            ++index;
            continue;
        }
        if (c == '"' || (shell != "cmd" && c == '\'')) { quote = c; ++index; continue; }
        if ((shell == "cmd" && c == '^') || (shell != "cmd" && c == '`')) {
            if (following) current.push_back(following);
            index += following ? 2 : 1;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) { flush(); ++index; continue; }
        if (c == '>' || c == '<') {
            flush();
            if (following == c) { tokens.push_back(std::string(2, c)); index += 2; }
            else { tokens.push_back(std::string(1, c)); ++index; }
            continue;
        }
        current.push_back(c);
        ++index;
    }
    flush();
    return tokens;
}

std::vector<Risk> classify_risks(const std::string& executable, const std::string& segment, const std::vector<std::string>& tokens) {
    std::vector<Risk> risks;
    const std::string lowered = lower_ascii(segment);
    if (delete_commands().contains(executable)) {
        if (is_bulk_delete(executable, tokens)) add_risk(risks, "delete", "批量删除", "递归、通配符、多目标或管道删除可能一次删除大量文件。");
        else add_risk(risks, "delete", "删除单个文件或目录", "仅删除工作区内的单个目标。", true);
    }
    if (overwrite_commands().contains(executable)) add_risk(risks, "overwrite", "覆盖或移动", "该命令可能覆盖、移动或重命名已有内容。", true);
    if (format_commands().contains(executable)) add_risk(risks, "format", "格式化", "该命令可能清除整个卷上的数据。");
    if (permission_commands().contains(executable)) add_risk(risks, "permission", "权限或所有者修改", "该命令可能改变文件 ACL 或系统权限。");
    if (system_modification_command(executable, tokens)) add_risk(risks, "system", "系统级修改", "该命令可能修改系统状态、服务、进程、环境变量或注册表。");
    if (std::any_of(tokens.begin(), tokens.end(), [](const std::string& token) { return token == ">" || token == ">>"; })) {
        add_risk(risks, "overwrite", "重定向写入", "输出重定向会创建、覆盖或追加文件。", true);
    }
    if (executable == "new-item" && std::any_of(tokens.begin(), tokens.end(), [](const std::string& token) { return iequals(token, "-force"); })) {
        add_risk(risks, "overwrite", "强制创建", "New-Item -Force 可能覆盖已有项目。", true);
    }
    if (executable == "git") {
        if (lowered.find("reset") != std::string::npos && lowered.find("--hard") != std::string::npos) add_risk(risks, "overwrite", "Git 硬重置", "git reset --hard 会丢弃工作区和暂存区修改。");
        if (lowered.find("clean") != std::string::npos && lowered.find("-f") != std::string::npos) add_risk(risks, "delete", "Git 清理", "git clean -f 可能删除未跟踪文件。");
        if ((lowered.find("checkout") != std::string::npos || lowered.find("restore") != std::string::npos) && std::find(tokens.begin(), tokens.end(), "--") != tokens.end()) add_risk(risks, "overwrite", "Git 恢复", "该命令可能丢弃工作区修改。");
        if (lowered.find("push") != std::string::npos && (lowered.find("--force") != std::string::npos || lowered.find(" -f") != std::string::npos)) add_risk(risks, "system", "Git 强制推送", "强制推送可能重写远程历史。");
        if (lowered.find("config") != std::string::npos && (lowered.find("--global") != std::string::npos || lowered.find("--system") != std::string::npos)) add_risk(risks, "system", "Git 全局配置", "git config --global/--system 会修改用户或系统级 Git 配置，可能影响后续所有仓库（如 core.sshCommand 可致代码执行）。");
    }
    if (executable == "robocopy" && std::any_of(tokens.begin(), tokens.end(), [](const std::string& token) {
            return iequals(token, "/mir") || iequals(token, "/purge");
        })) {
        add_risk(risks, "delete", "镜像同步删除", "robocopy /MIR 或 /PURGE 会删除目标目录中源不存在的文件，等同于破坏性同步。");
    }
    return risks;
}

} // namespace cmdagent
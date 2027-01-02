#include "cmdagent/cli.hpp"

#include <conio.h>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwctype>
#include <future>
#include <optional>

#include "cmdagent/agent.hpp"
#include "cmdagent/mcp.hpp"
#include "cmdagent/prompts.hpp"
#include "cmdagent/reasoning.hpp"
#include "cmdagent/roles.hpp"
#include "cmdagent/search.hpp"
#include "cmdagent/update.hpp"
#include "cmdagent/session.hpp"
#include "cmdagent/skills.hpp"

#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#ifndef ENABLE_VIRTUAL_TERMINAL_INPUT
#define ENABLE_VIRTUAL_TERMINAL_INPUT 0x0200
#endif

namespace cmdagent {
namespace {

const char* kVersion = kAppVersion;

// ---------------------------------------------------------------------------
// 颜色与输出
// ---------------------------------------------------------------------------

bool g_color = false;
bool g_vt_enabled = false;
std::mutex g_output_mutex;

std::atomic<bool> g_prompt_active{true};
std::atomic<bool> g_exit_requested{false};
std::atomic<int> g_cancel_presses{0};

std::string paint(const char* code, const std::string& text) {
    if (!g_color || !code || !*code) return text;
    return std::string("\x1b[") + code + "m" + text + "\x1b[0m";
}
std::string bold(const std::string& text) { return paint("1", text); }
std::string dim(const std::string& text) { return paint("2", text); }
std::string red(const std::string& text) { return paint("31", text); }
std::string green(const std::string& text) { return paint("32", text); }
std::string yellow(const std::string& text) { return paint("33", text); }
std::string blue(const std::string& text) { return paint("34", text); }
std::string magenta(const std::string& text) { return paint("35", text); }
std::string cyan(const std::string& text) { return paint("36", text); }
std::string gray(const std::string& text) { return paint("90", text); }

void out(const std::string& text) {
    std::lock_guard<std::mutex> lock(g_output_mutex);
    std::cout << text << std::flush;
}
void out_line(const std::string& text = {}) { out(text + "\n"); }
void err_line(const std::string& text) {
    std::lock_guard<std::mutex> lock(g_output_mutex);
    std::cerr << text << "\n" << std::flush;
}

void enable_virtual_terminal(bool no_color) {
    g_vt_enabled = false;
    g_color = false;
    HANDLE handle = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &mode)) {
        // Windows 10 1511+ 支持虚拟终端序列；旧版控制台（Win7/Win8 或部分精简环境）SetConsoleMode 会失败，
        // 此时绝不能输出 ANSI 转义码（否则终端显示乱码），全部回退为纯文本 + 老式控制台 API。
        const DWORD desired = mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_PROCESSED_OUTPUT;
        BOOL ok = TRUE;
        if ((mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) == 0) ok = SetConsoleMode(handle, desired);
        if (ok) {
            DWORD verify = 0;
            if (GetConsoleMode(handle, &verify) && (verify & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0) {
                g_vt_enabled = true;
                g_color = true;
            } else if (verify != mode) {
                SetConsoleMode(handle, mode);
            }
        }
    }
    if (no_color) g_color = false;
    if (const auto value = environment_value("NO_COLOR")) {
        if (!value->empty()) g_color = false;
    }
}

BOOL WINAPI console_ctrl_handler(DWORD control_type) {
    if (control_type == CTRL_C_EVENT || control_type == CTRL_BREAK_EVENT) {
        if (g_prompt_active.load()) {
            g_exit_requested.store(true);
            set_cancel_requested(true);
            return TRUE;
        }
        set_cancel_requested(true);
        if (g_cancel_presses.fetch_add(1) == 0) return TRUE; // 第一次：请求取消当前任务
        return FALSE;                                        // 第二次：默认终止
    }
    return FALSE;
}

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

std::string json_string(const json& object, const char* key, const std::string& fallback = {}) {
    if (object.is_object() && object.contains(key) && object.at(key).is_string()) return object.at(key).get<std::string>();
    return fallback;
}
int json_int(const json& object, const char* key, int fallback) {
    if (!object.is_object() || !object.contains(key)) return fallback;
    const json& value = object.at(key);
    if (value.is_number_integer()) return value.get<int>();
    if (value.is_number_unsigned()) return static_cast<int>(value.get<unsigned int>());
    if (value.is_number_float()) return static_cast<int>(value.get<double>());
    return fallback;
}
bool json_bool(const json& object, const char* key, bool fallback) {
    if (!object.is_object() || !object.contains(key) || !object.at(key).is_boolean()) return fallback;
    return object.at(key).get<bool>();
}
double json_double(const json& object, const char* key, double fallback) {
    if (!object.is_object() || !object.contains(key) || !object.at(key).is_number()) return fallback;
    return object.at(key).get<double>();
}

bool is_digits(const std::string& text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

std::string collapse(std::string text, std::size_t limit) {
    std::string result;
    bool space = false;
    for (char c : text) {
        if (c == '\r' || c == '\n' || c == '\t') { space = !result.empty(); continue; }
        if (space) { result.push_back(' '); space = false; }
        result.push_back(c);
    }
    bool truncated = false;
    const std::string shortened = utf8_prefix(result, limit, truncated);
    return shortened + (truncated ? "…" : "");
}

std::string first_lines(const std::string& text, int max_lines, std::size_t max_chars) {
    std::istringstream stream(text);
    std::string line;
    std::string result;
    int count = 0;
    std::size_t total = 0;
    while (std::getline(stream, line) && count < max_lines && total < max_chars) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (trim(line).empty()) continue;
        if (line.size() > 240) {
            bool cut = false;
            line = utf8_prefix(line, 240, cut) + "…";
        }
        result += (result.empty() ? "     " : "\n     ") + dim(line);
        total += line.size();
        ++count;
    }
    return result;
}

// ---------------------------------------------------------------------------
// 思考/等待动画
// ---------------------------------------------------------------------------

class Spinner {
public:
    ~Spinner() { stop(); }
    void start(const std::string& label) {
        if (!stdout_is_console() || !g_vt_enabled) return;
        stop();
        label_ = label;
        started_ = std::chrono::steady_clock::now();
        running_.store(true);
        active_ = true;
        thread_ = std::thread([this] { run(); });
    }
    void stop() {
        if (!running_.exchange(false)) return;
        if (thread_.joinable()) thread_.join();
        if (active_) {
            std::lock_guard<std::mutex> lock(g_output_mutex);
            std::cout << "\r\x1b[2K" << std::flush;
            active_ = false;
        }
    }
    void set_label(const std::string& label) { std::lock_guard<std::mutex> lock(g_output_mutex); label_ = label; }

private:
    void run() {
        static const char* frames[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
        int frame = 0;
        while (running_.load()) {
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
            char buffer[64];
            std::snprintf(buffer, sizeof(buffer), " %.1fs", elapsed);
            std::lock_guard<std::mutex> lock(g_output_mutex);
            if (!running_.load()) break;
            std::cout << "\r\x1b[2K" << cyan(frames[frame % 10]) << " " << dim(label_ + "…") << yellow("  Ctrl+C 取消") << dim(buffer) << std::flush;
            ++frame;
            std::this_thread::sleep_for(std::chrono::milliseconds(90));
        }
    }
    std::atomic<bool> running_{false};
    bool active_ = false;
    std::thread thread_;
    std::string label_;
    std::chrono::steady_clock::time_point started_{};
};

void clear_current_line() {
    if (!stdout_is_console()) { out("\n"); return; }
    if (g_vt_enabled) out("\r\x1b[2K");
    else out("\r        \r");
}

// ---------------------------------------------------------------------------
// 工具调用 / 结果的可视化
// ---------------------------------------------------------------------------

void render_tool_call(const std::string& name, const std::string& raw_arguments) {
    json args = json::object();
    bool parsed = true;
    try {
        args = json::parse(raw_arguments);
    } catch (const std::exception&) {
        parsed = false;
    }
    if (!parsed || !args.is_object()) args = json::object();
    auto arg = [&](const char* key) { return json_string(args, key); };
    std::string detail;
    if (name == "run_command") {
        detail = collapse(arg("command"), 160);
        const std::string shell = arg("shell");
        const std::string cwd = arg("cwd");
        if (!shell.empty()) detail += dim(" · " + shell);
        if (!cwd.empty()) detail += dim(" · cwd=" + cwd);
    } else if (name == "read_file") {
        detail = arg("path");
        const int offset = json_int(args, "offset", 1);
        const int limit = json_int(args, "limit", 0);
        if (offset > 1 || limit > 0) detail += dim(" · 行 " + std::to_string(offset) + (limit > 0 ? "+" + std::to_string(limit) : "…"));
    } else if (name == "write_file") {
        detail = arg("path") + dim(" · " + std::to_string(arg("content").size()) + " 字节");
        if (json_bool(args, "append", false)) detail += dim(" · 追加");
    } else if (name == "edit_file") {
        detail = arg("path");
    } else if (name == "list_directory") {
        detail = arg("path");
    } else if (name == "make_directory") {
        detail = arg("path");
    } else if (name == "glob") {
        detail = arg("pattern");
        const std::string path = arg("path");
        if (!path.empty() && path != ".") detail += dim(" · " + path);
    } else if (name == "grep") {
        detail = arg("pattern");
        const std::string path = arg("path");
        if (!path.empty() && path != ".") detail += dim(" · " + path);
    } else {
        detail = collapse(raw_arguments, 120);
    }
    out("\n" + green("● ") + bold(name) + "(" + cyan(detail) + ")\n");
    if (name == "edit_file") {
        const std::string old_text = arg("old_string");
        const std::string new_text = arg("new_string");
        out("   " + red("- " + collapse(old_text, 100)) + "\n");
        out("   " + green("+ " + collapse(new_text, 100)) + "\n");
    }
}

void result_line(const std::string& summary) { out("  " + gray("↳ ") + summary + "\n"); }

void render_tool_result(const std::string& name, const std::string& raw_result) {
    json payload;
    bool parsed = true;
    try {
        payload = json::parse(raw_result);
    } catch (const std::exception&) {
        parsed = false;
    }
    if (parsed && payload.is_object() && payload.contains("error")) {
        const std::string type = json_string(payload, "type", "tool_error");
        const std::string message = json_string(payload, "error");
        if (type == "cancelled") result_line(yellow("已取消：") + collapse(message, 240));
        else result_line(red("错误：") + collapse(message, 300));
        return;
    }
    if (!parsed || !payload.is_object()) {
        result_line(collapse(raw_result, 300));
        return;
    }
    if (name == "run_command" && payload.contains("exit_code")) {
        const int exit_code = json_int(payload, "exit_code", -1);
        const bool timed_out = json_bool(payload, "timed_out", false);
        const double duration = json_double(payload, "duration_seconds", 0.0);
        char buffer[48];
        std::snprintf(buffer, sizeof(buffer), "%.1fs", duration);
        std::string summary = exit_code == 0 ? green("完成") : red("退出码 " + std::to_string(exit_code));
        if (timed_out) summary += yellow(" · 超时");
        summary += dim(std::string(" · ") + buffer);
        result_line(summary);
        const std::string stdout_text = json_string(payload, "stdout");
        const std::string stderr_text = json_string(payload, "stderr");
        if (!trim(stdout_text).empty()) {
            const std::string preview = first_lines(stdout_text, 6, 600);
            if (!preview.empty()) out(preview + "\n");
        }
        if (!trim(stderr_text).empty()) {
            const std::string preview = first_lines(stderr_text, 4, 400);
            if (!preview.empty()) out(dim("[stderr] ") + preview + "\n");
        }
        return;
    }
    if (name == "read_file" && payload.contains("content")) {
        const int total_lines = json_int(payload, "total_lines", 0);
        const int start_line = json_int(payload, "start_line", 1);
        const int end_line = json_int(payload, "end_line", total_lines);
        std::string summary = "读取 " + json_string(payload, "path");
        if (total_lines == 0) summary += dim(" · 空文件");
        else if (start_line == 1 && end_line == total_lines) summary += dim(" · " + std::to_string(total_lines) + " 行");
        else summary += dim(" · 第 " + std::to_string(start_line) + "-" + std::to_string(end_line) + " 行（共 " + std::to_string(total_lines) + " 行）");
        if (json_bool(payload, "truncated", false)) summary += yellow(" · 已截断");
        result_line(summary);
        return;
    }
    if (name == "write_file") {
        result_line("已写入 " + std::to_string(json_int(payload, "written_chars", 0)) + " 字节 → " + json_string(payload, "path") +
                    (json_bool(payload, "overwritten", false) ? dim("（覆盖）") : ""));
        return;
    }
    if (name == "edit_file") {
        result_line("已替换 " + std::to_string(json_int(payload, "replaced", 1)) + " 处 → " + json_string(payload, "path"));
        return;
    }
    if (name == "list_directory" && payload.contains("entries") && payload.at("entries").is_array()) {
        const int total = json_int(payload, "total_entries", 0);
        const int shown = static_cast<int>(payload.at("entries").size());
        std::string summary = "共 " + std::to_string(total) + " 项";
        if (json_bool(payload, "truncated", false)) summary += dim("（显示前 " + std::to_string(shown) + " 项）");
        result_line(summary);
        std::string preview;
        int count = 0;
        for (const json& entry : payload.at("entries")) {
            if (count++ >= 10) break;
            if (!entry.is_object()) continue;
            const bool directory = json_string(entry, "type") == "directory";
            const std::string item = json_string(entry, "name");
            preview += (preview.empty() ? "     " : "  ") + (directory ? blue(item + "/") : item);
        }
        if (!preview.empty()) out(preview + "\n");
        return;
    }
    if (name == "make_directory") {
        result_line("已创建目录 " + json_string(payload, "path"));
        return;
    }
    if (name == "glob" && payload.contains("matches") && payload.at("matches").is_array()) {
        std::string summary = "匹配 " + std::to_string(json_int(payload, "count", static_cast<int>(payload.at("matches").size()))) + " 个文件";
        if (json_bool(payload, "truncated", false)) summary += yellow("（已截断）");
        result_line(summary);
        std::string preview;
        int count = 0;
        for (const json& item : payload.at("matches")) {
            if (count++ >= 5) break;
            if (!item.is_string()) continue;
            preview += (preview.empty() ? "     " : "\n     ") + dim(item.get<std::string>());
        }
        if (!preview.empty()) out(preview + "\n");
        return;
    }
    if (name == "grep" && payload.contains("matches") && payload.at("matches").is_array()) {
        std::string summary = "匹配 " + std::to_string(json_int(payload, "count", static_cast<int>(payload.at("matches").size()))) + " 处";
        if (json_bool(payload, "truncated", false)) summary += yellow("（已截断）");
        result_line(summary);
        std::string preview;
        int count = 0;
        for (const json& item : payload.at("matches")) {
            if (count++ >= 4) break;
            if (!item.is_object()) continue;
            preview += (preview.empty() ? "     " : "\n     ") + dim(json_string(item, "file") + ":" + std::to_string(json_int(item, "line", 0)) + "  ") +
                collapse(json_string(item, "text"), 100);
        }
        if (!preview.empty()) out(preview + "\n");
        return;
    }
    result_line(collapse(raw_result, 300));
}

// ---------------------------------------------------------------------------
// 会话视图渲染器（把 Agent 事件转成终端输出）
// ---------------------------------------------------------------------------

struct ConsoleRenderer {
    Spinner spinner;
    bool show_reasoning = true; // 对应配置 ui.show_reasoning：关闭后不展示模型的思考过程
    bool text_open = false;
    bool reasoning_open = false;
    bool anything = false;
    bool stopped_printed = false;
    char last_char = 0;

    void begin_turn() {
        spinner.stop();
        text_open = false;
        reasoning_open = false;
        anything = false;
        stopped_printed = false;
        last_char = 0;
    }
    void close_reasoning() {
        if (reasoning_open) {
            if (last_char != '\n') { out("\n"); last_char = '\n'; }
            reasoning_open = false;
        }
    }
    void close_text() {
        if (text_open) {
            if (last_char != '\n') { out("\n"); last_char = '\n'; }
            text_open = false;
        }
    }
    void handle(const std::string& event, const json& data) {
        if (event == "iteration") {
            close_reasoning();
            close_text();
            spinner.start("思考中");
        } else if (event == "reasoning_delta") {
            if (!show_reasoning) return; // 关闭展示时忽略思考文本，等待动画继续转
            spinner.stop();
            const std::string text = json_string(data, "text");
            if (text.empty()) return;
            if (!reasoning_open) {
                if (!anything) { out("\n"); anything = true; }
                else if (last_char != '\n') out("\n");
                out(dim("✻ 思考："));
                reasoning_open = true;
                last_char = ' ';
            }
            out(dim(text));
            last_char = text.back();
            anything = true;
        } else if (event == "assistant_delta") {
            spinner.stop();
            close_reasoning();
            const std::string text = json_string(data, "text");
            if (text.empty()) return;
            if (!text_open) {
                if (!anything) { out("\n"); anything = true; }
                else if (last_char != '\n') out("\n");
                text_open = true;
            }
            out(text);
            last_char = text.back();
            anything = true;
        } else if (event == "smart_review_start") {
            spinner.start("智能审批中");
        } else if (event == "smart_approval") {
            spinner.stop();
            close_reasoning();
            close_text();
            const bool allowed = json_bool(data, "allowed", false);
            const std::string reason = json_string(data, "reason");
            if (!anything) { out("\n"); anything = true; }
            out((allowed ? green("  ✓ 智能审批：允许") : yellow("  ⚠ 智能审批建议拒绝")) + (reason.empty() ? "" : dim(" — " + reason)) + "\n");
            last_char = '\n';
        } else if (event == "tool_call") {
            spinner.stop();
            close_reasoning();
            close_text();
            if (!anything) { out("\n"); anything = true; }
            render_tool_call(json_string(data, "name"), json_string(data, "arguments"));
            last_char = '\n';
        } else if (event == "tool_result") {
            render_tool_result(json_string(data, "name"), json_string(data, "result"));
            last_char = '\n';
        } else if (event == "stopped") {
            spinner.stop();
            close_reasoning();
            close_text();
            if (!anything) { out("\n"); anything = true; }
            out(yellow("■ " + json_string(data, "reason")) + "\n");
            stopped_printed = true;
            last_char = '\n';
        }
    }
    void finish_turn() {
        spinner.stop();
        close_reasoning();
        close_text();
    }
};

// ---------------------------------------------------------------------------
// 交互式审批提示
// ---------------------------------------------------------------------------

struct ScopedRawConsoleInput {
    HANDLE handle = INVALID_HANDLE_VALUE;
    DWORD old_mode = 0;
    bool changed = false;

    explicit ScopedRawConsoleInput(bool raw) {
        if (!stdin_is_console()) return;
        handle = GetStdHandle(STD_INPUT_HANDLE);
        if (handle == nullptr || handle == INVALID_HANDLE_VALUE || !GetConsoleMode(handle, &old_mode)) return;
        DWORD mode = old_mode;
        if (raw) mode &= ~(ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_VIRTUAL_TERMINAL_INPUT);
        else mode |= ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT;
        if (SetConsoleMode(handle, mode)) changed = true;
    }
    ~ScopedRawConsoleInput() {
        if (changed) SetConsoleMode(handle, old_mode);
    }
    ScopedRawConsoleInput(const ScopedRawConsoleInput&) = delete;
    ScopedRawConsoleInput& operator=(const ScopedRawConsoleInput&) = delete;
};

int read_choice_key() {
    if (stdin_is_console()) {
        // 暂时关闭“系统处理 Ctrl+C”，让按键直接返回 3，避免审批界面被 Ctrl+C 卡住。
        ScopedRawConsoleInput raw(true);
        const wint_t ch = _getwch();
        if (ch == 3) return 3;
        if (ch > 0x7f) return 0;
        return static_cast<int>(ch);
    }
    std::string line;
    if (!std::getline(std::cin, line)) return 'n';
    for (char ch : line) {
        if (ch == ' ' || ch == '\t' || ch == '\r') continue;
        return std::tolower(static_cast<unsigned char>(ch));
    }
    return '\n';
}

Approver console_approver(AppConfig& config, bool non_interactive) {
    (void)config;
    return [non_interactive](const PermissionRequest& request, const std::string& smart_comment) -> ApprovalResult {
        out("\n" + yellow("╭────────────────────────────────────────────────────────────") + "\n");
        out("  " + yellow("│ ") + bold("需要授权") + dim("  ·  ") + bold(request.title) + "\n");
        std::istringstream lines(request.detail);
        std::string line;
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            out("  " + yellow("│ ") + bold(line) + "\n");
        }
        for (const std::string& reason : request.reasons) out("  " + yellow("│ ") + dim("• ") + reason + "\n");
        for (const Risk& risk : request.risks) out("  " + yellow("│ ") + red("⚠ [" + risk.category + "] " + risk.title) + dim("：" + risk.detail) + "\n");
        if (!smart_comment.empty()) out("  " + yellow("│ ") + yellow("智能审批意见：") + smart_comment + "\n");
        if (!request.remember_label.empty()) out("  " + yellow("│ ") + dim("选择 s / a 将记住：" + request.remember_label) + "\n");
        out("  " + yellow("╰────────────────────────────────────────────────────────────") + "\n");
        if (non_interactive) {
            out("  " + dim("非交互模式（stdin 不是交互控制台）：已自动拒绝；可预置 always_allow 规则或使用 --mode full。") + "\n");
            return {ApprovalDecision::Deny, "非交互模式自动拒绝"};
        }
        out("  " + green("[y]") + " 仅本次   " + cyan("[s]") + " 本会话始终允许   " + magenta("[a]") + " 永久允许（写入配置）   " + red("[n]") + " 拒绝   " + dim("(Ctrl+C 取消任务)") + "\n");
        while (true) {
            out("  " + bold("选择") + " [y/s/a/n]: ");
            const int key = read_choice_key();
            if (key == 3) {
                out("\n");
                set_cancel_requested(true);
                return {ApprovalDecision::Deny, "用户按 Ctrl+C 中断"};
            }
            if (key == 0 || key == 224) {
                if (stdin_is_console()) read_choice_key();
                continue;
            }
            if (stdin_is_console()) FlushConsoleInputBuffer(GetStdHandle(STD_INPUT_HANDLE));
            const char lower = static_cast<char>(std::tolower(key));
            if (lower == 'y') { out("y\n"); return {ApprovalDecision::AllowOnce, ""}; }
            if (lower == 's') { out("s\n"); return {ApprovalDecision::AllowSession, ""}; }
            if (lower == 'a') { out("a\n"); return {ApprovalDecision::AllowAlways, ""}; }
            if (lower == 'n') {
                out("n\n");
                std::string reason;
                if (stdin_is_console()) {
                    out("  " + dim("拒绝原因（可选，直接回车跳过）："));
                    std::getline(std::cin, reason);
                    reason = trim(reason);
                }
                return {ApprovalDecision::Deny, reason};
            }
            if (lower == '\r' || lower == '\n') continue;
            out("\n  " + yellow("请输入 y / s / a / n") + "\n");
        }
    };
}

bool prompt_line(const std::string& prompt, std::string& line);

// 把纯数字字符串安全转为 1..max 的序号；非法/超范围/超长返回 0，避免 std::stoul 溢出抛异常。
std::size_t selection_index(const std::string& text, std::size_t max) {
    if (text.empty() || text.size() > 18 || !is_digits(text)) return 0;
    std::size_t value = 0;
    for (char c : text) value = value * 10 + static_cast<std::size_t>(c - '0');
    return (value >= 1 && value <= max) ? value : 0;
}

// 安全解析无符号整数：超长/非数字返回 0，不抛 out_of_range（配合调用方范围检查给出友好提示）。
std::size_t safe_stoul(const std::string& text) {
    if (text.empty() || text.size() > 18) return 0;
    std::size_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return 0;
        value = value * 10 + static_cast<std::size_t>(c - '0');
    }
    return value;
}

// Agent ask_user 工具的终端交互：显示问题与可选选项，支持输入序号选择或直接输入自定义回答，回车取消。
QuestionHandler console_questioner(bool non_interactive) {
    if (non_interactive) return {};
    return [](const std::string& question, const std::vector<std::string>& options) -> std::optional<std::string> {
        if (!stdin_is_console()) return std::nullopt;
        out("\n" + cyan("╭────────────────────────────────────────────────────────────") + "\n");
        out("  " + cyan("│ ") + bold("Agent 提问") + "\n");
        out("  " + cyan("│ ") + bold(question) + "\n");
        for (std::size_t index = 0; index < options.size(); ++index) {
            out("  " + cyan("│ ") + green("[" + std::to_string(index + 1) + "] ") + options[index] + "\n");
        }
        out("  " + cyan("╰────────────────────────────────────────────────────────────") + "\n");
        std::string answer;
        const std::string prompt = options.empty() ? "你的回答（直接回车取消）> " : "输入选项序号或直接回答（直接回车取消）> ";
        if (!prompt_line(cyan(prompt), answer)) return std::nullopt;
        answer = trim(answer);
        if (answer.empty()) return std::nullopt;
        if (!options.empty()) {
            const std::size_t index = selection_index(answer, options.size());
            if (index) return options[index - 1];
        }
        return answer;
    };
}

// ---------------------------------------------------------------------------
// 模型浏览（分页）
// ---------------------------------------------------------------------------

bool prompt_line(const std::string& prompt, std::string& line) {
    out(prompt);
    if (!std::getline(std::cin, line)) return false;
    return true;
}

// 掩码输入（用于 API Key 等敏感信息）：临时关闭控制台回显，避免肩窥明文。
bool prompt_secret(const std::string& prompt, std::string& line) {
    out(prompt);
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD old_mode = 0;
    const bool console = input && input != INVALID_HANDLE_VALUE && GetConsoleMode(input, &old_mode) != 0;
    if (console) SetConsoleMode(input, old_mode & ~ENABLE_ECHO_INPUT);
    const bool ok = static_cast<bool>(std::getline(std::cin, line));
    if (console) { SetConsoleMode(input, old_mode); out("\n"); }
    return ok;
}

// ---------------------------------------------------------------------------
// 商业 CLI 风格输入行编辑：持久化历史（Data\history.txt）、方向键、Tab 补全、Ctrl+C 退出
// ---------------------------------------------------------------------------

fs::path history_file_path() { return app_data_directory() / L"history.txt"; }

std::vector<std::string> load_input_history() {
    std::vector<std::string> history;
    std::ifstream stream(history_file_path(), std::ios::binary);
    if (!stream) return history;
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (trim(line).empty()) continue;
        history.push_back(line);
    }
    if (history.size() > 500) history.erase(history.begin(), history.end() - 500);
    return history;
}

void save_input_history(const std::string& line) {
    std::string cleaned = trim(line);
    if (cleaned.empty()) return;
    for (char& c : cleaned) if (c == '\n' || c == '\r' || c == '\t') c = ' '; // 多行输入折叠为单行也入历史
    std::error_code error;
    fs::create_directories(app_data_directory(), error);
    const fs::path file = history_file_path();
    std::vector<std::string> lines;
    {
        std::ifstream input(file, std::ios::binary);
        std::string item;
        while (std::getline(input, item)) if (!item.empty()) lines.push_back(item);
    }
    if (lines.empty() || lines.back() != cleaned) lines.push_back(cleaned);
    constexpr std::size_t kMaxHistory = 1000; // 保存时裁剪，避免历史文件无限增长
    if (lines.size() > kMaxHistory) lines.erase(lines.begin(), lines.begin() + static_cast<std::ptrdiff_t>(lines.size() - kMaxHistory));
    std::ofstream stream(file, std::ios::binary | std::ios::trunc);
    if (!stream) return;
    for (const std::string& item : lines) stream << item << "\n";
}

const std::vector<std::string>& slash_completions() {
    static const std::vector<std::string> commands = {
        "/help", "/status", "/usage", "/cost", "/models", "/model", "/provider", "/mode", "/settings", "/prefs",
        "/effort", "/dealful", "/default", "/reasoning", "/permissions", "/add-dir", "/sessions", "/resume", "/new", "/clear",
        "/history", "/context", "/compact", "/export", "/copy", "/undo", "/init", "/doctor",
        "/skills", "/skill", "/role", "/prompt", "/mcp", "/reload", "/setup", "/aux-window", "/window", "/update",
        "/clear-data", "/exit", "/quit"
    };
    return commands;
}

int wchar_display_cells(wchar_t ch) {
    if (ch < 0x20 || ch == 0x7f) return 0;
    // 组合字符/零宽字符不占列，避免光标错位。
    if (ch >= 0x0300 && ch <= 0x036f) return 0;
    if (ch >= 0x200b && ch <= 0x200f) return 0;
    if (ch >= 0xfe00 && ch <= 0xfe0f) return 0;
    if (ch >= 0x1100 && ch <= 0x115f) return 2;
    if (ch >= 0x2300 && ch <= 0x23ff) return 2;
    if (ch >= 0x2600 && ch <= 0x27bf) return 2;
    if (ch >= 0x2e80 && ch <= 0xa4cf) return 2;
    if (ch >= 0xac00 && ch <= 0xd7a3) return 2;
    if (ch >= 0xf900 && ch <= 0xfaff) return 2;
    if (ch >= 0xfe30 && ch <= 0xfe6f) return 2;
    if (ch >= 0xff00 && ch <= 0xff60) return 2;
    if (ch >= 0xffe0 && ch <= 0xffe6) return 2;
    return 1;
}

std::size_t tail_display_cells(const std::wstring& text, std::size_t cursor) {
    std::size_t cells = 0;
    for (std::size_t index = cursor; index < text.size(); ++index) cells += static_cast<std::size_t>(wchar_display_cells(text[index]));
    return cells;
}

void clear_screen();

bool read_repl_input(const std::string& prompt, std::vector<std::string>& history, std::string& line_out) {
    line_out.clear();
    if (!stdin_is_console() || !stdout_is_console()) {
        out(prompt);
        std::string line;
        if (!std::getline(std::cin, line)) return false;
        if (!trim(line).empty()) {
            if (history.empty() || history.back() != line) history.push_back(line);
            save_input_history(line);
        }
        line_out = line;
        return true;
    }
    ScopedRawConsoleInput raw(true);
    const bool vt = g_vt_enabled;
    // 提示词前的空行只在进入输入行时输出一次；每次按键重绘只能使用单行提示词。
    std::size_t prompt_leading_size = 0;
    while (prompt_leading_size < prompt.size() && (prompt[prompt_leading_size] == '\n' || prompt[prompt_leading_size] == '\r')) ++prompt_leading_size;
    const std::string leading_newlines = prompt.substr(0, prompt_leading_size);
    const std::string active_prompt = prompt.substr(prompt_leading_size);
    if (!leading_newlines.empty()) out(leading_newlines);
    std::wstring buffer;
    std::size_t cursor = 0;
    std::size_t history_index = history.size();
    std::wstring saved_current;
    int last_cells = 0;
    int last_cursor_row = 0;
    int last_end_row = 0;
    bool rendered = false;
    bool last_trailing_newline = false;

    auto console_width = []() -> int {
        HANDLE handle = GetStdHandle(STD_OUTPUT_HANDLE);
        CONSOLE_SCREEN_BUFFER_INFO info{};
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(handle, &info)) {
            const int width = static_cast<int>(info.srWindow.Right - info.srWindow.Left + 1);
            if (width >= 20) return width;
        }
        return 80;
    };
    auto build_layout = [&]() { return layout_repl_input(active_prompt, buffer, cursor, console_width()); };
    auto finish_input = [&]() {
        const bool already_newline = vt && rendered && last_trailing_newline;
        if (vt && rendered) {
            const int down = last_end_row - last_cursor_row;
            if (down > 0) out("\x1b[" + std::to_string(down) + "B");
            out("\r");
        }
        if (!already_newline) out("\n");
        rendered = false;
        last_cursor_row = 0;
        last_end_row = 0;
        last_cells = 0;
        last_trailing_newline = false;
    };

    auto render = [&]() {
        const std::string text = utf8_from_wide(buffer);
        if (vt) {
            const ReplInputLayout layout = build_layout();
            std::string sequence;
            if (rendered) {
                sequence += "\r";
                if (last_cursor_row > 0) sequence += "\x1b[" + std::to_string(last_cursor_row) + "A";
                sequence += "\x1b[J";
            } else {
                sequence += "\r\x1b[J";
            }
            sequence += layout.text;
            const int up = layout.end_row - layout.cursor_row;
            if (up > 0) sequence += "\x1b[" + std::to_string(up) + "A";
            sequence += "\r";
            if (layout.cursor_col > 0) sequence += "\x1b[" + std::to_string(layout.cursor_col) + "C";
            out(sequence);
            last_cursor_row = layout.cursor_row;
            last_end_row = layout.end_row;
            last_trailing_newline = layout.trailing_newline;
            rendered = true;
        } else {
            std::size_t cells = 0;
            for (wchar_t c : wide_from_utf8(active_prompt)) cells += static_cast<std::size_t>(wchar_display_cells(c));
            for (wchar_t c : buffer) cells += static_cast<std::size_t>(wchar_display_cells(c));
            std::string line = "\r" + active_prompt + text;
            if (last_cells > static_cast<int>(cells)) line += std::string(static_cast<std::size_t>(last_cells) - cells, ' ');
            last_cells = static_cast<int>(cells);
            out(line);
        }
    };
    auto set_buffer = [&](const std::wstring& value) {
        buffer = value;
        cursor = buffer.size();
    };

    render();
    while (true) {
        const wint_t ch = _getwch();
        if (ch == 0 || ch == 0xE0) {
            const wint_t code = _getwch();
            if (code == 72 || code == 141) { // Up / Ctrl+Up
                if (history.empty()) continue;
                if (history_index == history.size()) saved_current = buffer;
                if (history_index > 0) --history_index;
                set_buffer(wide_from_utf8(history[history_index]));
                render();
            } else if (code == 80 || code == 145) { // Down / Ctrl+Down
                if (history_index >= history.size()) continue;
                ++history_index;
                set_buffer(history_index == history.size() ? saved_current : wide_from_utf8(history[history_index]));
                render();
            } else if (code == 75 && vt) { // Left
                if (cursor > 0) { --cursor; if (cursor > 0 && buffer[cursor] >= 0xDC00 && buffer[cursor] <= 0xDFFF) --cursor; render(); }
            } else if (code == 77 && vt) { // Right
                if (cursor < buffer.size()) { ++cursor; if (cursor < buffer.size() && buffer[cursor] >= 0xDC00 && buffer[cursor] <= 0xDFFF) ++cursor; render(); }
            } else if (code == 71 && vt) { // Home
                cursor = 0; render();
            } else if (code == 79 && vt) { // End
                cursor = buffer.size(); render();
            } else if (code == 83 && vt) { // Delete
                if (cursor < buffer.size()) {
                    std::size_t count = 1;
                    if (buffer[cursor] >= 0xD800 && buffer[cursor] <= 0xDBFF && cursor + 1 < buffer.size()) count = 2;
                    buffer.erase(cursor, count);
                    render();
                }
            }
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            finish_input();
            const std::string line = utf8_from_wide(buffer);
            if (!trim(line).empty()) {
                if (history.empty() || history.back() != line) {
                    history.push_back(line);
                    if (history.size() > 500) history.erase(history.begin(), history.end() - 500);
                    save_input_history(line);
                }
            }
            line_out = line;
            return true;
        }
        if (ch == 3) { // Ctrl+C
            out("^C\n");
            g_exit_requested.store(true);
            return false;
        }
        if (ch == 26) { // Ctrl+Z（EOF）
            if (buffer.empty()) { out("\n"); return false; }
            continue;
        }
        if (ch == 4) { // Ctrl+D
            if (buffer.empty()) { out("\n"); return false; }
            if (vt && cursor < buffer.size()) { buffer.erase(cursor, 1); render(); }
            continue;
        }
        if (ch == 8 || ch == 127) {
            if (cursor > 0) {
                std::size_t count = 1;
                if (cursor >= 2 && buffer[cursor - 1] >= 0xDC00 && buffer[cursor - 1] <= 0xDFFF && buffer[cursor - 2] >= 0xD800 && buffer[cursor - 2] <= 0xDBFF) count = 2;
                buffer.erase(cursor - count, count);
                cursor -= count;
                render();
            }
            continue;
        }
        if (ch == 9) { // Tab 补全斜杠命令
            const std::string current = utf8_from_wide(buffer);
            if (!current.empty() && current.front() == '/' && current.find_first_of(" \t") == std::string::npos && cursor == buffer.size()) {
                std::vector<std::string> matches;
                for (const std::string& command : slash_completions()) {
                    if (command.starts_with(current)) matches.push_back(command);
                }
                if (matches.size() == 1) {
                    set_buffer(wide_from_utf8(matches.front() + " "));
                    render();
                } else if (matches.size() > 1) {
                    std::string common = matches.front();
                    for (const std::string& item : matches) {
                        std::size_t index = 0;
                        while (index < common.size() && index < item.size() && common[index] == item[index]) ++index;
                        common.resize(index);
                    }
                    if (common.size() > current.size()) {
                        set_buffer(wide_from_utf8(common));
                        render();
                    } else {
                        finish_input();
                        for (const std::string& item : matches) out(dim(item) + "  ");
                        out("\n");
                        rendered = false;
                        last_cursor_row = 0;
                        last_end_row = 0;
                        render();
                    }
                }
            }
            continue;
        }
        if (ch == 1 && vt) { cursor = 0; render(); continue; }
        if (ch == 5 && vt) { cursor = buffer.size(); render(); continue; }
        if (ch == 12) { // Ctrl+L 清屏重绘
            clear_screen();
            last_cells = 0;
            rendered = false;
            last_cursor_row = 0;
            last_end_row = 0;
            render();
            continue;
        }
        if (ch == 21) { // Ctrl+U 删除到行首
            buffer.erase(0, cursor);
            cursor = 0;
            render();
            continue;
        }
        if (ch == 11) { // Ctrl+K 删除到行尾
            buffer.erase(cursor);
            render();
            continue;
        }
        if (ch == 23) { // Ctrl+W 删除前一个词
            std::size_t begin = cursor;
            while (begin > 0 && iswspace(buffer[begin - 1])) --begin;
            while (begin > 0 && !iswspace(buffer[begin - 1])) --begin;
            buffer.erase(begin, cursor - begin);
            cursor = begin;
            render();
            continue;
        }
        if (ch == 16) { // Ctrl+P 上一条历史
            if (!history.empty()) {
                if (history_index == history.size()) saved_current = buffer;
                if (history_index > 0) --history_index;
                set_buffer(wide_from_utf8(history[history_index]));
                render();
            }
            continue;
        }
        if (ch == 14) { // Ctrl+N 下一条历史
            if (history_index < history.size()) {
                ++history_index;
                set_buffer(history_index == history.size() ? saved_current : wide_from_utf8(history[history_index]));
                render();
            }
            continue;
        }
        if (ch < 32) continue;
        buffer.insert(buffer.begin() + static_cast<std::ptrdiff_t>(cursor), static_cast<wchar_t>(ch));
        ++cursor;
        render();
    }
}

bool confirm_yes(const std::string& answer) {
    const std::string value = lower_ascii(trim(answer));
    return value == "y" || value == "yes" || value == "是";
}

struct ModelEntry {
    std::string provider;
    std::string id;
    std::string owned_by;
};

struct ProviderModelFetch {
    std::string provider;
    ApiConfig api;
    std::vector<ModelInfo> models;
    std::string error;
    std::string notice;
};

// 本地/回环地址上的服务（Ollama、LM Studio、vLLM 等）通常无需 API Key。
bool is_loopback_base_url(const std::string& base_url) {
    std::string lower = lower_ascii(trim(base_url));
    const std::size_t scheme = lower.find("://");
    std::string authority = scheme == std::string::npos ? lower : lower.substr(scheme + 3);
    authority = authority.substr(0, authority.find_first_of("/?#"));
    if (const std::size_t at = authority.rfind('@'); at != std::string::npos) authority = authority.substr(at + 1);
    if (!authority.empty() && authority.front() == '[') {
        const std::size_t end = authority.find(']');
        const std::string host = end == std::string::npos ? authority.substr(1) : authority.substr(1, end - 1);
        return host == "::1";
    }
    const std::size_t colon = authority.find(':');
    const std::string host = colon == std::string::npos ? authority : authority.substr(0, colon);
    return host == "localhost" || host == "0.0.0.0" || host.starts_with("127.") || host.ends_with(".localhost");
}

// 并发拉取所有已配置供应商的模型列表（每个供应商用各自 Base URL / API Key）。
// 当前供应商排在最前；未配置 API Key 的远程供应商直接跳过，避免不可达地址把整个列表拖住。
std::vector<ProviderModelFetch> fetch_provider_models(const AppConfig& config) {
    std::vector<const ProviderConfig*> ordered;
    const ProviderConfig* active = config.find_provider(config.api.provider);
    if (active) ordered.push_back(active);
    for (const ProviderConfig& provider : config.providers) {
        if (&provider != active) ordered.push_back(&provider);
    }
    std::vector<ProviderModelFetch> results;
    results.reserve(ordered.size());
    for (const ProviderConfig* provider : ordered) {
        ProviderModelFetch item;
        item.provider = provider->name;
        item.api = config.api_config_for(*provider);
        // /models 是列表/诊断请求：限制单次等待时间且不自动重试，避免某个慢供应商让界面长时间空白。
        item.api.timeout = std::min(item.api.timeout, 12);
        item.api.max_retries = 0;
        const bool has_key = !item.api.resolved_api_key().empty();
        if (!has_key && !is_loopback_base_url(item.api.base_url)) {
            item.notice = "[" + provider->name + "] 未配置 API Key，已跳过联网获取模型列表（仍显示预置模型）";
        }
        results.push_back(std::move(item));
    }
    std::vector<std::future<void>> tasks;
    tasks.reserve(results.size());
    for (std::size_t index = 0; index < results.size(); ++index) {
        if (!results[index].notice.empty()) continue;
        tasks.push_back(std::async(std::launch::async, [&results, index]() {
            try {
                OpenAIClient client(results[index].api);
                results[index].models = client.list_models();
            } catch (const std::exception& error) {
                results[index].error = error.what();
            }
        }));
    }
    for (auto& task : tasks) task.get();
    return results;
}

// 汇总全部供应商模型：联网获取的模型 + 配置中预置的 models（去重），按供应商顺序（当前供应商优先）分组、组内按名称排序。
std::vector<ModelEntry> collect_model_entries(const AppConfig& config, std::vector<std::string>& errors, std::vector<std::string>* notices = nullptr) {
    std::vector<ModelEntry> entries;
    for (ProviderModelFetch& fetch : fetch_provider_models(config)) {
        if (!fetch.error.empty()) errors.push_back("[" + fetch.provider + "] " + fetch.error);
        if (!fetch.notice.empty() && notices) notices->push_back(fetch.notice);
        const std::size_t begin = entries.size();
        std::vector<std::string> seen;
        auto add = [&](const std::string& id, const std::string& owned_by) {
            const std::string clean = trim(id);
            if (clean.empty()) return;
            for (const std::string& existing : seen) if (iequals(existing, clean)) return;
            seen.push_back(clean);
            entries.push_back({fetch.provider, clean, owned_by});
        };
        for (const ModelInfo& model : fetch.models) add(model.id, model.owned_by);
        if (const ProviderConfig* provider = config.find_provider(fetch.provider)) {
            for (const std::string& id : provider->models) add(id, "");
        }
        std::sort(entries.begin() + static_cast<std::ptrdiff_t>(begin), entries.end(), [](const ModelEntry& left, const ModelEntry& right) {
            const std::string a = lower_ascii(left.id);
            const std::string b = lower_ascii(right.id);
            if (a != b) return a < b;
            return lower_ascii(left.owned_by) < lower_ascii(right.owned_by);
        });
    }
    return entries;
}

std::size_t count_model_providers(const std::vector<ModelEntry>& entries) {
    std::vector<std::string> seen;
    for (const ModelEntry& entry : entries) {
        const bool exists = std::any_of(seen.begin(), seen.end(), [&](const std::string& name) { return iequals(name, entry.provider); });
        if (!exists) seen.push_back(entry.provider);
    }
    return seen.size();
}

void print_model_fetch_report(const std::vector<std::string>& errors, const std::vector<std::string>& notices) {
    for (const std::string& notice : notices) out_line(yellow("提示：") + notice);
    for (const std::string& error : errors) out_line(yellow("未能获取模型列表：") + error);
}

std::vector<ModelEntry> filter_model_entries(const std::vector<ModelEntry>& entries, const std::string& query, int limit) {
    std::vector<std::string> terms;
    std::istringstream stream(query);
    std::string term;
    while (stream >> term) {
        std::string cleaned;
        for (char c : lower_ascii(term)) {
            if (c != '[' && c != ']') cleaned.push_back(c);
        }
        if (!cleaned.empty()) terms.push_back(cleaned);
    }
    std::vector<ModelEntry> matched;
    for (const ModelEntry& entry : entries) {
        const std::string haystack = lower_ascii(entry.provider + " " + entry.id + " " + entry.owned_by);
        if (std::all_of(terms.begin(), terms.end(), [&](const std::string& item) { return haystack.find(item) != std::string::npos; })) {
            matched.push_back(entry);
        }
    }
    if (limit > 0 && matched.size() > static_cast<std::size_t>(limit)) matched.resize(static_cast<std::size_t>(limit));
    return matched;
}

bool is_current_model(const AppConfig& config, const ModelEntry& entry) {
    return iequals(entry.provider, config.api.provider) && iequals(entry.id, config.api.model);
}

// 模型列表行里统一显示该模型的默认思考强度（只在供应商单独配置过时显示，避免每行重复长串档位）。
std::string model_row_reasoning_suffix(const AppConfig& config, const ModelEntry& entry) {
    const ProviderConfig* provider = config.find_provider(entry.provider);
    if (!provider) return "";
    const std::string effort = provider->reasoning_default_for(entry.id);
    return effort.empty() ? std::string() : "  · 默认思考强度 " + effort;
}

bool select_model(AppConfig& config, const std::string& provider, const std::string& model) {
    try {
        config.select_model(provider, model);
        const bool saved = config.persist();
        out_line(green("✓ ") + "已切换模型：" + bold(config.active_model_label()) + dim(reasoning_choices_suffix()) +
                 (saved ? "" : yellow("（配置保存失败，本次运行仍生效）")));
        return true;
    } catch (const std::exception& error) {
        out_line(red("切换模型失败：") + error.what());
        return false;
    }
}

// 按文本切换模型：支持 [供应商] 模型名、供应商:模型名、模型 ID（自动推断供应商）。
bool select_model(AppConfig& config, std::string input) {
    try {
        const ModelSelection selection = config.parse_model_selection(input);
        return select_model(config, selection.provider, selection.model);
    } catch (const std::exception& error) {
        out_line(red("切换模型失败：") + error.what());
        return false;
    }
}

// 分页浏览模型：n 下一页、p 上一页、/关键词 筛选（可匹配供应商名）、序号 选择、r 刷新、q 取消。
bool browse_models(AppConfig& config, const std::string& initial_query, int page_size = 15) {
    auto clear_line = []() { clear_current_line(); };
    out(dim("正在获取模型列表…"));
    std::vector<std::string> fetch_errors;
    std::vector<std::string> fetch_notices;
    std::vector<ModelEntry> all = collect_model_entries(config, fetch_errors, &fetch_notices);
    clear_line();
    print_model_fetch_report(fetch_errors, fetch_notices);
    if (all.empty()) {
        out_line(yellow("没有可用模型（未配置预置模型，且供应商 /models 请求失败或返回为空）。"));
        return false;
    }
    const std::string initial_filter = trim(initial_query);
    if (!stdin_is_console() || !stdout_is_console()) {
        // 非交互/管道模式：不进入等待输入的翻页器，直接输出当前筛选结果，避免吞掉后续命令或脚本输入。
        const std::vector<ModelEntry> matched = filter_model_entries(all, initial_filter, 0);
        if (matched.empty()) {
            out_line(yellow("没有匹配模型：" + (initial_filter.empty() ? "(全部)" : initial_filter)));
            return false;
        }
        const std::size_t limit = page_size > 0 ? static_cast<std::size_t>(page_size) : 15;
        const std::size_t shown_count = std::min(matched.size(), limit);
        std::string header = bold("模型列表") + dim(" · 共 " + std::to_string(matched.size()) + " 个 · 来自 " + std::to_string(count_model_providers(matched)) + " 个供应商");
        if (!initial_filter.empty()) header += dim(" · 筛选 “" + initial_filter + "”");
        if (matched.size() > shown_count) {
            header += dim(" · 非交互模式仅显示前 " + std::to_string(shown_count) + " 个");
        }
        out_line(header);
        out_line(dim("可用思考强度：" + reasoning_effort_choices_text() + " · /dealful <模型> <强度> 设置模型默认 · 消息末尾 -强度 或 /effort 切换本对话"));
        for (std::size_t index = 0; index < shown_count; ++index) {
            char number[24];
            std::snprintf(number, sizeof(number), "%4zu.", index + 1);
            const ModelEntry& entry = matched[index];
            std::string row = dim(number) + " " + cyan("[" + entry.provider + "]") + " " + entry.id;
            if (!entry.owned_by.empty()) row += dim("  · " + entry.owned_by);
            const std::string reasoning_suffix = model_row_reasoning_suffix(config, entry);
            if (!reasoning_suffix.empty()) row += dim(reasoning_suffix);
            if (is_current_model(config, entry)) row += "  " + green("← 当前");
            out_line(row);
        }
        if (matched.size() > shown_count) out_line(dim("  … 还有 " + std::to_string(matched.size() - shown_count) + " 个；可用 /models <关键词> 筛选，或运行 CMDAgent models 选择。"));
        return false;
    }
    std::string filter = initial_filter;
    std::size_t page = 0;
    bool positioned = false;
    while (true) {
        const std::vector<ModelEntry> matched = filter_model_entries(all, filter, 0);
        if (!positioned) {
            positioned = true;
            for (std::size_t index = 0; index < matched.size(); ++index) {
                if (is_current_model(config, matched[index])) { page = index / static_cast<std::size_t>(page_size); break; }
            }
        }
        const std::size_t total_pages = matched.empty() ? 1 : (matched.size() + static_cast<std::size_t>(page_size) - 1) / static_cast<std::size_t>(page_size);
        if (page >= total_pages) page = total_pages - 1;
        const std::size_t begin = page * static_cast<std::size_t>(page_size);
        const std::size_t end = std::min(matched.size(), begin + static_cast<std::size_t>(page_size));
        out("\n");
        std::string header = bold("模型列表") + dim(" · 共 " + std::to_string(matched.size()) + " 个 · 来自 " + std::to_string(count_model_providers(matched)) + " 个供应商");
        if (!filter.empty()) header += dim(" · 筛选 “" + filter + "”");
        header += dim(" · 第 " + std::to_string(page + 1) + "/" + std::to_string(total_pages) + " 页");
        out_line(header);
        out_line(dim("可用思考强度：" + reasoning_effort_choices_text() + " · /dealful <模型> <强度> 设置模型默认 · 消息末尾 -强度 或 /effort 切换本对话"));
        for (std::size_t index = begin; index < end; ++index) {
            char number[24];
            std::snprintf(number, sizeof(number), "%4zu.", index + 1);
            const ModelEntry& entry = matched[index];
            std::string row = dim(number) + " " + cyan("[" + entry.provider + "]") + " " + entry.id;
            if (!entry.owned_by.empty()) row += dim("  · " + entry.owned_by);
            const std::string reasoning_suffix = model_row_reasoning_suffix(config, entry);
            if (!reasoning_suffix.empty()) row += dim(reasoning_suffix);
            if (is_current_model(config, entry)) row += "  " + green("← 当前");
            out_line(row);
        }
        if (end < matched.size()) out_line(dim("  … 还有 " + std::to_string(matched.size() - end) + " 个，输入 n 查看下一页"));
        if (matched.empty()) out_line(yellow("  没有匹配当前筛选的模型；输入 b 清空筛选。"));
        out_line(dim("操作：") + "序号" + dim(" 切换模型（可连续切换）· ") + "n" + dim(" 下一页 · ") + "p" + dim(" 上一页 · ") + "/关键词" +
                 dim(" 筛选（可匹配供应商名）· ") + "r" + dim(" 刷新 · ") + "q" + dim(" 退出"));
        std::string input;
        if (!prompt_line(cyan("选择> "), input)) {
            out("\n");
            return false;
        }
        const std::string choice = trim(input);
        if (choice.empty() || choice == "n" || choice == "next") {
            if (page + 1 < total_pages) ++page;
            else out_line(yellow("已经是最后一页。"));
        } else if (choice == "p" || choice == "prev") {
            if (page > 0) --page;
            else out_line(yellow("已经是第一页。"));
        } else if (choice == "q" || choice == "quit" || choice == "exit") {
            out_line(dim("已退出模型面板。"));
            return false;
        } else if (choice == "b" || choice == "back") {
            filter.clear();
            page = 0;
        } else if (choice == "r" || choice == "refresh") {
            out(dim("正在刷新模型列表…"));
            fetch_errors.clear();
            fetch_notices.clear();
            all = collect_model_entries(config, fetch_errors, &fetch_notices);
            clear_line();
            print_model_fetch_report(fetch_errors, fetch_notices);
            positioned = false;
        } else if (choice.starts_with("/")) {
            filter = trim(choice.substr(1));
            page = 0;
        } else if (is_digits(choice)) {
            std::size_t index = 0;
            try { index = safe_stoul(choice); } catch (const std::exception&) { index = 0; }
            if (index >= 1 && index <= matched.size()) {
                // 选中后留在面板内，支持连续查看和切换多个模型；按 q 才退出。
                select_model(config, matched[index - 1].provider, matched[index - 1].id);
                positioned = false;
                continue;
            }
            out_line(yellow("无效序号，请输入当前筛选结果中的编号（1-" + std::to_string(matched.size()) + "）。"));
        } else {
            const ModelEntry* exact = nullptr;
            bool ambiguous = false;
            for (const ModelEntry& entry : all) {
                if (iequals(format_model_label(entry.provider, entry.id), choice)) { exact = &entry; break; }
            }
            if (!exact) {
                for (const ModelEntry& entry : all) {
                    if (!iequals(entry.id, choice)) continue;
                    if (iequals(entry.provider, config.api.provider)) { exact = &entry; ambiguous = false; break; }
                    if (!exact) exact = &entry;
                    else if (!iequals(exact->provider, entry.provider)) ambiguous = true;
                }
            }
            if (exact && !ambiguous) {
                select_model(config, exact->provider, exact->id);
                positioned = false;
                continue;
            }
            if (exact && ambiguous) out_line(yellow("多个供应商都有该模型，请使用 [供应商名] 模型名 或输入序号。"));
            else out_line(yellow("未知操作。可用：序号 / n / p / /关键词 / r / q"));
        }
    }
}

void print_models_plain(AppConfig& config, const std::string& query, int limit, bool select) {
    std::vector<std::string> fetch_errors;
    std::vector<std::string> fetch_notices;
    const std::vector<ModelEntry> all = collect_model_entries(config, fetch_errors, &fetch_notices);
    print_model_fetch_report(fetch_errors, fetch_notices);
    const std::vector<ModelEntry> models = filter_model_entries(all, query, limit > 0 ? limit : 50);
    if (models.empty()) {
        out_line("未找到匹配模型：" + (query.empty() ? "(全部)" : query));
        return;
    }
    out_line("供应商模型（" + std::to_string(models.size()) + " 条结果，当前模型：" + config.active_model_label() + "）：");
    out_line("可用思考强度：" + reasoning_effort_choices_text() + " · /dealful <模型> <强度> 设置模型默认");
    for (std::size_t index = 0; index < models.size(); ++index) {
        char number[24];
        std::snprintf(number, sizeof(number), "%4zu.", index + 1);
        std::string row = std::string(number) + " " + format_model_label(models[index].provider, models[index].id);
        if (!models[index].owned_by.empty()) row += "  · " + models[index].owned_by;
        const std::string reasoning_suffix = model_row_reasoning_suffix(config, models[index]);
        if (!reasoning_suffix.empty()) row += reasoning_suffix;
        out_line(row);
    }
    if (!select) return;
    std::string answer;
    if (!prompt_line("输入序号保存为当前模型（留空取消）：", answer)) return;
    answer = trim(answer);
    if (answer.empty()) { out_line("已取消，配置未修改。"); return; }
    if (!is_digits(answer)) throw ConfigError("无效的模型序号。");
    const std::size_t selected = safe_stoul(answer);
    if (selected < 1 || selected > models.size()) throw ConfigError("无效的模型序号。");
    select_model(config, models[selected - 1].provider, models[selected - 1].id);
}

// ---------------------------------------------------------------------------
// 配置加载、帮助文本、通用打印
// ---------------------------------------------------------------------------

std::string session_dir_text(const AppConfig& config) { return path_text(config.base_dir() / wide_from_utf8(config.session.dir)); }

fs::path discover_skill_path(const fs::path& workspace) {
    const fs::path executable_directory = current_executable_path().parent_path();
    fs::path candidate = executable_directory / L"skills";
    if (fs::is_directory(candidate)) return candidate;
    for (int depth = 1; depth <= 3; ++depth) {
        fs::path parent = executable_directory;
        for (int step = 0; step < depth; ++step) parent = parent.parent_path();
        candidate = parent / L"skills";
        if (fs::is_directory(candidate)) return candidate;
    }
    candidate = workspace / L"skills";
    if (fs::is_directory(candidate)) return candidate;
    return executable_directory / L"skills";
}

AppConfig heal_workspace_paths(AppConfig config) {
    bool changed = false;
    bool workspace_replaced = false;
    std::vector<WorkspaceRoot> fixed;
    for (const WorkspaceRoot& root : config.workspaces) {
        const fs::path path = config.resolve_path(root.path);
        std::error_code error;
        if (fs::exists(path, error) && fs::is_directory(path, error)) {
            fixed.push_back(root);
            continue;
        }
        const fs::path replacement = detect_project_root(fs::current_path());
        out(yellow("提示：") + "配置中的工作区暂不可用，本次会话临时改用 " + path_text(replacement) + dim("（原路径：" + root.path + "，未写入配置；盘符恢复后自动生效）") + "\n");
        fixed.push_back({path_text(replacement), root.read, root.write});
        workspace_replaced = true;
    }
    // 加载时自愈：旧配置里缺少协议的 Base URL、非法角色名等已在 from_json 中规范化，这里把修复结果写回磁盘。
    if (config.data.contains("providers") && config.data.at("providers").is_array()) {
        for (json& item : config.data["providers"]) {
            if (!item.is_object()) continue;
            const ProviderConfig* provider = config.find_provider(item.value("name", std::string()));
            if (!provider) continue;
            if (item.value("base_url", std::string()) != provider->base_url) {
                item["base_url"] = provider->base_url;
                changed = true;
            }
        }
    }
    if (config.data.contains("api") && config.data.at("api").is_object()) {
        if (config.data["api"].value("base_url", std::string()) != config.api.base_url) {
            config.data["api"]["base_url"] = config.api.base_url;
            changed = true;
        }
    }
    if (config.data.contains("roles") && config.data.at("roles").is_object()) {
        if (config.data["roles"].value("active", std::string()) != config.roles.active) {
            config.data["roles"]["active"] = config.roles.active;
            changed = true;
        }
    }
    config.workspaces = fixed; // 内存中临时使用（含替换路径）
    if (changed) {
        // 仅在没有发生临时工作区替换时才把工作区写回磁盘，避免把 U 盘/网络盘暂不可用固化成永久改写。
        if (!workspace_replaced) {
            json array = json::array();
            for (const WorkspaceRoot& root : fixed) array.push_back({{"path", root.path}, {"read", root.read}, {"write", root.write}});
            config.data["workspaces"] = array;
        }
        config.persist();
    }
    return config;
}

AppConfig load_or_create_config(const fs::path& path) {
    if (fs::is_regular_file(path)) return heal_workspace_paths(load_config(path));
    if (iequals(path_text(path), path_text(default_config_path())) && migrate_legacy_layout(app_home_directory())) {
        out("已把旧版用户数据迁入 Data 目录：" + path_text(app_data_directory()) + "\n");
    }
    if (fs::is_regular_file(path)) return heal_workspace_paths(load_config(path));
    const fs::path cwd = normalized_path(fs::current_path());
    const fs::path project_root = detect_project_root(cwd);
    const fs::path skills = user_skills_directory();
    AppConfig config = create_default_config(path, project_root, skills);
    out("已自动创建配置：" + path_text(config.path) + "\n主工作区：" + path_text(project_root) + "\n");
    return config;
}

struct WindowsVersionInfo {
    DWORD major = 0;
    DWORD minor = 0;
    DWORD build = 0;
    bool valid = false;
};

WindowsVersionInfo query_windows_version() {
    struct OsVersionInfo {
        DWORD size;
        DWORD major;
        DWORD minor;
        DWORD build;
        DWORD platform;
        WCHAR service_pack[128];
    } info{};
    info.size = sizeof(info);
    using RtlGetVersionFn = LONG(WINAPI*)(OsVersionInfo*);
    LONG status = -1;
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        if (const auto fn = reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")))) {
            status = fn(&info);
        }
    }
    if (status != 0) return {};
    return {info.major, info.minor, info.build, true};
}

std::string windows_version_text(const WindowsVersionInfo& version) {
    if (!version.valid) return "Windows（版本未知）";
    std::string name;
    if (version.major == 10 && version.minor == 0) name = version.build >= 22000 ? "Windows 11" : "Windows 10";
    else name = "Windows " + std::to_string(version.major) + "." + std::to_string(version.minor);
    return name + " (Build " + std::to_string(version.build) + ")";
}

std::string windows_version_text() { return windows_version_text(query_windows_version()); }

std::wstring quote_windows_arg(const std::wstring& value);

std::string bundled_python_probe() {
    if (!bundled_python_available()) return {};
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &security, 0)) return {};
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
    HANDLE null_input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = null_input != INVALID_HANDLE_VALUE ? null_input : GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = write_pipe;
    startup.hStdError = write_pipe;
    std::wstring command = quote_windows_arg(bundled_python_executable().wstring()) +
        L" -c \"import sys; print(sys.version.split()[0] + ' / ' + str(sys.maxsize > 2**32 and 64 or 32) + '-bit')\"";
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    PROCESS_INFORMATION process{};
    const BOOL created = CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
    CloseHandle(write_pipe);
    if (null_input != INVALID_HANDLE_VALUE) CloseHandle(null_input);
    if (!created) { CloseHandle(read_pipe); return {}; }
    CloseHandle(process.hThread);
    const DWORD wait = WaitForSingleObject(process.hProcess, 5000);
    if (wait == WAIT_TIMEOUT) TerminateProcess(process.hProcess, 1);
    std::string output;
    char buffer[512];
    DWORD read = 0;
    while (ReadFile(read_pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0) output.append(buffer, read);
    CloseHandle(read_pipe);
    CloseHandle(process.hProcess);
    return trim(output);
}

// 环境自检：配置、各供应商 Key 与连通性、工作区可写性、Skill、会话/临时目录。
int run_doctor(AppConfig& config) {
    int problems = 0;
    auto report = [&](bool ok, const std::string& label, const std::string& detail) {
        if (!ok) ++problems;
        out_line((ok ? green("  ✓ ") : yellow("  ⚠ ")) + label + dim(" — " + detail));
    };
    out_line(bold("CMDAgent 诊断"));
    out_line(dim("配置文件：") + path_text(config.path));
    out_line(dim("当前模型：") + bold(config.active_model_label()) + dim(" · " + std::to_string(config.providers.size()) + " 个供应商"));
    out_line(bold("运行环境："));
    {
        std::string console_state = "输出已重定向（纯文本模式）";
        if (stdout_is_console()) console_state = g_vt_enabled ? "现代控制台（VT 彩色已启用）" : "旧版控制台（不支持 VT，已自动回退纯文本）";
        const WindowsVersionInfo version = query_windows_version();
        out_line(dim("  系统：") + windows_version_text(version) + dim("（最低要求 Windows 10）"));
        if (version.valid && version.major < 10) {
            report(false, "系统版本", "低于最低支持版本 Windows 10，任务执行与终端显示可能出现异常，建议升级系统");
        } else if (!version.valid) {
            out_line(yellow("  ⚠ 系统版本 — 无法读取（RtlGetVersion 不可用）"));
        }
        out_line(dim("  终端：") + console_state + dim(" · 代码页 UTF-8 · " + std::string(sizeof(void*) == 8 ? "64" : "32") + " 位程序"));
        if (bundled_python_available()) {
            const std::string probed = bundled_python_probe();
            report(!probed.empty(), "内置 Python", probed.empty() ? "找到解释器但启动探测失败：" + path_text(bundled_python_executable())
                                                                 : probed + " · " + path_text(bundled_python_directory()));
        } else {
            report(false, "内置 Python", "未找到 " + path_text(bundled_python_executable()) + "（请确认 Python 目录随软件一起分发；仍可尝试使用系统 PATH 中的 python）");
        }
    }
    out_line(bold("供应商："));
    for (const ProviderConfig& provider : config.providers) {
        const bool active = iequals(provider.name, config.api.provider);
        std::string model_hint = active ? config.api.model : provider.last_model;
        if (model_hint.empty() && !provider.models.empty()) model_hint = provider.models.front();
        out_line((active ? green("● ") : dim("○ ")) + bold("[" + provider.name + "]") + (active ? green(" 当前") : "") +
                 dim("  " + provider.base_url) + dim(" · 模型 ") + (model_hint.empty() ? dim("(未指定)") : format_model_label(provider.name, model_hint)));
        const std::string key = provider.resolved_api_key();
        bool key_from_env = false;
        if (trim(provider.api_key).empty() && !provider.api_key_env.empty()) {
            if (const auto env = environment_value(provider.api_key_env); env && !trim(*env).empty()) key_from_env = true;
        }
        report(!key.empty(), "API Key", key.empty() ?
               (provider.api_key_env.empty() ? std::string("未配置（可用 /setup 或 /provider add 输入 API Key）") :
                "未配置（可用 /setup 输入 API Key，或设置环境变量 " + provider.api_key_env + "）") :
               (key_from_env ? "已配置（来源：环境变量 " + provider.api_key_env + "）" : "已配置（来源：配置文件）"));
        if (key.empty() && !is_loopback_base_url(provider.base_url)) {
            // 没有 API Key 的远程供应商不需要发请求（否则在离线/受限网络电脑上会白等超时）；本机服务可能无需 Key，仍测试。
            out_line(yellow("  ⚠ ") + "API 连通性" + dim(" — 跳过：未配置 API Key（配置后可重新运行 doctor 检查连通性）"));
            continue;
        }
        out(dim("  正在测试 API 连通性…"));
        const auto started = std::chrono::steady_clock::now();
        try {
            ApiConfig provider_api = config.api_config_for(provider, model_hint);
            // 自检不长时间阻塞：每个供应商最多等待 10 秒，不重试。
            provider_api.timeout = std::min(provider_api.timeout > 0 ? provider_api.timeout : 10, 10);
            provider_api.max_retries = 0;
            OpenAIClient client(provider_api);
            const std::vector<ModelInfo> models = client.list_models();
            clear_current_line();
            const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
            report(true, "API 连通性", "GET /models 成功，返回 " + std::to_string(models.size()) + " 个模型，耗时 " + std::to_string(ms) + " ms");
        } catch (const std::exception& error) {
            clear_current_line();
            report(false, "API 连通性", std::string("失败：") + error.what());
        }
    }
    out_line(bold("工作区："));
    WorkspaceManager workspace(config);
    for (const ResolvedRoot& root : workspace.roots()) {
        std::error_code error;
        const bool exists = fs::is_directory(root.path, error);
        bool writable = false;
        if (exists && root.write) {
            const fs::path probe = root.path / (L".cmdagent-probe-" + std::to_wstring(GetCurrentProcessId()));
            std::ofstream stream(probe, std::ios::binary);
            if (stream) { stream << "probe"; stream.close(); writable = true; fs::remove(probe, error); }
        }
        std::string detail = exists ? (root.write ? (writable ? "存在，可写" : "存在，但不可写") : "存在，只读") : "目录不存在";
        report(exists && (!root.write || writable), "工作区 " + path_text(root.path), detail);
    }
    SkillManager skills(config);
    report(true, "Skill", skills.skills().empty() ? std::string("未安装 Skill（可选）") :
           std::to_string(skills.skills().size()) + " 个" + (skills.warnings().empty() ? "" : "，" + std::to_string(skills.warnings().size()) + " 条警告"));
    {
        std::error_code error;
        const fs::path sessions = config.base_dir() / wide_from_utf8(config.session.dir);
        fs::create_directories(sessions, error);
        report(fs::is_directory(sessions, error), "会话目录", path_text(sessions));
        error.clear();
        fs::create_directories(app_temp_directory(), error);
        report(fs::is_directory(app_temp_directory(), error), "临时目录", path_text(app_temp_directory()));
        ensure_prompt_files();
        report(fs::is_directory(app_prompts_directory()), "提示词目录（Prompt）", path_text(app_prompts_directory()));
        int enabled_mcp = 0;
        for (const McpServerConfig& server : config.mcp.servers) {
            if (server.enabled) ++enabled_mcp;
        }
        report(true, "MCP 配置", std::to_string(config.mcp.servers.size()) + " 个服务（" + std::to_string(enabled_mcp) + " 个启用）");
    }
    out_line(problems == 0 ? green("全部检查通过。") : yellow("发现 " + std::to_string(problems) + " 个需要关注的问题。"));
    return problems == 0 ? 0 : 1;
}

void print_skills(AppConfig& config) {
    SkillManager manager(config);
    const fs::path user_dir = user_skills_directory();
    if (manager.skills().empty()) out_line("未加载到 Skill。");
    for (const Skill& skill : manager.skills()) {
        const bool user_skill = path_is_within(skill.path, user_dir);
        out_line("- " + skill.name + ": " + skill.description + (user_skill ? dim("  （用户 Skill）") : "") + "\n  " + dim(path_text(skill.path)));
    }
    for (const std::string& warning : manager.warnings()) err_line("警告：" + warning);
    out_line("共 " + std::to_string(manager.skills().size()) + " 个 Skill；用户 Skill 目录：" + path_text(user_dir));
    out_line(dim("安装：/skill add <SKILL.md 或包含 SKILL.md 的目录> [--force] · 新建模板：/skill new <名称> · 删除：/skill remove <名称>"));
}

void print_check(AppConfig& config) {
    WorkspaceManager workspace(config);
    SkillManager skills(config);
    std::string key_source = "未配置";
    if (!trim(config.api.api_key).empty()) key_source = "配置文件";
    else if (!config.api.api_key_env.empty()) {
        if (const auto value = environment_value(config.api.api_key_env)) {
            if (!trim(*value).empty()) key_source = "环境变量 " + config.api.api_key_env;
        }
    }
    out_line("配置文件：" + path_text(config.path));
    out_line("供应商：" + std::to_string(config.providers.size()) + " 个（当前 [" + config.api.provider + "] " + config.api.base_url + "）");
    out_line("当前模型：" + config.active_model_label() + (config.api.recent_models.size() > 1 ? "（最近使用 " + std::to_string(config.api.recent_models.size()) + " 个）" : ""));
    out_line("API Key：" + key_source);
    out_line(std::string("权限模式：") + permission_mode_name(config.permissions.mode) + "（" + permission_mode_label(config.permissions.mode) +
             "），永久允许规则 " + std::to_string(config.permissions.always_allow.size()) + " 条");
    out_line("默认 Shell：" + config.commands.default_shell + "，最大迭代：" + (config.agent.max_iterations > 0 ? std::to_string(config.agent.max_iterations) : std::string("不限")) +
             "，历史上限：" + std::to_string(config.agent.max_history_chars) + " 字符");
    out_line("工作区：");
    out_line(workspace.describe());
    out_line("允许命令数：" + std::to_string(config.commands.allowed_executables.size()) + "，Skill 数：" + std::to_string(skills.skills().size()));
    for (const std::string& warning : skills.warnings()) out_line("Skill 警告：" + warning);
    out_line("会话目录：" + session_dir_text(config));
    out_line("临时目录：" + path_text(app_temp_directory()));
    ensure_prompt_files();
    out_line("提示词目录：" + path_text(app_prompts_directory()));
    out_line("MCP 服务：" + std::to_string(config.mcp.servers.size()) + " 个");
    out_line("配置检查通过；未发起网络请求。");
}

void clear_screen() {
    if (!stdout_is_console()) return;
    if (g_vt_enabled) {
        // VT：清屏 + 清空回滚缓冲 + 光标回到左上角。
        out("\x1b[2J\x1b[3J\x1b[H");
        return;
    }
    // 旧版控制台（不支持 VT）使用 Win32 控制台 API 清屏。
    HANDLE handle = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE || !GetConsoleScreenBufferInfo(handle, &info)) return;
    const DWORD cells = static_cast<DWORD>(info.dwSize.X) * static_cast<DWORD>(info.dwSize.Y);
    const COORD home{0, 0};
    DWORD written = 0;
    FillConsoleOutputCharacterW(handle, L' ', cells, home, &written);
    FillConsoleOutputAttribute(handle, info.wAttributes, cells, home, &written);
    SetConsoleCursorPosition(handle, home);
}

// 把一段已保存会话的完整对话记录打印到窗口（用户消息 + 助手正文，跳过 system / tool 消息）。
void print_conversation_history(const json& messages) {
    std::size_t turns = 0;
    out("\n" + dim("──────────────────────── ") + bold("完整会话记录") + dim(" ────────────────────────") + "\n");
    for (const json& message : messages) {
        if (!message.is_object()) continue;
        const std::string role = message.value("role", std::string());
        if (!message.contains("content") || !message.at("content").is_string()) continue;
        const std::string content = message.at("content").get<std::string>();
        if (role == "user") {
            if (trim(content).empty()) continue;
            ++turns;
            if (content.starts_with("以下是此前对话的压缩摘要")) {
                out("\n" + dim("❯ [压缩摘要]") + "\n" + dim(content) + "\n");
            } else {
                out("\n" + paint("36", "❯") + " " + content + "\n");
            }
        } else if (role == "assistant") {
            if (trim(content).empty()) continue;
            ++turns;
            out("\n" + content + (content.back() == '\n' ? "" : "\n"));
        }
    }
    if (turns == 0) out_line(dim("（这个会话还没有对话内容）"));
    out_line(dim("──────────────────────── 以上为历史记录，可继续对话 ────────────────────────"));
}

// 辅助面板窗口结束前等待按键，避免窗口一闪而过（非交互输出时跳过，避免卡住管道）。
void pause_before_close() {
    if (!stdin_is_console() || !stdout_is_console()) return;
    out_line(dim("按任意键关闭窗口…"));
    while (true) {
        const wint_t ch = _getwch();
        if (ch == 0 || ch == 224) { _getwch(); continue; }
        break;
    }
}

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

std::string local_time_text() {
    std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    char buffer[32] = {};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &local);
    return buffer;
}

bool copy_to_clipboard(const std::string& text) {
    const std::wstring wide = wide_from_utf8(text);
    if (!OpenClipboard(nullptr)) return false;
    EmptyClipboard();
    const std::size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory) { CloseClipboard(); return false; }
    void* data = GlobalLock(memory);
    if (!data) { GlobalFree(memory); CloseClipboard(); return false; }
    std::memcpy(data, wide.c_str(), bytes);
    GlobalUnlock(memory);
    if (!SetClipboardData(CF_UNICODETEXT, memory)) {
        GlobalFree(memory);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

struct MentionExpansion {
    std::string text;
    std::vector<std::string> attached;
    std::vector<std::string> missing;
};

// 展开消息里的 @文件 / @目录 / @"带空格路径"，把工作区内对应内容附在消息前面。
MentionExpansion expand_file_mentions(const WorkspaceManager& workspace, const std::string& input, std::size_t per_file_limit) {
    MentionExpansion result;
    result.text = input;
    std::vector<std::string> names;
    std::size_t position = 0;
    while (position < input.size()) {
        while (position < input.size() && std::isspace(static_cast<unsigned char>(input[position]))) ++position;
        if (position >= input.size()) break;
        if (input[position] == '@') {
            const std::size_t start = position + 1;
            std::string value;
            if (start < input.size() && input[start] == '"') {
                const std::size_t close = input.find('"', start + 1);
                if (close != std::string::npos) { value = input.substr(start + 1, close - start - 1); position = close + 1; }
                else { value = input.substr(start); position = input.size(); }
            } else {
                std::size_t end = start;
                while (end < input.size() && !std::isspace(static_cast<unsigned char>(input[end]))) ++end;
                value = input.substr(start, end - start);
                position = end;
            }
            while (!value.empty()) {
                const char last = value.back();
                if (last == ',' || last == '.' || last == ';' || last == '!' || last == '?' || last == ')' || last == ']' || last == ':') value.pop_back();
                else break;
            }
            if (!value.empty() && value != "." && value != "..") names.push_back(value);
            continue;
        }
        while (position < input.size() && !std::isspace(static_cast<unsigned char>(input[position]))) ++position;
    }
    if (names.empty()) return result;
    // 仅当名字呈路径形状或带常见文件扩展名时才报告“未找到”，避免 user@domain.com、@人名 等误报。
    auto looks_like_path = [](const std::string& n) {
        if (n.find_first_of("/\\:") != std::string::npos) return true;
        if (!n.empty() && (n.front() == '.' || n.front() == '~')) return true;
        static const std::set<std::string> exts = {
            ".md", ".txt", ".cpp", ".c", ".h", ".hpp", ".cc", ".py", ".js", ".ts", ".tsx", ".jsx",
            ".json", ".yaml", ".yml", ".toml", ".ini", ".cfg", ".log", ".csv", ".html", ".htm", ".css",
            ".rs", ".go", ".java", ".sh", ".bat", ".ps1", ".xml", ".pdf", ".png", ".jpg", ".jpeg",
            ".gif", ".svg", ".zip", ".rar", ".7z", ".exe", ".dll", ".lib", ".obj", ".sql", ".rb", ".php"
        };
        const std::string lower = lower_ascii(n);
        const std::size_t dot = lower.rfind('.');
        return dot != std::string::npos && exts.contains(lower.substr(dot));
    };
    std::string block;
    for (const std::string& name : names) {
        fs::path candidate = fs::path(wide_from_utf8(name));
        if (candidate.is_relative()) candidate = workspace.primary_root().path / candidate;
        candidate = normalized_path(candidate);
        std::error_code error;
        if (fs::is_regular_file(candidate, error)) {
            std::string content;
            try { content = read_text_file(candidate); } catch (const std::exception&) { result.missing.push_back(name); continue; }
            bool truncated = false;
            const std::string shown = utf8_prefix(content, per_file_limit, truncated);
            block += "\n--- @ 引用文件：" + name + " ---\n" + shown + (truncated ? "\n...[内容已截断]" : "") + "\n--- 引用结束 ---\n";
            result.attached.push_back(name);
        } else if (fs::is_directory(candidate, error)) {
            std::vector<std::string> entries;
            for (fs::directory_iterator it(candidate, error), end; !error && it != end && entries.size() < 150; it.increment(error)) {
                entries.push_back(path_text(it->path().filename()) + (it->is_directory() ? "/" : ""));
            }
            std::sort(entries.begin(), entries.end());
            block += "\n--- @ 引用目录：" + name + " ---\n";
            for (const std::string& entry : entries) block += entry + "\n";
            block += "--- 引用结束 ---\n";
            result.attached.push_back(name + "/");
        } else {
            if (looks_like_path(name)) result.missing.push_back(name);
        }
    }
    if (!block.empty()) result.text = "[用户引用了以下工作区内容，请在回答时参考]\n" + block + "\n" + input;
    return result;
}

// 终端里把文件拖进窗口通常会把路径粘贴成输入：自动把已存在的文件/目录转成 @ 引用。
// 支持整条消息就是拖入路径，也支持在普通文字中夹带带引号或绝对路径的拖入项。
std::string auto_attach_dropped_paths(const WorkspaceManager& workspace, const std::string& input) {
    const std::string trimmed = trim(input);
    if (trimmed.empty() || trimmed.front() == '/' || trimmed.front() == '!' || trimmed.front() == '#' || trimmed.front() == '@') return input;
    struct PathToken {
        std::size_t start = 0;
        std::size_t end = 0;
        std::string value;
        bool quoted = false;
    };
    std::vector<PathToken> tokens;
    std::size_t position = 0;
    while (position < input.size()) {
        while (position < input.size() && std::isspace(static_cast<unsigned char>(input[position]))) ++position;
        if (position >= input.size()) break;
        PathToken token;
        token.start = position;
        while (position < input.size() && !std::isspace(static_cast<unsigned char>(input[position]))) {
            if (input[position] == '"' || input[position] == '\'') {
                token.quoted = true;
                const char quote = input[position++];
                while (position < input.size() && input[position] != quote) token.value.push_back(input[position++]);
                if (position < input.size() && input[position] == quote) ++position;
            } else {
                token.value.push_back(input[position++]);
            }
        }
        token.end = position;
        if (!token.value.empty()) tokens.push_back(std::move(token));
    }
    if (tokens.empty()) return input;
    auto exists_as_path = [&](const std::string& value) -> bool {
        if (value.empty() || value == "." || value == "..") return false;
        std::error_code error;
        fs::path candidate = fs::path(wide_from_utf8(value));
        if (candidate.is_relative()) candidate = workspace.primary_root().path / candidate;
        candidate = normalized_path(candidate);
        return fs::exists(candidate, error);
    };
    auto looks_like_path = [](const std::string& value, bool quoted) -> bool {
        if (quoted) return true;
        if (value.find('\\') != std::string::npos || value.find('/') != std::string::npos) return true;
        if (value.size() >= 2 && std::isalpha(static_cast<unsigned char>(value[0])) && value[1] == ':') return true;
        if (value.starts_with(".") || value.starts_with("~")) return true;
        return value.find('.') != std::string::npos;
    };
    auto mention = [](const std::string& value) { return "@\"" + value + "\""; };
    bool all_paths = true;
    for (const PathToken& token : tokens) {
        if (token.value.starts_with("@") || !looks_like_path(token.value, token.quoted) || !exists_as_path(token.value)) {
            all_paths = false;
            break;
        }
    }
    if (all_paths) {
        std::string replaced;
        for (const PathToken& token : tokens) {
            if (!replaced.empty()) replaced.push_back(' ');
            replaced += mention(token.value);
        }
        return replaced;
    }
    // 混合在普通文字里的拖入路径：只替换带引号、绝对路径或显式相对路径，且必须真实存在。
    std::string replaced;
    std::size_t copied = 0;
    bool changed = false;
    for (const PathToken& token : tokens) {
        if (token.value.starts_with("@") || !exists_as_path(token.value)) continue;
        const bool absolute = (token.value.size() >= 3 && std::isalpha(static_cast<unsigned char>(token.value[0])) && token.value[1] == ':' &&
                               (token.value[2] == '\\' || token.value[2] == '/')) || token.value.starts_with("\\\\");
        const bool relative_explicit = token.value.starts_with("./") || token.value.starts_with(".\\") ||
                                       token.value.starts_with("../") || token.value.starts_with("..\\");
        if (!(token.quoted || absolute || relative_explicit)) continue;
        replaced.append(input, copied, token.start - copied);
        replaced += mention(token.value);
        copied = token.end;
        changed = true;
    }
    if (!changed) return input;
    replaced.append(input, copied, input.size() - copied);
    return replaced;
}

// 把一条记忆追加到项目上下文文件（CMDAGENT.md / AGENTS.md）的“用户记忆”小节。
fs::path append_project_memory(const AppConfig& config, const WorkspaceManager& workspace, const std::string& note) {
    const fs::path root = workspace.primary_root().path;
    fs::path target;
    for (const std::string& name : config.context.files) {
        const fs::path candidate = root / wide_from_utf8(name);
        std::error_code error;
        if (fs::is_regular_file(candidate, error)) { target = candidate; break; }
    }
    if (target.empty()) target = root / wide_from_utf8(config.context.files.empty() ? "CMDAGENT.md" : config.context.files.front());
    std::error_code error;
    std::string content;
    if (fs::is_regular_file(target, error)) content = read_text_file(target);
    if (content.empty()) content = "# 项目说明\n";
    if (content.find("## 用户记忆") == std::string::npos) {
        if (!content.empty() && content.back() != '\n') content.push_back('\n');
        content += "\n## 用户记忆\n";
    }
    content += "\n- " + note + "\n";
    fs::create_directories(target.parent_path(), error);
    write_text_file(target, content);
    return target;
}

fs::path export_conversation(const AppConfig& config, const WorkspaceManager& workspace, const std::string& session_id, const json& messages, const std::string& argument) {
    fs::path target;
    if (!argument.empty()) {
        std::string raw = argument;
        if (raw.size() >= 2 && ((raw.front() == '"' && raw.back() == '"') || (raw.front() == '\'' && raw.back() == '\''))) raw = raw.substr(1, raw.size() - 2);
        target = normalized_path(fs::path(wide_from_utf8(raw)), workspace.primary_root().path);
    } else {
        target = workspace.primary_root().path / wide_from_utf8("cmdagent-export-" + session_id + ".md");
    }
    std::string markdown = "# CMDAgent 会话导出\n\n- 会话：" + session_id + "\n- 模型：" + config.active_model_label() + "\n- 导出时间：" + local_time_text() + "\n";
    int user_turns = 0;
    int assistant_turns = 0;
    for (const json& message : messages) {
        if (!message.is_object()) continue;
        const std::string role = message.value("role", std::string());
        if (!message.contains("content") || !message.at("content").is_string()) continue;
        const std::string content = message.at("content").get<std::string>();
        if (role == "user") {
            if (trim(content).empty()) continue;
            ++user_turns;
            markdown += "\n## 用户\n\n" + content + "\n";
        } else if (role == "assistant") {
            if (trim(content).empty()) continue;
            ++assistant_turns;
            markdown += "\n## 助手\n\n" + content + "\n";
        }
    }
    markdown += "\n---\n\n共 " + std::to_string(user_turns) + " 条用户消息、" + std::to_string(assistant_turns) + " 条助手回复。\n";
    fs::create_directories(target.parent_path());
    write_text_file(target, markdown);
    return target;
}

void print_sessions(const SessionStore& store, const std::string& current_id) {
    const std::vector<SessionInfo> sessions = store.list();
    if (sessions.empty()) {
        out_line(dim("还没有保存的会话。"));
        return;
    }
    out_line(bold("已保存会话") + dim("（" + std::to_string(sessions.size()) + "）") + "：");
    int index = 0;
    for (const SessionInfo& session : sessions) {
        ++index;
        std::string row = "  " + std::to_string(index) + ". " + bold(session.id) + dim("  " + session.updated_at + "  ") + session.title +
                          dim("  (" + std::to_string(session.message_count) + " 条)");
        if (!session.model.empty()) row += dim("  " + session.model);
        if (session.id == current_id) row += "  " + green("← 当前");
        out_line(row);
    }
    out_line(dim("使用 /resume <编号|会话ID> 载入会话（命令行：--continue / --resume）。"));
}

// 模型面板（独立窗口 / 内联共用）：展示当前与最近使用的模型，支持按序号、[供应商] 模型名、模型 ID 或 ?关键词 切换。
// 选择成功后保持在面板内继续切换，只有回车、q 或 quit 才退出。
void print_model_panel(AppConfig& config) {
    while (true) {
        out_line("当前模型：" + bold(config.active_model_label()) + dim(reasoning_choices_suffix()));
        out_line(dim("当前供应商：") + config.api.provider + dim("（已配置 " + std::to_string(config.providers.size()) + " 个供应商，/provider 切换）"));
        const std::vector<std::string>& recent = config.api.recent_models;
        if (recent.size() > 1) {
            out_line(dim("最近使用："));
            const std::string current = config.active_model_label();
            for (std::size_t index = 0; index < recent.size(); ++index) {
                out_line("  " + std::to_string(index + 1) + ". " + recent[index] + (iequals(recent[index], current) ? green("  ← 当前") : ""));
            }
        }
        out_line(dim("输入序号或模型（支持 [供应商] 模型名 / 供应商:模型名 / 模型ID；?关键词 搜索全部供应商模型；回车或 q 退出）。"));
        std::string answer;
        if (!prompt_line(cyan("模型> "), answer)) return;
        answer = trim(answer);
        if (answer.empty() || iequals(answer, "q") || iequals(answer, "quit") || iequals(answer, "exit")) return;
        if (answer.starts_with("?")) {
            const std::string query = trim(answer.substr(1));
            try {
                std::vector<std::string> fetch_errors;
                std::vector<std::string> fetch_notices;
                const std::vector<ModelEntry> all = collect_model_entries(config, fetch_errors, &fetch_notices);
                print_model_fetch_report(fetch_errors, fetch_notices);
                const std::vector<ModelEntry> models = filter_model_entries(all, query, 30);
                if (models.empty()) { out_line(yellow("未找到匹配的模型。")); continue; }
                out_line(bold("搜索结果") + dim("（" + std::to_string(models.size()) + " 个）") + "：");
                for (std::size_t index = 0; index < models.size(); ++index) {
                    std::string row = "  " + std::to_string(index + 1) + ". " + format_model_label(models[index].provider, models[index].id);
                    if (!models[index].owned_by.empty()) row += dim("  · " + models[index].owned_by);
                    const std::string reasoning_suffix = model_row_reasoning_suffix(config, models[index]);
                    if (!reasoning_suffix.empty()) row += dim(reasoning_suffix);
                    out_line(row);
                }
                std::string pick;
                if (!prompt_line(cyan("选择序号或输入模型（回车取消）："), pick)) return;
                pick = trim(pick);
                if (pick.empty() || iequals(pick, "q") || iequals(pick, "quit") || iequals(pick, "exit")) continue;
                if (is_digits(pick)) {
                    const std::size_t index = safe_stoul(pick);
                    if (index >= 1 && index <= models.size()) select_model(config, models[index - 1].provider, models[index - 1].id);
                    else out_line(red("无效序号。"));
                } else {
                    select_model(config, pick);
                }
            } catch (const std::exception& error) {
                out_line(red("搜索失败：") + error.what());
            }
            continue;
        }
        if (is_digits(answer)) {
            const std::size_t index = safe_stoul(answer);
            if (index >= 1 && index <= recent.size()) select_model(config, recent[index - 1]);
            else out_line(red("无效序号，请输入 1-" + std::to_string(recent.size()) + "，或直接输入模型 ID。"));
            continue;
        }
        select_model(config, answer);
    }
}

void interactive_setup(AppConfig& config) {
    while (true) {
    out_line(bold("快速设置") + dim("（直接回车保留当前值）"));
    ProviderConfig* provider = config.find_provider(config.api.provider);
    std::string value;
    if (provider) {
        if (prompt_line("供应商名称 [" + provider->name + "]：", value)) {
            value = trim(value);
            if (!value.empty() && !iequals(value, provider->name)) {
                const std::string old_name = provider->name;
                try {
                    config.rename_provider(old_name, value);
                    out_line(green("✓ ") + "供应商名称已更新：" + old_name + " → " + provider->name);
                } catch (const std::exception& error) {
                    out_line(red("供应商名称未修改：") + error.what());
                }
            }
        }
        if (prompt_line("API Base URL [" + provider->base_url + "]：", value)) {
            value = trim(value);
            if (!value.empty()) {
                try {
                    const std::string normalized = normalize_base_url(value, "API Base URL");
                    provider->base_url = normalized;
                    config.api.base_url = normalized;
                    if (!iequals(normalized, value)) out_line(dim("已自动规范化 API Base URL：" + normalized));
                } catch (const std::exception& error) {
                    out_line(red("API Base URL 未修改：") + error.what());
                }
            }
        }
        std::string key_prompt = "API Key（输入隐藏；留空";
        if (trim(provider->api_key).empty() && !provider->api_key_env.empty()) key_prompt += "继续使用环境变量 " + provider->api_key_env;
        else key_prompt += "保留当前值";
        key_prompt += "）：";
        if (prompt_secret(key_prompt, value)) {
            value = trim(value);
            if (!value.empty()) {
                // 用户重新输入了 API Key：使用这份 Key，并清掉旧的环境变量绑定，避免被环境变量覆盖或误导。
                provider->api_key = value;
                provider->api_key_env.clear();
                config.api.api_key = value;
                config.api.api_key_env.clear();
            }
        }
    } else {
        if (prompt_line("API Base URL [" + config.api.base_url + "]：", value)) {
            value = trim(value);
            if (!value.empty()) {
                try {
                    const std::string normalized = normalize_base_url(value, "API Base URL");
                    config.api.base_url = normalized;
                    if (!iequals(normalized, value)) out_line(dim("已自动规范化 API Base URL：" + normalized));
                } catch (const std::exception& error) {
                    out_line(red("API Base URL 未修改：") + error.what());
                }
            }
        }
        if (prompt_secret("API Key（输入隐藏；留空保留当前值）：", value)) {
            value = trim(value);
            if (!value.empty()) {
                config.api.api_key = value;
                config.api.api_key_env.clear();
            }
        }
    }
    if (prompt_line("模型（支持 模型ID / [供应商] 模型名，当前 " + config.active_model_label() + "）：", value)) {
        value = trim(value);
        if (!value.empty()) {
            try {
                config.set_model(value);
            } catch (const std::exception& error) {
                out_line(red("模型设置失败：") + error.what());
            }
        }
    }
    if (config.persist()) out_line(green("✓ ") + "配置已保存：" + path_text(config.path));
    else out_line(yellow("配置保存失败，本次运行仍使用新设置。"));
    std::string again;
    if (!prompt_line(cyan("继续修改？输入 r 继续，回车/其他退出："), again)) return;
    again = trim(again);
    if (!iequals(again, "r") && !iequals(again, "retry") && !iequals(again, "y") && !iequals(again, "yes")) return;
    }
}

// 交互式新增供应商：可连续多次添加，所有供应商共存于配置文件的 providers 列表中。
bool add_provider_interactive(AppConfig& config) {
    out_line(bold("新增模型供应商"));
    std::string name;
    std::string base_url;
    std::string api_key;
    std::string key_env;
    std::string models_text;
    if (!prompt_line("供应商名称（如 deepseek / openrouter，不含方括号，回车取消）：", name)) return false;
    name = trim(name);
    if (name.empty()) { out_line(dim("已取消新增供应商。")); return false; }
    if (name.find('[') != std::string::npos || name.find(']') != std::string::npos) {
        out_line(red("供应商名称不能包含方括号。"));
        return false;
    }
    if (config.find_provider(name)) {
        out_line(red("供应商名称已存在：" + name + "（大小写不敏感）；如需修改请切换后用 /setup 或 /provider rename。"));
        return false;
    }
    if (!prompt_line("API Base URL（如 https://api.deepseek.com/v1）：", base_url)) return false;
    base_url = trim(base_url);
    if (base_url.empty()) { out_line(red("Base URL 不能为空，已取消。")); return false; }
    try {
        const std::string normalized = normalize_base_url(base_url, "API Base URL");
        if (!iequals(normalized, base_url)) out_line(dim("已自动规范化 API Base URL：" + normalized));
        base_url = normalized;
    } catch (const std::exception& error) {
        out_line(red("Base URL 无效，已取消：") + error.what());
        return false;
    }
    if (!prompt_secret("API Key（输入隐藏；留空则改用环境变量）：", api_key)) return false;
    api_key = trim(api_key);
    std::string default_env;
    for (unsigned char c : name) {
        if (std::isalnum(c)) {
            if (c >= 'a' && c <= 'z') c = static_cast<unsigned char>(c - 'a' + 'A');
            default_env.push_back(static_cast<char>(c));
        } else if (!default_env.empty() && default_env.back() != '_') {
            default_env.push_back('_');
        }
    }
    while (!default_env.empty() && default_env.back() == '_') default_env.pop_back();
    if (default_env.empty()) default_env = "CMDAGENT";
    default_env += "_API_KEY";
    // 已经输入 API Key 时不再追问环境变量；只有 Key 留空才需要填写要读取的环境变量名。
    if (api_key.empty()) {
        if (!prompt_line("API Key 环境变量 [" + default_env + "]：", key_env)) return false;
        key_env = trim(key_env);
        if (key_env.empty()) key_env = default_env;
    } else {
        key_env.clear();
    }
    if (!prompt_line("预置模型列表（可留空，之后可用 /models 在线获取；逗号或空格分隔）：", models_text)) return false;
    auto replace_all = [](std::string& text, const std::string& from, const std::string& to) {
        std::size_t position = 0;
        while ((position = text.find(from, position)) != std::string::npos) {
            text.replace(position, from.size(), to);
            position += to.size();
        }
    };
    replace_all(models_text, "，", " ");
    replace_all(models_text, "；", " ");
    replace_all(models_text, ",", " ");
    replace_all(models_text, ";", " ");
    std::vector<std::string> models;
    std::istringstream model_stream(models_text);
    std::string item;
    while (model_stream >> item) {
        item = trim(item);
        if (item.empty()) continue;
        bool duplicate = false;
        for (const std::string& existing : models) if (iequals(existing, item)) { duplicate = true; break; }
        if (!duplicate) models.push_back(item);
    }
    // 把新供应商当作独立 JSON 构造：只使用自身字段与默认值，不复制当前供应商的超时/请求头等配置。
    ProviderConfig provider;
    provider.name = name;
    provider.base_url = base_url;
    provider.api_key = api_key;
    provider.api_key_env = key_env;
    provider.models = models;
    if (!models.empty()) provider.last_model = models.front();
    try {
        config.add_provider(provider, false);
        std::string answer;
        bool make_active = true;
        if (prompt_line("是否设为当前供应商？[Y/n]：", answer)) {
            const std::string choice = lower_ascii(trim(answer));
            make_active = choice.empty() || choice == "y" || choice == "yes" || choice == "是" || choice == "1";
        }
        if (make_active) config.switch_provider(name);
        const bool saved = config.persist();
        out_line(green("✓ ") + "已添加供应商 " + bold("[" + name + "]") + dim("，当前共 " + std::to_string(config.providers.size()) + " 个供应商 · 当前模型 ") +
                 bold(config.active_model_label()) + (saved ? "" : yellow("（配置保存失败，本次运行仍生效）")));
        if (make_active && config.api.model.empty()) {
            out_line(dim("提示：[") + name + dim("] 尚未指定模型（不会沿用其他供应商的模型），请用 /models 获取并选择模型，或用 /model 指定模型。"));
        }
        return true;
    } catch (const std::exception& error) {
        out_line(red("添加供应商失败：") + error.what());
        return false;
    }
}

std::string answer_argument(const std::string& input) {
    const std::size_t space = input.find_first_of(" \t");
    if (space == std::string::npos) return "";
    return trim(input.substr(space + 1));
}

std::string provider_display_model(const AppConfig& config, const ProviderConfig& provider) {
    if (iequals(provider.name, config.api.provider)) return config.api.model;
    if (!provider.last_model.empty()) return provider.last_model;
    if (!provider.models.empty()) return provider.models.front();
    return "";
}

std::size_t display_cells(const std::string& text) {
    std::size_t cells = 0;
    for (wchar_t ch : wide_from_utf8(text)) cells += static_cast<std::size_t>(wchar_display_cells(ch));
    return cells;
}

std::string fit_display_cells(const std::string& text, std::size_t max_cells) {
    const std::wstring wide = wide_from_utf8(text);
    std::wstring out_wide;
    std::size_t cells = 0;
    bool truncated = false;
    for (wchar_t ch : wide) {
        const std::size_t width = static_cast<std::size_t>(wchar_display_cells(ch));
        if (cells + width > max_cells) { truncated = true; break; }
        out_wide.push_back(ch);
        cells += width;
    }
    return utf8_from_wide(out_wide) + (truncated ? "…" : "");
}

std::string pad_display_cells(const std::string& text, std::size_t target_cells) {
    const std::size_t cells = display_cells(text);
    return cells >= target_cells ? text : text + std::string(target_cells - cells, ' ');
}

std::string red_highlight(const std::string& text) { return paint("1;97;41", text); }

// 编辑已有供应商：直接回车保留原值；API Key / 环境变量 / 预置模型输入 - 可清空。
void edit_provider_interactive(AppConfig& config, const std::string& target_name) {
    ProviderConfig* provider = config.find_provider(target_name);
    if (!provider) { out_line(red("未知供应商：") + target_name); return; }
    const std::string old_name = provider->name;
    out_line(bold("编辑供应商") + dim(" [" + old_name + "]（直接回车保留原值）"));
    std::string input;
    std::string new_name;
    std::string new_url;
    std::string new_key;
    std::string new_env;
    std::string new_models;
    if (!prompt_line("供应商名称 [" + provider->name + "]：", input)) return;
    new_name = trim(input);
    if (!prompt_line("API Base URL [" + provider->base_url + "]：", input)) return;
    new_url = trim(input);
    const std::string key_status = trim(provider->api_key).empty() ? "(未设置)" : "(已设置)";
    if (!prompt_secret("API Key " + key_status + "（输入隐藏；留空保留，输入 - 清空）：", input)) return;
    new_key = trim(input);
    const std::string env_status = trim(provider->api_key_env).empty() ? "(无)" : "[" + provider->api_key_env + "]";
    if (!prompt_line("API Key 环境变量 " + env_status + "（留空保留，输入 - 清空）：", input)) return;
    new_env = trim(input);
    std::string models_text;
    for (std::size_t index = 0; index < provider->models.size(); ++index) {
        if (index > 0) models_text += ", ";
        models_text += provider->models[index];
    }
    if (!prompt_line("预置模型列表 [" + models_text + "]（留空保留，输入 - 清空，逗号或空格分隔）：", input)) return;
    new_models = trim(input);

    bool changed = false;
    std::string working_name = old_name;
    if (!new_name.empty() && !iequals(new_name, old_name)) {
        try {
            config.rename_provider(old_name, new_name);
            const ProviderConfig* renamed = config.find_provider(new_name);
            working_name = renamed ? renamed->name : new_name;
            changed = true;
        } catch (const std::exception& error) {
            out_line(red("供应商名称未修改：") + error.what());
        }
    }
    ProviderConfig* target = config.find_provider(working_name);
    if (!target) { out_line(red("找不到供应商，编辑已取消。")); return; }
    if (!new_url.empty()) {
        try {
            const std::string normalized = normalize_base_url(new_url, "API Base URL");
            if (!iequals(normalized, new_url)) out_line(dim("已自动规范化 API Base URL：" + normalized));
            if (target->base_url != normalized) { target->base_url = normalized; changed = true; }
        } catch (const std::exception& error) {
            out_line(red("API Base URL 未修改：") + error.what());
        }
    }
    if (new_key == "-") {
        if (!target->api_key.empty()) { target->api_key.clear(); changed = true; }
    } else if (!new_key.empty()) {
        target->api_key = new_key;
        if (!target->api_key_env.empty()) target->api_key_env.clear();
        changed = true;
    }
    if (new_env == "-") {
        if (!target->api_key_env.empty()) { target->api_key_env.clear(); changed = true; }
    } else if (!new_env.empty() && target->api_key_env != new_env) {
        target->api_key_env = new_env;
        changed = true;
    }
    if (new_models == "-") {
        if (!target->models.empty()) { target->models.clear(); changed = true; }
    } else if (!new_models.empty()) {
        std::string cleaned = new_models;
        for (const std::string& separator : {std::string("，"), std::string("；"), std::string(","), std::string(";")}) {
            std::size_t pos = 0;
            while ((pos = cleaned.find(separator, pos)) != std::string::npos) {
                cleaned.replace(pos, separator.size(), " ");
                pos += 1;
            }
        }
        std::istringstream stream(cleaned);
        std::vector<std::string> models;
        std::string item;
        while (stream >> item) {
            item = trim(item);
            if (item.empty()) continue;
            bool duplicate = false;
            for (const std::string& existing : models) if (iequals(existing, item)) { duplicate = true; break; }
            if (!duplicate) models.push_back(item);
        }
        if (models != target->models) {
            target->models = models;
            if (target->last_model.empty() && !target->models.empty()) target->last_model = target->models.front();
            changed = true;
        }
    }
    if (iequals(config.api.provider, target->name)) {
        config.api.base_url = target->base_url;
        config.api.api_key = target->api_key;
        config.api.api_key_env = target->api_key_env;
    }
    const bool saved = config.persist();
    if (!changed) out_line(dim("未修改任何供应商信息。"));
    else out_line(green("✓ ") + "已更新供应商 " + bold("[" + target->name + "]") + " · " + target->base_url +
                   dim(saved ? " · 配置已保存" : " · 配置保存失败，本次运行仍生效"));
}

void print_provider_list(const AppConfig& config) {
    out_line(bold("模型供应商") + dim("（" + std::to_string(config.providers.size()) + " 个 · 当前 [" + config.api.provider + "] · 模型 " + config.active_model_label() + "）"));
    for (std::size_t index = 0; index < config.providers.size(); ++index) {
        const ProviderConfig& provider = config.providers[index];
        const bool active = iequals(provider.name, config.api.provider);
        const std::string model = provider_display_model(config, provider);
        out_line((active ? green("● ") : dim("○ ")) + std::to_string(index + 1) + ". " + (active ? bold("[" + provider.name + "]") : "[" + provider.name + "]") +
                 dim("  " + provider.base_url));
        out_line(dim("     模型：") + (model.empty() ? dim("(未指定)") : format_model_label(provider.name, model)) +
                 dim(" · 预置模型 " + std::to_string(provider.models.size()) + " 个"));
    }
    out_line(dim("操作：/provider <名称|序号> 切换 · /provider edit <名称|序号> 编辑 · /provider add 新增 · /provider remove <名称|序号> 删除 · /provider rename <旧名> <新名> 重命名"));
    out_line(dim("也可以用 /models 浏览全部供应商模型；/provider 无参数可在面板中按 ↑/↓ 选择后按 Enter 编辑。"));
}

// 交互式供应商面板：↑/↓ 调整选择，选中行红色高亮；Enter 编辑，s 切换，a 新增，d 删除，q 退出。
// 面板保持打开，连续操作后自动重绘，只有按 q/Esc 才退出。
void run_provider_panel_arrows(AppConfig& config) {
    auto active_index = [&]() -> std::size_t {
        for (std::size_t index = 0; index < config.providers.size(); ++index) {
            if (iequals(config.providers[index].name, config.api.provider)) return index;
        }
        return 0;
    };
    std::size_t selected = active_index();
    enum class PanelAction { None, Edit, Switch, Add, Remove, Quit };
    while (true) {
        if (config.providers.empty()) {
            out_line(yellow("没有可管理的供应商。"));
            return;
        }
        if (selected >= config.providers.size()) selected = config.providers.size() - 1;
        out_line(bold("模型供应商") + dim("（" + std::to_string(config.providers.size()) + " 个 · 当前 [" + config.api.provider + "]）"));
        out_line(dim("↑/↓ 调整选择（红色高亮） · Enter 编辑所选供应商 · s 设为当前 · a 新增 · d 删除 · q 退出"));
        PanelAction action = PanelAction::None;
        std::size_t chosen = selected;
        bool drawn = false;
        {
            ScopedRawConsoleInput raw(true);
            auto draw = [&]() {
                if (drawn) out("\x1b[" + std::to_string(config.providers.size()) + "A");
                for (std::size_t index = 0; index < config.providers.size(); ++index) {
                    const ProviderConfig& provider = config.providers[index];
                    const bool active = iequals(provider.name, config.api.provider);
                    const std::string model = provider_display_model(config, provider);
                    std::string row = std::string(active ? "● " : "○ ") + "[" + provider.name + "]  " + provider.base_url + "  ·  模型 " +
                                      (model.empty() ? std::string("(未指定)") : format_model_label(provider.name, model));
                    row = fit_display_cells(row, 74);
                    if (index == selected) row = red_highlight(" ▶ " + pad_display_cells(row, 78));
                    else row = "   " + row;
                    out("\r\x1b[2K" + row + "\n");
                }
                drawn = true;
            };
            draw();
            while (true) {
                const wint_t ch = _getwch();
                if (ch == 0 || ch == 0xE0) {
                    const wint_t code = _getwch();
                    if (code == 72 || code == 141) { // Up
                        if (!config.providers.empty()) selected = (selected + config.providers.size() - 1) % config.providers.size();
                        draw();
                    } else if (code == 80 || code == 145) { // Down
                        if (!config.providers.empty()) selected = (selected + 1) % config.providers.size();
                        draw();
                    }
                    continue;
                }
                if (ch == 3 || ch == 27 || ch == 'q' || ch == 'Q') { action = PanelAction::Quit; chosen = selected; break; }
                if (ch == 13 || ch == '\r' || ch == '\n' || ch == 'e' || ch == 'E') { action = PanelAction::Edit; chosen = selected; break; }
                if (ch == 's' || ch == 'S') { action = PanelAction::Switch; chosen = selected; break; }
                if (ch == 'a' || ch == 'A') { action = PanelAction::Add; break; }
                if (ch == 'd' || ch == 'D') { action = PanelAction::Remove; chosen = selected; break; }
            }
        }
        out("\n");
        if (action == PanelAction::Quit || action == PanelAction::None) return;
        if (chosen >= config.providers.size()) continue;
        const std::string target = config.providers[chosen].name;
        if (action == PanelAction::Edit) {
            edit_provider_interactive(config, target);
            if (!config.providers.empty()) selected = std::min(chosen, config.providers.size() - 1);
            continue;
        }
        if (action == PanelAction::Add) {
            add_provider_interactive(config);
            selected = active_index();
            continue;
        }
        if (action == PanelAction::Switch) {
            try {
                config.switch_provider(target);
                const bool saved = config.persist();
                out_line(green("✓ ") + "已切换当前供应商：" + bold("[" + config.api.provider + "]") + " · 当前模型：" + bold(config.active_model_label()) +
                         dim(saved ? "" : "（配置保存失败，本次运行仍生效）"));
                if (config.api.model.empty()) out_line(dim("提示：该供应商尚未指定模型（不会沿用其他供应商的模型），请用 /models 或 /model 选择模型。"));
            } catch (const std::exception& error) {
                out_line(red("切换供应商失败：") + error.what());
            }
            selected = active_index();
            continue;
        }
        if (action == PanelAction::Remove) {
            std::string confirm;
            if (!prompt_line(yellow("确认删除供应商 [" + target + "]？输入 y 确认，其他取消："), confirm)) return;
            if (!iequals(trim(confirm), "y") && !iequals(trim(confirm), "yes") && trim(confirm) != "是") {
                out_line(dim("已取消删除。"));
                continue;
            }
            try {
                config.remove_provider(target);
                const bool saved = config.persist();
                out_line(green("✓ ") + "已删除供应商 " + bold("[" + target + "]") + dim("，当前供应商 [" + config.api.provider + "] · 模型 ") +
                         bold(config.active_model_label()) + dim(saved ? "" : "（配置保存失败，本次运行仍生效）"));
            } catch (const std::exception& error) {
                out_line(red("删除供应商失败：") + error.what());
            }
            selected = active_index();
            continue;
        }
    }
}

// 非交互环境下的文本供应商面板（保持管道/脚本兼容）。
void print_provider_panel_text(AppConfig& config) {
    while (true) {
        print_provider_list(config);
        out_line(dim("输入序号或供应商名称切换 · a 新增供应商 · d <序号|名称> 删除 · 回车或 q 退出。可连续操作。"));
        std::string answer;
        if (!prompt_line(cyan("供应商> "), answer)) return;
        answer = trim(answer);
        const std::string action = lower_ascii(answer);
        if (answer.empty() || action == "q" || action == "quit" || action == "exit") return;
        if (action == "a" || action == "add") {
            add_provider_interactive(config);
            continue;
        }
        if (action == "d" || action == "del" || action == "delete" || action == "remove" || action.starts_with("d ") ||
            action.starts_with("del ") || action.starts_with("delete ") || action.starts_with("remove ")) {
            std::string target = answer;
            const std::size_t space = action.find(' ');
            if (space != std::string::npos) target = trim(answer.substr(space + 1));
            else {
                if (!prompt_line("要删除的供应商序号或名称：", target)) return;
                target = trim(target);
            }
            if (target.empty()) { out_line(dim("已取消删除。")); continue; }
            if (is_digits(target)) {
                const std::size_t index = safe_stoul(target);
                if (index < 1 || index > config.providers.size()) { out_line(red("无效序号，请输入 1-" + std::to_string(config.providers.size()) + "。")); continue; }
                target = config.providers[index - 1].name;
            }
            try {
                config.remove_provider(target);
                const bool saved = config.persist();
                out_line(green("✓ ") + "已删除供应商 " + bold("[" + target + "]") + dim("，当前供应商 [" + config.api.provider + "] · 模型 ") +
                         bold(config.active_model_label()) + dim(saved ? "" : "（配置保存失败，本次运行仍生效）"));
            } catch (const std::exception& error) {
                out_line(red("删除供应商失败：") + error.what());
            }
            continue;
        }
        std::string target = answer;
        if (is_digits(target)) {
            const std::size_t index = safe_stoul(target);
            if (index < 1 || index > config.providers.size()) { out_line(red("无效序号，请输入 1-" + std::to_string(config.providers.size()) + "。")); continue; }
            target = config.providers[index - 1].name;
        }
        const ProviderConfig* provider = config.find_provider(target);
        if (!provider) { out_line(red("未知供应商：") + answer + dim("；输入 a 新增供应商，或输入现有供应商的序号。")); continue; }
        try {
            config.switch_provider(provider->name);
            const bool saved = config.persist();
            out_line(green("✓ ") + "已切换当前供应商：" + bold("[" + config.api.provider + "]") + " · 当前模型：" + bold(config.active_model_label()) +
                     dim(saved ? "" : "（配置保存失败，本次运行仍生效）"));
            if (config.api.model.empty()) out_line(dim("提示：该供应商尚未指定模型（不会沿用其他供应商的模型），请用 /models 或 /model 选择模型。"));
        } catch (const std::exception& error) {
            out_line(red("切换供应商失败：") + error.what());
        }
    }
}

// 供应商面板（独立窗口 / 内联共用）：交互终端下用 ↑/↓ + 红色高亮选择；非交互环境保留文本输入。
void print_provider_panel(AppConfig& config) {
    if (!stdin_is_console() || !stdout_is_console()) { print_provider_list(config); return; }
    if (g_vt_enabled) { run_provider_panel_arrows(config); return; }
    print_provider_panel_text(config);
}

// 设置菜单：↑/↓ 选择行，←/→ 调整值/切换分类，Enter 切换，修改后立即保存。
void run_settings_menu(AppConfig& config, PermissionManager& permissions, std::string& session_reasoning_effort, bool& show_reasoning) {
    const std::vector<std::string> efforts = {"auto", "minimal", "low", "medium", "high", "xhigh", "max"};
    if (!stdin_is_console() || !stdout_is_console() || !g_vt_enabled) {
        out_line(bold("当前设置"));
        out_line("偏好设置：思考过程显示 " + std::string(show_reasoning ? "on" : "off") + " · 辅助命令新窗口 " + (config.ui.command_window ? "on" : "off") +
                 " · 自动保存会话 " + (config.session.persist ? "on" : "off") + " · 默认 Shell " + config.commands.default_shell);
        out_line("模型运行设置：" + config.active_model_label() + " · 思考强度 " + reasoning_status_text(config, session_reasoning_effort) +
                 " · 权限模式 " + permission_mode_name(permissions.mode()));
        out_line(dim("当前环境不支持交互菜单；可在交互终端运行 /settings，或用 /reasoning、/mode、/effort、/model、/provider 等命令修改。"));
        return;
    }
    std::size_t tab = 0;
    int selected = 0; // 0 = 分类行，1..N = 当前分类的设置项
    int drawn_lines = 0;
    std::string status = "修改后立即保存到配置文件";
    auto cycle_index = [](int current, int delta, std::size_t size) -> std::size_t {
        if (size == 0) return 0;
        if (current < 0) current = 0;
        int next = (current + delta) % static_cast<int>(size);
        if (next < 0) next += static_cast<int>(size);
        return static_cast<std::size_t>(next);
    };
    auto save_status = [&]() {
        const bool saved = config.persist();
        status = saved ? "已保存到配置文件" : "保存失败，本次运行内仍生效";
    };
    auto provider_models = [&]() -> std::vector<std::string> {
        std::vector<std::string> result;
        const ProviderConfig* provider = config.find_provider(config.api.provider);
        if (!provider) return result;
        if (!trim(config.api.model).empty()) result.push_back(config.api.model);
        for (const std::string& model : provider->models) {
            bool seen = false;
            for (const std::string& existing : result) if (iequals(existing, model)) { seen = true; break; }
            if (!seen) result.push_back(model);
        }
        return result;
    };
    auto rows = [&]() -> std::vector<std::pair<std::string, std::string>> {
        std::vector<std::pair<std::string, std::string>> result;
        if (tab == 0) {
            result.push_back({"显示模型思考过程", show_reasoning ? "on（展示）" : "off（不展示）"});
            result.push_back({"辅助命令在新窗口打开", config.ui.command_window ? "开" : "关"});
            result.push_back({"自动保存会话", config.session.persist ? "开" : "关"});
            result.push_back({"默认终端 Shell", config.commands.default_shell});
        } else {
            const std::string model_value = config.active_model_label().empty() ? "(未指定)" : config.active_model_label();
            result.push_back({"当前供应商", "[" + config.api.provider + "]"});
            result.push_back({"当前模型", model_value});
            result.push_back({"本对话思考强度", reasoning_status_text(config, session_reasoning_effort)});
            result.push_back({"权限模式", std::string(permission_mode_name(permissions.mode())) + "（" + permission_mode_label(permissions.mode()) + "）"});
            const ProviderConfig* provider = config.find_provider(config.api.provider);
            const int max_tokens = provider ? provider->max_tokens : config.api.max_tokens;
            const int timeout = provider ? provider->timeout : config.api.timeout;
            result.push_back({"最大输出 Token", std::to_string(max_tokens)});
            result.push_back({"请求超时（秒）", std::to_string(timeout)});
        }
        return result;
    };
    auto adjust = [&](std::size_t item, int delta) {
        if (tab == 0) {
            if (item == 0) {
                show_reasoning = !show_reasoning;
                config.ui.show_reasoning = show_reasoning;
                save_status();
            } else if (item == 1) {
                config.ui.command_window = !config.ui.command_window;
                save_status();
            } else if (item == 2) {
                config.session.persist = !config.session.persist;
                save_status();
            } else if (item == 3) {
                std::vector<std::string> shells = config.commands.allowed_shells;
                if (shells.empty()) shells = {"cmd", "powershell"};
                int current = 0;
                for (std::size_t i = 0; i < shells.size(); ++i) if (iequals(shells[i], config.commands.default_shell)) { current = static_cast<int>(i); break; }
                config.commands.default_shell = lower_ascii(shells[cycle_index(current, delta, shells.size())]);
                save_status();
            }
            return;
        }
        if (item == 0) {
            if (config.providers.empty()) return;
            int current = 0;
            for (std::size_t i = 0; i < config.providers.size(); ++i) {
                if (iequals(config.providers[i].name, config.api.provider)) { current = static_cast<int>(i); break; }
            }
            const std::size_t next = cycle_index(current, delta, config.providers.size());
            try {
                config.switch_provider(config.providers[next].name);
                cmdagent::sync_reasoning_effort(config, session_reasoning_effort);
                save_status();
            } catch (const std::exception& error) { status = std::string("切换供应商失败：") + error.what(); }
        } else if (item == 1) {
            ProviderConfig* provider = config.find_provider(config.api.provider);
            if (!provider) return;
            const std::vector<std::string> models = provider_models();
            if (models.empty()) { status = "该供应商尚未配置预置模型，请用 /model 指定模型"; return; }
            int current = 0;
            for (std::size_t i = 0; i < models.size(); ++i) if (iequals(models[i], config.api.model)) { current = static_cast<int>(i); break; }
            const std::string& chosen = models[cycle_index(current, delta, models.size())];
            try {
                config.select_model(provider->name, chosen);
                cmdagent::sync_reasoning_effort(config, session_reasoning_effort);
                save_status();
            } catch (const std::exception& error) { status = std::string("切换模型失败：") + error.what(); }
        } else if (item == 2) {
            const std::string current = trim(session_reasoning_effort).empty() ? std::string("auto") : lower_ascii(trim(session_reasoning_effort));
            int index = 0;
            for (std::size_t i = 0; i < efforts.size(); ++i) if (efforts[i] == current) { index = static_cast<int>(i); break; }
            const std::string& chosen = efforts[cycle_index(index, delta, efforts.size())];
            session_reasoning_effort = chosen == "auto" ? std::string() : chosen;
            cmdagent::sync_reasoning_effort(config, session_reasoning_effort);
            status = "本对话思考强度已更新（随会话保存）";
        } else if (item == 3) {
            const std::vector<PermissionMode> modes = {PermissionMode::Ask, PermissionMode::Smart, PermissionMode::Full};
            int current = 0;
            for (std::size_t i = 0; i < modes.size(); ++i) if (modes[i] == permissions.mode()) { current = static_cast<int>(i); break; }
            const PermissionMode chosen = modes[cycle_index(current, delta, modes.size())];
            permissions.set_mode(chosen);
            config.permissions.mode = chosen;
            save_status();
        } else if (item == 4) {
            ProviderConfig* provider = config.find_provider(config.api.provider);
            if (!provider) return;
            std::vector<int> choices = {2048, 4096, 8192, 16384, 32768};
            const int current_value = provider->max_tokens;
            if (std::find(choices.begin(), choices.end(), current_value) == choices.end()) {
                choices.push_back(current_value);
                std::sort(choices.begin(), choices.end());
            }
            int current = 0;
            for (std::size_t i = 0; i < choices.size(); ++i) if (choices[i] == current_value) { current = static_cast<int>(i); break; }
            provider->max_tokens = choices[cycle_index(current, delta, choices.size())];
            config.api.max_tokens = provider->max_tokens;
            save_status();
        } else if (item == 5) {
            ProviderConfig* provider = config.find_provider(config.api.provider);
            if (!provider) return;
            std::vector<int> choices = {30, 60, 120, 300};
            const int current_value = provider->timeout;
            if (std::find(choices.begin(), choices.end(), current_value) == choices.end()) {
                choices.push_back(current_value);
                std::sort(choices.begin(), choices.end());
            }
            int current = 0;
            for (std::size_t i = 0; i < choices.size(); ++i) if (choices[i] == current_value) { current = static_cast<int>(i); break; }
            provider->timeout = choices[cycle_index(current, delta, choices.size())];
            config.api.timeout = provider->timeout;
            save_status();
        }
    };
    {
        ScopedRawConsoleInput raw(true);
        auto draw = [&]() {
            const std::vector<std::pair<std::string, std::string>> items = rows();
            std::vector<std::string> lines;
            lines.push_back(bold("CMDAgent 设置") + dim("   ↑/↓ 选择 · ←/→ 修改 · Enter 切换 · q 退出"));
            std::string category = tab == 0 ? " 分类：[偏好设置]    模型运行设置" : " 分类： 偏好设置    [模型运行设置]";
            category = fit_display_cells(category, 74);
            if (selected == 0) lines.push_back(red_highlight(" ▶ " + pad_display_cells(category, 74)));
            else lines.push_back("   " + category);
            for (std::size_t i = 0; i < items.size(); ++i) {
                std::string row = " " + items[i].first + "：" + items[i].second;
                row = fit_display_cells(row, 74);
                if (selected == static_cast<int>(i + 1)) lines.push_back(red_highlight(" ▶ " + pad_display_cells(row, 74)));
                else lines.push_back("   " + row);
            }
            lines.push_back(dim(" 状态：") + status);
            if (drawn_lines > 0) out("\x1b[" + std::to_string(drawn_lines) + "A");
            for (const std::string& line : lines) out("\r\x1b[2K" + line + "\n");
            drawn_lines = static_cast<int>(lines.size());
        };
        draw();
        while (true) {
            const wint_t ch = _getwch();
            bool redraw = false;
            if (ch == 0 || ch == 0xE0) {
                const wint_t code = _getwch();
                const int max_selection = tab == 0 ? 4 : 6;
                if (code == 72 || code == 141) { // Up
                    selected = (selected + max_selection) % (max_selection + 1);
                    redraw = true;
                } else if (code == 80 || code == 145) { // Down
                    selected = (selected + 1) % (max_selection + 1);
                    redraw = true;
                } else if (code == 75) { // Left
                    if (selected == 0) { tab = (tab + 1) % 2; selected = 0; status = "已切换分类"; }
                    else adjust(static_cast<std::size_t>(selected - 1), -1);
                    redraw = true;
                } else if (code == 77) { // Right
                    if (selected == 0) { tab = (tab + 1) % 2; selected = 0; status = "已切换分类"; }
                    else adjust(static_cast<std::size_t>(selected - 1), 1);
                    redraw = true;
                }
            } else if (ch == 13 || ch == '\r' || ch == '\n' || ch == ' ') {
                if (selected == 0) { tab = (tab + 1) % 2; selected = 0; status = "已切换分类"; }
                else adjust(static_cast<std::size_t>(selected - 1), 1);
                redraw = true;
            } else if (ch == 3 || ch == 27 || ch == 'q' || ch == 'Q') {
                break;
            }
            if (redraw) draw();
        }
    }
    out("\n");
    out_line(green("✓ ") + "设置菜单已关闭" + dim(" · 配置文件：" + path_text(config.path)));
}

const char* repl_help() {
    return "可用命令：\n"
           "  /help                        显示帮助（在新窗口打开）\n"
           "  /status                      查看当前会话、模型、权限、工作区与用量\n"
           "  /usage | /cost               查看本次运行与最近一轮的 token 用量明细\n"
           "  /models [关键词]             分页浏览全部供应商模型并切换（默认在新窗口打开）\n"
           "  /search [关键词|status|templates|setup|use|endpoint|key]  搜索模板/配置/测试（含 DeepSeek、Tavily、Serper、Brave、Exa、维基百科、SearXNG 等免 Key/需 Key 模板）\n"
           "  /model [序号|模型]           查看当前与最近使用的模型，或直接切换（支持 [供应商] 模型名 / 供应商:模型名）\n"
           "  /provider [名称|序号]        查看/切换已配置的多个模型供应商；无参数面板支持 ↑/↓ 选择、Enter 编辑；add 新增、edit 编辑、remove 删除、rename 重命名\n"
           "  /mode [ask|smart|full]       查看或切换权限模式\n"
           "  /settings | /prefs           打开设置菜单：↑/↓ 选择；在“分类”行左右切换“偏好设置/模型运行设置”，在设置项上左右修改\n"
           "  /effort [强度|auto]          查看或设置本对话思考强度（同消息末尾 -强度；auto 恢复模型默认）\n"
           "  /dealful <模型> <强度|auto>  调整某模型的默认思考强度（别名 /default；按供应商独立保存，例：/dealful [deepseek] deepseek-reasoner high）\n"
           "  /reasoning [on|off]          查看或切换思考过程（CoT）是否展示，并写入配置（思考强度用 /effort 或 /dealful）\n"
           "  /permissions [操作]          查看权限规则；clear-session / clear-always / remove <序号>\n"
           "  /add-dir <目录>              把目录加入当前对话的授权工作区（读写，随会话保存）\n"
           "  拖入文件                     直接把文件/文件夹拖进终端，自动变成 @\"路径\" 引用并随消息发送\n"
           "  /sessions                    列出已保存的会话（在新窗口打开）\n"
           "  /resume <编号|ID>            清屏并载入已保存的会话，回放完整聊天记录后继续\n"
           "  /new | /clear                清屏并开始新会话\n"
           "  /history                     查看当前会话的用户消息列表\n"
           "  /context                     查看上下文占用：系统提示、历史、项目说明与 Skill\n"
           "  /compact [要求]              把当前对话压缩成摘要，释放上下文长度\n"
           "  /export [文件]               把当前会话导出为 Markdown（默认保存到工作区）\n"
           "  /copy                        复制最后一条助手回复到剪贴板\n"
           "  /undo                        撤销最近一轮对话对文件做的创建/覆盖/编辑（不含 run_command 等命令的副作用）\n"
           "  /init                        让模型分析项目并生成 CMDAGENT.md 项目说明\n"
           "  /doctor                      环境自检：配置、工作区、目录与 API 连通性（在新窗口打开）\n"
           "  /skills                      列出已加载的 Skill（在新窗口打开）\n"
           "  /skill add <路径> [--force]  安装 SKILL.md 或包含 SKILL.md 的目录到 Data\\skills\n"
           "  /skill new [名称]            在 Data\\skills 新建 SKILL.md 模板\n"
           "  /skill remove <名称>         删除用户 Skill\n"
           "  /skill path                  查看用户 Skill 目录（Data\\skills）\n"
           "  /role [编号|名称|add|remove|reload] 查看/切换角色（支持输入列表数字编号）；add 新建角色、remove 按编号或名称删除、reload 刷新\n"
           "  /prompt [reload]             查看/重新加载可编辑提示词目录 Prompt（system.md 等）\n"
           "  /mcp [list|tools|add|remove|enable|disable|restart]  管理 MCP 服务与工具（stdio 或 HTTP/HTTPS 流式；/mcp help 查看详情）\n"
           "  /reload                      重新扫描 Skill 与项目说明文件\n"
           "  /setup                       设置当前供应商名称/地址/Key 与模型（在新窗口打开）\n"
           "  /aux-window [on|off]         查看或切换辅助命令是否在新窗口打开\n"
           "  /Update                      从 GitHub Release 检查并更新 CMDAgent（始终在独立新窗口执行，保留 Data/Temp/Prompt）\n"
           "  /window                      在新窗口中启动另一个 CMDAgent\n"
           "  /clear-data | /wipe          清空所有用户数据（Data 与 Temp；三层核验 + 英文打字确认）\n"
           "  /exit | /quit                退出（会话会自动保存）\n\n"
           "输入快捷方式：\n"
           "  !<命令>                      直接在工作区执行本地 Shell 命令（不经过模型）\n"
           "  #<文字>                      写入项目记忆（CMDAGENT.md 的“用户记忆”）并重新加载\n"
           "  @文件 或 @目录               在消息中引用工作区文件/目录，发送时自动附带内容（支持 @\"带 空格 的路径\"）\n"
           "  -<思考强度>                  消息末尾追加（如 帮我检查代码 -high），从这条起本对话持续使用该强度；-auto 恢复模型默认\n    （可用：auto/minimal/low/medium/high/xhigh/max；/effort 等价，/dealful 设置模型默认）\n\n"
           "辅助面板：/help、/model（无参数）、/models、/provider、/sessions、/skills、/setup、/doctor 默认在当前窗口内联显示，\n"
           "可用 /aux-window on 改为在独立新窗口打开（关闭窗口后自动回到当前会话并同步模型等配置）。\n"
           "模型显示格式：[供应商名] 模型名（例如 [openai] gpt-4o-mini），模型名后同时显示当前与可用思考强度。\n"
           "输入行快捷键：↑/↓ 历史记录（保存在 Data\\history.txt） · Tab 补全斜杠命令 · Ctrl+A/E 行首行尾 · Ctrl+U/K/W 删除 · Ctrl+L 清屏。\n"
           "随时打断：任务/工具执行中按 Ctrl+C 取消当前任务（HTTP 请求、命令与 MCP 调用会立即中止）；空输入行按 Ctrl+C 退出。\n"
           "内置运行时：软件目录下 Python\\ 为随软件分发的 Python 3.15（已加入命令 PATH，命令里直接运行 python 即可）。\n";
}

std::string usage_text() {
    return "CMDAgent Native " + std::string(kVersion) + " — 原生 Win32 命令行 AI Agent（直接执行 CMD / PowerShell）\n\n"
           "用法：\n"
           "  CMDAgent [选项]                    启动交互式会话\n"
           "  CMDAgent run <任务...> [选项]      执行单个任务后退出\n"
           "  CMDAgent models [关键词] [选项]    浏览/切换供应商模型（交互终端下支持翻页）\n"
           "  CMDAgent sessions                  列出已保存的会话\n"
           "  CMDAgent init [选项]               创建配置文件\n"
           "  CMDAgent doctor                    环境自检（系统/控制台/Python/配置/目录/API 连通性）\n"
           "  CMDAgent skills | check | window   其它子命令\n\n"
           "选项：\n"
           "  --accept-eula          首次非交互运行：表示已阅读并同意 EULA（交互终端会显示协议并需输入同意）\n"
           "  --config <文件>        指定配置文件（默认 <软件目录>\\Data\\native-config.json）\n"
           "  --mode <模式>          权限模式：ask（询问，默认）| smart（智能审批）| full（完全权限）\n"
           "  --yolo                 等同 --mode full（完全权限，不再询问）\n"
           "  --reasoning <on|off>   是否展示模型的思考过程（CoT），默认取配置 ui.show_reasoning\n"
           "  --no-reasoning         等同 --reasoning off\n"
           "  --model <模型>         指定本次运行的模型并写回配置（支持 [供应商] 模型名 / 供应商:模型名，交互会话与 run 均生效）\n"
           "  --provider <名称>      切换当前供应商（支持配置中的名称或序号，搭配 --model 时按该供应商执行）\n"
           "  --no-command-window    禁用辅助命令的新窗口，改为在当前窗口内执行\n"
           "  --add-dir <目录>       额外授权一个工作区目录（可重复，随当前对话保存）\n"
           "  --continue, -c         继续当前目录最近的会话\n"
           "  --resume <编号|ID>     恢复指定会话\n"
           "  --max-iterations <N>   run 模式：覆盖本轮最大迭代次数（0=不限，默认不限）\n"
           "  --non-interactive      非交互：自动拒绝需要授权的操作\n"
           "  --no-color             关闭彩色输出\n"
           "  -h, --help             显示本帮助\n"
           "  -V, --version          显示版本\n\n"
           "init 选项：--workspace <目录> --base-url <URL> --provider <名称> --model <模型> --api-key <Key> --force\n"
           "models 选项：--limit <N>（非交互列出数量） --select（手动选择）\n\n"
           "Copyright (c) 2026 Saradaki 版权所有 · MIT License\n";
}

// ---------------------------------------------------------------------------
// 选项解析
// ---------------------------------------------------------------------------

struct Options {
    fs::path config_path = default_config_path();
    std::string command;
    std::vector<std::string> positional;
    bool version = false;
    bool help = false;
    bool accept_eula = false;
    bool no_bootstrap = false;
    bool force = false;
    bool check = false;
    bool select = false;
    bool non_interactive = false;
    bool no_color = false;
    bool continue_latest = false;
    bool model_explicit = false;
    bool provider_explicit = false;
    bool no_command_window = false;
    std::optional<PermissionMode> mode;
    std::optional<bool> show_reasoning;
    std::vector<std::string> add_dirs;
    std::string resume_id;
    int limit = 0;
    int max_iterations = -1;
    std::string workspace = ".";
    std::string base_url = "https://api.openai.com/v1";
    std::string model = "gpt-4o-mini";
    std::string provider;
    std::string api_key;
};

Options parse_options(const std::vector<std::string>& arguments) {
    Options options;
    auto next = [&](std::size_t& index, const char* name) -> std::string {
        if (index + 1 >= arguments.size()) throw ConfigError(std::string(name) + " 缺少参数值。");
        return arguments[++index];
    };
    std::size_t index = 0;
    while (index < arguments.size()) {
        const std::string& item = arguments[index];
        if (item == "--version" || item == "-V") options.version = true;
        else if (item == "--help" || item == "-h") options.help = true;
        else if (item == "--accept-eula") options.accept_eula = true;
        else if (item == "--no-bootstrap") options.no_bootstrap = true;
        else if (item == "--config") options.config_path = normalized_path(fs::path(wide_from_utf8(next(index, "--config"))));
        else if (item == "init" || item == "run" || item == "models" || item == "skills" || item == "check" || item == "window" || item == "sessions" ||
                 item == "doctor" || item == "panel") {
            if (options.command.empty()) options.command = item;
            else options.positional.push_back(item);
        } else if (item == "--force") options.force = true;
        else if (item == "--check") options.check = true;
        else if (item == "--select") options.select = true;
        else if (item == "--non-interactive") options.non_interactive = true;
        else if (item == "--no-color") options.no_color = true;
        else if (item == "--continue" || item == "-c") options.continue_latest = true;
        else if (item == "--resume" || item == "-r") options.resume_id = next(index, "--resume");
        else if (item == "--mode") {
            const std::string value = next(index, "--mode");
            const auto parsed = parse_permission_mode(value);
            if (!parsed.has_value()) throw ConfigError("--mode 仅支持 ask、smart 或 full。");
            options.mode = *parsed;
        } else if (item == "--yolo" || item == "--dangerously-skip-permissions" || item == "--full-access") options.mode = PermissionMode::Full;
        else if (item == "--reasoning" || item == "--show-reasoning" || item == "--cot") {
            const std::string value = lower_ascii(trim(next(index, "--reasoning")));
            if (value == "on" || value == "show" || value == "yes" || value == "true" || value == "1") options.show_reasoning = true;
            else if (value == "off" || value == "hide" || value == "no" || value == "false" || value == "0") options.show_reasoning = false;
            else throw ConfigError("--reasoning 仅支持 on 或 off。");
        } else if (item == "--no-reasoning" || item == "--hide-reasoning") options.show_reasoning = false;
        else if (item == "--no-command-window" || item == "--no-aux-window") options.no_command_window = true;
        else if (item == "--add-dir") options.add_dirs.push_back(next(index, "--add-dir"));
        else if (item == "--workspace") options.workspace = next(index, "--workspace");
        else if (item == "--base-url") options.base_url = next(index, "--base-url");
        else if (item == "--model") { options.model = next(index, "--model"); options.model_explicit = true; }
        else if (item == "--provider") { options.provider = next(index, "--provider"); options.provider_explicit = true; }
        else if (item == "--api-key") options.api_key = next(index, "--api-key");
        else if (item == "--limit") options.limit = std::stoi(next(index, "--limit"));
        else if (item == "--max-iterations") options.max_iterations = std::stoi(next(index, "--max-iterations"));
        else if (item.size() > 2 && item[0] == '-' && item[1] == '-') throw ConfigError("未知选项：" + item + "（用 --help 查看可用选项）。");
        else options.positional.push_back(item);
        ++index;
    }
    return options;
}

// ---------------------------------------------------------------------------
// 会话辅助
// ---------------------------------------------------------------------------

std::string unique_session_id(const SessionStore& store) {
    std::string id = SessionStore::new_id();
    std::error_code error;
    if (!fs::exists(store.directory() / (wide_from_utf8(id) + L".json"), error)) return id;
    for (int suffix = 2; suffix < 100; ++suffix) {
        const std::string candidate = id + "-" + std::to_string(suffix);
        if (!fs::exists(store.directory() / (wide_from_utf8(candidate) + L".json"), error)) return candidate;
    }
    return id + "-" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
}

std::vector<std::string> split_shell_words(const std::string& text, bool* ok = nullptr) {
    std::vector<std::string> words;
    std::string current;
    bool in_single = false;
    bool in_double = false;
    bool has_token = false;
    for (std::size_t index = 0; index < text.size(); ++index) {
        const char ch = text[index];
        if (in_single) {
            if (ch == '\'') in_single = false;
            else current.push_back(ch);
            continue;
        }
        if (in_double) {
            if (ch == '"') in_double = false;
            else if (ch == '\\' && index + 1 < text.size() && (text[index + 1] == '"' || text[index + 1] == '\\')) current.push_back(text[++index]);
            else current.push_back(ch);
            continue;
        }
        if (ch == '\'') { in_single = true; has_token = true; continue; }
        if (ch == '"') { in_double = true; has_token = true; continue; }
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            if (has_token) {
                words.push_back(current);
                current.clear();
                has_token = false;
            }
            continue;
        }
        current.push_back(ch);
        has_token = true;
    }
    if (in_single || in_double) {
        if (ok) *ok = false;
        return {};
    }
    if (has_token) words.push_back(current);
    if (ok) *ok = true;
    return words;
}

std::string strip_outer_quotes(const std::string& raw) {
    std::string value = trim(raw);
    if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') || (value.front() == '\'' && value.back() == '\''))) {
        value = value.substr(1, value.size() - 2);
    }
    return value;
}

// 交互式 MCP 快速添加向导：一次只问一个问题，留空使用默认值，适合不熟悉命令行参数的用户。
std::optional<McpServerConfig> prompt_mcp_add_wizard(const McpManager& mcp, const fs::path& default_cwd, const std::string& initial_name) {
    out_line(bold("MCP 快速添加向导") + dim("（按提示逐项输入；留空使用默认值；输入 :cancel 可随时取消）"));
    auto read = [&](const std::string& prompt, std::string& value) -> bool {
        if (!prompt_line(prompt, value)) {
            out_line();
            out_line(dim("输入已结束，已取消添加。"));
            return false;
        }
        value = trim(value);
        if (iequals(value, ":cancel") || iequals(value, ":q")) {
            out_line(dim("已取消添加，未保存任何配置。"));
            return false;
        }
        return true;
    };
    auto existing_server = [&](const std::string& name) {
        for (const McpServerStatus& item : mcp.statuses()) {
            if (iequals(item.name, name)) return true;
        }
        return false;
    };

    McpServerConfig server;
    server.timeout = 30;
    std::string input;

    out_line(dim("第 1 步 · 服务名称"));
    out_line(dim("  支持中文、英文、其他语言（工具名会自动转为合法 ASCII 并带哈希防碰撞）；不能包含空格、斜杠/反斜杠或控制字符。"));
    std::string candidate_name = trim(initial_name);
    for (;;) {
        if (!candidate_name.empty()) {
            input = candidate_name;
            candidate_name.clear();
            out_line(dim("  服务名称：") + input);
        } else if (!read(cyan("MCP 名称> "), input)) {
            return std::nullopt;
        }
        if (input.empty())         { out_line(yellow("名称不能为空，请重新输入。")); continue; }
        if (input.find_first_of(" \t\r\n/\\") != std::string::npos) {
            out_line(yellow("名称不能包含空格、斜杠或反斜杠，请重新输入。"));
            continue;
        }
        if (existing_server(input)) {
            out_line(yellow("已存在同名 MCP 服务：" + input + "。请换一个名称，或先执行 /mcp remove " + input + " 删除旧服务。"));
            continue;
        }
        try {
            server.name = normalize_mcp_server_name(input);
        } catch (const ConfigError& error) {
            out_line(yellow(error.what()));
            continue;
        }
        break;
    }

    out_line(dim("第 2 步 · 连接方式"));
    out_line("  " + cyan("1") + "  HTTP / HTTPS 远程服务（推荐：只要填一个 URL，不需要本机安装 Node.js 或 Python）");
    out_line("  " + cyan("2") + "  本地 stdio 命令（用 npx、python 等启动本机 MCP 服务）");
    for (;;) {
        if (!read(cyan("请选择连接方式 [1/2，回车默认 1]> "), input)) return std::nullopt;
        const std::string choice = lower_ascii(input);
        if (choice.empty() || choice == "1" || choice == "http" || choice == "https") {
            server.transport = "http";
            break;
        }
        if (choice == "2" || choice == "stdio") {
            server.transport = "stdio";
            break;
        }
        out_line(yellow("请输入 1 或 2。"));
    }

    if (server.transport == "http") {
        out_line(dim("第 3 步 · 服务地址"));
        out_line(dim("  例如 https://example.com/mcp 或本机 http://127.0.0.1:8765/mcp（以 /mcp 结尾很常见）。"));
        for (;;) {
            if (!read(cyan("MCP URL> "), input)) return std::nullopt;
            input = strip_outer_quotes(input);
            const std::string lower = lower_ascii(input);
            if (!lower.starts_with("http://") && !lower.starts_with("https://")) {
                out_line(yellow("地址必须以 http:// 或 https:// 开头，请重新输入。"));
                continue;
            }
            if (input.find_first_of(" \t\r\n") != std::string::npos) {
                out_line(yellow("地址中不能包含空格或换行，请重新输入。"));
                continue;
            }
            server.url = input;
            break;
        }
        out_line(dim("第 4 步 · 认证请求头（可选）"));
        out_line(dim("  需要 API Key 的服务通常填 Authorization，值形如 Bearer sk-xxx；不需要认证就直接回车。"));
        bool want_headers = false;
        for (;;) {
            if (!read(cyan("是否需要添加请求头？[y/N]> "), input)) return std::nullopt;
            if (input.empty() || iequals(input, "n") || iequals(input, "no")) { want_headers = false; break; }
            if (iequals(input, "y") || iequals(input, "yes")) { want_headers = true; break; }
            out_line(yellow("请输入 y 或 n。"));
        }
        if (want_headers) {
            out_line(dim("  逐个添加请求头：先输入名称，再输入值；名称直接回车表示结束。也可以一次输入 “名称: 值”。"));
            for (;;) {
                if (!read(cyan("请求头名称（直接回车结束）> "), input)) return std::nullopt;
                if (input.empty()) break;
                std::string header_name;
                std::string header_value;
                const std::size_t colon = input.find(':');
                if (colon != std::string::npos) {
                    header_name = trim(input.substr(0, colon));
                    header_value = trim(input.substr(colon + 1));
                    if (header_name.empty()) { out_line(yellow("请求头名称不能为空。")); continue; }
                    if (header_value.empty() && !read(cyan("请求头的值> "), header_value)) return std::nullopt;
                } else {
                    header_name = input;
                    if (header_name.find_first_of(" \t") != std::string::npos) {
                        out_line(yellow("请求头名称不能包含空格；如果要一次输入名称和值，请用 “名称: 值” 格式。"));
                        continue;
                    }
                    if (!read(cyan("请求头的值> "), header_value)) return std::nullopt;
                }
                if (header_name.find_first_of("\r\n") != std::string::npos || header_value.find_first_of("\r\n") != std::string::npos) {
                    out_line(yellow("请求头名称和值不能包含换行符。"));
                    continue;
                }
                server.headers[header_name] = header_value;
                out_line(green("  ✓ ") + "已添加请求头：" + header_name);
            }
        }
        out_line(dim("第 5 步 · 超时时间"));
    } else {
        out_line(dim("第 3 步 · 启动命令"));
        out_line(dim("  把命令和参数写在一行，例如：npx -y @modelcontextprotocol/server-filesystem \"C:\\Users\\你的名字\\Documents\""));
        out_line(dim("  路径含空格请用双引号包住；使用 npx 需要本机已安装 Node.js。"));
        for (;;) {
            if (!read(cyan("启动命令> "), input)) return std::nullopt;
            bool words_ok = true;
            std::vector<std::string> words = split_shell_words(input, &words_ok);
            if (!words_ok) { out_line(yellow("引号没有配对，请重新输入。")); continue; }
            if (words.empty()) { out_line(yellow("启动命令不能为空，请重新输入。")); continue; }
            server.command = strip_outer_quotes(words.front());
            server.args.assign(words.begin() + 1, words.end());
            break;
        }
        out_line(dim("第 4 步 · 工作目录（可选）"));
        out_line(dim("  直接回车使用当前主工作区：" + path_text(default_cwd)));
        if (!read(cyan("工作目录> "), input)) return std::nullopt;
        if (!input.empty()) server.cwd = strip_outer_quotes(input);

        out_line(dim("第 5 步 · 环境变量（可选）"));
        out_line(dim("  需要给 MCP 子进程传 API Key 等变量时填写，例如 GITHUB_TOKEN；没有就直接回车。"));
        bool want_env = false;
        for (;;) {
            if (!read(cyan("是否需要设置环境变量？[y/N]> "), input)) return std::nullopt;
            if (input.empty() || iequals(input, "n") || iequals(input, "no")) { want_env = false; break; }
            if (iequals(input, "y") || iequals(input, "yes")) { want_env = true; break; }
            out_line(yellow("请输入 y 或 n。"));
        }
        if (want_env) {
            out_line(dim("  逐个添加环境变量：先输入变量名，再输入值；变量名直接回车结束。也可以一次输入 KEY=VALUE。"));
            for (;;) {
                if (!read(cyan("环境变量名（直接回车结束）> "), input)) return std::nullopt;
                if (input.empty()) break;
                std::string env_name;
                std::string env_value;
                const std::size_t equals = input.find('=');
                if (equals != std::string::npos) {
                    env_name = trim(input.substr(0, equals));
                    env_value = trim(input.substr(equals + 1));
                    if (env_name.empty()) { out_line(yellow("环境变量名不能为空。")); continue; }
                    if (env_value.empty() && !read(cyan("环境变量的值> "), env_value)) return std::nullopt;
                } else {
                    env_name = input;
                    if (env_name.find_first_of(" \t") != std::string::npos) {
                        out_line(yellow("环境变量名不能包含空格；如果要一次输入名称和值，请用 KEY=VALUE 格式。"));
                        continue;
                    }
                    if (!read(cyan("环境变量的值> "), env_value)) return std::nullopt;
                }
                if (env_name.find_first_of("\r\n") != std::string::npos || env_value.find_first_of("\r\n") != std::string::npos) {
                    out_line(yellow("环境变量名和值不能包含换行符。"));
                    continue;
                }
                server.env[env_name] = env_value;
                out_line(green("  ✓ ") + "已设置环境变量：" + env_name);
            }
        }
        out_line(dim("第 6 步 · 超时时间"));
    }

    for (;;) {
        if (!read(cyan("超时秒数 [回车默认 30]> "), input)) return std::nullopt;
        if (input.empty()) { server.timeout = 30; break; }
        try {
            std::size_t used = 0;
            const int parsed = std::stoi(input, &used);
            if (used != input.size() || parsed < 1 || parsed > 3600) throw std::invalid_argument("timeout");
            server.timeout = parsed;
            break;
        } catch (const std::exception&) {
            out_line(yellow("请输入 1 到 3600 之间的整数秒数。"));
        }
    }

    out_line();
    out_line(bold("请确认要添加的 MCP 服务"));
    out_line("  名称：" + bold(server.name));
    if (server.transport == "http") {
        out_line("  类型：HTTP / HTTPS 流式（Streamable HTTP）");
        out_line("  地址：" + server.url);
        if (!server.headers.empty()) {
            std::string names;
            for (const auto& [key, value] : server.headers) {
                if (!names.empty()) names += "、";
                names += key;
            }
            out_line("  请求头：" + names + dim("（值已隐藏）"));
        }
    } else {
        out_line("  类型：本地 stdio 命令");
        std::string command_line = server.command;
        for (const std::string& part : server.args) {
            command_line += " ";
            if (part.find_first_of(" \t\"") == std::string::npos) command_line += part;
            else {
                command_line += "\"";
                for (char c : part) { if (c == '"') command_line += "\\\""; else command_line += c; }
                command_line += "\"";
            }
        }
        out_line("  命令：" + command_line);
        out_line("  工作目录：" + (server.cwd.empty() ? path_text(default_cwd) + dim("（主工作区）") : server.cwd));
        if (!server.env.empty()) {
            std::string names;
            for (const auto& [key, value] : server.env) {
                if (!names.empty()) names += "、";
                names += key;
            }
            out_line("  环境变量：" + names + dim("（值已隐藏）"));
        }
    }
    out_line("  超时：" + std::to_string(server.timeout) + " 秒");
    for (;;) {
        if (!read(cyan("确认保存并连接？[Y/n]> "), input)) return std::nullopt;
        if (input.empty() || iequals(input, "y") || iequals(input, "yes")) break;
        if (iequals(input, "n") || iequals(input, "no")) {
            out_line(dim("已取消，未保存任何配置。"));
            return std::nullopt;
        }
        out_line(yellow("请输入 y 或 n。"));
    }
    return server;
}

UsageStats usage_delta(const UsageStats& before, const UsageStats& after) {
    UsageStats delta;
    delta.prompt_tokens = std::max(0LL, after.prompt_tokens - before.prompt_tokens);
    delta.completion_tokens = std::max(0LL, after.completion_tokens - before.completion_tokens);
    delta.cached_prompt_tokens = std::max(0LL, after.cached_prompt_tokens - before.cached_prompt_tokens);
    delta.reasoning_tokens = std::max(0LL, after.reasoning_tokens - before.reasoning_tokens);
    delta.requests = std::max(0, after.requests - before.requests);
    return delta;
}

std::string format_count(long long value) {
    std::string raw = std::to_string(value < 0 ? -value : value);
    std::string result;
    int count = 0;
    for (auto it = raw.rbegin(); it != raw.rend(); ++it) {
        if (count > 0 && count % 3 == 0) result.push_back(',');
        result.push_back(*it);
        ++count;
    }
    if (value < 0) result.push_back('-');
    std::reverse(result.begin(), result.end());
    return result;
}

std::string format_seconds(double seconds) {
    std::ostringstream stream;
    stream.setf(std::ios::fixed);
    stream.precision(seconds < 10.0 ? 2 : 1);
    stream << std::max(0.0, seconds);
    return stream.str();
}

double elapsed_seconds(const std::chrono::steady_clock::time_point& started) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
}

// 每轮任务结束后显示本轮请求数、token 用量与耗时（类似商业 Agent 的 turn usage 行）。
void print_turn_usage(const UsageStats& before, const UsageStats& after, double seconds, const Agent& agent) {
    const UsageStats delta = usage_delta(before, after);
    if (delta.requests <= 0 && delta.prompt_tokens == 0 && delta.completion_tokens == 0) return;
    const long long total = delta.prompt_tokens + delta.completion_tokens;
    std::string line = cyan("用量") + dim(" · ") + bold(std::to_string(delta.requests)) + " 次请求" + dim(" · 输入 ") + green(format_count(delta.prompt_tokens)) +
                       dim(" tokens · 输出 ") + yellow(format_count(delta.completion_tokens)) + dim(" tokens · 合计 ") + bold(format_count(total)) + dim(" tokens");
    if (delta.cached_prompt_tokens > 0) line += dim(" · 缓存命中 ") + format_count(delta.cached_prompt_tokens);
    if (delta.reasoning_tokens > 0) line += dim(" · 思考 ") + format_count(delta.reasoning_tokens);
    line += dim(" · 耗时 ") + format_seconds(seconds) + dim("s · 上下文 ") + std::to_string(agent.messages().size()) + dim(" 条消息");
    out_line(line);
}

void print_usage_report(const Agent& agent, const UsageStats& last_turn, double last_seconds) {
    const UsageStats& total = agent.usage();
    const long long all_tokens = total.prompt_tokens + total.completion_tokens;
    std::size_t context_chars = 0;
    for (const json& message : agent.messages()) {
        if (!message.is_object() || message.value("role", "") == "system") continue;
        if (message.contains("content") && message.at("content").is_string()) context_chars += message.at("content").get<std::string>().size();
        if (message.contains("tool_calls")) context_chars += dump_json(message.at("tool_calls")).size();
    }
    out_line(bold("用量统计") + dim("（本次运行累计）"));
    out_line("  请求次数：" + std::to_string(total.requests));
    out_line("  输入 tokens：" + format_count(total.prompt_tokens));
    out_line("  输出 tokens：" + format_count(total.completion_tokens));
    out_line("  合计 tokens：" + format_count(all_tokens));
    if (total.cached_prompt_tokens > 0) out_line("  缓存命中 tokens：" + format_count(total.cached_prompt_tokens));
    if (total.reasoning_tokens > 0) out_line("  思考 tokens：" + format_count(total.reasoning_tokens));
    out_line("  上下文：" + std::to_string(agent.messages().size()) + " 条消息 · 约 " + format_count(static_cast<long long>(context_chars)) + " 字符");
    if (last_turn.requests > 0) {
        out_line(dim("最近一轮：") + std::to_string(last_turn.requests) + " 次请求 · 输入 " + format_count(last_turn.prompt_tokens) + " · 输出 " +
                 format_count(last_turn.completion_tokens) + " · 耗时 " + format_seconds(last_seconds) + "s");
    } else {
        out_line(dim("最近一轮：尚未执行任务。"));
    }
}

bool save_session(const AppConfig& config, const SessionStore& store, const std::string& session_id, const Agent& agent,
                  const WorkspaceManager& workspace, const std::string& reasoning_effort = "") {
    if (!config.session.persist || session_id.empty()) return false;
    // 没有任何用户消息的空会话不落盘，避免污染 /sessions 列表和 --continue 的结果。
    bool has_user_message = false;
    for (const json& message : agent.messages()) {
        if (message.is_object() && message.value("role", std::string()) == "user") { has_user_message = true; break; }
    }
    if (!has_user_message) return false;
    json workspaces = json::array();
    const ResolvedRoot& primary = workspace.primary_root();
    auto append_root = [&](const ResolvedRoot& root) {
        workspaces.push_back({{"path", path_text(root.path)}, {"read", root.read}, {"write", root.write}});
    };
    append_root(primary);
    for (const ResolvedRoot& root : workspace.roots()) {
        if (!iequals(path_text(root.path), path_text(primary.path))) append_root(root);
    }
    return store.save(session_id, agent.messages(), config.active_model_label(), primary.path, workspaces, reasoning_effort);
}

// 子窗口（/model、/models、/setup 等）关闭后，把磁盘上的最新配置同步回内存。
// 注意：OpenAIClient 持有 config.api 的引用，必须原地赋值而不是重建 config。
void reload_config_values(AppConfig& config, bool preserve_show_reasoning) {
    try {
        AppConfig fresh = load_config(config.path);
        config.api = fresh.api;
        config.providers = fresh.providers;
        config.agent = fresh.agent;
        config.workspaces = fresh.workspaces;
        config.commands = fresh.commands;
        config.safety = fresh.safety;
        config.permissions = fresh.permissions;
        config.context = fresh.context;
        config.session = fresh.session;
        config.skills = fresh.skills;
        config.roles = fresh.roles;
        config.mcp = fresh.mcp;
        const bool reasoning = preserve_show_reasoning ? config.ui.show_reasoning : fresh.ui.show_reasoning;
        config.ui = fresh.ui;
        config.ui.show_reasoning = reasoning;
        config.data = fresh.data;
    } catch (const std::exception&) {
        // 配置被外部改坏时保留内存中的旧配置，不影响当前会话。
    }
}

// ---------------------------------------------------------------------------
// REPL
// ---------------------------------------------------------------------------

struct ReplOptions {
    bool non_interactive = false;
    bool continue_latest = false;
    std::string resume_id;
    std::optional<PermissionMode> mode;
    std::optional<bool> show_reasoning;
    std::vector<std::string> add_dirs;
};

int repl(AppConfig& config, const ReplOptions& options) {
    SkillManager skills(config);
    WorkspaceManager workspace(config);
    for (const std::string& dir : options.add_dirs) {
        const fs::path path = normalized_path(wide_from_utf8(dir));
        if (fs::is_directory(path)) workspace.add_root(path, true, true);
        else out_line(yellow("提示：--add-dir 指定的目录不存在，已忽略：") + path_text(path));
    }
    auto client = std::make_shared<OpenAIClient>(config.api);
    ConsoleRenderer renderer;
    renderer.show_reasoning = options.show_reasoning.value_or(config.ui.show_reasoning);
    const bool reasoning_overridden = options.show_reasoning.has_value();
    PermissionManager permissions(config, console_approver(config, options.non_interactive || !stdin_is_console()), client,
                                  [&renderer](const std::string& event, const json& data) { renderer.handle(event, data); });
    if (options.mode.has_value()) permissions.set_mode(*options.mode);
    CommandExecutor shell_executor(config, workspace, permissions);
    McpManager mcp(config, workspace.primary_root().path);
    mcp.start_all();
    Agent agent(config, client, workspace, skills, permissions,
                [&renderer](const std::string& event, const json& data) { renderer.handle(event, data); }, &mcp,
                console_questioner(options.non_interactive || !stdin_is_console()));
    SessionStore store(config.base_dir() / wide_from_utf8(config.session.dir));

    std::string session_id = unique_session_id(store);
    bool resumed = false;
    UsageStats last_turn_usage;
    double last_turn_seconds = 0.0;
    // 当前对话的思考强度覆盖（空 = 跟随模型默认）；随会话保存与恢复，切换模型/供应商后仍保持。
    std::string session_reasoning_effort;
    std::vector<std::string> input_history = load_input_history();
    // 把会话自己保存的工作区恢复回来（/add-dir 追加的目录随对话保留），旧会话没有记录时回到配置默认值。
    auto restore_session_workspaces = [&](const json& record) {
        std::vector<WorkspaceRoot> saved;
        if (record.contains("workspaces") && record.at("workspaces").is_array()) {
            for (const json& item : record.at("workspaces")) {
                if (!item.is_object()) continue;
                WorkspaceRoot root;
                root.path = item.value("path", "");
                if (trim(root.path).empty()) continue;
                root.read = item.value("read", true);
                root.write = item.value("write", false);
                saved.push_back(std::move(root));
            }
        }
        if (saved.empty()) {
            workspace.reset_to_config();
            return;
        }
        const std::size_t total = saved.size();
        const std::vector<fs::path> missing = workspace.restore_roots(saved);
        for (const fs::path& path : missing) {
            out_line(yellow("提示：该对话保存的工作区已不存在，已跳过：") + path_text(path));
        }
        if (missing.size() >= total) workspace.reset_to_config();
    };
    auto sync_reasoning_effort = [&]() { cmdagent::sync_reasoning_effort(config, session_reasoning_effort); };
    auto load_session = [&](const std::string& id) -> bool {
        const auto record = store.load(id);
        if (!record.has_value()) return false;
        restore_session_workspaces(*record);
        for (const std::string& dir : options.add_dirs) {
            const fs::path path = normalized_path(wide_from_utf8(dir));
            if (fs::is_directory(path)) workspace.add_root(path, true, true);
        }
        json messages = record->contains("messages") ? record->at("messages") : json::array();
        agent.set_messages(std::move(messages));
        session_id = id;
        session_reasoning_effort.clear();
        if (record->contains("reasoning_effort") && record->at("reasoning_effort").is_string()) {
            const std::optional<std::string> saved = parse_reasoning_effort(record->at("reasoning_effort").get<std::string>(), false);
            if (saved.has_value()) session_reasoning_effort = *saved;
        }
        sync_reasoning_effort();
        return true;
    };
    if (!options.resume_id.empty()) {
        const auto info = store.find(options.resume_id);
        if (info.has_value() && load_session(info->id)) resumed = true;
        else out_line(yellow("未找到会话：") + options.resume_id + "，已开始新会话。");
    } else if (options.continue_latest) {
        const auto info = store.latest(workspace.primary_root().path);
        if (info.has_value() && load_session(info->id)) resumed = true;
        else out_line(yellow("没有可继续的历史会话，已开始新会话。"));
    }
    sync_reasoning_effort();
    if (!config.roles.active.empty() && !role_exists(config.roles.active)) {
        out_line(yellow("提示：") + "当前角色目录不存在，已回退为默认角色：" + config.roles.active);
        config.roles.active.clear();
        config.persist();
    }

    // 辅助面板新窗口：/model、/models、/sessions、/skills、/help、/setup、/doctor 在独立控制台窗口打开，
    // 关闭后回到当前会话并同步模型等配置；非控制台（管道/重定向）或关闭开关时自动回退为内联输出。
    auto aux_window_enabled = [&]() {
        return config.ui.command_window && !options.non_interactive && stdin_is_console() && stdout_is_console();
    };
    auto launch_aux_panel = [&](const std::vector<std::string>& args) -> bool {
        if (args.empty() || !aux_window_enabled()) return false;
        const std::string previous_model = config.active_model_label();
        const std::string previous_provider = config.api.provider;
        const std::string previous_base_url = config.api.base_url;
        std::wstring command_line = quote_windows_arg(current_executable_path().wstring()) + L" --no-bootstrap --config " +
                                    quote_windows_arg(config.path.wstring()) + L" panel";
        for (const std::string& arg : args) command_line += L" " + quote_windows_arg(wide_from_utf8(arg));
        if (!g_color) command_line += L" --no-color";
        out_line(dim("已在新窗口打开面板（关闭窗口后自动返回）…"));
        DWORD exit_code = 0;
        if (!run_in_new_window(command_line, workspace.primary_root().path, exit_code)) {
            out_line(yellow("无法打开新窗口，改为在当前窗口执行。"));
            return false;
        }
        reload_config_values(config, reasoning_overridden);
        sync_reasoning_effort();
        if (!reasoning_overridden) renderer.show_reasoning = config.ui.show_reasoning;
        agent.reload_skills();
        if (!iequals(previous_provider, config.api.provider)) out_line(green("✓ ") + "当前供应商已切换为：" + bold("[" + config.api.provider + "]"));
        if (!iequals(previous_model, config.active_model_label())) out_line(green("✓ ") + "模型已切换为：" + bold(config.active_model_label()));
        if (!iequals(previous_base_url, config.api.base_url)) out_line(green("✓ ") + "API 地址已更新为：" + config.api.base_url);
        return true;
    };

    // 欢迎横幅（载入会话 / 新会话后也会重新打印）
    auto print_banner = [&]() {
        const std::string provider_badge = config.api.provider.empty() ? std::string() : cyan("[" + config.api.provider + "] ");
        const std::string model_name = trim(config.api.model).empty() ? std::string("(未指定模型)") : trim(config.api.model);
        const std::string effective_effort = reasoning_effort_display(resolve_reasoning_effort(config, session_reasoning_effort));
        const bool session_effort_active = !trim(session_reasoning_effort).empty();
        const bool full_mode = permissions.mode() == PermissionMode::Full;
        const std::string mode_badge = full_mode ? paint("1;31", "full") : (permissions.mode() == PermissionMode::Smart ? yellow("smart") : green("ask"));
        out("\n" + paint("1;36", "CMDAgent") + dim(" " + std::string(kVersion)) + dim("  ·  原生 Win32 命令行 AI Agent") + "\n");
        out(paint("36", "──────────────────────────────────────────────────────────────────────") + "\n");
        out("  " + dim("模型  ") + provider_badge + bold(model_name) + dim("  ·  思考强度 ") +
            (session_effort_active ? yellow(effective_effort) : cyan(effective_effort)) +
            dim("（可用 " + reasoning_effort_choices_text() + (session_effort_active ? " · 会话覆盖" : "") + "）") + "\n");
        out("  " + dim("内核  ") + dim("原生 C++/Win32 · 直接调度 CMD / PowerShell · WinHTTP 流式直连 · 单文件轻量快速") + "\n");
        out("  " + dim("权限  ") + mode_badge + dim("  ·  ") + dim("工作区  ") + path_text(workspace.primary_root().path) + "\n");
        out("  " + dim("会话  ") + cyan(session_id) + (resumed ? green("  （已恢复）") : "") + dim("  ·  角色 ") +
            (config.roles.active.empty() ? std::string("默认") : bold(config.roles.active)) +
            dim("  ·  Skill " + std::to_string(skills.skills().size()) +
            " 个  ·  MCP " + std::to_string(mcp.running_count()) + "/" + std::to_string(config.mcp.servers.size()) + " 服务、" +
            std::to_string(mcp.tool_count()) + " 工具") + "\n");
        out("  " + dim("能力  ") + dim("思考过程 ") + (renderer.show_reasoning ? green("展示") : dim("不展示")) + dim("  ·  Python ") +
            (bundled_python_available() ? green("内置 " + path_text(bundled_python_directory())) : yellow("未内置")) + "\n");
        out(paint("36", "──────────────────────────────────────────────────────────────────────") + "\n");
        out("  " + dim("© 2026 Saradaki 版权所有 · MIT License") + "\n");
        if (config.api.resolved_api_key().empty()) {
            std::string hint = "提示：尚未配置 API Key，输入 /setup 快速设置";
            if (!config.api.api_key_env.empty()) hint += "（或设置环境变量 " + config.api.api_key_env + "）";
            out_line(yellow(hint + "。"));
        }
        out_line(dim("直接输入任务开始 · /help 查看命令 · /mode 切换权限模式 · 任务中 Ctrl+C 取消 · /exit 退出"));
        if (full_mode) out_line(yellow("⚠ 当前为完全权限模式（full）：所有命令与路径访问都会直接执行，不再询问。"));
    };
    // 载入已有会话（--resume / --continue / /resume）：先清屏，再带完整聊天记录进入。
    if (resumed) clear_screen();
    print_banner();
    if (resumed) print_conversation_history(agent.messages());

    auto handle_command = [&](const std::string& input, std::string& pending_task) -> bool {
        std::string command = input;
        std::string argument;
        const std::size_t space = input.find_first_of(" \t");
        if (space != std::string::npos) {
            command = input.substr(0, space);
            argument = trim(input.substr(space + 1));
        }
        command = lower_ascii(command);
        // 每次命令执行前先用当前会话覆盖刷新运行时思考强度，避免 /model、/provider 等切换后沿用旧默认值。
        sync_reasoning_effort();
        if (command == "/exit" || command == "/quit") return false;
        if (command == "/clear-data" || command == "/clear_data" || command == "/wipe" || command == "/wipe-data" || command == "/reset-data") {
            out_line(bold("清空所有用户数据"));
            out_line(dim("将删除：") + path_text(app_data_directory()) + dim(" 和 ") + path_text(app_temp_directory()) + dim(" 中的全部内容。"));
            out_line(dim("包括：配置文件（含 API Key）、全部会话、最近模型、权限规则与临时文件；工作区中的项目文件不会被删除。"));
            out_line(yellow("此操作不可恢复。"));
            std::string answer;
            if (!prompt_line(cyan("第 1/3 层核验：") + "确认清空所有 CMDAgent 用户数据？输入 y 继续，其他取消：", answer) || !confirm_yes(answer)) {
                out_line(dim("已取消，未删除任何数据。"));
                return true;
            }
            if (!prompt_line(cyan("第 2/3 层核验：") + "再次确认将永久删除以上全部内容且无法恢复？输入 y 继续，其他取消：", answer) || !confirm_yes(answer)) {
                out_line(dim("已取消，未删除任何数据。"));
                return true;
            }
            if (!prompt_line(cyan("第 3/3 层核验（英语打字确认）：") + "请输入 DELETE ALL USER DATA 确认：", answer)) {
                out_line(dim("已取消，未删除任何数据。"));
                return true;
            }
            if (trim(answer) != "DELETE ALL USER DATA") {
                out_line(red("英文确认短语不匹配（需完整输入大写：DELETE ALL USER DATA），已取消，未删除任何数据。"));
                return true;
            }
            try {
                clear_user_data();
                config.session.persist = false;
                agent.set_messages(json::array());
                out_line(green("✓ ") + "已清空所有用户数据：Data 与 Temp 已重置为空目录。");
                out_line(dim("软件将立即退出；下次启动会重新生成默认配置，并继续使用软件目录下的 Data 与 Temp。"));
                return false;
            } catch (const std::exception& error) {
                out_line(red("清空用户数据失败：") + error.what());
                return true;
            }
        }
        if (command == "/help" || command == "/?") {
            if (launch_aux_panel({"help"})) return true;
            out(repl_help());
            return true;
        }
        if (command == "/status") {
            out_line(bold("会话 ") + session_id + dim(" · " + std::to_string(agent.messages().size()) + " 条消息") + (resumed ? dim("（已恢复）") : ""));
            out_line("模型：" + bold(config.active_model_label()) + dim(reasoning_choices_suffix()) + "（最近使用 " + std::to_string(config.api.recent_models.size()) + " 个）");
            out_line("思考强度：" + bold(reasoning_status_text(config, session_reasoning_effort)) +
                     dim(" · /effort 或消息末尾 -强度 切换本对话；/dealful <模型> <强度> 设置模型默认"));
            out_line("供应商：" + std::to_string(config.providers.size()) + " 个 · 当前 [" + config.api.provider + "] " + dim(config.api.base_url));
            out_line(std::string("权限模式：") + bold(permission_mode_name(permissions.mode())) + "（" + permission_mode_label(permissions.mode()) + "）" +
                     dim(" · 会话规则 " + std::to_string(permissions.session_rules().size()) + " 条 · 永久规则 " + std::to_string(permissions.always_rules().size()) + " 条"));
            out_line("工作区：");
            out_line(workspace.describe());
            out_line(std::string("项目上下文：") + (agent.project_context_source().empty() ? dim("未找到") : green(agent.project_context_source() + " 已加载")));
            out_line("角色：" + bold(config.roles.active.empty() ? std::string("default（默认）") : config.roles.active) +
                     dim(" · /role 查看或切换 · 角色目录 " + path_text(roles_directory())));
            out_line("Skill：" + std::to_string(skills.skills().size()) + " 个");
            out_line("MCP：" + std::to_string(mcp.running_count()) + " 个服务运行中 / 共 " + std::to_string(mcp.tool_count()) + " 个工具" +
                     dim(" · 用 /mcp 管理"));
            const UsageStats& usage = agent.usage();
            if (usage.requests > 0) {
                out_line("本次运行用量：" + std::to_string(usage.requests) + " 次模型请求 · 输入 " + format_count(usage.prompt_tokens) + " tokens · 输出 " +
                         format_count(usage.completion_tokens) + " tokens · 合计 " + format_count(usage.prompt_tokens + usage.completion_tokens) + " tokens");
            }
            if (last_turn_usage.requests > 0) {
                out_line("最近一轮：" + std::to_string(last_turn_usage.requests) + " 次请求 · 输入 " + format_count(last_turn_usage.prompt_tokens) + " · 输出 " +
                         format_count(last_turn_usage.completion_tokens) + " · 耗时 " + format_seconds(last_turn_seconds) + "s");
            }
            out_line("会话目录：" + session_dir_text(config));
            out_line("配置文件：" + path_text(config.path));
            out_line(std::string("思考过程显示：") + (renderer.show_reasoning ? "展示（on）" : "不展示（off）") + dim(" · 用 /reasoning on|off 切换"));
            out_line(std::string("新窗口面板：") + (config.ui.command_window ? "开启" : "关闭") + dim(" · /model、/models 等辅助命令在新窗口打开 · 用 /aux-window on|off 切换"));
            return true;
        }
        if (command == "/usage" || command == "/cost") {
            print_usage_report(agent, last_turn_usage, last_turn_seconds);
            return true;
        }
        if (command == "/clear" || command == "/reset" || command == "/new") {
            workspace.reset_to_config();
            agent.reset();
            agent.reset_usage();
            session_id = unique_session_id(store);
            resumed = false;
            session_reasoning_effort.clear();
            sync_reasoning_effort();
            renderer.begin_turn();
            clear_screen();
            print_banner();
            out_line(green("✓ ") + "已开始新会话（对话历史已清空），Skill、项目上下文与默认工作区保留。");
            return true;
        }
        if (command == "/history") {
            int turn = 0;
            out_line(bold("当前会话：") + session_id + dim(" · " + std::to_string(agent.messages().size()) + " 条消息"));
            for (const json& message : agent.messages()) {
                if (message.value("role", "") != "user") continue;
                if (!message.contains("content") || !message.at("content").is_string()) continue;
                const std::string content = message.at("content").get<std::string>();
                if (content.starts_with("以下是此前对话的压缩摘要")) continue;
                ++turn;
                out_line(dim("  " + std::to_string(turn) + ". ") + collapse(content, 90));
            }
            if (turn == 0) out_line(dim("还没有用户消息。"));
            return true;
        }
        if (command == "/sessions") {
            if (launch_aux_panel({"sessions"})) return true;
            print_sessions(store, session_id);
            return true;
        }
        if (command == "/context") {
            const std::string system = agent.system_prompt();
            std::size_t history_chars = 0;
            int user_count = 0;
            int assistant_count = 0;
            int tool_count = 0;
            for (const json& message : agent.messages()) {
                if (!message.is_object()) continue;
                const std::string role = message.value("role", std::string());
                if (role == "system") continue;
                if (role == "user") ++user_count;
                else if (role == "assistant") ++assistant_count;
                else if (role == "tool") ++tool_count;
                if (message.contains("content") && message.at("content").is_string()) history_chars += message.at("content").get<std::string>().size();
                if (message.contains("tool_calls")) history_chars += message.at("tool_calls").dump().size();
            }
            out_line(bold("上下文概览") + dim(" · " + std::to_string(agent.messages().size()) + " 条消息"));
            out_line("  系统提示：" + std::to_string(system.size()) + " 字符（含工作区、Skill、项目说明与权限模式）");
            out_line("  对话历史：" + std::to_string(history_chars) + " 字符（用户 " + std::to_string(user_count) + " · 助手 " + std::to_string(assistant_count) +
                     " · 工具 " + std::to_string(tool_count) + "）");
            out_line("  项目上下文：" + (agent.project_context_source().empty() ? dim("未加载") : agent.project_context_source()));
            out_line("  工作区：" + std::to_string(workspace.roots().size()) + " 个根目录 · Skill：" + std::to_string(skills.skills().size()) + " 个");
            out_line(dim("  对话过长时可用 /compact 压缩；@ 引用文件按 " + std::to_string(config.context.max_file_chars) + " 字符截断。"));
            return true;
        }
        if (command == "/export") {
            try {
                const fs::path target = export_conversation(config, workspace, session_id, agent.messages(), argument);
                out_line(green("✓ ") + "会话已导出：" + path_text(target));
            } catch (const std::exception& error) {
                out_line(red("导出失败：") + error.what());
            }
            return true;
        }
        if (command == "/copy") {
            std::string last;
            for (auto it = agent.messages().rbegin(); it != agent.messages().rend(); ++it) {
                if (!it->is_object() || it->value("role", std::string()) != "assistant") continue;
                if (it->contains("content") && it->at("content").is_string()) {
                    last = it->at("content").get<std::string>();
                    if (!trim(last).empty()) break;
                }
            }
            if (trim(last).empty()) { out_line(dim("还没有可复制的助手回复。")); return true; }
            if (copy_to_clipboard(last)) out_line(green("✓ ") + "已复制最后一条助手回复到剪贴板（" + std::to_string(last.size()) + " 字符）。");
            else out_line(red("复制失败：无法访问剪贴板。"));
            return true;
        }
        if (command == "/undo") {
            if (!agent.has_undo()) { out_line(dim("最近一轮没有可撤销的文件修改。")); return true; }
            try {
                const std::vector<std::string> restored = agent.undo_last_turn();
                out_line(green("✓ ") + "已撤销最近一轮对话对文件的修改（" + std::to_string(restored.size()) + " 个）：");
                for (const std::string& path : restored) out_line("  - " + path);
                out_line(dim("对话记录保持不变；如果模型已基于旧内容作答，可继续追问让它按当前文件重新处理。"));
            } catch (const std::exception& error) {
                out_line(red("撤销失败：") + error.what());
            }
            return true;
        }
        if (command == "/doctor") {
            if (launch_aux_panel({"doctor"})) return true;
            run_doctor(config);
            return true;
        }
        if (command == "/aux-window" || command == "/auxwindow") {
            const std::string value = lower_ascii(argument);
            if (value.empty()) {
                out_line(std::string("辅助面板新窗口：") + bold(config.ui.command_window ? "开启" : "关闭"));
                out_line(dim("  开启时 /help、/model（无参数）、/models、/provider、/sessions、/skills、/setup、/doctor 在独立新窗口打开，关闭后自动返回。"));
                out_line(dim("  用 /aux-window on|off 切换并写入配置 ui.command_window；命令行 --no-command-window 可临时关闭。"));
                return true;
            }
            bool enabled = true;
            if (value == "on" || value == "true" || value == "1" || value == "yes") enabled = true;
            else if (value == "off" || value == "false" || value == "0" || value == "no") enabled = false;
            else { out_line(red("用法：/aux-window on|off")); return true; }
            config.ui.command_window = enabled;
            const bool saved = config.persist();
            out_line(green("✓ ") + "新窗口面板已" + (enabled ? "开启" : "关闭") + dim(saved ? "，已写入配置" : "，但写入配置失败（仅本次运行生效）"));
            if (enabled && (!stdin_is_console() || !stdout_is_console())) {
                out_line(dim("当前不是交互式终端，无法真正弹出新窗口，将自动回退为当前窗口内执行。"));
            }
            return true;
        }
        if (command == "/settings" || command == "/prefs") {
            run_settings_menu(config, permissions, session_reasoning_effort, renderer.show_reasoning);
            cmdagent::sync_reasoning_effort(config, session_reasoning_effort);
            agent.refresh_system_prompt();
            return true;
        }
        if (command == "/resume") {
            if (argument.empty()) { out_line("用法：/resume <编号|会话ID>；先输入 /sessions 查看列表。"); return true; }
            const auto info = store.find(argument);
            if (!info.has_value()) { out_line(red("未找到会话：") + argument); return true; }
            if (load_session(info->id)) {
                resumed = true;
                renderer.begin_turn();
                clear_screen();
                print_banner();
                print_conversation_history(agent.messages());
            } else {
                out_line(red("无法载入会话：") + argument);
            }
            return true;
        }
        if (command == "/effort" || command == "/thinking-effort" || command == "/reasoning-effort") {
            if (argument.empty()) {
                out_line("本对话思考强度：" + bold(reasoning_status_text(config, session_reasoning_effort)));
                out_line(dim("  用法：/effort <强度|auto>；等价于在消息末尾加 -强度（例如 帮我检查代码 -high）。"));
                out_line(dim("  可用：" + reasoning_effort_choices_text() + "；auto 清除会话覆盖并跟随模型默认（/dealful 设置模型默认）。"));
                return true;
            }
            const std::optional<std::string> parsed = parse_reasoning_effort(argument, true);
            if (!parsed.has_value()) {
                out_line(red("无效思考强度：" + argument) + dim("；可用：" + reasoning_effort_choices_text()));
                return true;
            }
            if (*parsed == "auto") {
                session_reasoning_effort.clear();
                sync_reasoning_effort();
                out_line(green("✓ ") + "已清除本对话思考强度覆盖，恢复模型默认：" +
                         bold(reasoning_effort_display(resolve_reasoning_effort(config, session_reasoning_effort))));
            } else {
                session_reasoning_effort = *parsed;
                sync_reasoning_effort();
                out_line(green("✓ ") + "本对话思考强度已设为：" + bold(session_reasoning_effort) +
                         dim("（后续请求持续生效；-auto 或 /effort auto 恢复模型默认）"));
            }
            save_session(config, store, session_id, agent, workspace, session_reasoning_effort);
            return true;
        }
        if (command == "/dealful" || command == "/default" || command == "/default-effort") {
            const std::string usage_line = "用法：/dealful <模型> <强度|auto>（省略模型则作用当前模型）；可用：" + reasoning_effort_choices_text();
            if (argument.empty()) {
                out_line(bold("模型默认思考强度") + dim("（按供应商独立保存于 native-config.json 的 reasoning_defaults）"));
                bool any = false;
                for (const ProviderConfig& provider : config.providers) {
                    if (provider.reasoning_defaults.empty()) continue;
                    any = true;
                    out_line("  [" + provider.name + "]");
                    for (const auto& [model, effort] : provider.reasoning_defaults) out_line("    " + model + " -> " + effort);
                }
                if (!any) out_line(dim("  （尚未设置任何模型默认；未设置时为 auto，不发送 reasoning_effort）"));
                out_line("当前模型：" + bold(config.active_model_label()) + " · 本对话思考强度：" + bold(reasoning_status_text(config, session_reasoning_effort)));
                out_line(dim(usage_line));
                return true;
            }
            const std::string trimmed = trim(argument);
            const std::size_t space = trimmed.find_last_of(" \t");
            std::string effort_token;
            std::string model_spec;
            if (space == std::string::npos) {
                effort_token = trimmed;
            } else {
                effort_token = trim(trimmed.substr(space + 1));
                model_spec = trim(trimmed.substr(0, space));
            }
            const std::optional<std::string> parsed = parse_reasoning_effort(effort_token, true);
            if (!parsed.has_value()) {
                out_line(red("无效参数：") + effort_token);
                out_line(dim(usage_line));
                return true;
            }
            ModelSelection selection;
            try {
                if (model_spec.empty()) {
                    if (trim(config.api.model).empty()) {
                        out_line(red("当前尚未指定模型；请写全：/dealful <模型> <强度>"));
                        return true;
                    }
                    selection = {config.api.provider, config.api.model};
                } else {
                    selection = config.parse_model_selection(model_spec);
                }
            } catch (const std::exception& error) {
                out_line(red("解析模型失败：") + error.what());
                return true;
            }
            ProviderConfig* provider = config.find_provider(selection.provider);
            if (!provider) { out_line(red("未知供应商：") + selection.provider); return true; }
            std::string model_key = trim(selection.model);
            if (model_key.empty()) { out_line(red("模型名称不能为空。")); return true; }
            for (const std::string& known : provider->models) {
                if (iequals(known, model_key)) { model_key = known; break; }
            }
            provider->set_reasoning_default(model_key, *parsed);
            const bool saved = config.persist();
            const bool active = iequals(provider->name, config.api.provider) && iequals(model_key, config.api.model);
            if (active) sync_reasoning_effort();
            const std::string label = format_model_label(provider->name, model_key);
            if (*parsed == "auto") {
                out_line(green("✓ ") + "已清除模型默认思考强度：" + bold(label) + dim(" → auto（不发送 reasoning_effort）"));
            } else {
                out_line(green("✓ ") + "已设置模型默认思考强度：" + bold(label) + dim(" → ") + cyan(*parsed));
            }
            if (active) {
                if (!trim(session_reasoning_effort).empty()) {
                    out_line(dim("当前对话存在会话覆盖 ") + yellow(session_reasoning_effort) +
                             dim("，仍优先使用；输入 -auto 或 /effort auto 可恢复模型默认。"));
                } else {
                    out_line(dim("当前生效：") + bold(reasoning_effort_display(config.api.reasoning_effort)));
                }
            } else {
                out_line(dim("已写入供应商 [" + provider->name + "] 的独立配置；切换到该模型后生效。"));
            }
            if (!saved) out_line(yellow("提示：写入配置文件失败，本次运行内仍生效。"));
            return true;
        }
        if (command == "/reasoning" || command == "/thinking" || command == "/cot") {
            if (argument.empty()) {
                out_line("思考过程（CoT）显示：" + bold(renderer.show_reasoning ? "on（展示）" : "off（不展示）"));
                out_line(dim("  使用 /reasoning on|off 切换；设置会写入配置 ui.show_reasoning，下次启动继续生效。"));
                out_line(dim("  调整思考强度（reasoning_effort）请用 /effort <强度|auto>、消息末尾 -强度，或 /dealful 设置模型默认。"));
                return true;
            }
            const std::string value = lower_ascii(argument);
            bool enabled = true;
            if (value == "on" || value == "show" || value == "yes" || value == "true" || value == "1") enabled = true;
            else if (value == "off" || value == "hide" || value == "no" || value == "false" || value == "0") enabled = false;
            else { out_line(red("用法：/reasoning on|off") + dim("；调整思考强度请用 /effort <强度> 或 /dealful <模型> <强度>")); return true; }
            config.ui.show_reasoning = enabled;
            renderer.show_reasoning = enabled;
            const bool saved = config.persist();
            out_line(green("✓ ") + "思考过程显示已" + (enabled ? "开启（展示）" : "关闭（不展示）") +
                     dim(saved ? "，已写入配置" : "，但写入配置失败（仅本次运行生效）"));
            return true;
        }
        if (command == "/model") {
            if (argument.empty()) {
                if (launch_aux_panel({"model"})) return true;
                out_line("当前模型：" + bold(config.active_model_label()) + dim(reasoning_choices_suffix()));
                out_line("本对话思考强度：" + bold(reasoning_status_text(config, session_reasoning_effort)));
                if (config.api.recent_models.size() > 1) {
                    out_line(dim("最近使用："));
                    for (std::size_t index = 0; index < config.api.recent_models.size(); ++index) {
                        const std::string& model = config.api.recent_models[index];
                        out_line("  " + std::to_string(index + 1) + ". " + model + (iequals(model, config.active_model_label()) ? green("  ← 当前") : ""));
                    }
                }
                out_line(dim("可输入 /model <序号|模型> 直接切换（支持 [供应商] 模型名 / 供应商:模型名）；/models 浏览全部供应商模型，/provider 切换供应商。"));
                return true;
            }
            if (is_digits(argument)) {
                const std::size_t index = safe_stoul(argument);
                if (index >= 1 && index <= config.api.recent_models.size()) {
                    if (select_model(config, config.api.recent_models[index - 1])) sync_reasoning_effort();
                    return true;
                }
                out_line(red("无效序号，") + "/model 查看最近使用列表。");
                return true;
            }
            if (select_model(config, argument)) sync_reasoning_effort();
            return true;
        }
        if (command == "/provider" || command == "/providers") {
            if (argument.empty()) {
                if (launch_aux_panel({"provider"})) return true;
                print_provider_panel(config);
                agent.reload_skills();
                sync_reasoning_effort();
                return true;
            }
            const std::string action = lower_ascii(argument);
            if (action == "add" || action == "new") {
                add_provider_interactive(config);
                agent.reload_skills();
                return true;
            }
            if (action == "edit" || action == "change" || action == "modify" || action.starts_with("edit ") || action.starts_with("change ") ||
                action.starts_with("modify ")) {
                std::string target = answer_argument(argument);
                if (target.empty()) {
                    if (stdin_is_console() && stdout_is_console() && g_vt_enabled) {
                        print_provider_panel(config); // 交互面板：↑/↓ 选择后 Enter 直接进入编辑
                        agent.reload_skills();
                        sync_reasoning_effort();
                    } else {
                        out_line("用法：/provider edit <名称|序号>；交互终端下也可在 /provider 面板用 ↑/↓ 选择后按 Enter 编辑。");
                    }
                    return true;
                }
                if (is_digits(target)) {
                    const std::size_t index = safe_stoul(target);
                    if (index < 1 || index > config.providers.size()) {
                        out_line(red("无效序号，请输入 1-" + std::to_string(config.providers.size()) + "。"));
                        return true;
                    }
                    target = config.providers[index - 1].name;
                }
                const ProviderConfig* existing = config.find_provider(target);
                if (!existing) {
                    out_line(red("未知供应商：") + target + dim("；输入 /provider 查看已配置的供应商。"));
                    return true;
                }
                edit_provider_interactive(config, existing->name);
                agent.reload_skills();
                sync_reasoning_effort();
                return true;
            }
            if (action == "remove" || action == "del" || action == "delete" || action.starts_with("remove ") ||
                action.starts_with("del ") || action.starts_with("delete ")) {
                std::string target = answer_argument(argument);
                if (target.empty()) {
                    out_line("用法：/provider remove <名称|序号>；先用 /provider 查看已配置供应商。");
                    return true;
                }
                if (is_digits(target)) {
                    const std::size_t index = safe_stoul(target);
                    if (index < 1 || index > config.providers.size()) {
                        out_line(red("无效序号，请输入 1-" + std::to_string(config.providers.size()) + "。"));
                        return true;
                    }
                    target = config.providers[index - 1].name;
                }
                const ProviderConfig* existing = config.find_provider(target);
                if (!existing) {
                    out_line(red("未知供应商：") + target + dim("；输入 /provider 查看已配置的供应商。"));
                    return true;
                }
                const std::string removed_name = existing->name;
                try {
                    config.remove_provider(removed_name);
                    const bool saved = config.persist();
                    out_line(green("✓ ") + "已删除供应商 " + bold("[" + removed_name + "]") + dim("，当前供应商 [" + config.api.provider + "] · 模型 ") +
                             bold(config.active_model_label()) + dim(saved ? "" : "（配置保存失败，本次运行仍生效）"));
                } catch (const std::exception& error) {
                    out_line(red("删除供应商失败：") + error.what());
                }
                return true;
            }
            if (action == "rename" || action.starts_with("rename ")) {
                std::istringstream stream(answer_argument(argument));
                std::string old_name;
                std::string new_name;
                if (!(stream >> old_name >> new_name)) {
                    out_line("用法：/provider rename <旧名称> <新名称>；也可以切换后用 /setup 修改当前供应商名称。");
                    return true;
                }
                try {
                    config.rename_provider(old_name, new_name);
                    const bool saved = config.persist();
                    out_line(green("✓ ") + "供应商已重命名：" + old_name + " → " + bold("[" + new_name + "]") +
                             dim(saved ? "" : "（配置保存失败，本次运行仍生效）"));
                } catch (const std::exception& error) {
                    out_line(red("重命名供应商失败：") + error.what());
                }
                return true;
            }
            std::string target = argument;
            if (is_digits(target)) {
                const std::size_t index = selection_index(target, config.providers.size());
                if (!index) {
                    out_line(red("无效序号，请输入 1-" + std::to_string(config.providers.size()) + "；/provider 查看列表。"));
                    return true;
                }
                target = config.providers[index - 1].name;
            }
            const ProviderConfig* provider = config.find_provider(target);
            if (!provider) {
                out_line(red("未知供应商：") + argument + dim("；输入 /provider 查看已配置的供应商，或 /provider add 新增。"));
                return true;
            }
            try {
                config.switch_provider(provider->name);
                const bool saved = config.persist();
                out_line(green("✓ ") + "已切换当前供应商：" + bold("[" + config.api.provider + "]") + " · 当前模型：" + bold(config.active_model_label()) +
                         dim(saved ? "" : "（配置保存失败，本次运行仍生效）"));
                if (config.api.model.empty()) out_line(dim("提示：该供应商尚未指定模型（不会沿用其他供应商的模型），请用 /models 或 /model 选择模型。"));
            } catch (const std::exception& error) {
                out_line(red("切换供应商失败：") + error.what());
            }
            return true;
        }
        if (command == "/models") {
            if (launch_aux_panel(argument.empty() ? std::vector<std::string>{"models"} : std::vector<std::string>{"models", argument})) return true;
            try {
                browse_models(config, argument);
            } catch (const std::exception& error) {
                out_line(red("错误：") + error.what());
            }
            return true;
        }
        if (command == "/search") {
            const auto& all_templates = search_provider_templates();
            auto usage = [&]() {
                out_line(bold("搜索命令"));
                out_line("  /search | /search status              查看当前搜索服务商、端点与 Key 状态");
                out_line("  /search templates                     列出内置搜索运营商模板（含免 Key 模板）");
                out_line("  /search setup                         向导选择模板、填写端点/Key 并保存");
                out_line("  /search use <编号|模板名>             切换搜索服务商模板（切换会清空旧 API Key，避免串用）");
                out_line("  /search endpoint <URL>                修改当前模板的搜索接口地址");
                out_line("  /search key                           隐藏输入并更新当前搜索服务的 API Key");
                out_line("  /search <关键词>                      直接测试搜索；模型对话中通过 web_search 调用");
            };
            auto resolve_template = [&](const std::string& raw) -> const SearchProviderTemplate* {
                const std::string value = strip_outer_quotes(trim(raw));
                if (value.empty()) return nullptr;
                bool digits = true;
                for (unsigned char c : value) if (!std::isdigit(c)) { digits = false; break; }
                if (digits) {
                    const std::size_t index = selection_index(value, all_templates.size());
                    return index ? &all_templates[index - 1] : nullptr;
                }
                return find_search_provider_template(value);
            };
            auto print_templates = [&]() {
                out_line(bold("Search 运营商模板") + dim("（用 /search use <编号> 或 /search setup 选择）"));
                for (std::size_t index = 0; index < all_templates.size(); ++index) {
                    const SearchProviderTemplate& item = all_templates[index];
                    std::string tags;
                    tags += item.requires_key ? yellow("需要 Key") : green("免 Key");
                    if (item.requires_endpoint) tags += dim(" · 需填端点");
                    if (item.supports_stream) tags += dim(" · 支持流式");
                    out_line("  [" + std::to_string(index + 1) + "] " + bold(item.display_name) + dim(" (" + item.id + ")") + "  [" + tags + "]");
                    out_line(dim("      " + item.description));
                    if (!item.endpoint.empty()) out_line(dim("      默认端点：" + item.endpoint));
                    if (!item.api_key_env.empty()) out_line(dim("      环境变量：" + item.api_key_env));
                }
            };
            auto persist_search = [&]() -> bool {
                const bool saved = config.persist();
                out_line(dim(saved ? "" : "（配置保存失败，本次会话仍生效）"));
                return saved;
            };
            const std::vector<std::string> parts = split_shell_words(argument);
            const std::string head = parts.empty() ? "" : lower_ascii(parts[0]);
            if (trim(argument).empty() || head == "status") {
                const SearchProviderTemplate* tpl = find_search_provider_template(config.search.provider);
                const std::string display = tpl ? tpl->display_name : config.search.provider;
                const std::string key = search_resolve_api_key(config);
                const std::string endpoint = trim(config.search.endpoint).empty() ? (tpl ? tpl->endpoint : "") : config.search.endpoint;
                out_line(bold("搜索接口") + dim("（" + display + " / " + config.search.provider + "）：") + endpoint);
                out_line(dim("状态：") + (search_is_configured(config) ? green("已配置") : yellow("未配置（可能需要 API Key、端点或已禁用）")) +
                         dim(" · Key=" + std::string(key.empty() ? "未设置" : "已设置（值隐藏）") +
                             " · 需要 Key=" + std::string(tpl && tpl->requires_key ? "是" : "否") +
                             " · 最多返回=" + std::to_string(config.search.max_results) +
                             " · need_content=" + std::string(config.search.need_content ? "true" : "false") +
                             " · stream=" + std::string(config.search.stream ? "true" : "false")));
                if (!config.search.api_key_env.empty()) out_line(dim("API Key 环境变量：" + config.search.api_key_env));
                if (tpl) out_line(dim("模板说明：" + tpl->description));
                out_line(dim("用法：/search templates 查看模板 · /search setup 向导配置 · /search <关键词> 测试"));
                return true;
            }
            if (head == "templates" || head == "list" || head == "providers") {
                print_templates();
                return true;
            }
            if (head == "help" || head == "?") {
                usage();
                return true;
            }
            if (head == "use" || head == "provider" || head == "template") {
                const std::string choice = trim(argument.substr(head.size()));
                const SearchProviderTemplate* tpl = resolve_template(choice);
                if (!tpl) {
                    out_line(red("未知搜索模板：") + choice + dim("；输入 /search templates 查看编号与名称。"));
                    return true;
                }
                const bool changed = !iequals(config.search.provider, tpl->id);
                config.search.enabled = true;
                config.search.provider = tpl->id;
                config.search.endpoint = tpl->endpoint;
                config.search.api_key_env = tpl->api_key_env;
                if (changed) config.search.api_key.clear(); // 防止旧服务商的 Key 被发送给新服务商
                out_line(green("✓ ") + "已切换搜索模板：" + bold(tpl->display_name) + dim(" (" + tpl->id + ")"));
                if (changed && !tpl->api_key_env.empty()) out_line(dim("旧 API Key 已清空；可设置环境变量 " + tpl->api_key_env + " 或执行 /search key。"));
                if (tpl->requires_endpoint && tpl->endpoint.empty()) out_line(yellow("该模板需要填写接口地址：") + "/search endpoint <URL> 或 /search setup");
                if (tpl->requires_key && search_resolve_api_key(config).empty()) out_line(yellow("该模板需要 API Key：") + "/search key 或设置环境变量 " + (tpl->api_key_env.empty() ? std::string("search.api_key") : tpl->api_key_env));
                if (!tpl->requires_key) out_line(dim("该模板无需 API Key，可直接 /search <关键词> 测试。"));
                persist_search();
                return true;
            }
            if (head == "endpoint" || head == "url") {
                const std::string value = strip_outer_quotes(trim(argument.substr(head.size())));
                if (value.empty()) { out_line("用法：/search endpoint <URL>"); return true; }
                try {
                    const std::string normalized = normalize_base_url(value, "search.endpoint");
                    const std::size_t sep = normalized.find("://");
                    const std::size_t end = normalized.find_first_of("/?#", sep + 3);
                    const std::string authority = normalized.substr(sep + 3, (end == std::string::npos ? normalized.size() : end) - (sep + 3));
                    if (authority.find('@') != std::string::npos) throw ConfigError("search.endpoint 不允许包含用户名或密码。");
                    config.search.endpoint = normalized;
                    out_line(green("✓ ") + "搜索接口地址已更新：" + bold(normalized));
                    persist_search();
                } catch (const std::exception& error) {
                    out_line(red("设置搜索地址失败：") + error.what());
                }
                return true;
            }
            if (head == "key" || head == "set-key") {
                std::string value;
                if (!prompt_secret("搜索 API Key（输入隐藏；留空保留当前值，输入 - 清空）：", value)) { out_line("已取消。"); return true; }
                value = trim(value);
                if (value == "-") config.search.api_key.clear();
                else if (!value.empty()) config.search.api_key = value;
                out_line(green("✓ ") + "搜索 API Key 已更新" + dim("（值已隐藏）"));
                persist_search();
                return true;
            }
            if (head == "setup" || head == "wizard" || head == "add") {
                print_templates();
                std::string choice;
                if (!prompt_line(cyan("选择模板编号或名称（回车取消）："), choice) || trim(choice).empty()) { out_line("已取消。"); return true; }
                const SearchProviderTemplate* tpl = resolve_template(choice);
                if (!tpl) { out_line(red("未知搜索模板：") + choice); return true; }
                std::string endpoint_value;
                while (true) {
                    const std::string hint = tpl->endpoint.empty() ? std::string("必填，例如 https://searx.example/search") : ("回车默认 " + tpl->endpoint);
                    if (!prompt_line(cyan("搜索接口地址（" + hint + "）："), endpoint_value)) { out_line("已取消。"); return true; }
                    endpoint_value = trim(endpoint_value);
                    if (endpoint_value.empty()) endpoint_value = tpl->endpoint;
                    if (!endpoint_value.empty()) break;
                    out_line(yellow("该模板必须填写接口地址。"));
                }
                std::string normalized_endpoint;
                try {
                    normalized_endpoint = normalize_base_url(endpoint_value, "search.endpoint");
                    const std::size_t sep = normalized_endpoint.find("://");
                    const std::size_t end = normalized_endpoint.find_first_of("/?#", sep + 3);
                    const std::string authority = normalized_endpoint.substr(sep + 3, (end == std::string::npos ? normalized_endpoint.size() : end) - (sep + 3));
                    if (authority.find('@') != std::string::npos) throw ConfigError("search.endpoint 不允许包含用户名或密码。");
                } catch (const std::exception& error) {
                    out_line(red("搜索接口地址无效：") + error.what());
                    return true;
                }
                std::string key_value;
                if (tpl->requires_key) {
                    const std::string env_hint = tpl->api_key_env.empty() ? std::string() : ("（留空则使用环境变量 " + tpl->api_key_env + "）");
                    const std::string existing = search_resolve_api_key(config);
                    const std::string prompt = existing.empty() ? ("搜索 API Key（输入隐藏；" + (env_hint.empty() ? std::string("可留空稍后设置") : env_hint.substr(1, env_hint.size() - 2) + "，可留空") + "）：")
                                                               : "搜索 API Key（输入隐藏；留空保留当前值）：";
                    if (!prompt_secret(prompt, key_value)) { out_line("已取消。"); return true; }
                    key_value = trim(key_value);
                }
                config.search.enabled = true;
                config.search.provider = tpl->id;
                config.search.endpoint = normalized_endpoint;
                config.search.api_key_env = tpl->api_key_env;
                config.search.api_key = tpl->requires_key ? key_value : std::string();
                out_line(green("✓ ") + "搜索配置已保存：" + bold(tpl->display_name) + dim(" (" + tpl->id + ") · " + normalized_endpoint));
                if (tpl->requires_key && search_resolve_api_key(config).empty()) {
                    out_line(yellow("尚未配置 API Key；请执行 /search key 或设置环境变量 ") + (tpl->api_key_env.empty() ? "search.api_key" : tpl->api_key_env) + "。");
                } else {
                    out_line(dim("现在可用 /search <关键词> 测试搜索。"));
                }
                persist_search();
                return true;
            }
            try {
                SearchRequest request;
                request.query = argument;
                const json result = execute_web_search(config, request);
                out_line(green("✓ ") + "搜索完成：" + result.value("provider_name", result.value("provider", "")) +
                         dim(" · 流式=" + std::string(result.value("streamed", false) ? "是" : "否") +
                             " · " + std::to_string(result.value("count", 0)) + " 条结果"));
                const json& results = result.contains("results") && result.at("results").is_array() ? result.at("results") : json::array();
                for (std::size_t index = 0; index < results.size(); ++index) {
                    const json& item = results[index];
                    out_line("  " + std::to_string(index + 1) + ". " + bold(item.value("title", "")));
                    if (!item.value("url", "").empty()) out_line("     " + dim(item.value("url", "")));
                    const std::string summary = item.value("snippet", "").empty() ? item.value("summary", "") : item.value("snippet", "");
                    if (!summary.empty()) out_line("     " + summary);
                }
                if (!result.value("answer", "").empty()) out_line(dim("摘要：") + result.value("answer", ""));
            } catch (const std::exception& error) {
                out_line(red("搜索失败：") + error.what());
            }
            return true;
        }
        if (command == "/mode") {
            if (argument.empty()) {
                out_line("当前权限模式：" + bold(std::string(permission_mode_name(permissions.mode()))) + "（" + permission_mode_label(permissions.mode()) + "）");
                out_line(dim("  ask   询问授权：按风险审批，普通 CMD/PowerShell、curl、嵌套安全命令、内联脚本、任意读取直接放行；批量删除/持久化系统修改/越界写入才询问"));
                out_line(dim("  smart 智能审批：先由审批模型判断，允许则直接执行，拒绝或不可用时再询问你"));
                out_line(dim("  full  完全权限：不再询问，所有命令与路径访问直接执行"));
                out_line(dim("使用 /mode ask|smart|full 切换（仅本次运行生效；默认值见配置 permissions.mode，命令行 --yolo 等同 full）。"));
                return true;
            }
            const auto mode = parse_permission_mode(argument);
            if (!mode.has_value()) { out_line(red("未知权限模式：") + argument + "，可选 ask / smart / full。"); return true; }
            permissions.set_mode(*mode);
            agent.reload_skills(); // 更新系统提示中的权限模式说明
            if (*mode == PermissionMode::Full) out_line(yellow("⚠ 已进入完全权限模式：所有命令与路径访问都不再询问确认。") + dim("（仅本次运行有效）"));
            else out_line(green("✓ ") + "权限模式已切换为 " + bold(permission_mode_name(*mode)) + "（" + permission_mode_label(*mode) + "）");
            return true;
        }
        if (command == "/permissions") {
            if (argument == "clear-session") {
                permissions.clear_session_rules();
                out_line(green("✓ ") + "已清除本会话的授权规则。");
                return true;
            }
            if (argument == "clear-always") {
                permissions.clear_always_rules();
                out_line(green("✓ ") + "已清除永久允许规则并写回配置。");
                return true;
            }
            if (argument.starts_with("remove ")) {
                const std::string number = trim(argument.substr(7));
                if (is_digits(number)) {
                    const std::size_t index = safe_stoul(number);
                    if (index >= 1 && index <= permissions.always_rules().size()) {
                        permissions.remove_always_rule(index - 1);
                        out_line(green("✓ ") + "已删除永久规则 #" + std::to_string(index));
                    } else out_line(red("无效序号。"));
                } else out_line("用法：/permissions remove <永久规则序号>");
                return true;
            }
            out_line(std::string("权限模式：") + bold(permission_mode_name(permissions.mode())) + "（" + permission_mode_label(permissions.mode()) + "）");
            out_line("默认放行：MCP 工具=" + std::string(config.permissions.confirm_mcp_tools ? "需要确认（confirm_mcp_tools=true）" : "直接通过") +
                     "；工作区已有文件覆盖=" + std::string(config.permissions.confirm_overwrite ? "需要确认（confirm_overwrite=true）" : "直接通过"));
            out_line("工作区：");
            out_line(workspace.describe());
            const auto& session_rules = permissions.session_rules();
            const auto& always_rules = permissions.always_rules();
            out_line(bold("本会话规则") + dim("（" + std::to_string(session_rules.size()) + " 条，退出后失效）") + "：");
            if (session_rules.empty()) out_line(dim("  （无）"));
            for (std::size_t index = 0; index < session_rules.size(); ++index) out_line("  " + std::to_string(index + 1) + ". " + session_rules[index]);
            out_line(bold("永久允许规则") + dim("（" + std::to_string(always_rules.size()) + " 条，保存在配置文件中）") + "：");
            if (always_rules.empty()) out_line(dim("  （无）"));
            for (std::size_t index = 0; index < always_rules.size(); ++index) out_line("  " + std::to_string(index + 1) + ". " + always_rules[index]);
            out_line(dim("规则语法：cmd:<程序> 允许该程序；path:<read|write>:<目录> 允许读写目录；overwrite:<文件> 允许覆盖文件；mcp:<服务>/<工具> 或 mcp:<服务> 在开启 confirm_mcp_tools 时放行。"));
            out_line(dim("配置开关：permissions.confirm_mcp_tools（默认 false）、permissions.confirm_overwrite（默认 false）"));
            out_line(dim("操作：/permissions clear-session · /permissions remove <序号> · /permissions clear-always"));
            return true;
        }
        if (command == "/add-dir") {
            if (argument.empty()) { out_line("用法：/add-dir <目录>；把目录加入当前对话的授权工作区（读写，随会话保存）。"); return true; }
            std::string raw_dir = argument;
            if (raw_dir.size() >= 2 && ((raw_dir.front() == '"' && raw_dir.back() == '"') || (raw_dir.front() == '\'' && raw_dir.back() == '\''))) {
                raw_dir = raw_dir.substr(1, raw_dir.size() - 2);
            }
            const fs::path path = normalized_path(fs::path(wide_from_utf8(raw_dir)));
            if (!fs::is_directory(path)) { out_line(red("目录不存在：") + path_text(path)); return true; }
            workspace.add_root(path, true, true);
            agent.reload_skills(); // 刷新系统提示中的工作区说明
            save_session(config, store, session_id, agent, workspace, session_reasoning_effort);
            out_line(green("✓ ") + "已添加工作区：" + path_text(path) + dim("（读写，本对话始终有效，随会话保存）"));
            return true;
        }
        if (command == "/compact") {
            if (agent.messages().size() <= 2) { out_line(dim("当前会话太短，无需压缩。")); return true; }
            renderer.spinner.start("压缩对话历史中");
            set_cancel_requested(false);
            g_cancel_presses.store(0);
            const std::size_t before = agent.messages().size();
            const UsageStats compact_before = agent.usage();
            const auto compact_started = std::chrono::steady_clock::now();
            std::string summary;
            try {
                summary = agent.compact(argument);
                renderer.spinner.stop();
            } catch (...) {
                renderer.spinner.stop();
                throw;
            }
            out_line(green("✓ ") + "对话历史已压缩：" + std::to_string(before) + " 条 → " + std::to_string(agent.messages().size()) + " 条消息。");
            out_line(dim(collapse(summary, 240)));
            {
                const double seconds = elapsed_seconds(compact_started);
                last_turn_usage = usage_delta(compact_before, agent.usage());
                last_turn_seconds = seconds;
                print_turn_usage(compact_before, agent.usage(), seconds, agent);
            }
            save_session(config, store, session_id, agent, workspace, session_reasoning_effort);
            return true;
        }
        if (command == "/init") {
            pending_task = "请分析当前项目（目录结构、构建方式、测试命令、代码风格与约定），然后使用 write_file 在项目根目录创建 CMDAGENT.md 项目说明文件。"
                           "内容简洁实用（不超过 80 行），使用简体中文，供后续 AI 助手快速了解本项目；写完后简要总结。";
            return true;
        }
        if (command == "/role" || command == "/roles") {
            ensure_prompt_files();
            auto current_role_label = [&]() { return config.roles.active.empty() ? std::string("default（默认）") : config.roles.active; };
            auto role_usage = [&]() {
                out_line(bold("角色命令") + dim("（角色目录：" + path_text(roles_directory()) + "）"));
                out_line("  /role list                          查看全部角色（带编号）与当前角色（内置：default、Minimal）");
                out_line("  /role <编号|名称>                   按列表编号或名称切换角色（/role 1 或 /role default 回到默认角色）");
                out_line("  /role add <名称>                    新建角色模板并立即切换");
                out_line("  /role remove <编号|名称>            按编号或名称删除用户角色（默认角色与 Minimal 不可删除）");
                out_line("  /role reload                        修改角色文件后立即刷新系统提示词");
                out_line("  /role path                          显示角色目录");
                out_line(dim("  每个角色：system.md 为系统提示词（追加到 system 消息）；tone.md 为语气要求（随当前 user 消息发送，不写入会话历史）。"));
            };
            auto first_rest = [&](const std::string& text) -> std::string {
                const std::size_t separator = text.find_first_of(" \t");
                if (separator == std::string::npos) return "";
                return strip_outer_quotes(trim(text.substr(separator + 1)));
            };
            auto is_number_text = [](const std::string& text) {
                if (text.empty()) return false;
                for (unsigned char c : text) if (!std::isdigit(c)) return false;
                return true;
            };
            auto switch_role = [&](const std::string& raw_target) {
                const std::string target = strip_outer_quotes(trim(raw_target));
                if (target.empty()) { out_line(red("请指定角色编号或名称；/role 查看已存在的角色。")); return; }
                const std::vector<RoleInfo> roles = list_roles();
                const std::string canonical = resolve_role_choice(target, roles);
                if (canonical.empty()) {
                    if (is_number_text(target)) {
                        out_line(red("无效角色编号：") + target + dim("；请输入 1-" + std::to_string(roles.size()) + "，/role 查看编号列表。"));
                    } else {
                        out_line(red("未找到角色：") + target + dim("；/role 查看全部角色，或 /role add <名称> 新建。"));
                    }
                    return;
                }
                if (is_default_role(canonical)) config.roles.active.clear();
                else config.roles.active = canonical;
                const bool saved = config.persist();
                agent.refresh_system_prompt();
                out_line(green("✓ ") + "已切换角色：" + bold(current_role_label()) +
                         dim(saved ? "" : "（配置保存失败，本次会话仍生效）"));
                if (!config.roles.active.empty()) {
                    out_line(dim("系统提示词：" + path_text(roles_directory() / wide_from_utf8(config.roles.active) / L"system.md") +
                                 " · 语气：" + path_text(roles_directory() / wide_from_utf8(config.roles.active) / L"tone.md")));
                }
            };
            const std::vector<std::string> tokens = split_shell_words(argument);
            const std::string action = tokens.empty() ? "list" : lower_ascii(tokens[0]);
            if (argument.empty() || action == "list" || action == "ls") {
                const std::vector<RoleInfo> roles = list_roles();
                out_line(bold("角色") + dim("（当前：" + current_role_label() + "；输入 /role <编号> 即可切换）"));
                for (std::size_t index = 0; index < roles.size(); ++index) {
                    const RoleInfo& role = roles[index];
                    const bool active = role.is_default ? config.roles.active.empty() : iequals(role.name, config.roles.active);
                    std::string row = dim("[" + std::to_string(index + 1) + "] ") + (active ? green("● ") : dim("○ ")) + (active ? bold(role.name) : role.name);
                    if (role.is_default) {
                        row += dim("  使用 Prompt\\system.md，无附加语气");
                    } else {
                        if (role.builtin) row += dim("  [内置]");
                        row += dim("  系统提示词 ") + (role.has_system ? green("✓") : dim("—")) +
                               dim(" · 语气 ") + (role.has_tone ? green("✓") : dim("—")) +
                               dim(" · " + path_text(role.directory));
                    }
                    out_line(row);
                }
                out_line(dim("用法：/role <编号|名称> 切换 · /role add <名称> 新建并切换 · /role remove <编号|名称> 删除 · /role help 查看全部命令"));
                return true;
            }
            if (action == "help" || action == "?" || action == "h") { role_usage(); return true; }
            if (action == "path" || action == "dir" || action == "folder") {
                out_line("角色目录：" + path_text(roles_directory()));
                out_line(dim("每个子目录放 system.md（系统提示词）与 tone.md（语气文件）；创建文件夹后 /role <名称> 即可切换。"));
                return true;
            }
            if (action == "add" || action == "new" || action == "create") {
                std::string name = first_rest(argument);
                if (name.empty()) {
                    if (!prompt_line(cyan("角色名称："), name) || trim(name).empty()) { out_line("已取消。"); return true; }
                }
                try {
                    const fs::path directory = create_role_template(name);
                    const std::string canonical = path_text(directory.filename());
                    config.roles.active = canonical;
                    const bool saved = config.persist();
                    agent.refresh_system_prompt();
                    out_line(green("✓ ") + "已创建角色：" + bold(canonical) + dim("（" + path_text(directory) + "）") + "，并切换为当前角色" +
                             dim(saved ? "" : "（配置保存失败，本次会话仍生效）"));
                    out_line(dim("编辑 system.md 写角色系统提示词，编辑 tone.md 写语气；保存后 /role reload 或下一轮对话自动生效。"));
                } catch (const std::exception& error) {
                    out_line(red("创建角色失败：") + error.what());
                }
                return true;
            }
            if (action == "remove" || action == "delete" || action == "rm") {
                std::string target = first_rest(argument);
                const std::vector<RoleInfo> roles = list_roles();
                if (target.empty()) {
                    out_line(bold("可删除的角色") + dim("（输入编号或名称，留空取消）："));
                    for (std::size_t index = 0; index < roles.size(); ++index) {
                        const RoleInfo& role = roles[index];
                        out_line("  [" + std::to_string(index + 1) + "] " + role.name + (role.is_default || role.builtin ? dim("（内置，不可删除）") : ""));
                    }
                    if (!prompt_line(cyan("要删除的角色编号或名称："), target) || trim(target).empty()) { out_line("已取消。"); return true; }
                    target = strip_outer_quotes(trim(target));
                }
                const std::string canonical = resolve_role_choice(target, roles);
                if (canonical.empty()) {
                    if (is_number_text(target)) out_line(red("无效角色编号：") + target + dim("；请输入 1-" + std::to_string(roles.size()) + "，/role 查看编号列表。"));
                    else out_line(red("未找到角色：") + target);
                    return true;
                }
                try {
                    const bool was_active = !config.roles.active.empty() && iequals(config.roles.active, canonical);
                    remove_role(canonical);
                    if (was_active) config.roles.active.clear();
                    const bool saved = config.persist();
                    agent.refresh_system_prompt();
                    out_line(green("✓ ") + "已删除角色：" + bold(canonical) +
                             (was_active ? dim("；已回退为默认角色") : std::string()) +
                             dim(saved ? "" : "（配置保存失败，本次会话仍生效）"));
                } catch (const std::exception& error) {
                    out_line(red("删除角色失败：") + error.what());
                }
                return true;
            }
            if (action == "reload") {
                agent.refresh_system_prompt();
                out_line(green("✓ ") + "已重新读取系统提示词与角色文件（当前角色：" + current_role_label() + "）。");
                return true;
            }
            if (action == "switch" || action == "use") {
                switch_role(first_rest(argument));
                return true;
            }
            switch_role(argument);
            return true;
        }
        if (command == "/prompt" || command == "/prompts") {
            ensure_prompt_files();
            if (iequals(argument, "reload")) {
                agent.refresh_system_prompt();
                out_line(green("✓ ") + "已重新读取系统提示词（Prompt\\system.md）。");
                return true;
            }
            out_line(bold("提示词目录：") + path_text(app_prompts_directory()));
            const std::vector<std::string> files = {"system.md", "smart_approval.md", "compact.md", "README.md"};
            for (const std::string& file : files) {
                const fs::path path = app_prompts_directory() / wide_from_utf8(file);
                std::error_code error;
                const bool exists = fs::is_regular_file(path, error);
                out_line("  " + std::string(exists ? "✓ " : "✗ ") + file + dim("  " + path_text(path)));
            }
            out_line(dim("用任意文本编辑器修改；system.md 修改后执行 /prompt reload 立即生效，其他模板在下次调用时自动读取。"));
            return true;
        }
        if (command == "/mcp") {
            const std::vector<std::string> tokens = split_shell_words(argument);
            const std::string action = tokens.empty() ? "list" : lower_ascii(tokens[0]);
            auto mcp_usage = [&]() {
                out_line(bold("MCP 命令") + dim("（stdio 子进程 或 Streamable HTTP / HTTPS 流式服务器）"));
                out_line("  /mcp | /mcp list                  查看 MCP 服务状态、传输方式与工具数量");
                out_line("  /mcp tools [服务名]               列出已连接 MCP 工具（暴露为 mcp__<服务>__<工具>）");
                out_line("  /mcp add                          快速添加向导：逐项提问（名称、HTTP URL 或本地命令、请求头/环境变量等），回车用默认值");
                out_line("  /mcp add <名称>                   带上名称进入向导（其余问题逐项回答）");
                out_line("  /mcp add <名称> <命令> [参数...] [--env K=V ...] [--cwd 目录] [--timeout 秒] [--disabled]");
                out_line("                                     高级用法：一行添加 stdio MCP 服务，例如：/mcp add fs npx -y @modelcontextprotocol/server-filesystem C:\\temp");
                out_line("  /mcp add <名称> --url <URL> [--header \"名称: 值\" ...] [--timeout 秒] [--disabled]");
                out_line("                                     高级用法：一行添加 HTTP/HTTPS Streamable HTTP 服务（POST + JSON/SSE 流，自动处理 Mcp-Session-Id）");
                out_line("                                     例如：/mcp add remote --url https://example.com/mcp --header \"Authorization: Bearer <token>\"");
                out_line("  /mcp remove <名称>                删除 MCP 服务并停止连接/进程");
                out_line("  /mcp enable|disable <名称>        启用/禁用 MCP 服务（保存到配置）");
                out_line("  /mcp restart [名称]               重启指定或全部已启用的 MCP 服务");
                out_line("  /mcp check                        立即检测所有 MCP 连通性（会话每轮发送前也会自动检测；失联服务 15 秒节流重连）");
                out_line(dim("  配置文件：" + path_text(config.path) + "（mcp.servers）"));
            };
            if (action == "list") {
                const std::vector<McpServerStatus> list = mcp.statuses();
                if (list.empty()) {
                    out_line("  " + cyan("/mcp add") + " 快速添加：直接输入 /mcp add 回车，按提示一项一项填（HTTP 只需填 URL；本地 stdio 只需填启动命令）。");
                    out_line(dim("  也可用一行高级写法：/mcp add <名称> --url <URL> 或 /mcp add <名称> <命令> [参数...]。"));
                    out_line(dim("  更多说明：/mcp help"));
                } else {
                    out_line(bold("MCP 服务") + dim(" · 运行中 " + std::to_string(mcp.running_count()) + " 个 · 工具 " + std::to_string(mcp.tool_count()) + " 个"));
                    for (const McpServerStatus& item : list) {
                        std::string state_text;
                        if (!item.enabled) state_text = dim("已禁用");
                        else if (item.running) state_text = green("运行中") + dim(" · " + std::to_string(item.tool_count) + " 个工具");
                        else state_text = red("未启动") + (trim(item.error).empty() ? "" : dim(" · " + item.error));
                        const std::string badge = item.transport == "http" ? cyan("[HTTP]") : magenta("[stdio]");
                        out_line("  " + badge + " " + bold(item.name) + "  [" + state_text + "]  " + dim(item.command));
                    }
                    out_line(dim("用 /mcp tools 查看工具；/mcp restart <名称> 重启；/mcp remove <名称> 删除。"));
                }
                return true;
            }
            if (action == "tools") {
                const std::string filter = tokens.size() >= 2 ? tokens[1] : "";
                const std::vector<McpToolInfo> all = mcp.tools();
                int shown = 0;
                for (const McpToolInfo& tool : all) {
                    if (!filter.empty() && !iequals(tool.server, filter)) continue;
                    ++shown;
                    out_line(green("• ") + bold(tool.exposed_name) + dim("  ← [" + tool.server + "] " + tool.name));
                    if (!trim(tool.description).empty()) out_line(dim("    " + collapse(tool.description, 160)));
                }
                if (shown == 0) {
                    if (all.empty()) out_line(dim("当前没有已连接的 MCP 工具（检查 /mcp list 中的错误信息或先 /mcp restart）。"));
                    else out_line(dim("该 MCP 服务下没有已连接的工具：" + filter));
                }
                return true;
            }
            if (action == "add") {
                // 两种用法：/mcp add [名称] 进入逐项提问向导；或一行高级写法 /mcp add <名称> <命令...> / --url <URL>。
                McpServerConfig server;
                if (tokens.size() <= 2) {
                    std::optional<McpServerConfig> guided = prompt_mcp_add_wizard(mcp, workspace.primary_root().path, tokens.size() == 2 ? tokens[1] : "");
                    if (!guided.has_value()) return true;
                    server = std::move(*guided);
                } else {
                    server.name = tokens[1];
                    bool parse_error = false;
                    std::size_t option_start = 2;
                const std::string first_lower = lower_ascii(tokens[2]);
                if (!first_lower.starts_with("--")) {
                    server.command = strip_outer_quotes(tokens[2]);
                    option_start = 3;
                }
                for (std::size_t index = option_start; index < tokens.size() && !parse_error; ++index) {
                    const std::string token = tokens[index];
                    const std::string lower = lower_ascii(token);
                    auto option_value = [&](const std::string& option, std::string& value) -> bool {
                        const std::string prefix = option + "=";
                        if (lower.starts_with(prefix)) {
                            value = token.substr(prefix.size());
                            return true;
                        }
                        if (lower == option) {
                            if (index + 1 >= tokens.size()) {
                                out_line(red("选项缺少值：" + option));
                                parse_error = true;
                                return false;
                            }
                            value = tokens[++index];
                            return true;
                        }
                        return false;
                    };
                    if (lower == "--disabled") {
                        server.enabled = false;
                    } else if (lower == "--url" || lower.starts_with("--url=")) {
                        std::string value;
                        if (!option_value("--url", value)) break;
                        server.url = strip_outer_quotes(value);
                        server.transport = "http";
                    } else if (lower == "--transport" || lower.starts_with("--transport=")) {
                        std::string value;
                        if (!option_value("--transport", value)) break;
                        server.transport = lower_ascii(strip_outer_quotes(value));
                        if (server.transport == "https" || server.transport == "streamable-http") server.transport = "http";
                        if (server.transport != "http" && server.transport != "stdio") {
                            out_line(red("--transport 仅支持 stdio 或 http（旧版 sse 已废弃）：" + value));
                            parse_error = true;
                            break;
                        }
                    } else if (lower == "--header" || lower.starts_with("--header=")) {
                        std::string value;
                        if (!option_value("--header", value)) break;
                        value = strip_outer_quotes(value);
                        std::size_t separator = value.find(':');
                        if (separator == std::string::npos) separator = value.find('=');
                        if (separator == std::string::npos || separator == 0) {
                            out_line(red("--header 需要 \"名称: 值\" 形式，例如 --header \"Authorization: Bearer xxx\""));
                            parse_error = true;
                            break;
                        }
                        const std::string header_name = trim(value.substr(0, separator));
                        const std::string header_value = trim(value.substr(separator + 1));
                        if (header_name.empty() || header_name.find_first_of("\r\n") != std::string::npos || header_value.find_first_of("\r\n") != std::string::npos) {
                            out_line(red("--header 名称不能为空且不能包含换行符。"));
                            parse_error = true;
                            break;
                        }
                        server.headers[header_name] = header_value;
                    } else if (lower == "--env" || lower.starts_with("--env=")) {
                        std::string value;
                        if (!option_value("--env", value)) break;
                        const std::size_t equals = value.find('=');
                        if (equals == std::string::npos || equals == 0) {
                            out_line(red("--env 需要 K=V 形式，例如 --env API_KEY=abc"));
                            parse_error = true;
                            break;
                        }
                        server.env[value.substr(0, equals)] = value.substr(equals + 1);
                    } else if (lower == "--cwd" || lower.starts_with("--cwd=")) {
                        std::string value;
                        if (!option_value("--cwd", value)) break;
                        server.cwd = strip_outer_quotes(value);
                    } else if (lower == "--timeout" || lower.starts_with("--timeout=")) {
                        std::string value;
                        if (!option_value("--timeout", value)) break;
                        try {
                            server.timeout = std::stoi(value);
                            if (server.timeout <= 0) throw std::invalid_argument("timeout");
                        } catch (const std::exception&) {
                            out_line(red("--timeout 需要正整数秒数：" + value));
                            parse_error = true;
                            break;
                        }
                    } else if (lower.starts_with("--") && server.command.empty()) {
                        out_line(red("未知选项：" + token));
                        parse_error = true;
                        break;
                    } else if (!server.command.empty()) {
                        server.args.push_back(strip_outer_quotes(token));
                    } else {
                        out_line(red("HTTP 服务只支持 --url/--header/--timeout/--disabled 选项，未知参数：" + token));
                        parse_error = true;
                        break;
                    }
                }
                if (parse_error) return true;
                }
                std::string error;
                if (!mcp.add_server(server, &error)) {
                    out_line(red("添加 MCP 服务失败：") + error);
                    return true;
                }
                out_line(green("✓ ") + "已添加并保存 MCP 服务：" + bold(server.name));
                if (server.enabled) {
                    std::string start_error;
                    if (mcp.start_server(server.name, &start_error)) {
                        const std::vector<McpServerStatus> list = mcp.statuses();
                        int count = 0;
                        for (const McpServerStatus& item : list) {
                            if (iequals(item.name, server.name)) count = item.tool_count;
                        }
                        out_line(green("✓ ") + "连接成功，发现 " + std::to_string(count) + " 个 MCP 工具。");
                    } else {
                        out_line(yellow("⚠ ") + "服务已保存，但启动/握手失败：" + start_error);
                        out_line(dim("  请检查 URL/启动命令/请求头/超时；修正后可用 /mcp restart " + server.name + " 重试，或 /mcp remove " + server.name + " 删除。"));
                    }
                } else {
                    out_line(dim("该服务已标记为禁用；可用 /mcp enable " + server.name + " 启用。"));
                }
                agent.refresh_system_prompt();
                return true;
            }
            if (action == "remove" || action == "delete" || action == "rm") {
                if (tokens.size() < 2) { out_line(red("用法：/mcp remove <名称>")); return true; }
                std::string error;
                if (!mcp.remove_server(tokens[1], &error)) {
                    out_line(red("删除 MCP 服务失败：") + error);
                    return true;
                }
                agent.refresh_system_prompt();
                out_line(green("✓ ") + "已删除 MCP 服务：" + tokens[1]);
                return true;
            }
            if (action == "enable" || action == "disable") {
                if (tokens.size() < 2) { out_line(red("用法：/mcp " + action + " <名称>")); return true; }
                std::string error;
                const bool enabled = action == "enable";
                if (!mcp.set_enabled(tokens[1], enabled, &error)) {
                    out_line(red((enabled ? "启用失败：" : "禁用失败：")) + error);
                    agent.refresh_system_prompt();
                    return true;
                }
                agent.refresh_system_prompt();
                out_line(green("✓ ") + "已" + (enabled ? "启用并启动" : "禁用") + " MCP 服务：" + tokens[1]);
                return true;
            }
            if (action == "restart") {
                const std::string target = tokens.size() >= 2 ? tokens[1] : "";
                std::vector<std::string> names;
                for (const McpServerStatus& item : mcp.statuses()) {
                    if (!target.empty()) {
                        if (iequals(item.name, target)) names.push_back(item.name);
                    } else if (item.enabled) {
                        names.push_back(item.name);
                    }
                }
                if (names.empty()) {
                    out_line(dim(target.empty() ? "没有已配置的 MCP 服务。" : "未知 MCP 服务：" + target));
                    return true;
                }
                for (const std::string& name : names) {
                    std::string error;
                    if (mcp.restart_server(name, &error)) {
                        int count = 0;
                        for (const McpServerStatus& item : mcp.statuses()) {
                            if (iequals(item.name, name)) count = item.tool_count;
                        }
                        out_line(green("✓ ") + "已重启 MCP 服务：" + bold(name) + dim("（" + std::to_string(count) + " 个工具）"));
                    } else {
                        out_line(red("✗ ") + "重启 MCP 服务失败：" + name + "：" + error);
                    }
                }
                agent.refresh_system_prompt();
                return true;
            }
            if (action == "check") {
                out_line(dim("正在检测全部已启用的 MCP 服务连通性…"));
                mcp.refresh_connectivity();
                agent.refresh_system_prompt();
                const std::vector<McpServerStatus> checked = mcp.statuses();
                if (checked.empty()) { out_line(dim("没有已配置的 MCP 服务。")); return true; }
                for (const McpServerStatus& item : checked) {
                    if (!item.enabled) out_line("  " + dim("已禁用 ") + bold(item.name));
                    else if (item.running) out_line("  " + green("✓ ") + bold(item.name) + dim(" · 可联通 · " + std::to_string(item.tool_count) + " 个工具"));
                    else out_line("  " + red("✗ ") + bold(item.name) + dim(" · 未联通") + (trim(item.error).empty() ? "" : dim(" · " + item.error)));
                }
                return true;
            }
            if (action == "help" || action == "?") {
                mcp_usage();
                return true;
            }
            out_line(red("未知 MCP 子命令：" + action));
            mcp_usage();
            return true;
        }
        if (command == "/skill" || (command == "/skills" && !argument.empty())) {
            const std::string raw_argument = command == "/skills" ? argument : argument;
            if (raw_argument.empty() || iequals(raw_argument, "list") || iequals(raw_argument, "ls")) {
                print_skills(config);
                return true;
            }
            std::string action = lower_ascii(raw_argument);
            std::string rest;
            const std::size_t separator = raw_argument.find_first_of(" \t");
            if (separator != std::string::npos) {
                action = lower_ascii(raw_argument.substr(0, separator));
                rest = trim(raw_argument.substr(separator + 1));
            }
            if (action == "add" || action == "install" || action == "import") {
                bool overwrite = false;
                std::vector<std::string> parts = split_shell_words(rest);
                std::vector<std::string> path_parts;
                for (const std::string& part : parts) {
                    if (part == "--force" || part == "-f") overwrite = true;
                    else path_parts.push_back(part);
                }
                std::string raw_path;
                for (const std::string& part : path_parts) {
                    if (!raw_path.empty()) raw_path += " ";
                    raw_path += part;
                }
                raw_path = strip_outer_quotes(raw_path);
                if (raw_path.empty()) {
                    out_line("用法：/skill add <SKILL.md 或包含 SKILL.md 的目录> [--force]");
                    return true;
                }
                try {
                    const fs::path source = normalized_path(fs::path(wide_from_utf8(raw_path)), workspace.primary_root().path);
                    const fs::path installed = install_user_skill(source, overwrite);
                    agent.reload_skills();
                    out_line(green("✓ ") + "已安装 Skill 到：" + path_text(installed));
                    out_line(dim("已重新加载，当前共 " + std::to_string(skills.skills().size()) + " 个 Skill；可直接继续对话。"));
                } catch (const std::exception& error) {
                    out_line(red("安装 Skill 失败：") + error.what());
                }
                return true;
            }
            if (action == "new" || action == "create" || action == "init") {
                std::string name = rest;
                if (name.empty()) {
                    if (!prompt_line(cyan("Skill 名称："), name) || trim(name).empty()) {
                        out_line("已取消。");
                        return true;
                    }
                }
                try {
                    const fs::path directory = create_user_skill_template(name);
                    agent.reload_skills();
                    out_line(green("✓ ") + "已创建 Skill 模板：" + path_text(directory / L"SKILL.md"));
                    out_line(dim("用任意文本编辑器修改该文件，然后执行 /reload 或重启生效；也可直接用 Agent 编辑它。"));
                } catch (const std::exception& error) {
                    out_line(red("创建 Skill 失败：") + error.what());
                }
                return true;
            }
            if (action == "remove" || action == "delete" || action == "rm") {
                const std::string target = strip_outer_quotes(rest);
                if (target.empty()) {
                    out_line("用法：/skill remove <名称>；先用 /skills 查看已加载的 Skill。");
                    return true;
                }
                const fs::path user_dir = normalized_path(user_skills_directory());
                const Skill* selected = nullptr;
                for (const Skill& skill : skills.skills()) {
                    if (iequals(skill.name, target)) { selected = &skill; break; }
                    if (iequals(path_text(skill.path.parent_path().filename()), target)) { selected = &skill; break; }
                }
                if (!selected) {
                    out_line(red("未找到 Skill：") + target + dim("；/skills 查看列表。"));
                    return true;
                }
                if (!path_is_within(selected->path, user_dir) || iequals(path_text(selected->path.parent_path()), path_text(user_dir))) {
                    out_line(red("只能删除用户 Skill 目录中的 Skill：") + path_text(selected->path));
                    return true;
                }
                std::error_code error;
                const fs::path directory = selected->path.parent_path();
                fs::remove_all(directory, error);
                if (error) {
                    out_line(red("删除 Skill 失败：") + error.message());
                    return true;
                }
                agent.reload_skills();
                out_line(green("✓ ") + "已删除 Skill：" + target + dim("（" + path_text(directory) + "）"));
                return true;
            }
            if (action == "path" || action == "dir" || action == "folder") {
                std::error_code error;
                fs::create_directories(user_skills_directory(), error);
                out_line("用户 Skill 目录：" + path_text(user_skills_directory()));
                out_line(dim("可放入 <名称>/SKILL.md，或使用 /skill add <路径> 安装；修改后 /reload 重新加载。"));
                return true;
            }
            if (action == "reload") {
                agent.reload_skills();
                out_line(green("✓ ") + "已重新加载 Skill，当前共 " + std::to_string(skills.skills().size()) + " 个。");
                return true;
            }
            out_line("Skill 命令：");
            out_line("  /skills                      查看已加载的 Skill 与用户 Skill 目录");
            out_line("  /skill add <路径> [--force]  安装 SKILL.md 或包含 SKILL.md 的目录");
            out_line("  /skill new [名称]            新建 SKILL.md 模板");
            out_line("  /skill remove <名称>         删除用户 Skill");
            out_line("  /skill path                  显示/创建用户 Skill 目录（Data\\skills）");
            out_line("  /skill reload                重新扫描 Skill");
            return true;
        }
        if (command == "/skills") {
            if (launch_aux_panel({"skills"})) return true;
            print_skills(config);
            return true;
        }
        if (command == "/reload") {
            agent.reload_skills();
            out_line(green("✓ ") + "已重新加载 Skill、角色与项目上下文（" + std::to_string(skills.skills().size()) + " 个 Skill）。");
            return true;
        }
        if (command == "/setup") {
            if (launch_aux_panel({"setup"})) return true;
            interactive_setup(config);
            agent.reload_skills();
            return true;
        }
        if (command == "/update") {
            std::vector<std::string> update_args;
            for (const std::string& token : split_shell_words(argument)) {
                if (iequals(token, "--check") || iequals(token, "-c") || iequals(token, "--force") || iequals(token, "-f")) {
                    update_args.push_back(lower_ascii(token));
                } else {
                    out_line(red("未知 /update 参数：") + token + dim("（可用 --check 只检查、--force 强制重装）"));
                    return true;
                }
            }
            if (!stdin_is_console() || !stdout_is_console()) {
                out_line(red("请在交互式终端中使用 /Update；更新必须在独立窗口执行。"));
                return true;
            }
            std::wstring command_line = quote_windows_arg(current_executable_path().wstring()) + L" --no-bootstrap --config " +
                                        quote_windows_arg(config.path.wstring()) + L" panel update";
            for (const std::string& item : update_args) command_line += L" " + quote_windows_arg(wide_from_utf8(item));
            if (!g_color) command_line += L" --no-color";
            out_line(dim("已在新窗口打开更新程序（独立进程执行；不会修改 Data / Temp / Prompt）…"));
            DWORD exit_code = 0;
            if (!run_in_new_window(command_line, workspace.primary_root().path, exit_code)) {
                out_line(red("无法打开独立更新窗口，已取消更新（未改动任何文件）。"));
                return true;
            }
            if (exit_code == STILL_ACTIVE) {
                out_line(yellow("已离开等待，更新窗口仍在后台独立运行；可稍后查看该窗口结果。"));
            } else if (exit_code == 0) {
                out_line(green("✓ ") + "更新窗口已结束；若已安装新版本，请退出当前旧窗口并重新启动 CMDAgent。");
            } else {
                out_line(yellow("更新窗口已关闭（退出码 ") + std::to_string(exit_code) + "）；请查看更新窗口内的提示。");
            }
            return true;
        }
        if (command == "/window") {
            launch_client_in_new_shell(current_executable_path(), config.path, workspace.primary_root().path, true);
            return true;
        }
        out_line(yellow("未知命令：") + command + dim("；输入 /help 查看可用命令。"));
        return true;
    };

    auto append_cancel_notice = [&]() {
        if (!agent.messages().is_array() || agent.messages().empty()) return;
        const json& last = agent.messages().back();
        if (last.is_object() && last.value("role", std::string()) == "user") {
            json messages = agent.messages();
            messages.push_back({{"role", "assistant"}, {"content", "[本轮已被用户取消，未完成回复]"}});
            agent.set_messages(std::move(messages));
        }
    };

    while (true) {
        // 每次回到输入行都清理上一轮任务留下的取消标志，避免影响后续斜杠命令或新任务。
        set_cancel_requested(false);
        g_cancel_presses.store(0);
        g_exit_requested.store(false);
        g_prompt_active.store(true);
        const bool full = permissions.mode() == PermissionMode::Full;
        const std::string prompt = "\n" + paint(full ? "1;31" : "1;36", full ? (g_vt_enabled ? "▶" : ">") : (g_vt_enabled ? "❯" : ">")) + (full ? paint("1;31", " [full]") : "") + " ";
        std::string line;
        if (!read_repl_input(prompt, input_history, line)) {
            g_prompt_active.store(false);
            if (g_exit_requested.load()) out_line(dim("已退出。"));
            else out_line(dim("输入已结束，退出。"));
            break;
        }
        g_prompt_active.store(false);
        std::string user_input = trim(line);
        if (user_input.empty()) continue;
        const UsageStats turn_usage_before = agent.usage();
        const auto turn_started = std::chrono::steady_clock::now();
        try {
            // ! 直接执行本地 Shell 命令（不经过模型与审批）。
            if (user_input.starts_with("!")) {
                const std::string command_line = trim(user_input.substr(1));
                if (command_line.empty()) { out_line("用法：!<命令>，例如 !dir 或 !git status"); continue; }
                set_cancel_requested(false);
                g_cancel_presses.store(0);
                out_line(dim("$ ") + command_line);
                renderer.spinner.start("执行中");
                ExecutionResult result;
                try {
                    result = shell_executor.execute(command_line, config.commands.default_shell, {}, 0, true);
                } catch (...) {
                    renderer.spinner.stop();
                    throw;
                }
                renderer.spinner.stop();
                if (!result.stdout_text.empty()) out(result.stdout_text + (result.stdout_text.back() == '\n' ? "" : "\n"));
                if (!result.stderr_text.empty()) out(red(result.stderr_text) + (result.stderr_text.back() == '\n' ? "" : "\n"));
                std::ostringstream duration;
                duration.setf(std::ios::fixed);
                duration.precision(2);
                duration << result.duration_seconds;
                if (result.timed_out) out_line(yellow("命令超时") + dim(" · " + duration.str() + "s"));
                else if (result.exit_code == 0) out_line(green("✓ 退出码 0") + dim(" · " + duration.str() + "s"));
                else out_line(red("退出码 " + std::to_string(result.exit_code)) + dim(" · " + duration.str() + "s"));
                continue;
            }
            // # 把内容追加到项目记忆文件并立即重新加载。
            if (user_input.starts_with("#")) {
                const std::string note = trim(user_input.substr(1));
                if (note.empty()) { out_line("用法：#<记忆内容>，例如 #这个项目用 zig 编译"); continue; }
                try {
                    const fs::path target = append_project_memory(config, workspace, note);
                    agent.reload_skills();
                    out_line(green("✓ ") + "已写入项目记忆：" + path_text(target) + dim("（后续对话自动加载）"));
                } catch (const std::exception& error) {
                    out_line(red("写入记忆失败：") + error.what());
                }
                continue;
            }
            std::string pending_task;
            if (user_input.starts_with("/")) {
                if (!handle_command(user_input, pending_task)) break;
                if (pending_task.empty()) continue;
                user_input = pending_task;
            }
            // 消息末尾 -强度：只剥离合法档位，作为本对话后续持续生效的思考强度覆盖。
            const TrailingReasoningEffort trailing_effort = extract_trailing_reasoning_effort(user_input);
            if (trailing_effort.effort.has_value()) {
                if (*trailing_effort.effort == "auto") {
                    session_reasoning_effort.clear();
                    sync_reasoning_effort();
                    out_line(green("✓ ") + "本对话思考强度已恢复模型默认：" +
                             bold(reasoning_effort_display(resolve_reasoning_effort(config, session_reasoning_effort))));
                } else {
                    session_reasoning_effort = *trailing_effort.effort;
                    sync_reasoning_effort();
                    out_line(green("✓ ") + "本对话思考强度已切换为：" + bold(session_reasoning_effort) +
                             dim("（从现在起本对话持续生效；-auto 恢复模型默认）"));
                }
                save_session(config, store, session_id, agent, workspace, session_reasoning_effort);
                user_input = trailing_effort.prompt;
                if (trim(user_input).empty()) continue;
            }
            user_input = auto_attach_dropped_paths(workspace, user_input);
            const MentionExpansion mention = expand_file_mentions(workspace, user_input, static_cast<std::size_t>(std::max(1, config.context.max_file_chars)));
            if (!mention.attached.empty()) {
                std::string joined;
                for (const std::string& name : mention.attached) { if (!joined.empty()) joined += "、"; joined += name; }
                out_line(dim("已引用：" + joined));
            }
            if (!mention.missing.empty()) {
                std::string joined;
                for (const std::string& name : mention.missing) { if (!joined.empty()) joined += "、"; joined += name; }
                out_line(yellow("提示：未找到引用的工作区文件/目录：") + joined);
            }
            user_input = mention.text;
            if (trim(config.api.model).empty()) {
                out_line(yellow("当前供应商 [") + config.api.provider + "] 尚未指定模型，请先用 /models 或 /model 选择模型（不会自动使用其他供应商的模型）。");
                continue;
            }
            set_cancel_requested(false);
            g_cancel_presses.store(0);
            sync_reasoning_effort();
            renderer.begin_turn();
            const std::string result = agent.run(user_input);
            renderer.finish_turn();
            if (!renderer.anything) out("\n" + result + "\n");
            {
                const double seconds = elapsed_seconds(turn_started);
                last_turn_usage = usage_delta(turn_usage_before, agent.usage());
                last_turn_seconds = seconds;
                print_turn_usage(turn_usage_before, agent.usage(), seconds, agent);
            }
            save_session(config, store, session_id, agent, workspace, session_reasoning_effort);
        } catch (const CancelledByUser& error) {
            renderer.finish_turn();
            append_cancel_notice();
            out("\n" + yellow("■ 已取消") + dim(std::string("：") + error.what()) + "\n");
            print_turn_usage(turn_usage_before, agent.usage(), elapsed_seconds(turn_started), agent);
            save_session(config, store, session_id, agent, workspace, session_reasoning_effort);
        } catch (const AgentError& error) {
            renderer.finish_turn();
            err_line(red("错误：") + error.what());
            print_turn_usage(turn_usage_before, agent.usage(), elapsed_seconds(turn_started), agent);
            save_session(config, store, session_id, agent, workspace, session_reasoning_effort);
        } catch (const std::exception& error) {
            renderer.finish_turn();
            err_line(red("错误：") + error.what());
            print_turn_usage(turn_usage_before, agent.usage(), elapsed_seconds(turn_started), agent);
        }
    }
    save_session(config, store, session_id, agent, workspace, session_reasoning_effort);
    return 0;
}

// ---------------------------------------------------------------------------
// 子命令
// ---------------------------------------------------------------------------

int run_task_command(AppConfig& config, const Options& options) {
    std::string task;
    for (std::size_t index = 0; index < options.positional.size(); ++index) {
        if (index) task.push_back(' ');
        task += options.positional[index];
    }
    if (trim(task).empty()) throw ConfigError("用法：CMDAgent run <任务内容>");
    WorkspaceManager workspace(config);
    for (const std::string& dir : options.add_dirs) {
        const fs::path path = normalized_path(wide_from_utf8(dir));
        if (fs::is_directory(path)) workspace.add_root(path, true, true);
        else out_line(yellow("提示：--add-dir 指定的目录不存在，已忽略：") + path_text(path));
    }
    SkillManager skills(config);
    auto client = std::make_shared<OpenAIClient>(config.api);
    ConsoleRenderer renderer;
    renderer.show_reasoning = options.show_reasoning.value_or(config.ui.show_reasoning);
    PermissionManager permissions(config, console_approver(config, options.non_interactive || !stdin_is_console()), client,
                                  [&renderer](const std::string& event, const json& data) { renderer.handle(event, data); });
    if (options.mode.has_value()) permissions.set_mode(*options.mode);
    McpManager mcp(config, workspace.primary_root().path);
    mcp.start_all();
    Agent agent(config, client, workspace, skills, permissions,
                [&renderer](const std::string& event, const json& data) { renderer.handle(event, data); }, &mcp,
                console_questioner(options.non_interactive || !stdin_is_console()));
    SessionStore store(config.base_dir() / wide_from_utf8(config.session.dir));

    std::string session_id = unique_session_id(store);
    std::string session_reasoning_effort;
    // 与交互式会话一致：恢复会话保存的工作区（/add-dir 等），避免 run --resume 丢失附加目录。
    auto restore_ws = [&](const json& record) {
        std::vector<WorkspaceRoot> saved;
        if (record.contains("workspaces") && record.at("workspaces").is_array()) {
            for (const json& item : record.at("workspaces")) {
                if (!item.is_object()) continue;
                WorkspaceRoot root;
                root.path = item.value("path", "");
                if (trim(root.path).empty()) continue;
                root.read = item.value("read", true);
                root.write = item.value("write", false);
                saved.push_back(std::move(root));
            }
        }
        if (saved.empty()) return;
        const std::size_t total = saved.size();
        const std::vector<fs::path> missing = workspace.restore_roots(saved);
        for (const fs::path& path : missing) out_line(yellow("提示：该对话保存的工作区已不存在，已跳过：") + path_text(path));
        if (missing.size() >= total) workspace.reset_to_config();
    };
    if (!options.resume_id.empty()) {
        const auto info = store.find(options.resume_id);
        if (info.has_value()) {
            const auto record = store.load(info->id);
            if (record.has_value()) {
                json messages = record->contains("messages") ? record->at("messages") : json::array();
                agent.set_messages(std::move(messages));
                restore_ws(*record);
                session_id = info->id;
                if (record->contains("reasoning_effort") && record->at("reasoning_effort").is_string()) {
                    const std::optional<std::string> saved = parse_reasoning_effort(record->at("reasoning_effort").get<std::string>(), false);
                    if (saved.has_value()) session_reasoning_effort = *saved;
                }
            }
        } else out_line(yellow("未找到会话：") + options.resume_id + "，已开始新会话。");
    } else if (options.continue_latest) {
        const auto info = store.latest(workspace.primary_root().path);
        if (info.has_value()) {
            const auto record = store.load(info->id);
            if (record.has_value()) {
                json messages = record->contains("messages") ? record->at("messages") : json::array();
                agent.set_messages(std::move(messages));
                restore_ws(*record);
                session_id = info->id;
                if (record->contains("reasoning_effort") && record->at("reasoning_effort").is_string()) {
                    const std::optional<std::string> saved = parse_reasoning_effort(record->at("reasoning_effort").get<std::string>(), false);
                    if (saved.has_value()) session_reasoning_effort = *saved;
                }
            }
        }
    }
    sync_reasoning_effort(config, session_reasoning_effort);
    if (trim(config.api.model).empty()) {
        throw ConfigError("当前供应商 [" + config.api.provider + "] 尚未指定模型，请先指定模型（例如 --model <模型> 或在交互会话中用 /models、/model 选择）。");
    }
    const std::string attached_task = auto_attach_dropped_paths(workspace, task);
    const MentionExpansion mention = expand_file_mentions(workspace, attached_task, static_cast<std::size_t>(config.context.max_file_chars > 0 ? config.context.max_file_chars : 8000));
    if (!mention.attached.empty()) {
        std::string joined;
        for (const std::string& name : mention.attached) { if (!joined.empty()) joined += "、"; joined += name; }
        out_line(dim("已引用：" + joined));
    }
    set_cancel_requested(false);
    g_cancel_presses.store(0);
    renderer.begin_turn();
    const UsageStats task_usage_before = agent.usage();
    const auto task_started = std::chrono::steady_clock::now();
    try {
        const std::string result = agent.run(mention.text, options.max_iterations);
        renderer.finish_turn();
        if (!renderer.anything) out("\n" + result + "\n");
        print_turn_usage(task_usage_before, agent.usage(), elapsed_seconds(task_started), agent);
        save_session(config, store, session_id, agent, workspace, session_reasoning_effort);
        return 0;
    } catch (const CancelledByUser& error) {
        renderer.finish_turn();
        err_line(yellow("已取消：") + error.what());
        print_turn_usage(task_usage_before, agent.usage(), elapsed_seconds(task_started), agent);
        save_session(config, store, session_id, agent, workspace, session_reasoning_effort);
        return 130;
    }
}

int models_command(AppConfig& config, const Options& options) {
    const std::string query = options.positional.empty() ? "" : options.positional.front();
    if (stdout_is_console() && options.limit == 0) {
        browse_models(config, query);
        return 0;
    }
    print_models_plain(config, query, options.limit, options.select);
    return 0;
}

int init_command(const Options& options) {
    const fs::path workspace = normalized_path(fs::path(wide_from_utf8(options.workspace)));
    if (!fs::is_directory(workspace)) throw ConfigError("工作区不存在或不是目录：" + path_text(workspace));
    if (fs::is_regular_file(options.config_path) && !options.force) {
        out_line("配置文件已存在：" + path_text(options.config_path));
        std::string answer;
        if (!prompt_line("输入 YES 覆盖配置，其他输入取消：", answer) || !iequals(trim(answer), "YES")) {
            out_line("已取消。");
            return 1;
        }
    }
    json data = default_config_data(workspace, user_skills_directory());
    data["api"]["base_url"] = options.base_url;
    data["api"]["model"] = options.model;
    data["api"]["api_key"] = options.api_key;
    if (!options.provider.empty()) data["api"]["provider"] = options.provider;
    data["api"]["recent_models"] = json::array({options.model});
    AppConfig config = AppConfig::from_json(options.config_path, data);
    if (!config.persist()) throw ConfigError("无法保存配置文件：" + path_text(config.path));
    out_line("已创建配置：" + path_text(config.path));
    out_line("主工作区：" + path_text(workspace));
    out_line("当前模型：" + config.active_model_label());
    if (trim(config.api.api_key).empty()) {
        out_line("请设置 " + config.api.api_key_env + " 环境变量，或运行 CMDAgent 后在交互会话中输入 /setup 完成快速设置。");
    } else {
        out_line("API Key 已写入配置；可运行 CMDAgent 后在交互会话中输入 /setup 修改供应商与模型。");
    }
    return 0;
}

int sessions_command(AppConfig& config) {
    SessionStore store(config.base_dir() / wide_from_utf8(config.session.dir));
    print_sessions(store, "");
    return 0;
}

// 隐藏子命令 panel：由 /model、/models 等命令在新窗口中启动，运行单个面板后关闭。
int panel_command(AppConfig& config, const Options& options) {
    const std::string name = options.positional.empty() ? "" : lower_ascii(options.positional.front());
    std::vector<std::string> args;
    if (options.positional.size() > 1) args.assign(options.positional.begin() + 1, options.positional.end());
    if (name == "help") {
        out(repl_help());
        pause_before_close();
        return 0;
    }
    if (name == "model") {
        print_model_panel(config);
        pause_before_close();
        return 0;
    }
    if (name == "provider" || name == "providers") {
        print_provider_panel(config);
        pause_before_close();
        return 0;
    }
    if (name == "models") {
        int code = 0;
        try {
            browse_models(config, args.empty() ? "" : args.front());
        } catch (const std::exception& error) {
            out_line(red("错误：") + error.what());
            code = 1;
        }
        pause_before_close();
        return code;
    }
    if (name == "sessions") {
        SessionStore store(config.base_dir() / wide_from_utf8(config.session.dir));
        print_sessions(store, "");
    } else if (name == "skills") {
        print_skills(config);
    } else if (name == "setup") {
        interactive_setup(config);
    } else if (name == "doctor") {
        const int code = run_doctor(config);
        pause_before_close();
        return code;
    } else if (name == "update") {
        std::vector<std::string> update_args = args;
        if (options.force) update_args.push_back("--force");
        if (options.check) update_args.push_back("--check");
        const int code = run_update_panel(config, update_args);
        pause_before_close();
        return code;
    } else {
        err_line("未知面板：" + name + "；可用：model、provider、models、sessions、skills、help、setup、doctor、update");
        pause_before_close();
        return 1;
    }
    pause_before_close();
    return 0;
}

// 首次运行 EULA：交互终端需输入“同意”/“AGREE”；非交互自动化首次运行需显式 --accept-eula。
bool ensure_eula_accepted(bool accept_flag) {
    if (is_eula_accepted()) return true;
    if (accept_flag) {
        if (!record_eula_accepted()) {
            err_line("错误：无法写入 EULA 接受记录：" + path_text(eula_record_path()));
            return false;
        }
        out_line(green("✓ ") + "已接受 EULA（--accept-eula） · " + dim(copyright_notice()));
        return true;
    }
    if (!stdin_is_console() || !stdout_is_console()) {
        std::cerr << "错误：首次运行需先阅读并接受 CMDAgent 最终用户许可协议（EULA）。\n\n"
                  << eula_text()
                  << "\n请先在交互终端启动并输入“同意”，或在命令行追加 --accept-eula 表示已阅读并同意。\n";
        return false;
    }
    out("\n" + paint("1;36", "CMDAgent 最终用户许可协议（EULA 1.0）") + "\n");
    out(paint("36", "──────────────────────────────────────────────────────────────────────") + "\n\n");
    out(eula_text());
    out("\n");
    std::string answer;
    if (!prompt_line(cyan("请输入 同意 或 AGREE 表示接受；输入其他内容将退出："), answer)) {
        out_line(yellow("未接受 EULA，已退出。"));
        return false;
    }
    answer = trim(answer);
    if (!(answer == "同意" || iequals(answer, "agree") || iequals(answer, "i agree"))) {
        out_line(yellow("未接受 EULA，已退出。"));
        return false;
    }
    if (!record_eula_accepted()) {
        out_line(red("错误：无法写入 EULA 接受记录：") + path_text(eula_record_path()));
        return false;
    }
    out_line(green("✓ ") + "已接受 EULA，接受记录已保存到 Data\\eula.json");
    out_line(dim("  " + copyright_notice()));
    return true;
}

} // namespace

ReplInputLayout layout_repl_input(const std::string& prompt, const std::wstring& buffer, std::size_t cursor, int width) {
    if (width < 10) width = 80;
    const std::wstring prompt_wide = wide_from_utf8(prompt);
    std::wstring rendered_wide;
    rendered_wide.reserve(prompt_wide.size() + buffer.size() + 32);
    int row = 0;
    int row_cells = 0;
    int escape_state = 0; // 1=刚读到 ESC；2=正在 CSI 序列中
    auto append_prompt = [&](wchar_t wc) {
        if (escape_state == 1) {
            rendered_wide.push_back(wc);
            escape_state = (wc == L'[') ? 2 : 0;
            return;
        }
        if (escape_state == 2) {
            rendered_wide.push_back(wc);
            if (wc >= L'@' && wc <= L'~') escape_state = 0;
            return;
        }
        if (wc == 27) { rendered_wide.push_back(wc); escape_state = 1; return; }
        const int cells = wchar_display_cells(wc);
        if (cells > 0 && row_cells + cells > width && row_cells > 0) {
            rendered_wide += L"\r\n";
            ++row;
            row_cells = 0;
        }
        rendered_wide.push_back(wc);
        row_cells += std::max(0, cells);
    };
    for (wchar_t wc : prompt_wide) append_prompt(wc);
    int cursor_row = row;
    int cursor_col = row_cells;
    bool trailing_newline = false;
    for (std::size_t index = 0; index < buffer.size();) {
        const wchar_t wc = buffer[index];
        const bool surrogate_pair = wc >= 0xD800 && wc <= 0xDBFF && index + 1 < buffer.size() &&
                                    buffer[index + 1] >= 0xDC00 && buffer[index + 1] <= 0xDFFF;
        const std::size_t units = surrogate_pair ? 2 : 1;
        const int cells = wc == L'\t' ? 4 : (surrogate_pair ? 2 : wchar_display_cells(wc));
        if (index == cursor) {
            if (row_cells >= width) { cursor_row = row + 1; cursor_col = 0; }
            else { cursor_row = row; cursor_col = row_cells; }
        }
        if (wc == L'\t') {
            for (int k = 0; k < 4; ++k) {
                if (row_cells + 1 > width && row_cells > 0) { rendered_wide += L"\r\n"; ++row; row_cells = 0; }
                rendered_wide.push_back(L' ');
                ++row_cells;
            }
            ++index;
            continue;
        }
        if (cells > 0 && row_cells + cells > width && row_cells > 0) {
            rendered_wide += L"\r\n";
            ++row;
            row_cells = 0;
        }
        rendered_wide.append(buffer, index, units);
        row_cells += std::max(0, cells);
        index += units;
    }
    if (cursor >= buffer.size()) {
        if (row_cells >= width) {
            rendered_wide += L"\r\n";
            ++row;
            row_cells = 0;
            cursor_row = row;
            cursor_col = 0;
            trailing_newline = true;
        } else {
            cursor_row = row;
            cursor_col = row_cells;
        }
    }
    return ReplInputLayout{utf8_from_wide(rendered_wide), cursor_row, cursor_col, row, trailing_newline};
}

int run_cli(const std::vector<std::string>& arguments) {
    const Options options = parse_options(arguments);
    if (options.version) {
        out("CMDAgent Native " + std::string(kVersion) + "\n");
        out(copyright_notice() + "\n");
        return 0;
    }
    if (options.help) {
        out(usage_text());
        return 0;
    }
    enable_virtual_terminal(options.no_color);
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    if (stdin_is_console()) {
        // 确保任务运行期间 Ctrl+C 以控制台事件形式送达处理器（而不是被当作普通输入字符缓冲）。
        HANDLE input_handle = GetStdHandle(STD_INPUT_HANDLE);
        DWORD input_mode = 0;
        if (input_handle != nullptr && input_handle != INVALID_HANDLE_VALUE && GetConsoleMode(input_handle, &input_mode)) {
            if ((input_mode & ENABLE_PROCESSED_INPUT) == 0) SetConsoleMode(input_handle, input_mode | ENABLE_PROCESSED_INPUT);
        }
    }
    {
        // 用户数据在 Data、临时文件在 Temp、提示词在 Prompt：启动时确保目录与默认模板就绪。
        std::error_code temp_error;
        fs::create_directories(app_temp_directory(), temp_error);
        temp_error.clear();
        fs::create_directories(user_skills_directory(), temp_error);
        ensure_prompt_files();
    }
    if (!ensure_eula_accepted(options.accept_eula)) return 3;
    if (options.command == "init") return init_command(options);
    AppConfig config = load_or_create_config(options.config_path);
    if (options.no_command_window) config.ui.command_window = false;
    if (options.provider_explicit || options.model_explicit) {
        try {
            const std::string previous_provider = config.api.provider;
            const std::string previous_label = config.active_model_label();
            const ProviderConfig* target_provider = nullptr;
            if (options.provider_explicit) {
                std::string target = trim(options.provider);
                if (is_digits(target)) {
                    const std::size_t index = safe_stoul(target);
                    if (index < 1 || index > config.providers.size()) throw ConfigError("无效的供应商序号：" + options.provider);
                    target = config.providers[index - 1].name;
                }
                target_provider = config.find_provider(target);
                if (!target_provider) throw ConfigError("未知供应商：" + options.provider + "（输入 /provider 查看已配置的供应商）。");
            }
            if (options.model_explicit) {
                // 搭配 --provider 时按该供应商执行；--model 自带 [供应商] / 供应商: 前缀时以前缀为准。
                if (target_provider) {
                    std::string provider_name = target_provider->name;
                    std::string model = trim(options.model);
                    bool explicit_prefix = model.starts_with("[");
                    if (!explicit_prefix) {
                        const std::size_t colon = model.find(':');
                        explicit_prefix = colon != std::string::npos && config.find_provider(trim(model.substr(0, colon)));
                    }
                    if (explicit_prefix) {
                        const ModelSelection selection = config.parse_model_selection(model);
                        provider_name = selection.provider;
                        model = selection.model;
                    }
                    config.select_model(provider_name, model);
                } else {
                    const ModelSelection selection = config.parse_model_selection(options.model);
                    config.select_model(selection.provider, selection.model);
                }
            } else {
                config.switch_provider(target_provider->name);
            }
            config.persist();
            if (!iequals(previous_provider, config.api.provider)) out_line(green("✓ ") + "已切换供应商：" + bold("[" + config.api.provider + "]"));
            if (!iequals(previous_label, config.active_model_label())) out_line(green("✓ ") + "已切换模型：" + bold(config.active_model_label()));
        } catch (const ConfigError& error) {
            throw ConfigError(std::string("启动参数错误：") + error.what());
        }
    }
    if (options.command == "doctor") {
        const int code = run_doctor(config);
        if (stdin_is_console() && stdout_is_console()) pause_before_close();
        return code;
    }
    if (options.command == "panel") return panel_command(config, options);
    if (options.command == "models") return models_command(config, options);
    if (options.command == "skills") { print_skills(config); return 0; }
    if (options.command == "check") { print_check(config); return 0; }
    if (options.command == "sessions") return sessions_command(config);
    if (options.command == "window") {
        launch_client_in_new_shell(current_executable_path(), config.path, WorkspaceManager(config).primary_root().path, true);
        return 0;
    }
    if (options.command == "run") return run_task_command(config, options);
    ReplOptions repl_options;
    repl_options.non_interactive = options.non_interactive;
    repl_options.continue_latest = options.continue_latest;
    repl_options.resume_id = options.resume_id;
    repl_options.mode = options.mode;
    repl_options.show_reasoning = options.show_reasoning;
    repl_options.add_dirs = options.add_dirs;
    return repl(config, repl_options);
}

} // namespace cmdagent
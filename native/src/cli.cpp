#include "cmdagent/cli.hpp"

#include <conio.h>
#include <cctype>
#include <cstdio>

#include "cmdagent/agent.hpp"
#include "cmdagent/session.hpp"
#include "cmdagent/skills.hpp"

#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif

namespace cmdagent {
namespace {

const char* kVersion = "0.2.0";

// ---------------------------------------------------------------------------
// 颜色与输出
// ---------------------------------------------------------------------------

bool g_color = false;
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
    HANDLE handle = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &mode)) {
        SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_PROCESSED_OUTPUT);
        g_color = true;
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
        if (!stdout_is_console()) return;
        stop();
        label_ = label;
        started_ = std::chrono::steady_clock::now();
        running_.store(true);
        thread_ = std::thread([this] { run(); });
    }
    void stop() {
        if (!running_.exchange(false)) return;
        if (thread_.joinable()) thread_.join();
        std::lock_guard<std::mutex> lock(g_output_mutex);
        std::cout << "\r\x1b[2K" << std::flush;
    }
    void set_label(const std::string& label) { label_ = label; }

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
            std::cout << "\r\x1b[2K" << cyan(frames[frame % 10]) << " " << dim(label_ + "…") << dim(buffer) << std::flush;
            ++frame;
            std::this_thread::sleep_for(std::chrono::milliseconds(90));
        }
    }
    std::atomic<bool> running_{false};
    std::thread thread_;
    std::string label_;
    std::chrono::steady_clock::time_point started_{};
};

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
    out("\n" + green("⏺ ") + bold(name) + "(" + cyan(detail) + ")\n");
    if (name == "edit_file") {
        const std::string old_text = arg("old_string");
        const std::string new_text = arg("new_string");
        out("   " + red("- " + collapse(old_text, 100)) + "\n");
        out("   " + green("+ " + collapse(new_text, 100)) + "\n");
    }
}

void result_line(const std::string& summary) { out("  " + gray("⎿ ") + summary + "\n"); }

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
        const std::string body = trim(stdout_text).empty() ? stderr_text : stdout_text;
        if (!trim(body).empty()) {
            const std::string preview = first_lines(body, 6, 600);
            if (!preview.empty()) out(preview + "\n");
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

int read_choice_key() {
    if (stdin_is_console()) {
        const wint_t ch = _getwch();
        if (ch == 3) return 3;
        if (ch > 0x7f) return 0;
        return static_cast<int>(ch);
    }
    const int ch = std::cin.get();
    return ch == EOF ? 'n' : ch;
}

Approver console_approver(AppConfig& config, bool non_interactive) {
    (void)config;
    return [non_interactive](const PermissionRequest& request, const std::string& smart_comment) -> ApprovalResult {
        out("\n" + yellow("────────────────────────────────────────────────────────────") + "\n");
        out("  " + yellow("需要授权") + " · " + bold(request.title) + "\n");
        std::istringstream lines(request.detail);
        std::string line;
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            out("  " + bold(line) + "\n");
        }
        for (const std::string& reason : request.reasons) out("  " + dim("• ") + reason + "\n");
        for (const Risk& risk : request.risks) out("  " + red("⚠ [" + risk.category + "] " + risk.title) + dim("：" + risk.detail) + "\n");
        if (!smart_comment.empty()) out("  " + yellow("智能审批意见：") + smart_comment + "\n");
        if (!request.remember_label.empty()) out("  " + dim("选择 s / a 将记住：" + request.remember_label) + "\n");
        if (non_interactive) {
            out("  " + dim("非交互模式：已自动拒绝。") + "\n");
            return {ApprovalDecision::Deny, "非交互模式自动拒绝"};
        }
        out("  " + green("[y]") + " 仅本次   " + cyan("[s]") + " 本会话始终允许   " + magenta("[a]") + " 永久允许（写入配置）   " + red("[n]") + " 拒绝\n");
        while (true) {
            out("  " + bold("选择") + " [y/s/a/n]: ");
            const int key = read_choice_key();
            if (key == 3) {
                out("\n");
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

// ---------------------------------------------------------------------------
// 模型浏览（分页）
// ---------------------------------------------------------------------------

bool prompt_line(const std::string& prompt, std::string& line) {
    out(prompt);
    if (!std::getline(std::cin, line)) return false;
    return true;
}

bool select_model(AppConfig& config, const std::string& id) {
    config.set_model(id);
    const bool saved = config.persist();
    out_line(green("✓ ") + "已切换模型：" + bold(id) + (saved ? "" : yellow("（配置保存失败，本次运行仍生效）")));
    return true;
}

// 分页浏览模型：n 下一页、p 上一页、/关键词 筛选、序号 选择、r 刷新、q 取消。
bool browse_models(AppConfig& config, IApiClient& client, const std::string& initial_query, int page_size = 15) {
    out(dim("正在获取模型列表…"));
    std::vector<ModelInfo> all = client.list_models();
    out("\r\x1b[2K");
    if (all.empty()) {
        out_line(yellow("供应商返回的模型列表为空。"));
        return false;
    }
    std::string filter = trim(initial_query);
    std::size_t page = 0;
    bool positioned = false;
    while (true) {
        const std::vector<ModelInfo> matched = filter_models(all, filter, 0);
        if (!positioned) {
            positioned = true;
            for (std::size_t index = 0; index < matched.size(); ++index) {
                if (iequals(matched[index].id, config.api.model)) { page = index / static_cast<std::size_t>(page_size); break; }
            }
        }
        const std::size_t total_pages = matched.empty() ? 1 : (matched.size() + static_cast<std::size_t>(page_size) - 1) / static_cast<std::size_t>(page_size);
        if (page >= total_pages) page = total_pages - 1;
        const std::size_t begin = page * static_cast<std::size_t>(page_size);
        const std::size_t end = std::min(matched.size(), begin + static_cast<std::size_t>(page_size));
        out("\n");
        std::string header = bold("模型列表") + dim(" · 共 " + std::to_string(matched.size()) + " 个");
        if (!filter.empty()) header += dim(" · 筛选 “" + filter + "”");
        header += dim(" · 第 " + std::to_string(page + 1) + "/" + std::to_string(total_pages) + " 页");
        out_line(header);
        for (std::size_t index = begin; index < end; ++index) {
            char number[24];
            std::snprintf(number, sizeof(number), "%4zu.", index + 1);
            std::string row = dim(number) + " " + matched[index].id;
            if (!matched[index].owned_by.empty()) row += dim("  [" + matched[index].owned_by + "]");
            if (iequals(matched[index].id, config.api.model)) row += "  " + green("← 当前");
            out_line(row);
        }
        if (end < matched.size()) out_line(dim("  … 还有 " + std::to_string(matched.size() - end) + " 个，输入 n 查看下一页"));
        if (matched.empty()) out_line(yellow("  没有匹配当前筛选的模型；输入 b 清空筛选。"));
        out_line(dim("操作：") + "序号" + dim(" 切换模型 · ") + "n" + dim(" 下一页 · ") + "p" + dim(" 上一页 · ") + "/关键词" +
                 dim(" 筛选 · ") + "r" + dim(" 刷新 · ") + "q" + dim(" 取消"));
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
            out_line(dim("已取消，模型未改变。"));
            return false;
        } else if (choice == "b" || choice == "back") {
            filter.clear();
            page = 0;
        } else if (choice == "r" || choice == "refresh") {
            out(dim("正在刷新模型列表…"));
            all = client.list_models();
            out("\r\x1b[2K");
            positioned = false;
        } else if (choice.starts_with("/")) {
            filter = trim(choice.substr(1));
            page = 0;
        } else if (is_digits(choice)) {
            std::size_t index = 0;
            try { index = static_cast<std::size_t>(std::stoul(choice)); } catch (const std::exception&) { index = 0; }
            if (index >= 1 && index <= matched.size()) return select_model(config, matched[index - 1].id);
            out_line(yellow("无效序号，请输入当前筛选结果中的编号（1-" + std::to_string(matched.size()) + "）。"));
        } else {
            bool exact = false;
            for (const ModelInfo& model : all) {
                if (iequals(model.id, choice)) {
                    select_model(config, model.id);
                    exact = true;
                    break;
                }
            }
            if (!exact) out_line(yellow("未知操作。可用：序号 / n / p / /关键词 / r / q"));
        }
    }
}

void print_models_plain(AppConfig& config, IApiClient& client, const std::string& query, int limit, bool select) {
    const std::vector<ModelInfo> models = client.search_models(query, limit > 0 ? limit : 50);
    if (models.empty()) {
        out_line("未找到匹配模型：" + (query.empty() ? "(全部)" : query));
        return;
    }
    out_line("供应商模型（" + std::to_string(models.size()) + " 条结果，当前模型：" + config.api.model + "）：");
    for (std::size_t index = 0; index < models.size(); ++index) {
        char number[24];
        std::snprintf(number, sizeof(number), "%4zu.", index + 1);
        out_line(std::string(number) + " " + models[index].id + (models[index].owned_by.empty() ? "" : "  [" + models[index].owned_by + "]"));
    }
    if (!select) return;
    std::string answer;
    if (!prompt_line("输入序号保存为当前模型（留空取消）：", answer)) return;
    answer = trim(answer);
    if (answer.empty()) { out_line("已取消，配置未修改。"); return; }
    if (!is_digits(answer)) throw ConfigError("无效的模型序号。");
    const std::size_t selected = static_cast<std::size_t>(std::stoul(answer));
    if (selected < 1 || selected > models.size()) throw ConfigError("无效的模型序号。");
    select_model(config, models[selected - 1].id);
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
    std::vector<WorkspaceRoot> fixed;
    for (const WorkspaceRoot& root : config.workspaces) {
        const fs::path path = config.resolve_path(root.path);
        std::error_code error;
        if (fs::exists(path, error) && fs::is_directory(path, error)) {
            fixed.push_back(root);
            continue;
        }
        const fs::path replacement = detect_project_root(fs::current_path());
        out(yellow("提示：") + "配置中的工作区不存在，已临时改用 " + path_text(replacement) + dim("（原路径：" + root.path + "）") + "\n");
        fixed.push_back({path_text(replacement), root.read, root.write});
        changed = true;
    }
    if (changed) {
        config.workspaces = fixed;
        json array = json::array();
        for (const WorkspaceRoot& root : fixed) array.push_back({{"path", root.path}, {"read", root.read}, {"write", root.write}});
        config.data["workspaces"] = array;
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
    const fs::path skills = discover_skill_path(project_root);
    AppConfig config = create_default_config(path, project_root, skills);
    out("已自动创建配置：" + path_text(config.path) + "\n主工作区：" + path_text(project_root) + "\n");
    return config;
}

void print_skills(AppConfig& config) {
    SkillManager manager(config);
    if (manager.skills().empty()) out_line("未加载到 Skill。");
    for (const Skill& skill : manager.skills()) {
        out_line("- " + skill.name + ": " + skill.description + "\n  " + dim(path_text(skill.path)));
    }
    for (const std::string& warning : manager.warnings()) err_line("警告：" + warning);
    out_line("共 " + std::to_string(manager.skills().size()) + " 个 Skill。");
}

void print_check(AppConfig& config) {
    WorkspaceManager workspace(config);
    SkillManager skills(config);
    std::string key_source = "未配置";
    if (const auto value = environment_value(config.api.api_key_env)) {
        if (!trim(*value).empty()) key_source = "环境变量 " + config.api.api_key_env;
    }
    if (key_source == "未配置" && !config.api.api_key.empty()) key_source = "配置文件";
    out_line("配置文件：" + path_text(config.path));
    out_line("Base URL：" + config.api.base_url);
    out_line("模型：" + config.api.model + (config.api.recent_models.size() > 1 ? "（最近使用 " + std::to_string(config.api.recent_models.size()) + " 个）" : ""));
    out_line("API Key：" + key_source);
    out_line(std::string("权限模式：") + permission_mode_name(config.permissions.mode) + "（" + permission_mode_label(config.permissions.mode) +
             "），永久允许规则 " + std::to_string(config.permissions.always_allow.size()) + " 条");
    out_line("默认 Shell：" + config.commands.default_shell + "，最大迭代：" + std::to_string(config.agent.max_iterations) +
             "，历史上限：" + std::to_string(config.agent.max_history_chars) + " 字符");
    out_line("工作区：");
    out_line(workspace.describe());
    out_line("允许命令数：" + std::to_string(config.commands.allowed_executables.size()) + "，Skill 数：" + std::to_string(skills.skills().size()));
    for (const std::string& warning : skills.warnings()) out_line("Skill 警告：" + warning);
    out_line("会话目录：" + session_dir_text(config));
    out_line("临时目录：" + path_text(app_temp_directory()));
    out_line("配置检查通过；未发起网络请求。");
}

void clear_screen() {
    if (!stdout_is_console()) return;
    // VT：清屏 + 清空回滚缓冲 + 光标回到左上角。
    out("\x1b[2J\x1b[3J\x1b[H");
}

// 把一段已保存会话的完整对话记录打印到窗口（用户消息 + 助手正文，跳过 system / tool 消息）。
void print_conversation_history(const json& messages) {
    std::size_t turns = 0;
    out("\n" + dim("──────────────────────── 完整会话记录 ────────────────────────") + "\n");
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

void interactive_setup(AppConfig& config) {
    out_line(bold("快速设置") + dim("（直接回车保留当前值）"));
    std::string value;
    if (prompt_line("API Base URL [" + config.api.base_url + "]：", value)) {
        value = trim(value);
        if (!value.empty()) {
            config.api.base_url = value;
            while (config.api.base_url.ends_with('/')) config.api.base_url.pop_back();
            config.data["api"]["base_url"] = config.api.base_url;
        }
    }
    if (prompt_line("API Key（输入可见；留空继续使用环境变量 / 当前值）：", value)) {
        value = trim(value);
        if (!value.empty()) {
            config.api.api_key = value;
            config.data["api"]["api_key"] = value;
        }
    }
    if (prompt_line("模型 [" + config.api.model + "]：", value)) {
        value = trim(value);
        if (!value.empty()) config.set_model(value);
    }
    if (config.persist()) out_line(green("✓ ") + "配置已保存：" + path_text(config.path));
    else out_line(yellow("配置保存失败，本次运行仍使用新设置。"));
}

const char* repl_help() {
    return "可用命令：\n"
           "  /help                 显示帮助\n"
           "  /status               查看当前会话、模型、权限、工作区与用量\n"
           "  /models [关键词]      分页浏览供应商模型并切换（n 下一页 / p 上一页 / 序号 选择 / /关键词 筛选）\n"
           "  /model [序号|模型ID]  查看当前与最近使用的模型，或切换模型\n"
           "  /mode [ask|smart|full] 查看或切换权限模式\n"
           "  /reasoning [on|off]   查看或切换思考过程（CoT）是否展示，并写入配置\n"
           "  /permissions [操作]   查看权限规则；clear-session / clear-always / remove <序号>\n"
           "  /add-dir <目录>       把目录加入本次运行的授权工作区（读写）\n"
           "  /sessions             列出已保存的会话\n"
           "  /resume <编号|ID>     载入已保存的会话继续对话\n"
           "  /new | /clear         开始新会话（清空对话历史）\n"
           "  /history              查看当前会话的用户消息列表\n"
           "  /compact [要求]       把当前对话压缩成摘要，释放上下文长度\n"
           "  /init                 让模型分析项目并生成 CMDAGENT.md 项目说明\n"
           "  /skills               列出已加载的 Skill\n"
           "  /reload               重新扫描 Skill 与项目说明文件\n"
           "  /setup                设置 API 地址、Key 与模型\n"
           "  /window               在新窗口中启动另一个 CMDAgent\n"
           "  /exit | /quit         退出（会话会自动保存）\n\n"
           "快捷键：Ctrl+C 取消当前任务（再按一次强制退出）；输入框处 Ctrl+C 退出。\n";
}

const char* usage_text() {
    return "CMDAgent Native 0.2.0 — Windows 命令行 AI 助手\n\n"
           "用法：\n"
           "  CMDAgent [选项]                    启动交互式会话\n"
           "  CMDAgent run <任务...> [选项]      执行单个任务后退出\n"
           "  CMDAgent models [关键词] [选项]    浏览/切换供应商模型（交互终端下支持翻页）\n"
           "  CMDAgent sessions                  列出已保存的会话\n"
           "  CMDAgent init [选项]               创建配置文件\n"
           "  CMDAgent skills | check | window   其它子命令\n\n"
           "选项：\n"
           "  --config <文件>        指定配置文件（默认 %APPDATA%\\CMDAgent\\Data\\native-config.json）\n"
           "  --mode <模式>          权限模式：ask（询问，默认）| smart（智能审批）| full（完全权限）\n"
           "  --yolo                 等同 --mode full（完全权限，不再询问）\n"
           "  --reasoning <on|off>   是否展示模型的思考过程（CoT），默认取配置 ui.show_reasoning\n"
           "  --no-reasoning         等同 --reasoning off\n"
           "  --add-dir <目录>       额外授权一个工作区目录（可重复，仅本次运行）\n"
           "  --continue, -c         继续当前目录最近的会话\n"
           "  --resume <编号|ID>     恢复指定会话\n"
           "  --max-iterations <N>   run 模式：覆盖本轮最大迭代次数\n"
           "  --non-interactive      非交互：自动拒绝需要授权的操作\n"
           "  --no-color             关闭彩色输出\n"
           "  -h, --help             显示本帮助\n"
           "  -V, --version          显示版本\n\n"
           "init 选项：--workspace <目录> --base-url <URL> --model <模型> --api-key <Key> --force\n"
           "models 选项：--limit <N>（非交互列出数量） --select（手动选择）\n";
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
    bool no_bootstrap = false;
    bool force = false;
    bool select = false;
    bool non_interactive = false;
    bool no_color = false;
    bool continue_latest = false;
    std::optional<PermissionMode> mode;
    std::optional<bool> show_reasoning;
    std::vector<std::string> add_dirs;
    std::string resume_id;
    int limit = 0;
    int max_iterations = 0;
    std::string workspace = ".";
    std::string base_url = "https://api.openai.com/v1";
    std::string model = "gpt-4o-mini";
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
        else if (item == "--no-bootstrap") options.no_bootstrap = true;
        else if (item == "--config") options.config_path = normalized_path(fs::path(wide_from_utf8(next(index, "--config"))));
        else if (item == "init" || item == "run" || item == "models" || item == "skills" || item == "check" || item == "window" || item == "sessions") {
            if (options.command.empty()) options.command = item;
            else options.positional.push_back(item);
        } else if (item == "--force") options.force = true;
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
        else if (item == "--add-dir") options.add_dirs.push_back(next(index, "--add-dir"));
        else if (item == "--workspace") options.workspace = next(index, "--workspace");
        else if (item == "--base-url") options.base_url = next(index, "--base-url");
        else if (item == "--model") options.model = next(index, "--model");
        else if (item == "--api-key") options.api_key = next(index, "--api-key");
        else if (item == "--limit") options.limit = std::stoi(next(index, "--limit"));
        else if (item == "--max-iterations") options.max_iterations = std::stoi(next(index, "--max-iterations"));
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

bool save_session(const AppConfig& config, const SessionStore& store, const std::string& session_id, const Agent& agent, const WorkspaceManager& workspace) {
    if (!config.session.persist || session_id.empty()) return false;
    // 没有任何用户消息的空会话不落盘，避免污染 /sessions 列表和 --continue 的结果。
    bool has_user_message = false;
    for (const json& message : agent.messages()) {
        if (message.is_object() && message.value("role", std::string()) == "user") { has_user_message = true; break; }
    }
    if (!has_user_message) return false;
    return store.save(session_id, agent.messages(), config.api.model, workspace.primary_root().path);
}

// ---------------------------------------------------------------------------
// REPL
// ---------------------------------------------------------------------------

struct ReplOptions {
    bool non_interactive = false;
    bool continue_latest = false;
    std::string resume_id;
    std::optional<PermissionMode> mode;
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
    renderer.show_reasoning = config.ui.show_reasoning;
    PermissionManager permissions(config, console_approver(config, options.non_interactive || !stdin_is_console()), client,
                                  [&renderer](const std::string& event, const json& data) { renderer.handle(event, data); });
    if (options.mode.has_value()) permissions.set_mode(*options.mode);
    Agent agent(config, client, workspace, skills, permissions, [&renderer](const std::string& event, const json& data) { renderer.handle(event, data); });
    SessionStore store(config.base_dir() / wide_from_utf8(config.session.dir));

    std::string session_id = unique_session_id(store);
    bool resumed = false;
    auto load_session = [&](const std::string& id) -> bool {
        const auto record = store.load(id);
        if (!record.has_value()) return false;
        json messages = record->contains("messages") ? record->at("messages") : json::array();
        agent.set_messages(std::move(messages));
        session_id = id;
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

    // 欢迎横幅（载入会话 / 新会话后也会重新打印）
    auto print_banner = [&]() {
        out("\n" + bold("CMDAgent") + dim(" " + std::string(kVersion)) + "  " + dim("模型 ") + cyan(config.api.model) + "  " +
            dim("权限 ") + (permissions.mode() == PermissionMode::Full ? red(std::string(permission_mode_name(permissions.mode()))) : yellow(std::string(permission_mode_name(permissions.mode())))) +
            "  " + dim("工作区 ") + path_text(workspace.primary_root().path) + "\n");
        out(dim("会话 ") + session_id + (resumed ? green("（已恢复）") : "") + dim(" · Skill " + std::to_string(skills.skills().size()) + " 个 · 思考过程 ") +
            (renderer.show_reasoning ? green("展示") : dim("不展示")) + "\n");
        if (config.api.resolved_api_key().empty()) out_line(yellow("提示：") + "尚未配置 API Key，输入 /setup 快速设置（或设置环境变量 " + config.api.api_key_env + "）。");
        out_line(dim("直接输入任务开始；/help 查看命令；/mode 切换权限模式；/exit 退出。"));
        if (permissions.mode() == PermissionMode::Full) out_line(yellow("⚠ 当前为完全权限模式（full）：所有命令与路径访问都会直接执行，不再询问。"));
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
        if (command == "/exit" || command == "/quit") return false;
        if (command == "/help" || command == "/?") { out(repl_help()); return true; }
        if (command == "/status") {
            out_line(bold("会话 ") + session_id + dim(" · " + std::to_string(agent.messages().size()) + " 条消息") + (resumed ? dim("（已恢复）") : ""));
            out_line("模型：" + config.api.model + (config.api.recent_models.size() > 1 ? dim("（最近使用 " + std::to_string(config.api.recent_models.size()) + " 个）") : ""));
            out_line(std::string("权限模式：") + bold(permission_mode_name(permissions.mode())) + "（" + permission_mode_label(permissions.mode()) + "）" +
                     dim(" · 会话规则 " + std::to_string(permissions.session_rules().size()) + " 条 · 永久规则 " + std::to_string(permissions.always_rules().size()) + " 条"));
            out_line("工作区：");
            out_line(workspace.describe());
            out_line(std::string("项目上下文：") + (agent.project_context_source().empty() ? dim("未找到") : green(agent.project_context_source() + " 已加载")));
            out_line("Skill：" + std::to_string(skills.skills().size()) + " 个");
            const UsageStats& usage = agent.usage();
            if (usage.requests > 0) {
                out_line("本次运行用量：" + std::to_string(usage.requests) + " 次模型请求 · 输入 " + std::to_string(usage.prompt_tokens) + " tokens · 输出 " + std::to_string(usage.completion_tokens) + " tokens");
            }
            out_line("会话目录：" + session_dir_text(config));
            out_line("配置文件：" + path_text(config.path));
            out_line(std::string("思考过程显示：") + (renderer.show_reasoning ? "展示（on）" : "不展示（off）") + dim(" · 用 /reasoning on|off 切换"));
            return true;
        }
        if (command == "/clear" || command == "/reset" || command == "/new") {
            agent.reset();
            agent.reset_usage();
            session_id = unique_session_id(store);
            resumed = false;
            renderer.begin_turn();
            clear_screen();
            print_banner();
            out_line(green("✓ ") + "已开始新会话（对话历史已清空），Skill 与项目上下文保留。");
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
        if (command == "/sessions") { print_sessions(store, session_id); return true; }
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
        if (command == "/reasoning" || command == "/thinking" || command == "/cot") {
            if (argument.empty()) {
                out_line("思考过程（CoT）显示：" + bold(renderer.show_reasoning ? "on（展示）" : "off（不展示）"));
                out_line(dim("  使用 /reasoning on|off 切换；设置会写入配置 ui.show_reasoning，下次启动继续生效。"));
                return true;
            }
            const std::string value = lower_ascii(argument);
            bool enabled = true;
            if (value == "on" || value == "show" || value == "yes" || value == "true" || value == "1") enabled = true;
            else if (value == "off" || value == "hide" || value == "no" || value == "false" || value == "0") enabled = false;
            else { out_line(red("用法：/reasoning on|off")); return true; }
            config.ui.show_reasoning = enabled;
            renderer.show_reasoning = enabled;
            const bool saved = config.persist();
            out_line(green("✓ ") + "思考过程显示已" + (enabled ? "开启（展示）" : "关闭（不展示）") +
                     dim(saved ? "，已写入配置" : "，但写入配置失败（仅本次运行生效）"));
            return true;
        }
        if (command == "/model") {
            if (argument.empty()) {
                out_line("当前模型：" + bold(config.api.model));
                if (config.api.recent_models.size() > 1) {
                    out_line(dim("最近使用："));
                    for (std::size_t index = 0; index < config.api.recent_models.size(); ++index) {
                        const std::string& model = config.api.recent_models[index];
                        out_line("  " + std::to_string(index + 1) + ". " + model + (iequals(model, config.api.model) ? green("  ← 当前") : ""));
                    }
                }
                out_line(dim("使用 /model <序号|模型ID> 切换；/models 分页浏览全部模型。"));
                return true;
            }
            if (is_digits(argument)) {
                const std::size_t index = static_cast<std::size_t>(std::stoul(argument));
                if (index >= 1 && index <= config.api.recent_models.size()) { select_model(config, config.api.recent_models[index - 1]); return true; }
                out_line(red("无效序号，") + "/model 查看最近使用列表。");
                return true;
            }
            select_model(config, argument);
            return true;
        }
        if (command == "/models") {
            try {
                browse_models(config, *client, argument);
            } catch (const std::exception& error) {
                out_line(red("错误：") + error.what());
            }
            return true;
        }
        if (command == "/mode") {
            if (argument.empty()) {
                out_line("当前权限模式：" + bold(std::string(permission_mode_name(permissions.mode()))) + "（" + permission_mode_label(permissions.mode()) + "）");
                out_line(dim("  ask   询问授权：安全操作直接放行，风险/未知操作逐个询问（仅本次 / 本会话 / 永久 / 拒绝）"));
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
                    const std::size_t index = static_cast<std::size_t>(std::stoul(number));
                    if (index >= 1 && index <= permissions.always_rules().size()) {
                        permissions.remove_always_rule(index - 1);
                        out_line(green("✓ ") + "已删除永久规则 #" + std::to_string(index));
                    } else out_line(red("无效序号。"));
                } else out_line("用法：/permissions remove <永久规则序号>");
                return true;
            }
            out_line(std::string("权限模式：") + bold(permission_mode_name(permissions.mode())) + "（" + permission_mode_label(permissions.mode()) + "）");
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
            out_line(dim("规则语法：cmd:<程序> 允许该程序；path:<read|write>:<目录> 允许读写目录；overwrite:<文件> 允许覆盖文件。"));
            out_line(dim("操作：/permissions clear-session · /permissions remove <序号> · /permissions clear-always"));
            return true;
        }
        if (command == "/add-dir") {
            if (argument.empty()) { out_line("用法：/add-dir <目录>；把目录加入本次运行的授权工作区（读写）。"); return true; }
            std::string raw_dir = argument;
            if (raw_dir.size() >= 2 && ((raw_dir.front() == '"' && raw_dir.back() == '"') || (raw_dir.front() == '\'' && raw_dir.back() == '\''))) {
                raw_dir = raw_dir.substr(1, raw_dir.size() - 2);
            }
            const fs::path path = normalized_path(fs::path(wide_from_utf8(raw_dir)));
            if (!fs::is_directory(path)) { out_line(red("目录不存在：") + path_text(path)); return true; }
            workspace.add_root(path, true, true);
            agent.reload_skills(); // 刷新系统提示中的工作区说明
            out_line(green("✓ ") + "已添加工作区：" + path_text(path) + dim("（读写，仅本次运行）"));
            return true;
        }
        if (command == "/compact") {
            if (agent.messages().size() <= 2) { out_line(dim("当前会话太短，无需压缩。")); return true; }
            renderer.spinner.start("压缩对话历史中");
            set_cancel_requested(false);
            g_cancel_presses.store(0);
            const std::size_t before = agent.messages().size();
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
            save_session(config, store, session_id, agent, workspace);
            return true;
        }
        if (command == "/init") {
            pending_task = "请分析当前项目（目录结构、构建方式、测试命令、代码风格与约定），然后使用 write_file 在项目根目录创建 CMDAGENT.md 项目说明文件。"
                           "内容简洁实用（不超过 80 行），使用简体中文，供后续 AI 助手快速了解本项目；写完后简要总结。";
            return true;
        }
        if (command == "/skills") { print_skills(config); return true; }
        if (command == "/reload") {
            agent.reload_skills();
            out_line(green("✓ ") + "已重新加载 Skill 与项目上下文（" + std::to_string(skills.skills().size()) + " 个 Skill）。");
            return true;
        }
        if (command == "/setup") {
            interactive_setup(config);
            agent.reload_skills();
            return true;
        }
        if (command == "/window") {
            launch_client_in_new_shell(current_executable_path(), config.path, workspace.primary_root().path, true);
            return true;
        }
        out_line(yellow("未知命令：") + command + dim("；输入 /help 查看可用命令。"));
        return true;
    };

    while (true) {
        g_exit_requested.store(false);
        g_prompt_active.store(true);
        const bool full = permissions.mode() == PermissionMode::Full;
        out("\n" + paint(full ? "31" : "36", "❯") + (full ? red(" [full]") : "") + " ");
        std::string line;
        if (!std::getline(std::cin, line)) {
            g_prompt_active.store(false);
            out("\n");
            if (g_exit_requested.load()) out_line(dim("已退出。"));
            break;
        }
        g_prompt_active.store(false);
        std::string user_input = trim(line);
        if (user_input.empty()) continue;
        try {
            std::string pending_task;
            if (user_input.starts_with("/")) {
                if (!handle_command(user_input, pending_task)) break;
                if (pending_task.empty()) continue;
                user_input = pending_task;
            }
            set_cancel_requested(false);
            g_cancel_presses.store(0);
            renderer.begin_turn();
            const std::string result = agent.run(user_input);
            renderer.finish_turn();
            if (!renderer.anything) out("\n" + result + "\n");
            save_session(config, store, session_id, agent, workspace);
        } catch (const CancelledByUser& error) {
            renderer.finish_turn();
            out("\n" + yellow("■ 已取消") + dim(std::string("：") + error.what()) + "\n");
            save_session(config, store, session_id, agent, workspace);
        } catch (const AgentError& error) {
            renderer.finish_turn();
            err_line(red("错误：") + error.what());
            save_session(config, store, session_id, agent, workspace);
        } catch (const std::exception& error) {
            renderer.finish_turn();
            err_line(red("错误：") + error.what());
        }
    }
    save_session(config, store, session_id, agent, workspace);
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
    renderer.show_reasoning = config.ui.show_reasoning;
    PermissionManager permissions(config, console_approver(config, options.non_interactive || !stdin_is_console()), client,
                                  [&renderer](const std::string& event, const json& data) { renderer.handle(event, data); });
    if (options.mode.has_value()) permissions.set_mode(*options.mode);
    Agent agent(config, client, workspace, skills, permissions, [&renderer](const std::string& event, const json& data) { renderer.handle(event, data); });
    SessionStore store(config.base_dir() / wide_from_utf8(config.session.dir));

    std::string session_id = unique_session_id(store);
    if (!options.resume_id.empty()) {
        const auto info = store.find(options.resume_id);
        if (info.has_value()) {
            const auto record = store.load(info->id);
            if (record.has_value()) {
                json messages = record->contains("messages") ? record->at("messages") : json::array();
                agent.set_messages(std::move(messages));
                session_id = info->id;
            }
        } else out_line(yellow("未找到会话：") + options.resume_id + "，已开始新会话。");
    } else if (options.continue_latest) {
        const auto info = store.latest(workspace.primary_root().path);
        if (info.has_value()) {
            const auto record = store.load(info->id);
            if (record.has_value()) {
                json messages = record->contains("messages") ? record->at("messages") : json::array();
                agent.set_messages(std::move(messages));
                session_id = info->id;
            }
        }
    }
    set_cancel_requested(false);
    g_cancel_presses.store(0);
    renderer.begin_turn();
    try {
        const std::string result = agent.run(task, options.max_iterations);
        renderer.finish_turn();
        if (!renderer.anything) out("\n" + result + "\n");
        save_session(config, store, session_id, agent, workspace);
        return 0;
    } catch (const CancelledByUser& error) {
        renderer.finish_turn();
        err_line(yellow("已取消：") + error.what());
        save_session(config, store, session_id, agent, workspace);
        return 130;
    }
}

int models_command(AppConfig& config, const Options& options) {
    const std::string query = options.positional.empty() ? "" : options.positional.front();
    OpenAIClient client(config.api);
    if (stdout_is_console() && options.limit == 0) {
        browse_models(config, client, query);
        return 0;
    }
    print_models_plain(config, client, query, options.limit, options.select);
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
    json data = default_config_data(workspace, workspace / L"skills");
    data["api"]["base_url"] = options.base_url;
    data["api"]["model"] = options.model;
    data["api"]["api_key"] = options.api_key;
    AppConfig config = AppConfig::from_json(options.config_path, data);
    config.save();
    out_line("已创建配置：" + path_text(config.path));
    out_line("主工作区：" + path_text(workspace));
    out_line("请设置 CMDAGENT_API_KEY，或运行 CMDAgent 后在交互会话中输入 /setup 完成快速设置。");
    return 0;
}

int sessions_command(AppConfig& config) {
    SessionStore store(config.base_dir() / wide_from_utf8(config.session.dir));
    print_sessions(store, "");
    return 0;
}

} // namespace

int run_cli(const std::vector<std::string>& arguments) {
    const Options options = parse_options(arguments);
    if (options.version) {
        out("CMDAgent Native " + std::string(kVersion) + "\n");
        return 0;
    }
    if (options.help) {
        out(usage_text());
        return 0;
    }
    enable_virtual_terminal(options.no_color);
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    {
        // 用户数据在 Data、临时文件在 Temp：启动时确保 Temp 目录就绪。
        std::error_code temp_error;
        fs::create_directories(app_temp_directory(), temp_error);
    }
    if (options.command == "init") return init_command(options);
    AppConfig config = load_or_create_config(options.config_path);
    if (options.show_reasoning.has_value()) config.ui.show_reasoning = *options.show_reasoning;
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
    repl_options.add_dirs = options.add_dirs;
    return repl(config, repl_options);
}

} // namespace cmdagent
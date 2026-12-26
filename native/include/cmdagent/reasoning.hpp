#pragma once
#include "cmdagent/config.hpp"

#include <optional>
#include <string>
#include <vector>

namespace cmdagent {

// 与 OpenAI 兼容接口 reasoning_effort 字段对应的规范档位（由小到大）。
// 这里只负责“用户可选值/配置解析/展示/会话覆盖”的纯逻辑，不绑定任何具体供应商或模型；
// 实际请求体映射统一在客户端读取 config.api.reasoning_effort 完成。
const std::vector<std::string>& reasoning_effort_values();

// 把用户输入规范化为规范强度名；allow_auto 为 true 时也接受 auto/default/默认/自动（返回 "auto"）。
// 输入无效时返回 std::nullopt。
std::optional<std::string> parse_reasoning_effort(const std::string& text, bool allow_auto = false);
bool is_reasoning_effort_value(const std::string& canonical);

// 展示用：空字符串显示为 auto。
std::string reasoning_effort_display(const std::string& canonical_or_empty);
// 展示用：auto/minimal/low/medium/high/xhigh/max
std::string reasoning_effort_choices_text();
// 统一拼在模型名后面的可用思考强度后缀，例如 "  ·  思考强度: auto/minimal/low/medium/high/xhigh/max"。
std::string reasoning_choices_suffix();

// 配置中的模型默认强度（空字符串表示 auto）。
std::string reasoning_default_for(const ProviderConfig& provider, const std::string& model);
// 当前对话有效强度：会话覆盖 > 当前供应商该模型的默认强度 > auto（空字符串）。
std::string resolve_reasoning_effort(const AppConfig& config, const std::string& session_override);
// 将有效强度写入运行时 config.api.reasoning_effort；OpenAIClient 持有 config.api 引用，会立即读到。
void sync_reasoning_effort(AppConfig& config, const std::string& session_override);
// 展示当前强度来源与可用档位（不负责上色）。
std::string reasoning_status_text(const AppConfig& config, const std::string& session_override);

struct TrailingReasoningEffort {
    std::string prompt;
    std::optional<std::string> effort; // 规范强度名或 "auto"；仅在结尾确实是合法 -强度 时存在
};
// 解析消息结尾形如 " -high" / " -max" / " -auto" 的标记（必须作为独立 token，或整条消息就是 -强度）。
// 不是合法强度时原样返回输入，避免误伤普通文本中的连字符。
TrailingReasoningEffort extract_trailing_reasoning_effort(const std::string& input);

} // namespace cmdagent
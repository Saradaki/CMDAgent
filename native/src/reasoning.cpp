#include "cmdagent/reasoning.hpp"

#include <algorithm>
#include <cctype>

namespace cmdagent {
namespace {

std::string ascii_lower_trimmed(const std::string& text) {
    std::string value = trim(text);
    for (char& ch : value) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c >= 'A' && c <= 'Z') ch = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}

bool is_space_char(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
}

} // namespace

const std::vector<std::string>& reasoning_effort_values() {
    static const std::vector<std::string> values = {"minimal", "low", "medium", "high", "xhigh", "max"};
    return values;
}

bool is_reasoning_effort_value(const std::string& canonical) {
    const std::string value = ascii_lower_trimmed(canonical);
    const auto& values = reasoning_effort_values();
    return std::find(values.begin(), values.end(), value) != values.end();
}

std::optional<std::string> parse_reasoning_effort(const std::string& text, bool allow_auto) {
    const std::string value = ascii_lower_trimmed(text);
    if (value.empty()) return std::nullopt;
    if (value == "auto" || value == "default" || value == "default-effort" || value == "默认" || value == "自动") {
        if (allow_auto) return std::string("auto");
        return std::nullopt;
    }
    if (value == "minimal" || value == "min" || value == "最小" || value == "最低") return std::string("minimal");
    if (value == "low" || value == "lo" || value == "低") return std::string("low");
    if (value == "medium" || value == "med" || value == "中" || value == "中等" || value == "标准") return std::string("medium");
    if (value == "high" || value == "hi" || value == "高") return std::string("high");
    if (value == "xhigh" || value == "xh" || value == "extra-high" || value == "extra_high" || value == "超高") return std::string("xhigh");
    if (value == "max" || value == "maximum" || value == "ultra" || value == "最高" || value == "最大") return std::string("max");
    return std::nullopt;
}

std::string reasoning_effort_display(const std::string& canonical_or_empty) {
    const std::string value = trim(canonical_or_empty);
    return value.empty() ? std::string("auto") : value;
}

std::string reasoning_effort_choices_text() {
    std::string result = "auto";
    for (const std::string& value : reasoning_effort_values()) {
        result += "/";
        result += value;
    }
    return result;
}

std::string reasoning_choices_suffix() {
    return "  ·  可用思考强度: " + reasoning_effort_choices_text();
}

std::string reasoning_default_for(const ProviderConfig& provider, const std::string& model) {
    return provider.reasoning_default_for(model);
}

std::string resolve_reasoning_effort(const AppConfig& config, const std::string& session_override) {
    const std::string override_value = ascii_lower_trimmed(session_override);
    if (!override_value.empty() && override_value != "auto" && is_reasoning_effort_value(override_value)) return override_value;
    const ProviderConfig* provider = config.find_provider(config.api.provider);
    if (!provider) return "";
    return reasoning_default_for(*provider, config.api.model);
}

void sync_reasoning_effort(AppConfig& config, const std::string& session_override) {
    config.api.reasoning_effort = resolve_reasoning_effort(config, session_override);
}

std::string reasoning_status_text(const AppConfig& config, const std::string& session_override) {
    const std::string override_value = ascii_lower_trimmed(session_override);
    const std::string model_default = [&]() {
        const ProviderConfig* provider = config.find_provider(config.api.provider);
        return provider ? reasoning_default_for(*provider, config.api.model) : std::string();
    }();
    const std::string effective = resolve_reasoning_effort(config, session_override);
    std::string source;
    if (!override_value.empty() && override_value != "auto" && is_reasoning_effort_value(override_value)) source = "会话覆盖";
    else if (!model_default.empty()) source = "模型默认";
    else source = "由模型/供应商自行决定";
    return reasoning_effort_display(effective) + "（" + source + "；可用 " + reasoning_effort_choices_text() + "）";
}

TrailingReasoningEffort extract_trailing_reasoning_effort(const std::string& input) {
    TrailingReasoningEffort result;
    result.prompt = input;
    const std::string text = trim(input);
    if (text.empty()) return result;
    std::size_t start = text.size();
    while (start > 0 && !is_space_char(text[start - 1])) --start;
    const std::string token = text.substr(start);
    if (token.size() < 2 || token.front() != '-') return result;
    const std::optional<std::string> parsed = parse_reasoning_effort(token.substr(1), true);
    if (!parsed.has_value()) return result;
    result.prompt = trim(text.substr(0, start));
    result.effort = *parsed;
    return result;
}

} // namespace cmdagent
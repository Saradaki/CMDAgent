#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

// 用户可自由修改的提示词目录：<软件目录>/Promot。
fs::path app_prompts_directory();

// 目录不存在或默认文件缺失时写入默认模板（不覆盖用户已修改的文件）。
void ensure_prompt_files();

// 读取提示词模板并替换 {{变量}}；文件不存在时写入并返回 fallback（写失败则直接使用 fallback）。
std::string load_prompt_template(const std::string& filename, const std::string& fallback,
                                 const std::map<std::string, std::string>& variables = {});

// 纯文本 {{变量}} 替换。
std::string render_prompt_variables(const std::string& text, const std::map<std::string, std::string>& variables);

std::string default_system_prompt_template();
std::string default_smart_approval_prompt();
std::string default_compact_prompt_template();
std::string prompt_readme_text();

} // namespace cmdagent
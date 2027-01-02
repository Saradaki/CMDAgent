#pragma once
#include "cmdagent/config.hpp"

namespace cmdagent {

struct McpToolInfo {
    std::string server;
    std::string name;          // MCP 服务端原始工具名
    std::string exposed_name;  // 暴露给模型的名称：mcp__<server>__<tool>
    std::string description;
    json input_schema = json::object();
};

struct McpServerStatus {
    std::string name;
    bool enabled = true;
    bool running = false;
    std::string error;
    std::string command;   // stdio 命令或 HTTP 端点说明
    std::string transport; // "stdio" 或 "http"
    std::string endpoint;
    int tool_count = 0;
};

// MCP 客户端管理器：支持 stdio（子进程换行分隔 JSON-RPC 2.0）与
// Streamable HTTP（POST + JSON/SSE、HTTPS、Mcp-Session-Id、MCP-Protocol-Version、自定义请求头）。
// 连接后执行 initialize / tools/list，并把工具暴露为 mcp__<server>__<tool>；默认直接调用，可通过 permissions.confirm_mcp_tools 开启审批。
class McpManager {
public:
    McpManager(AppConfig& config, const fs::path& default_cwd = {});
    ~McpManager();
    McpManager(const McpManager&) = delete;
    McpManager& operator=(const McpManager&) = delete;

    void start_all();
    // 每轮发送前调用：对已运行服务执行 MCP ping，对失联/未连通服务按 15 秒节流自动重连并刷新工具列表。
    void refresh_connectivity();
    bool start_server(const std::string& name, std::string* error = nullptr);
    void stop_server(const std::string& name);
    bool restart_server(const std::string& name, std::string* error = nullptr);
    void stop_all();

    std::vector<McpServerStatus> statuses() const;
    std::vector<McpToolInfo> tools() const;
    json tool_schemas() const;
    const McpToolInfo* find_tool(const std::string& exposed_name) const;
    // 调用 MCP 工具，返回 JSON 字符串（包含 content / is_error 等）。失败抛出 AgentError。
    std::string call_tool(const std::string& exposed_name, const json& arguments);
    std::string summarize() const;
    int running_count() const;
    int tool_count() const;

    // 以下供 CLI 管理 MCP 配置并持久化（保存到 native-config.json 的 mcp.servers）。
    bool add_server(const McpServerConfig& server, std::string* error = nullptr);
    bool remove_server(const std::string& name, std::string* error = nullptr);
    bool set_enabled(const std::string& name, bool enabled, std::string* error = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 校验并返回规范 MCP 服务名称：支持中文与其他语言，拒绝控制字符、双向控制字符、路径分隔符等；非法时抛出 ConfigError。
std::string normalize_mcp_server_name(const std::string& raw);
// 校验并规范化 MCP HTTP 端点；拒绝 URL 内嵌凭据；非回环 http 且带自定义请求头时强制 https。
std::string normalize_mcp_server_url(const std::string& raw, const std::string& server_name, bool has_custom_headers);
// 校验 MCP 自定义请求头（名称 token、拒绝 CRLF/控制字符与受保护头）；非法时抛出 ConfigError。
std::string validate_mcp_header(const std::string& name, const std::string& value);
// 把服务名 / 工具名清洗为模型可接受的工具名片段（ASCII 安全字符；含非 ASCII/特殊字符时附带稳定哈希防碰撞）。
std::string mcp_sanitize_identifier(const std::string& value);
std::string mcp_exposed_tool_name(const std::string& server, const std::string& tool);

} // namespace cmdagent
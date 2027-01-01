#!/usr/bin/env python3
"""CMDAgent QA 用的本地模拟服务器：同时模拟 OpenAI 兼容模型 API 与 Streamable HTTP MCP 服务。

用法：
    native\\bin\\Python\\python.exe native\\qa\\mock_server.py [端口，默认 8765]

提供：
    模型 API（把供应商 Base URL 设为 http://127.0.0.1:8765/v1，API Key 随便填非空值即可）：
        GET  /v1/models               返回 mock-chat / mock-fast / mock-tools
        POST /v1/chat/completions     普通回复、流式思考、工具调用、慢速流（用于测试 Ctrl+C）
    本机 MCP 服务（在 /mcp add 向导中 URL 填 http://127.0.0.1:8765/mcp，名称填 remote）：
        initialize / notifications/initialized / tools/list / tools/call / DELETE
        工具：echo(text)、whoami()、expire()（模拟会话过期，让客户端自动重连）

聊天触发词（发给模型的消息里包含即可）：
    “慢”        每 0.5 秒输出一小段，共约 15 秒，用于测试 Ctrl+C 打断
    “工具”      第一次返回对 mcp__remote__echo 的工具调用；收到工具结果后正常总结
    “过期工具”  调用 mcp__remote__expire 触发 404 会话过期重连流程
    “计算”      调用 run_command 执行无害 python -c "print(40+2)"（用于验证默认权限直接放行）
    “待审批”    调用 run_command 执行嵌套 cmd 批量删除（用于测试审批面板与管道整行输入）
    “cmd原生”   调用 run_command(shell="cmd") 执行 echo CMD-NATIVE-OK（验证模型自动编写并执行 CMD）
    “ps原生”    调用 run_command(shell="powershell") 执行 Write-Output 'PS-NATIVE-OK'（验证自动编写并执行 PowerShell）
    “curl测试”  调用 run_command(shell="cmd") 执行 curl.exe --version（验证 .exe 规范化后普通 curl.exe 不再审批）
    “搜索测试”  调用内置 web_search 工具查询“CMDAgent 搜索测试”（需 search 配置指向本服务 /v1/tools/search）
    其他         普通流式回复（包含思考过程与用量）

注意：终端请保持运行本脚本的窗口不要关闭；日志直接打印在本窗口，方便核对请求头与会话。
"""
import json
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
LOCK = threading.Lock()
STATE = {"sessions": set(), "counter": 0, "expired_once": False}


def log(text):
    print(text, flush=True)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def read_body(self):
        length = int(self.headers.get("Content-Length", "0") or "0")
        return self.rfile.read(length) if length else b""

    def send_json(self, code, payload, extra_headers=None):
        data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        for key, value in (extra_headers or {}).items():
            self.send_header(key, value)
        self.end_headers()
        try:
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass

    def do_GET(self):
        log(f"[HTTP] GET {self.path}")
        if self.path.startswith("/v1/models"):
            self.send_json(200, {"object": "list", "data": [
                {"id": "mock-chat", "owned_by": "qa-mock"},
                {"id": "mock-fast", "owned_by": "qa-mock"},
                {"id": "mock-tools", "owned_by": "qa-mock"},
            ]})
        elif self.path == "/health":
            self.send_json(200, {"ok": True})
        else:
            self.send_json(404, {"error": "not found"})

    def do_DELETE(self):
        self.read_body()
        session = self.headers.get("Mcp-Session-Id")
        with LOCK:
            STATE["sessions"].discard(session)
        log(f"[MCP] DELETE 结束会话 session={session}")
        self.send_response(204)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_POST(self):
        body = self.read_body()
        try:
            payload = json.loads(body.decode("utf-8"))
        except Exception:
            payload = None
        if self.path.startswith("/v1/chat/completions"):
            self.handle_chat(payload)
        elif self.path == "/v1/tools/search":
            self.handle_search(payload)
        elif self.path == "/mcp":
            self.handle_mcp(payload)
        else:
            self.send_json(404, {"error": "not found"})

    # ---------------- 模拟搜索 API ----------------
    def handle_search(self, payload):
        query = payload.get("query", "") if isinstance(payload, dict) else ""
        count = payload.get("count", 1) if isinstance(payload, dict) else 1
        try:
            count = max(1, min(int(count), 5))
        except Exception:
            count = 1
        results = []
        for index in range(count):
            results.append({
                "title": "模拟搜索结果 %d：%s" % (index + 1, query),
                "url": "https://example.com/mock-%d" % (index + 1),
                "snippet": "这是模拟搜索摘要：%s" % query,
                "summary": "这是模拟搜索长摘要：%s" % query,
                "content": "模拟网页正文：%s" % query if payload.get("need_content") else "",
                "site_name": "Mock Search",
                "rerank_score": 2.1 - index * 0.1,
            })
        self.send_json(200, {"results": results})

    # ---------------- OpenAI 兼容模型 API ----------------
    def handle_chat(self, payload):
        messages = payload.get("messages", []) if isinstance(payload, dict) else []
        last_user = ""
        last_user_index = 0
        for index in range(len(messages) - 1, -1, -1):
            message = messages[index]
            if message.get("role") == "user":
                last_user = message.get("content") or ""
                if not isinstance(last_user, str):
                    last_user = json.dumps(last_user, ensure_ascii=False)
                last_user_index = index
                break
        # 只统计“本轮”用户消息之后的工具结果，避免上一轮工具结果影响本轮路由。
        tool_results = [m for m in messages[last_user_index + 1:] if m.get("role") == "tool"]
        stream = bool(payload.get("stream")) if isinstance(payload, dict) else False
        usage = {"prompt_tokens": 128, "completion_tokens": 32, "total_tokens": 160}
        log(f"[模型] chat stream={stream} reasoning_effort={payload.get('reasoning_effort', '(未发送)')!r} 用户消息={last_user[:40]!r} 已有工具结果={len(tool_results)}")

        if "慢" in last_user:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Connection", "close")
            self.end_headers()
            self.close_connection = True
            try:
                for index in range(30):
                    chunk = {"choices": [{"delta": {"content": f"慢速片段 {index} "}}]}
                    self.wfile.write(("data: " + json.dumps(chunk, ensure_ascii=False) + "\n\n").encode("utf-8"))
                    self.wfile.flush()
                    time.sleep(0.5)
                self.wfile.write(b"data: [DONE]\n\n")
                self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError, OSError):
                pass
            return

        if ("过期工具" in last_user or "工具" in last_user or "计算" in last_user or "待审批" in last_user or "cmd原生" in last_user or "ps原生" in last_user or "curl测试" in last_user or "搜索测试" in last_user) and not tool_results:
            want_expire = "过期工具" in last_user
            if want_expire:
                tool_name = "mcp__remote__expire"
                tool_args = "{}"
                call_id = "call_expire"
            elif "搜索测试" in last_user:
                tool_name = "web_search"
                tool_args = json.dumps({"query": "CMDAgent 搜索测试", "count": 2}, ensure_ascii=False)
                call_id = "call_web_search"
            elif "curl测试" in last_user:
                tool_name = "run_command"
                tool_args = json.dumps({"command": "curl.exe --version", "shell": "cmd"}, ensure_ascii=False)
                call_id = "call_curl_exe"
            elif "工具" in last_user:
                tool_name = "mcp__remote__echo"
                tool_args = "{\"text\":\"hello\"}"
                call_id = "call_echo"
            elif "待审批" in last_user:
                tool_name = "run_command"
                tool_args = json.dumps({"command": "cmd /c del /s /q QA_APPROVAL_PROBE.txt", "shell": "cmd"}, ensure_ascii=False)
                call_id = "call_approval"
            elif "cmd原生" in last_user:
                tool_name = "run_command"
                tool_args = json.dumps({"command": "echo CMD-NATIVE-OK", "shell": "cmd"}, ensure_ascii=False)
                call_id = "call_cmd_native"
            elif "ps原生" in last_user:
                tool_name = "run_command"
                tool_args = json.dumps({"command": "Write-Output 'PS-NATIVE-OK'", "shell": "powershell"}, ensure_ascii=False)
                call_id = "call_ps_native"
            else:
                tool_name = "run_command"
                tool_args = json.dumps({"command": "python -c \"print(40+2)\"", "shell": "cmd"}, ensure_ascii=False)
                call_id = "call_calc"
            if not stream:
                self.send_json(200, {
                    "choices": [{"message": {"role": "assistant", "content": None, "tool_calls": [
                        {"id": call_id, "type": "function", "function": {"name": tool_name, "arguments": tool_args}}
                    ]}}],
                    "usage": usage,
                })
                return
            split_at = len(tool_args) // 2
            events = [
                {"choices": [{"delta": {"reasoning_content": "先调用 MCP 工具获取结果。"}}]},
                {"choices": [{"delta": {"tool_calls": [{"index": 0, "id": call_id, "type": "function", "function": {"name": tool_name, "arguments": tool_args[:split_at]}}]}}]},
                {"choices": [{"delta": {"tool_calls": [{"index": 0, "function": {"arguments": tool_args[split_at:]}}]}}]},
                {"choices": [{"delta": {}}], "usage": usage},
            ]
            data = "".join("data: " + json.dumps(item, ensure_ascii=False) + "\n\n" for item in events) + "data: [DONE]\n\n"
            raw = data.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
            return

        text = "这是 QA 模拟模型的普通回复。"
        if tool_results:
            text = "工具返回已收到：" + (tool_results[-1].get("content") or "")[:160]
        if not stream:
            self.send_json(200, {"choices": [{"message": {"role": "assistant", "content": text}}], "usage": usage})
            return
        events = [
            {"choices": [{"delta": {"reasoning_content": "这是模拟的思考过程。"}}]},
            {"choices": [{"delta": {"content": text}}]},
            {"choices": [{"delta": {}}], "usage": usage},
        ]
        data = "".join("data: " + json.dumps(item, ensure_ascii=False) + "\n\n" for item in events) + "data: [DONE]\n\n"
        raw = data.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    # ---------------- Streamable HTTP MCP ----------------
    def handle_mcp(self, payload):
        method = payload.get("method") if isinstance(payload, dict) else None
        request_id = payload.get("id") if isinstance(payload, dict) else None
        session = self.headers.get("Mcp-Session-Id")
        token = self.headers.get("X-QA-Token", "")
        with LOCK:
            valid_session = session in STATE["sessions"] if session else False
        log(f"[MCP] POST method={method} session={session} token={token or '(无)'}")

        if method == "initialize":
            with LOCK:
                STATE["counter"] += 1
                new_session = f"qa-sess-{STATE['counter']}"
                STATE["sessions"].add(new_session)
            self.send_json(200, {
                "jsonrpc": "2.0",
                "id": request_id,
                "result": {
                    "protocolVersion": (payload.get("params") or {}).get("protocolVersion", "2025-06-18"),
                    "capabilities": {"tools": {"listChanged": False}},
                    "serverInfo": {"name": "qa-mock-http", "version": "1.0.0"},
                },
            }, {"Mcp-Session-Id": new_session})
            log(f"[MCP] 新会话 {new_session}")
            return

        if method == "notifications/initialized":
            if not valid_session:
                self.send_json(404, {"error": "unknown session"})
                return
            self.send_response(202)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        if not valid_session:
            self.send_json(404, {"error": "unknown session"})
            return

        if method == "tools/list":
            events = [
                {"jsonrpc": "2.0", "method": "notifications/message", "params": {"level": "info", "data": "listing"}},
                {"jsonrpc": "2.0", "id": request_id, "result": {"tools": [
                    {"name": "echo", "description": "原样返回输入文本（HTTP QA 测试用）",
                     "inputSchema": {"type": "object", "properties": {"text": {"type": "string"}}, "required": ["text"]}},
                    {"name": "whoami", "description": "返回本次请求收到的 X-QA-Token 请求头值",
                     "inputSchema": {"type": "object"}},
                    {"name": "expire", "description": "让当前会话说失效一次，用于测试自动重新初始化",
                     "inputSchema": {"type": "object"}},
                ]}},
            ]
            data = "".join(": keepalive\n\n" + "data: " + json.dumps(event, ensure_ascii=False) + "\n\n" for event in events).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return

        if method == "tools/call":
            params = payload.get("params") or {}
            name = params.get("name")
            arguments = params.get("arguments") or {}
            if name == "expire":
                with LOCK:
                    already = STATE["expired_once"]
                    if not already:
                        STATE["expired_once"] = True
                        STATE["sessions"].clear()
                if not already:
                    log("[MCP] 模拟会话过期，返回 404")
                    self.send_json(404, {"error": "session expired"})
                    return
                result = {"content": [{"type": "text", "text": "expired-then-ok"}]}
            elif name == "whoami":
                result = {"content": [{"type": "text", "text": "X-QA-Token=" + (token or "(未收到)")}]}
            else:
                result = {"content": [{"type": "text", "text": "HTTP-ECHO: " + str(arguments.get("text", ""))}]}
            sse = (
                "event: message\n"
                "data: " + json.dumps({"jsonrpc": "2.0", "method": "notifications/progress", "params": {"progress": 1}}) + "\n\n"
                "event: message\n"
                "data: " + json.dumps({"jsonrpc": "2.0", "id": request_id, "result": result}, ensure_ascii=False) + "\n\n"
            ).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Content-Length", str(len(sse)))
            self.end_headers()
            self.wfile.write(sse)
            return

        self.send_json(200, {"jsonrpc": "2.0", "id": request_id, "error": {"code": -32601, "message": "Method not found"}})


class QuietServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def handle_error(self, request, client_address):
        # 客户端退出或取消时主动断开连接是测试中的正常现象，不打印堆栈干扰 QA 观察。
        pass


if __name__ == "__main__":
    server = QuietServer(("127.0.0.1", PORT), Handler)
    log(f"QA mock server 已启动：")
    log(f"  模型 Base URL : http://127.0.0.1:{PORT}/v1")
    log(f"  MCP URL       : http://127.0.0.1:{PORT}/mcp")
    log("按 Ctrl+C 停止。")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        log("已停止。")
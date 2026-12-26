#!/usr/bin/env python3
"""CMDAgent QA 用的本地 stdio MCP 模拟服务。

用法（在 native 目录或任意目录下均可）：
    native\\bin\\Python\\python.exe native\\qa\\mock_mcp_stdio.py

协议：MCP stdio（每行一条 JSON-RPC 2.0 消息）；支持 initialize / tools/list / tools/call。
提供工具：
    echo(text)            原样返回 "STDIO-ECHO: <text>"
    add(a, b)             返回两数之和
"""
import json
import sys


def send(message):
    sys.stdout.write(json.dumps(message, ensure_ascii=False) + "\n")
    sys.stdout.flush()


def reply(request_id, result):
    send({"jsonrpc": "2.0", "id": request_id, "result": result})


def main():
    for raw in sys.stdin:
        raw = raw.strip()
        if not raw:
            continue
        try:
            message = json.loads(raw)
        except Exception:
            continue
        method = message.get("method")
        request_id = message.get("id")
        params = message.get("params") or {}
        if method == "initialize":
            reply(request_id, {
                "protocolVersion": params.get("protocolVersion", "2025-06-18"),
                "capabilities": {"tools": {"listChanged": False}},
                "serverInfo": {"name": "qa-mock-stdio", "version": "1.0.0"},
            })
        elif method == "notifications/initialized":
            continue
        elif method == "tools/list":
            reply(request_id, {"tools": [
                {
                    "name": "echo",
                    "description": "原样返回输入文本（QA 测试用）",
                    "inputSchema": {
                        "type": "object",
                        "properties": {"text": {"type": "string", "description": "要返回的文本"}},
                        "required": ["text"],
                    },
                },
                {
                    "name": "add",
                    "description": "计算两个整数之和（QA 测试用）",
                    "inputSchema": {
                        "type": "object",
                        "properties": {"a": {"type": "number"}, "b": {"type": "number"}},
                        "required": ["a", "b"],
                    },
                },
            ]})
        elif method == "tools/call":
            name = params.get("name")
            arguments = params.get("arguments") or {}
            if name == "echo":
                text = "STDIO-ECHO: " + str(arguments.get("text", ""))
                reply(request_id, {"content": [{"type": "text", "text": text}]})
            elif name == "add":
                try:
                    total = arguments.get("a", 0) + arguments.get("b", 0)
                    reply(request_id, {"content": [{"type": "text", "text": "SUM: " + str(total)}]})
                except Exception as error:
                    reply(request_id, {"content": [{"type": "text", "text": "ERROR: " + str(error)}], "isError": True})
            else:
                reply(request_id, {"content": [{"type": "text", "text": "ERROR: unknown tool " + str(name)}], "isError": True})
        elif request_id is not None:
            send({"jsonrpc": "2.0", "id": request_id, "error": {"code": -32601, "message": "Method not found"}})


if __name__ == "__main__":
    main()
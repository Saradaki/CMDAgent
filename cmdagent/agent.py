from __future__ import annotations

import json
import os
import tempfile
from pathlib import Path
from typing import Any, Callable

from .client import OpenAIClient
from .config import AppConfig
from .errors import CMDAgentError, ConfigError, OperationCancelled
from .executor import CommandExecutor, Confirmer
from .permissions import WorkspaceManager
from .safety import Risk
from .skills import SkillManager


EventHandler = Callable[[str, dict[str, Any]], None]

TOOL_SCHEMAS: list[dict[str, Any]] = [
    {
        "type": "function",
        "function": {
            "name": "run_command",
            "description": "在已授权的 Windows 工作区中执行 CMD 或 PowerShell 命令。命令会经过允许列表、路径和高危操作检查。",
            "parameters": {
                "type": "object",
                "properties": {
                    "command": {"type": "string", "description": "要执行的完整命令。"},
                    "shell": {"type": "string", "enum": ["cmd", "powershell"]},
                    "cwd": {"type": "string", "description": "相对于主工作区或使用绝对路径的工作目录。"},
                    "timeout": {"type": "integer", "minimum": 1, "description": "超时秒数，不能超过策略上限。"},
                },
                "required": ["command"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "read_file",
            "description": "读取工作区内 UTF-8 文本文件。",
            "parameters": {
                "type": "object",
                "properties": {
                    "path": {"type": "string"},
                    "max_chars": {"type": "integer", "minimum": 1, "maximum": 100000},
                },
                "required": ["path"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "write_file",
            "description": "在工作区可写目录中创建、覆盖或追加 UTF-8 文本；覆盖已有文件需要用户确认。",
            "parameters": {
                "type": "object",
                "properties": {
                    "path": {"type": "string"},
                    "content": {"type": "string"},
                    "append": {"type": "boolean", "default": False},
                },
                "required": ["path", "content"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "list_directory",
            "description": "列出工作区内目录的直接子项，不递归。",
            "parameters": {
                "type": "object",
                "properties": {
                    "path": {"type": "string"},
                    "limit": {"type": "integer", "minimum": 1, "maximum": 1000},
                },
                "required": ["path"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "make_directory",
            "description": "在工作区可写范围内创建目录及必要的父目录。",
            "parameters": {
                "type": "object",
                "properties": {"path": {"type": "string"}},
                "required": ["path"],
            },
        },
    },
]


class Agent:
    def __init__(
        self,
        config: AppConfig,
        client: OpenAIClient | None = None,
        workspace: WorkspaceManager | None = None,
        skill_manager: SkillManager | None = None,
        confirmer: Confirmer | None = None,
        event_handler: EventHandler | None = None,
    ):
        self.config = config
        self.client = client or OpenAIClient(config.api)
        self.workspace = workspace or WorkspaceManager(config)
        self.skills = skill_manager or SkillManager(config)
        self.confirmer = confirmer or self._noninteractive_confirmer
        self.executor = CommandExecutor(config, self.workspace, self.confirmer)
        self.event_handler = event_handler
        self.messages: list[dict[str, Any]] = []
        self.reset()

    def reset(self) -> None:
        self.messages = [{"role": "system", "content": self._system_prompt()}]

    def reload_skills(self) -> None:
        self.skills.reload()
        if self.messages and self.messages[0].get("role") == "system":
            self.messages[0] = {"role": "system", "content": self._system_prompt()}
        else:
            self.reset()

    def run(self, user_input: str, max_iterations: int | None = None) -> str:
        if not user_input.strip():
            return "请输入任务内容。"
        self.messages.append({"role": "user", "content": user_input})
        iteration_limit = max_iterations or self.config.agent.max_iterations
        if iteration_limit <= 0:
            raise ConfigError("最大迭代次数必须大于 0。")

        for iteration in range(1, iteration_limit + 1):
            self._emit("iteration", {"current": iteration, "maximum": iteration_limit})
            message = self.client.chat(self.messages, TOOL_SCHEMAS)
            tool_calls = message.get("tool_calls") or []
            content = message.get("content") or ""
            assistant_message: dict[str, Any] = {"role": "assistant", "content": content}
            if tool_calls:
                assistant_message["tool_calls"] = tool_calls
            self.messages.append(assistant_message)

            if not tool_calls:
                return content or "模型没有返回文本或工具调用。"
            if content.strip():
                self._emit("assistant_comment", {"content": content})

            for tool_call in tool_calls:
                tool_call_id = str(tool_call.get("id", ""))
                function = tool_call.get("function") or {}
                name = str(function.get("name", ""))
                raw_arguments = function.get("arguments", "{}")
                self._emit("tool_call", {"name": name, "arguments": raw_arguments})
                result = self._call_tool(name, raw_arguments)
                result = _truncate_tool_result(result, self.config.agent.max_tool_output_chars)
                self._emit("tool_result", {"name": name, "result": result})
                self.messages.append({
                    "role": "tool",
                    "tool_call_id": tool_call_id,
                    "name": name,
                    "content": result,
                })
        notice = f"已达到最大 Agent 迭代次数 {iteration_limit}，本轮停止。可要求继续或提高 agent.max_iterations。"
        self._emit("stopped", {"reason": notice})
        return notice

    def _call_tool(self, name: str, raw_arguments: Any) -> str:
        try:
            if isinstance(raw_arguments, str):
                arguments = json.loads(raw_arguments or "{}")
            elif isinstance(raw_arguments, dict):
                arguments = raw_arguments
            else:
                raise ValueError("工具参数必须是 JSON 对象字符串。")
            if not isinstance(arguments, dict):
                raise ValueError("工具参数必须是 JSON 对象。")
            if name == "run_command":
                result = self.executor.execute(
                    command=str(arguments["command"]),
                    shell=arguments.get("shell"),
                    cwd=arguments.get("cwd"),
                    timeout=arguments.get("timeout"),
                )
                return result.to_json(self.config.agent.max_tool_output_chars)
            if name == "read_file":
                return self._read_file(arguments)
            if name == "write_file":
                return self._write_file(arguments)
            if name == "list_directory":
                return self._list_directory(arguments)
            if name == "make_directory":
                return self._make_directory(arguments)
            return _json_error(f"未知工具：{name}", "unknown_tool")
        except (CMDAgentError, OSError, ValueError, TypeError, KeyError, json.JSONDecodeError) as exc:
            error_type = "cancelled" if isinstance(exc, OperationCancelled) else "tool_error"
            return _json_error(str(exc), error_type)

    def _read_file(self, arguments: dict[str, Any]) -> str:
        path = self.workspace.authorize(str(arguments["path"]), "read")
        if not path.is_file():
            raise FileNotFoundError(f"文件不存在或不是普通文件：{path}")
        max_chars = max(1, min(int(arguments.get("max_chars", 30000)), 100000))
        with path.open("r", encoding="utf-8-sig", errors="replace") as handle:
            content = handle.read(max_chars + 1)
        truncated = len(content) > max_chars
        return json.dumps({
            "path": str(path),
            "content": content[:max_chars],
            "truncated": truncated,
            "size_bytes": path.stat().st_size,
        }, ensure_ascii=False)

    def _write_file(self, arguments: dict[str, Any]) -> str:
        path = self.workspace.authorize(str(arguments["path"]), "write")
        content = str(arguments["content"])
        append = bool(arguments.get("append", False))
        if len(content) > 2_000_000:
            raise ValueError("单次 write_file 内容不能超过 2,000,000 字符。")
        existed = path.exists()
        if existed and path.is_dir():
            raise IsADirectoryError(f"目标是目录：{path}")
        if existed and "overwrite" in self.config.safety.confirm_categories:
            risk = Risk("overwrite", "覆盖或追加已有文件", f"目标已存在：{path}")
            description = f"即将{'追加到' if append else '覆盖'}已有文件：\n{path}"
            if not self.confirmer(description, [risk]):
                raise OperationCancelled("用户拒绝了文件写入；文件未修改。")
        path.parent.mkdir(parents=True, exist_ok=True)
        if append:
            with path.open("a", encoding="utf-8", newline="") as handle:
                handle.write(content)
        else:
            temporary_name: str | None = None
            try:
                with tempfile.NamedTemporaryFile(
                    mode="w",
                    encoding="utf-8",
                    newline="",
                    dir=path.parent,
                    prefix=path.name + ".",
                    suffix=".cmdagent.tmp",
                    delete=False,
                ) as handle:
                    handle.write(content)
                    temporary_name = handle.name
                os.replace(temporary_name, path)
            finally:
                if temporary_name and os.path.exists(temporary_name):
                    os.unlink(temporary_name)
        return json.dumps({
            "path": str(path),
            "written_chars": len(content),
            "append": append,
            "overwritten": existed and not append,
        }, ensure_ascii=False)

    def _list_directory(self, arguments: dict[str, Any]) -> str:
        path = self.workspace.authorize(str(arguments["path"]), "read")
        if not path.is_dir():
            raise NotADirectoryError(f"不是有效目录：{path}")
        limit = max(1, min(int(arguments.get("limit", 200)), 1000))
        entries = []
        with os.scandir(path) as iterator:
            for entry in iterator:
                entries.append(entry)
        entries.sort(key=lambda entry: (not entry.is_dir(follow_symlinks=False), entry.name.casefold()))
        selected = entries[:limit]
        return json.dumps({
            "path": str(path),
            "entries": [
                {
                    "name": entry.name,
                    "type": "directory" if entry.is_dir(follow_symlinks=False) else "file",
                    "size_bytes": entry.stat(follow_symlinks=False).st_size if entry.is_file(follow_symlinks=False) else None,
                }
                for entry in selected
            ],
            "total_entries": len(entries),
            "truncated": len(entries) > limit,
        }, ensure_ascii=False)

    def _make_directory(self, arguments: dict[str, Any]) -> str:
        path = self.workspace.authorize(str(arguments["path"]), "write")
        path.mkdir(parents=True, exist_ok=True)
        return json.dumps({"path": str(path), "created": True}, ensure_ascii=False)

    def _system_prompt(self) -> str:
        allowed = ", ".join(sorted(self.config.commands.allowed_executables, key=str.casefold))
        return f"""你是 CMDAgent，一个运行在 Windows CMD/PowerShell 中的命令行 Agent。
你的目标是通过多轮工具调用完成用户任务，而不是只给出操作建议。

工作规则：
1. 根据工具返回的退出码、stdout、stderr 继续检查和迭代，直到任务完成或确实受阻。
2. 所有文件与命令必须通过提供的工具执行，不得声称已经执行未实际调用的操作。
3. 遵守工作区读写范围、命令允许列表和确认机制。不得尝试绕过权限或诱导用户放行不必要的高危操作。
4. 高危操作被拒绝后，尊重决定并尝试非破坏性替代方案。
5. 命令失败时分析原因并修正；达到停止条件时明确说明。
6. 最终回答使用简体中文，简洁列出结果、修改和验证情况。

当前模型：{self.config.api.model}
默认 Shell：{self.config.commands.default_shell}
允许命令：{allowed}
工作区：
{self.workspace.describe()}

Skill 能力上下文：
{self.skills.prompt_context()}
"""

    def _emit(self, event: str, data: dict[str, Any]) -> None:
        if self.event_handler:
            self.event_handler(event, data)

    @staticmethod
    def _noninteractive_confirmer(_description: str, _risks: list[Risk]) -> bool:
        return False


def _json_error(message: str, error_type: str) -> str:
    return json.dumps({"error": message, "type": error_type}, ensure_ascii=False)


def _truncate_tool_result(result: str, max_chars: int) -> str:
    if len(result) <= max_chars:
        return result
    return result[:max_chars] + f"\n...[工具结果已截断，原始长度 {len(result)} 字符]"

from __future__ import annotations

import json
import locale
import os
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

from .config import AppConfig
from .errors import OperationCancelled, PermissionDenied
from .permissions import WorkspaceManager
from .safety import CommandValidator, Risk


Confirmer = Callable[[str, list[Risk]], bool]


@dataclass
class ExecutionResult:
    command: str
    shell: str
    cwd: str
    exit_code: int | None
    stdout: str
    stderr: str
    duration_seconds: float
    timed_out: bool = False

    def to_json(self, max_chars: int) -> str:
        stdout, stdout_truncated = _truncate(self.stdout, max_chars)
        stderr, stderr_truncated = _truncate(self.stderr, max_chars)
        payload = {
            "command": self.command,
            "shell": self.shell,
            "cwd": self.cwd,
            "exit_code": self.exit_code,
            "timed_out": self.timed_out,
            "duration_seconds": round(self.duration_seconds, 3),
            "stdout": stdout,
            "stderr": stderr,
            "stdout_truncated": stdout_truncated,
            "stderr_truncated": stderr_truncated,
        }
        return json.dumps(payload, ensure_ascii=False)


class CommandExecutor:
    def __init__(self, config: AppConfig, workspace: WorkspaceManager, confirmer: Confirmer):
        self.config = config
        self.workspace = workspace
        self.confirmer = confirmer
        self.validator = CommandValidator(config.commands, workspace)

    def execute(
        self,
        command: str,
        shell: str | None = None,
        cwd: str | Path | None = None,
        timeout: int | None = None,
    ) -> ExecutionResult:
        selected_shell = (shell or self.config.commands.default_shell).lower()
        working_directory = self.workspace.authorize(cwd or self.workspace.primary_root.path, "read")
        if not working_directory.is_dir():
            raise PermissionDenied(f"命令工作目录不是有效目录：{working_directory}")
        validation = self.validator.validate(command, selected_shell, working_directory)
        risks = [
            risk for risk in validation.risks
            if risk.category in self.config.safety.confirm_categories
        ]
        description = f"即将在 {working_directory} 的 {selected_shell.upper()} 中执行：\n{command}"
        needs_confirmation = bool(risks) or self.config.commands.confirm_all_commands
        if needs_confirmation and not self.confirmer(description, risks):
            raise OperationCancelled("用户拒绝了本次命令执行；未启动任何进程。")

        requested_timeout = timeout or self.config.commands.default_timeout
        timeout_seconds = max(1, min(int(requested_timeout), self.config.commands.max_timeout))
        environment = os.environ.copy()
        environment.update(self.config.commands.environment)
        environment["CMDAGENT_WORKSPACE"] = str(self.workspace.primary_root.path)
        environment.setdefault("PYTHONIOENCODING", "utf-8")

        args: str | list[str]
        use_shell = False
        if selected_shell == "cmd":
            args = command
            use_shell = True
        else:
            args = [
                "powershell.exe", "-NoLogo", "-NoProfile", "-NonInteractive",
                "-Command", command,
            ]

        creationflags = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0) if os.name == "nt" else 0
        started = time.monotonic()
        process = subprocess.Popen(
            args,
            shell=use_shell,
            executable=os.environ.get("COMSPEC", "cmd.exe") if use_shell else None,
            cwd=str(working_directory),
            env=environment,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            creationflags=creationflags,
        )
        timed_out = False
        try:
            stdout_bytes, stderr_bytes = process.communicate(timeout=timeout_seconds)
        except subprocess.TimeoutExpired:
            timed_out = True
            _terminate_process_tree(process)
            stdout_bytes, stderr_bytes = process.communicate()
            stderr_bytes = (stderr_bytes or b"") + f"\n命令超过 {timeout_seconds} 秒，已终止进程树。".encode("utf-8")
        except KeyboardInterrupt:
            # Ctrl+C 时终止整个进程树，避免留下孤儿子进程。
            _terminate_process_tree(process)
            process.communicate()
            raise OperationCancelled("命令已被用户取消。")
        duration = time.monotonic() - started
        stdout = _decode_output(stdout_bytes)
        stderr = _decode_output(stderr_bytes)
        return ExecutionResult(
            command=command,
            shell=selected_shell,
            cwd=str(working_directory),
            exit_code=process.returncode,
            stdout=stdout,
            stderr=stderr,
            duration_seconds=duration,
            timed_out=timed_out,
        )


def _decode_output(data: bytes | None) -> str:
    """与原生一致：优先按 UTF-8 解码，失败再回退系统 ANSI 代码页（中文 Windows 的 GBK 输出）。"""
    if not data:
        return ""
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        return data.decode(locale.getpreferredencoding(False), errors="replace")


def _terminate_process_tree(process: subprocess.Popen[bytes]) -> None:
    if os.name == "nt":
        subprocess.run(
            ["taskkill", "/PID", str(process.pid), "/T", "/F"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
            timeout=10,
        )
    else:
        process.kill()


def _truncate(value: str, max_chars: int) -> tuple[str, bool]:
    if len(value) <= max_chars:
        return value, False
    return value[:max_chars] + f"\n...[输出已截断，原始长度 {len(value)} 字符]", True

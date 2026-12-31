from __future__ import annotations

import ntpath
import os
import re
from dataclasses import dataclass
from pathlib import Path

from .config import CommandPolicy
from .errors import PermissionDenied
from .permissions import WorkspaceManager


@dataclass(frozen=True)
class Risk:
    category: str
    title: str
    detail: str


@dataclass(frozen=True)
class ValidationResult:
    risks: list[Risk]


DELETE_COMMANDS = {"del", "erase", "rd", "rmdir", "remove-item", "ri", "rm", "clear-content"}
OVERWRITE_COMMANDS = {
    "copy", "copy-item", "xcopy", "robocopy", "move", "move-item", "ren", "rename",
    "rename-item", "set-content", "add-content", "out-file",
}
FORMAT_COMMANDS = {"format", "format-volume"}
PERMISSION_COMMANDS = {"icacls", "cacls", "takeown", "set-acl"}
SYSTEM_COMMANDS = {
    "shutdown", "restart-computer", "stop-computer", "stop-process", "kill", "taskkill",
    "diskpart", "bcdedit", "reg", "sc",
}
WRITE_COMMANDS = DELETE_COMMANDS | OVERWRITE_COMMANDS | FORMAT_COMMANDS | PERMISSION_COMMANDS | {
    "mkdir", "md", "new-item",
}
FILE_COMMANDS = WRITE_COMMANDS | {
    "cd", "chdir", "dir", "type", "tree", "get-childitem", "get-content", "test-path",
    "resolve-path", "get-acl", "select-string",
}
INLINE_CODE_OPTIONS = {
    "python": {"-c", "--command"},
    "python.exe": {"-c", "--command"},
    "python3": {"-c", "--command"},
    "python3.exe": {"-c", "--command"},
    "pythonw": {"-c", "--command"},
    "pythonw.exe": {"-c", "--command"},
    "py": {"-c", "--command"},
    "py.exe": {"-c", "--command"},
    "node": {"-e", "--eval", "-p", "--print"},
    "node.exe": {"-e", "--eval", "-p", "--print"},
}
SENSITIVE_ENV_MARKERS = ("KEY", "SECRET", "TOKEN", "PASSWORD", "PASSWD", "CREDENTIAL", "APIKEY")
DANGEROUS_STATIC_METHODS = re.compile(
    r"\[(?:system\.)?(?:io\.(?:file|directory)|diagnostics\.process|net\.webclient|net\.sockets\.tcpclient)\]::"
    r"(?:delete|move|appendtext|appendalltext|writealltext|writeallbytes|copy|setattributes|start|downloadfile|downloadstring|connect)",
    re.IGNORECASE,
)
SHELL_EXECUTABLES = {"cmd", "cmd.exe", "powershell", "powershell.exe", "pwsh", "pwsh.exe", "wsl", "bash", "sh"}


class CommandValidator:
    """Performs conservative static validation before starting a Windows shell."""

    def __init__(self, policy: CommandPolicy, workspace: WorkspaceManager):
        self.policy = policy
        self.workspace = workspace
        self.allowed = {canonical_executable(item) for item in policy.allowed_executables}
        self.blocked = {canonical_executable(item) for item in policy.blocked_executables}

    def validate(self, command: str, shell: str, cwd: str | Path | None = None) -> ValidationResult:
        shell = shell.lower()
        if shell not in self.policy.allowed_shells:
            raise PermissionDenied(f"Shell [{shell}] 未在 allowed_shells 中启用。")
        if not command.strip():
            raise PermissionDenied("命令不能为空。")
        if not self.policy.allow_script_blocks and _contains_unquoted_brace(command, shell):
            raise PermissionDenied("默认禁止未检查的脚本块 { ... }；请改用脚本文件或调整 allow_script_blocks。")
        if shell == "powershell" and not self.policy.allow_script_blocks and _contains_unquoted_subexpression(command):
            raise PermissionDenied("默认禁止未检查的子表达式 $( ... )，以防绕过命令检查；请改用脚本文件或调整 allow_script_blocks。")
        if _references_sensitive_env(command):
            raise PermissionDenied("命令试图读取敏感环境变量（密钥/令牌/口令等），已拒绝执行以防泄漏。")

        segments = split_command_chains(command, shell)
        if not segments or any(not segment.strip() for segment in segments):
            raise PermissionDenied("命令包含空的连接段，已拒绝执行。")

        risks: list[Risk] = []
        for segment in segments:
            tokens = tokenize(segment, shell)
            if not tokens:
                raise PermissionDenied("命令包含无法解析的片段。")
            executable = canonical_executable(tokens[0])
            if executable in self.blocked:
                raise PermissionDenied(f"命令 [{tokens[0]}] 在 blocked_executables 中被明确禁止。")
            if executable in SHELL_EXECUTABLES and not self.policy.allow_nested_shell:
                raise PermissionDenied("默认禁止嵌套 Shell，以防绕过命令检查。")
            if executable not in self.allowed:
                raise PermissionDenied(f"命令 [{tokens[0]}] 不在 allowed_executables 允许列表中。")
            if not self.policy.allow_inline_code:
                options = INLINE_CODE_OPTIONS.get(executable, set())
                if any(token.lower() in options for token in tokens[1:]):
                    raise PermissionDenied(f"默认禁止 [{tokens[0]}] 内联代码参数，以防绕过路径检查。")

            risks.extend(classify_risks(executable, segment, tokens))
            if self.policy.restrict_paths_to_workspace:
                self._validate_paths(executable, tokens, cwd, shell)
        return ValidationResult(risks=_deduplicate_risks(risks))

    def _validate_paths(self, executable: str, tokens: list[str], cwd: str | Path | None, shell: str = "powershell") -> None:
        redirection_access: str | None = None
        for index, token in enumerate(tokens):
            lowered = token.lower()
            if token in {">", ">>"}:
                redirection_access = "write"
                continue
            if token == "<":
                redirection_access = "read"
                continue
            if index == 0:
                continue

            is_redirection_target = redirection_access is not None
            access = redirection_access
            redirection_access = None
            if re.fullmatch(r"&\d+", token):
                continue
            if token.startswith("-") and not is_redirection_target:
                continue
            if token.startswith("/") and not is_redirection_target:
                # cmd 的短开关（/S /Q /? 等）跳过；其余 / 开头按路径检查（PowerShell 中 / 是根相对路径）。
                if shell == "cmd" and len(token) <= 4 and all(c.isalnum() or c == "?" for c in token[1:]):
                    continue
            if "://" in token:
                continue

            expanded = _expand_path_variables(token)
            if not _looks_like_path(expanded, executable, is_redirection_target):
                continue
            if _has_unresolved_dynamic_path(expanded):
                raise PermissionDenied(f"无法静态确认动态路径 [{token}]，已拒绝执行。")
            required_access = access or ("write" if executable in WRITE_COMMANDS else "read")
            self.workspace.authorize(expanded, required_access, cwd=cwd)


def canonical_executable(value: str) -> str:
    cleaned = value.strip().strip("\"'")
    return ntpath.basename(cleaned).lower()


def split_command_chains(command: str, shell: str) -> list[str]:
    segments: list[str] = []
    buffer: list[str] = []
    quote: str | None = None
    index = 0
    while index < len(command):
        char = command[index]
        following = command[index + 1] if index + 1 < len(command) else ""
        previous = command[index - 1] if index else ""
        if quote:
            buffer.append(char)
            if char == quote:
                quote = None
            index += 1
            continue
        if char == '"' or (shell != "cmd" and char == "'"):
            quote = char
            buffer.append(char)
            index += 1
            continue
        if (shell == "cmd" and char == "^") or (shell == "powershell" and char == "`"):
            buffer.append(char)
            if following:
                buffer.append(following)
            index += 2 if following else 1
            continue
        if char in "\r\n":
            segments.append("".join(buffer))
            buffer = []
            index += 1
            continue
        is_redirection_ampersand = char == "&" and previous in {">", "<"}
        if char in {"&", "|"} and not is_redirection_ampersand:
            segments.append("".join(buffer))
            buffer = []
            index += 2 if following == char else 1
            continue
        if shell == "powershell" and char == ";":
            segments.append("".join(buffer))
            buffer = []
            index += 1
            continue
        buffer.append(char)
        index += 1
    if quote:
        raise PermissionDenied("命令包含未闭合的引号。")
    segments.append("".join(buffer))
    return segments


def tokenize(segment: str, shell: str = "powershell") -> list[str]:
    tokens: list[str] = []
    buffer: list[str] = []
    quote: str | None = None
    index = 0

    def flush() -> None:
        if buffer:
            tokens.append("".join(buffer))
            buffer.clear()

    while index < len(segment):
        char = segment[index]
        following = segment[index + 1] if index + 1 < len(segment) else ""
        if quote:
            if char == quote:
                quote = None
            else:
                buffer.append(char)
            index += 1
            continue
        # cmd 不把单引号当引号（否则 echo a'b & del x'c 可藏链）；PowerShell 单引号才是字符串。
        if char == '"' or (shell != "cmd" and char == "'"):
            quote = char
            index += 1
            continue
        if (shell == "cmd" and char == "^") or (shell != "cmd" and char == "`"):
            if following:
                buffer.append(following)
            index += 2 if following else 1
            continue
        if char.isspace():
            flush()
            index += 1
            continue
        if char in {">", "<"}:
            flush()
            if following == char:
                tokens.append(char + following)
                index += 2
            else:
                tokens.append(char)
                index += 1
            continue
        buffer.append(char)
        index += 1
    flush()
    return tokens


def classify_risks(executable: str, segment: str, tokens: list[str]) -> list[Risk]:
    risks: list[Risk] = []
    lowered = segment.lower()
    if executable in DELETE_COMMANDS:
        risks.append(Risk("delete", "删除或清空", "该命令可能永久删除文件、目录或清空内容。"))
    if executable in OVERWRITE_COMMANDS:
        risks.append(Risk("overwrite", "覆盖或移动", "该命令可能覆盖、移动或重命名已有内容。"))
    if executable in FORMAT_COMMANDS:
        risks.append(Risk("format", "格式化", "该命令可能清除整个卷上的数据。"))
    if executable in PERMISSION_COMMANDS:
        risks.append(Risk("permission", "权限或所有者修改", "该命令可能改变文件 ACL 或系统权限。"))
    if executable in SYSTEM_COMMANDS:
        risks.append(Risk("system", "系统级修改", "该命令可能修改系统状态、服务、进程或注册表。"))
    if any(token in {">", ">>"} for token in tokens):
        risks.append(Risk("overwrite", "重定向写入", "输出重定向会创建、覆盖或追加文件。"))
    if executable == "new-item" and "-force" in {token.lower() for token in tokens}:
        risks.append(Risk("overwrite", "强制创建", "New-Item -Force 可能覆盖已有项目。"))
    if executable == "git":
        if re.search(r"\bgit\s+reset\s+[^\r\n]*--hard\b", lowered):
            risks.append(Risk("overwrite", "Git 硬重置", "git reset --hard 会丢弃工作区和暂存区修改。"))
        if re.search(r"\bgit\s+clean\s+[^\r\n]*-[a-z]*f", lowered):
            risks.append(Risk("delete", "Git 清理", "git clean -f 可能删除未跟踪文件。"))
        if re.search(r"\bgit\s+(checkout|restore)\b", lowered) and "--" in tokens:
            risks.append(Risk("overwrite", "Git 恢复", "该命令可能丢弃工作区修改。"))
        if re.search(r"\bgit\s+push\s+[^\r\n]*(--force|-f)\b", lowered):
            risks.append(Risk("system", "Git 强制推送", "强制推送可能重写远程历史。"))
        if re.search(r"\bgit\s+config\b[^\r\n]*--(global|system)\b", lowered):
            risks.append(Risk("system", "Git 全局/系统配置", "git config --global/--system 会持久化修改用户或系统级 Git 配置。"))
    if executable == "robocopy" and re.search(r"/(mir|purge)\b", lowered):
        risks.append(Risk("delete", "Robocopy 镜像删除", "robocopy /MIR 或 /PURGE 会删除目标中多余的文件。"))
    if DANGEROUS_STATIC_METHODS.search(segment):
        risks.append(Risk("system", "危险 .NET 静态调用", "该命令调用 .NET 方法执行文件删除/移动/写入、进程启动或网络下载。"))
    if executable in {"python", "python.exe", "python3", "python3.exe", "pythonw", "pythonw.exe", "py", "py.exe"} and "-m" in {t.lower() for t in tokens[1:]}:
        risks.append(Risk("system", "Python 模块执行", "python -m 会执行任意模块代码，可能绕过路径检查。"))
    return risks


def _looks_like_path(token: str, executable: str, redirection_target: bool) -> bool:
    if redirection_target:
        return True
    if re.match(r"^[A-Za-z]:[\\/]", token) or token.startswith("\\\\"):
        return True
    if token.startswith(("~", ".\\", "./", "..\\", "../")):
        return True
    if "\\" in token or "/" in token:
        return True
    return executable in FILE_COMMANDS and not token.startswith(("-", "/"))


def _expand_path_variables(token: str) -> str:
    def replace_powershell_env(match: re.Match[str]) -> str:
        return os.environ.get(match.group(1), match.group(0))

    expanded = re.sub(r"\$env:([A-Za-z_][A-Za-z0-9_]*)", replace_powershell_env, token, flags=re.IGNORECASE)
    return os.path.expandvars(expanded)


def _has_unresolved_dynamic_path(token: str) -> bool:
    return bool(re.search(r"%[^%]+%|\$env:|\$\(", token, flags=re.IGNORECASE))


def _contains_unquoted_brace(command: str, shell: str = "powershell") -> bool:
    quote: str | None = None
    escaped = False
    for char in command:
        if escaped:
            escaped = False
            continue
        if (shell == "cmd" and char == "^") or (shell != "cmd" and char == "`"):
            escaped = True
            continue
        if quote:
            if char == quote:
                quote = None
            continue
        if char == '"' or (shell != "cmd" and char == "'"):
            quote = char
        elif char in {"{", "}"}:
            return True
    return False


def _deduplicate_risks(risks: list[Risk]) -> list[Risk]:
    seen: set[tuple[str, str]] = set()
    result: list[Risk] = []
    for risk in risks:
        key = (risk.category, risk.title)
        if key not in seen:
            seen.add(key)
            result.append(risk)
    return result


def _contains_unquoted_subexpression(command: str) -> bool:
    """检测 PowerShell 未 quoted 的 $( ... ) 子表达式（可嵌入任意命令绕过检查）。"""
    quote: str | None = None
    index = 0
    while index < len(command):
        char = command[index]
        following = command[index + 1] if index + 1 < len(command) else ""
        if quote:
            if char == quote:
                quote = None
            index += 1
            continue
        if char == "`":
            index += 2
            continue
        if char in {'"', "'"}:
            quote = char
            index += 1
            continue
        if char == "$" and following == "(":
            return True
        index += 1
    return False


def _references_sensitive_env(command: str) -> bool:
    """命令是否试图展开/读取名称含密钥/令牌/口令等敏感标记的环境变量。"""
    names = re.findall(r"%([^%]+)%", command)
    names += re.findall(r"\$env:([A-Za-z_][A-Za-z0-9_]*)", command, flags=re.IGNORECASE)
    names += re.findall(r"\$([A-Za-z_][A-Za-z0-9_]*)", command)
    for name in names:
        upper = name.upper()
        if any(marker in upper for marker in SENSITIVE_ENV_MARKERS):
            return True
    return False

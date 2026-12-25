from __future__ import annotations

import copy
import json
import os
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from .errors import ConfigError


DEFAULT_ALLOWED_EXECUTABLES = [
    "cd", "chdir", "dir", "pwd", "echo", "type", "tree", "where",
    "find", "findstr", "mkdir", "md", "copy", "move", "ren", "rename",
    "del", "erase", "rd", "rmdir", "xcopy", "robocopy",
    "git", "python", "py", "pip", "pip3", "pytest", "node", "npm", "npx",
    "dotnet", "go", "cargo", "rustc", "java", "javac", "cmake",
    "Get-Location", "Get-ChildItem", "Get-Content", "Get-Date", "Test-Path",
    "Resolve-Path", "Write-Output", "Select-String", "New-Item", "Set-Content",
    "Add-Content", "Out-File", "Remove-Item", "Clear-Content", "Copy-Item",
    "Move-Item", "Rename-Item", "Get-Acl", "Set-Acl", "Select-Object",
    "Sort-Object", "Where-Object", "Measure-Object", "Compare-Object",
]

DEFAULT_BLOCKED_EXECUTABLES = [
    "cmd", "cmd.exe", "powershell", "powershell.exe", "pwsh", "wsl", "bash", "sh",
]


def default_config_path() -> Path:
    override = os.environ.get("CMDAGENT_CONFIG")
    if override:
        return Path(override).expanduser().resolve()
    appdata = os.environ.get("APPDATA")
    base = Path(appdata) if appdata else Path.home() / "AppData" / "Roaming"
    return base / "CMDAgent" / "config.json"


@dataclass
class APIConfig:
    api_key: str = ""
    api_key_env: str = "CMDAGENT_API_KEY"
    base_url: str = "https://api.openai.com/v1"
    model: str = "gpt-4o-mini"
    timeout: int = 120
    max_tokens: int = 4096
    temperature: float | None = 0.2
    max_retries: int = 2
    extra_headers: dict[str, str] = field(default_factory=dict)

    def resolved_api_key(self) -> str:
        if self.api_key_env:
            environment_value = os.environ.get(self.api_key_env, "").strip()
            if environment_value:
                return environment_value
        return self.api_key.strip()


@dataclass
class AgentConfig:
    max_iterations: int = 16
    max_tool_output_chars: int = 16000


@dataclass
class WorkspaceRoot:
    path: str
    read: bool = True
    write: bool = False


@dataclass
class CommandPolicy:
    default_shell: str = "cmd"
    allowed_shells: list[str] = field(default_factory=lambda: ["cmd", "powershell"])
    allowed_executables: list[str] = field(default_factory=lambda: copy.deepcopy(DEFAULT_ALLOWED_EXECUTABLES))
    blocked_executables: list[str] = field(default_factory=lambda: copy.deepcopy(DEFAULT_BLOCKED_EXECUTABLES))
    confirm_all_commands: bool = False
    default_timeout: int = 60
    max_timeout: int = 600
    restrict_paths_to_workspace: bool = True
    allow_nested_shell: bool = False
    allow_inline_code: bool = False
    allow_script_blocks: bool = False
    environment: dict[str, str] = field(default_factory=dict)


@dataclass
class SafetyConfig:
    confirmation_text: str = "YES"
    confirm_categories: list[str] = field(
        default_factory=lambda: ["delete", "overwrite", "format", "permission", "system"]
    )


@dataclass
class SkillsConfig:
    paths: list[str] = field(default_factory=lambda: ["skills"])
    max_chars_per_skill: int = 16000
    max_total_chars: int = 40000


@dataclass
class AppConfig:
    path: Path
    data: dict[str, Any]
    api: APIConfig
    agent: AgentConfig
    workspaces: list[WorkspaceRoot]
    commands: CommandPolicy
    safety: SafetyConfig
    skills: SkillsConfig

    @property
    def base_dir(self) -> Path:
        return self.path.parent

    def resolve_path(self, value: str | Path) -> Path:
        path = Path(os.path.expandvars(str(value))).expanduser()
        if not path.is_absolute():
            path = self.base_dir / path
        return path.resolve()

    def set_model(self, model: str) -> None:
        model = model.strip()
        if not model:
            raise ConfigError("模型 ID 不能为空。")
        self.api.model = model
        self.data.setdefault("api", {})["model"] = model

    def save(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        temporary = self.path.with_suffix(self.path.suffix + ".tmp")
        temporary.write_text(
            json.dumps(self.data, ensure_ascii=False, indent=2) + "\n",
            encoding="utf-8",
        )
        os.replace(temporary, self.path)

    @classmethod
    def from_mapping(cls, path: Path, data: dict[str, Any]) -> "AppConfig":
        if not isinstance(data, dict):
            raise ConfigError("配置文件顶层必须是 JSON 对象。")

        api_data = _object_section(data, "api")
        agent_data = _object_section(data, "agent")
        command_data = _object_section(data, "commands")
        safety_data = _object_section(data, "safety")
        skills_data = _object_section(data, "skills")

        api = APIConfig(
            api_key=str(api_data.get("api_key", "")),
            api_key_env=str(api_data.get("api_key_env", "CMDAGENT_API_KEY")),
            base_url=str(api_data.get("base_url", "https://api.openai.com/v1")).rstrip("/"),
            model=str(api_data.get("model", "gpt-4o-mini")),
            timeout=_positive_int(api_data.get("timeout", 120), "api.timeout"),
            max_tokens=_positive_int(api_data.get("max_tokens", 4096), "api.max_tokens"),
            temperature=_optional_float(api_data.get("temperature", 0.2), "api.temperature"),
            max_retries=_nonnegative_int(api_data.get("max_retries", 2), "api.max_retries"),
            extra_headers={str(k): str(v) for k, v in _dict_value(api_data.get("extra_headers", {}), "api.extra_headers").items()},
        )
        if not api.base_url.startswith(("http://", "https://")):
            raise ConfigError("api.base_url 必须是 http:// 或 https:// URL。")
        if not api.model.strip():
            raise ConfigError("api.model 不能为空；可使用 models 命令搜索并选择模型。")

        agent = AgentConfig(
            max_iterations=_positive_int(agent_data.get("max_iterations", 16), "agent.max_iterations"),
            max_tool_output_chars=_positive_int(
                agent_data.get("max_tool_output_chars", 16000), "agent.max_tool_output_chars"
            ),
        )

        workspace_values = data.get("workspaces", [{"path": ".", "read": True, "write": True}])
        if not isinstance(workspace_values, list) or not workspace_values:
            raise ConfigError("workspaces 必须是非空数组。")
        workspaces: list[WorkspaceRoot] = []
        for index, item in enumerate(workspace_values):
            if not isinstance(item, dict) or not str(item.get("path", "")).strip():
                raise ConfigError(f"workspaces[{index}] 必须包含非空 path。")
            workspaces.append(
                WorkspaceRoot(
                    path=str(item["path"]),
                    read=bool(item.get("read", True)),
                    write=bool(item.get("write", False)),
                )
            )

        commands = CommandPolicy(
            default_shell=str(command_data.get("default_shell", "cmd")).lower(),
            allowed_shells=[str(v).lower() for v in _list_value(command_data.get("allowed_shells", ["cmd", "powershell"]), "commands.allowed_shells")],
            allowed_executables=[str(v) for v in _list_value(command_data.get("allowed_executables", DEFAULT_ALLOWED_EXECUTABLES), "commands.allowed_executables")],
            blocked_executables=[str(v) for v in _list_value(command_data.get("blocked_executables", DEFAULT_BLOCKED_EXECUTABLES), "commands.blocked_executables")],
            confirm_all_commands=bool(command_data.get("confirm_all_commands", False)),
            default_timeout=_positive_int(command_data.get("default_timeout", 60), "commands.default_timeout"),
            max_timeout=_positive_int(command_data.get("max_timeout", 600), "commands.max_timeout"),
            restrict_paths_to_workspace=bool(command_data.get("restrict_paths_to_workspace", True)),
            allow_nested_shell=bool(command_data.get("allow_nested_shell", False)),
            allow_inline_code=bool(command_data.get("allow_inline_code", False)),
            allow_script_blocks=bool(command_data.get("allow_script_blocks", False)),
            environment={str(k): str(v) for k, v in _dict_value(command_data.get("environment", {}), "commands.environment").items()},
        )
        if commands.default_shell not in {"cmd", "powershell"}:
            raise ConfigError("commands.default_shell 仅支持 cmd 或 powershell。")
        if commands.default_shell not in commands.allowed_shells:
            raise ConfigError("default_shell 必须包含在 allowed_shells 中。")
        if commands.max_timeout < commands.default_timeout:
            raise ConfigError("commands.max_timeout 不能小于 default_timeout。")

        safety = SafetyConfig(
            confirmation_text=str(safety_data.get("confirmation_text", "YES")),
            confirm_categories=[str(v) for v in _list_value(
                safety_data.get("confirm_categories", ["delete", "overwrite", "format", "permission", "system"]),
                "safety.confirm_categories",
            )],
        )
        if not safety.confirmation_text:
            raise ConfigError("safety.confirmation_text 不能为空。")

        skills = SkillsConfig(
            paths=[str(v) for v in _list_value(skills_data.get("paths", ["skills"]), "skills.paths")],
            max_chars_per_skill=_positive_int(skills_data.get("max_chars_per_skill", 16000), "skills.max_chars_per_skill"),
            max_total_chars=_positive_int(skills_data.get("max_total_chars", 40000), "skills.max_total_chars"),
        )
        return cls(
            path=path.resolve(),
            data=copy.deepcopy(data),
            api=api,
            agent=agent,
            workspaces=workspaces,
            commands=commands,
            safety=safety,
            skills=skills,
        )


def load_config(path: str | Path | None = None) -> AppConfig:
    config_path = Path(path).expanduser().resolve() if path else default_config_path()
    if not config_path.is_file():
        raise ConfigError(
            f"配置文件不存在：{config_path}\n"
            f"请先运行：cmdagent --config \"{config_path}\" init --workspace ."
        )
    try:
        data = json.loads(config_path.read_text(encoding="utf-8-sig"))
    except json.JSONDecodeError as exc:
        raise ConfigError(f"配置文件 JSON 无效：{exc}") from exc
    except OSError as exc:
        raise ConfigError(f"无法读取配置文件：{exc}") from exc
    return AppConfig.from_mapping(config_path, data)


def default_config_data(workspace: str | Path) -> dict[str, Any]:
    workspace_path = Path(workspace).expanduser().resolve()
    return {
        "api": {
            "api_key": "",
            "api_key_env": "CMDAGENT_API_KEY",
            "base_url": "https://api.openai.com/v1",
            "model": "gpt-4o-mini",
            "timeout": 120,
            "max_tokens": 4096,
            "temperature": 0.2,
            "max_retries": 2,
            "extra_headers": {},
        },
        "agent": {"max_iterations": 16, "max_tool_output_chars": 16000},
        "workspaces": [{"path": str(workspace_path), "read": True, "write": True}],
        "commands": {
            "default_shell": "cmd",
            "allowed_shells": ["cmd", "powershell"],
            "allowed_executables": copy.deepcopy(DEFAULT_ALLOWED_EXECUTABLES),
            "blocked_executables": copy.deepcopy(DEFAULT_BLOCKED_EXECUTABLES),
            "confirm_all_commands": False,
            "default_timeout": 60,
            "max_timeout": 600,
            "restrict_paths_to_workspace": True,
            "allow_nested_shell": False,
            "allow_inline_code": False,
            "allow_script_blocks": False,
            "environment": {},
        },
        "safety": {
            "confirmation_text": "YES",
            "confirm_categories": ["delete", "overwrite", "format", "permission", "system"],
        },
        "skills": {
            "paths": [str(workspace_path / "skills")],
            "max_chars_per_skill": 16000,
            "max_total_chars": 40000,
        },
    }


def _object_section(data: dict[str, Any], key: str) -> dict[str, Any]:
    value = data.get(key, {})
    return _dict_value(value, key)


def _dict_value(value: Any, name: str) -> dict[str, Any]:
    if not isinstance(value, dict):
        raise ConfigError(f"{name} 必须是 JSON 对象。")
    return value


def _list_value(value: Any, name: str) -> list[Any]:
    if not isinstance(value, list):
        raise ConfigError(f"{name} 必须是数组。")
    return value


def _positive_int(value: Any, name: str) -> int:
    try:
        result = int(value)
    except (TypeError, ValueError) as exc:
        raise ConfigError(f"{name} 必须是整数。") from exc
    if result <= 0:
        raise ConfigError(f"{name} 必须大于 0。")
    return result


def _nonnegative_int(value: Any, name: str) -> int:
    result = _positive_int(value, name) if value else 0
    if result < 0:
        raise ConfigError(f"{name} 不能小于 0。")
    return result


def _optional_float(value: Any, name: str) -> float | None:
    if value is None:
        return None
    try:
        return float(value)
    except (TypeError, ValueError) as exc:
        raise ConfigError(f"{name} 必须是数字或 null。") from exc

from __future__ import annotations

import os
from dataclasses import dataclass
from pathlib import Path

from .config import AppConfig, WorkspaceRoot
from .errors import ConfigError, PermissionDenied


@dataclass(frozen=True)
class ResolvedRoot:
    path: Path
    read: bool
    write: bool


class WorkspaceManager:
    """Resolves paths and enforces per-root read/write permissions."""

    def __init__(self, config: AppConfig):
        self.config = config
        self.roots = [self._resolve_root(item) for item in config.workspaces]
        if not any(root.read or root.write for root in self.roots):
            raise ConfigError("至少一个工作区需要启用 read 或 write。")
        self.primary_root = next(
            (root for root in self.roots if root.read and root.write),
            self.roots[0],
        )

    def _resolve_root(self, item: WorkspaceRoot) -> ResolvedRoot:
        path = self.config.resolve_path(item.path)
        if not path.exists() or not path.is_dir():
            raise ConfigError(f"工作区不存在或不是目录：{path}")
        return ResolvedRoot(path=path, read=item.read, write=item.write)

    def resolve(self, value: str | Path = ".", cwd: str | Path | None = None) -> Path:
        raw = os.path.expandvars(str(value))
        path = Path(raw).expanduser()
        if not path.is_absolute():
            base = Path(cwd) if cwd is not None else self.primary_root.path
            path = base / path
        return path.resolve()

    def authorize(
        self,
        value: str | Path = ".",
        access: str = "read",
        cwd: str | Path | None = None,
    ) -> Path:
        if access not in {"read", "write"}:
            raise ValueError("access 必须是 read 或 write")
        candidate = self.resolve(value, cwd=cwd)
        matches = [root for root in self.roots if _is_within(candidate, root.path)]
        matches.sort(key=lambda root: len(root.path.parts), reverse=True)
        for root in matches:
            allowed = root.read if access == "read" else root.write
            if allowed:
                return candidate
        if matches:
            raise PermissionDenied(f"工作区 [{matches[0].path}] 不允许{('读取' if access == 'read' else '写入')}：{candidate}")
        raise PermissionDenied(f"路径超出已授权工作区：{candidate}")

    def describe(self) -> str:
        lines = []
        for root in self.roots:
            permissions = []
            if root.read:
                permissions.append("读取")
            if root.write:
                permissions.append("写入")
            lines.append(f"- {root.path} ({'/'.join(permissions) or '无权限'})")
        return "\n".join(lines)


def _is_within(candidate: Path, root: Path) -> bool:
    try:
        candidate.relative_to(root)
        return True
    except ValueError:
        return False

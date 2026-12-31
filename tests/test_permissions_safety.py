from __future__ import annotations

import os
import tempfile
import unittest
from pathlib import Path

from cmdagent.config import AppConfig, default_config_data
from cmdagent.errors import OperationCancelled, PermissionDenied
from cmdagent.executor import CommandExecutor
from cmdagent.permissions import WorkspaceManager
from cmdagent.safety import CommandValidator


class PermissionAndSafetyTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        base = Path(self.temporary.name)
        self.root = base / "workspace"
        self.root.mkdir()
        self.outside = base / "outside.txt"
        self.outside.write_text("secret", encoding="utf-8")
        self.config = AppConfig.from_mapping(base / "config.json", default_config_data(self.root))
        self.workspace = WorkspaceManager(self.config)
        self.validator = CommandValidator(self.config.commands, self.workspace)

    def tearDown(self) -> None:
        self.temporary.cleanup()

    def test_workspace_allows_inside_and_denies_outside(self) -> None:
        inside = self.workspace.authorize("folder/file.txt", "write")
        self.assertEqual(inside, (self.root / "folder" / "file.txt").resolve())
        with self.assertRaises(PermissionDenied):
            self.workspace.authorize(self.outside, "read")

    def test_read_only_workspace_denies_write(self) -> None:
        data = default_config_data(self.root)
        data["workspaces"] = [{"path": str(self.root), "read": True, "write": False}]
        workspace = WorkspaceManager(AppConfig.from_mapping(self.config.path, data))
        self.assertEqual(workspace.authorize("file.txt", "read"), self.root / "file.txt")
        with self.assertRaises(PermissionDenied):
            workspace.authorize("file.txt", "write")

    def test_nested_writable_root_overrides_read_only_parent(self) -> None:
        child = self.root / "editable"
        child.mkdir()
        data = default_config_data(self.root)
        data["workspaces"] = [
            {"path": str(self.root), "read": True, "write": False},
            {"path": str(child), "read": True, "write": True},
        ]
        workspace = WorkspaceManager(AppConfig.from_mapping(self.config.path, data))
        self.assertEqual(workspace.authorize("file.txt", "write"), child / "file.txt")
        with self.assertRaises(PermissionDenied):
            workspace.authorize(self.root / "other.txt", "write")

    def test_safe_command_has_no_risk(self) -> None:
        self.assertEqual(self.validator.validate("dir", "cmd").risks, [])
        self.assertEqual(
            self.validator.validate("Get-ChildItem | Select-Object Name", "powershell").risks,
            [],
        )

    def test_v043_safety_regressions(self) -> None:
        v = self.validator
        v.allowed.update({"git", "robocopy"})
        # S7：git config --global/--system 持久化修改全局配置，标记 system 风险。
        self.assertIn(
            "system",
            [r.category for r in v.validate("git config --global user.name tester", "cmd").risks],
        )
        # S15：robocopy /MIR|/PURGE 会删除目标多余文件，标记 delete 风险。
        self.assertIn(
            "delete",
            [r.category for r in v.validate("robocopy src dst /MIR", "cmd").risks],
        )
        # P-S1：读取敏感环境变量直接拒绝。
        with self.assertRaises(PermissionDenied):
            v.validate("echo %OPENROUTER_API_KEY%", "cmd")
        with self.assertRaises(PermissionDenied):
            v.validate("Write-Output $env:OPENROUTER_API_KEY", "powershell")
        # P-S2：未加引号的 PowerShell 子表达式直接拒绝。
        with self.assertRaises(PermissionDenied):
            v.validate("Write-Output $(Remove-Item victim.txt)", "powershell")
        # cmd 单引号不是引号：合法 echo 不被误判，直接放行。
        self.assertEqual(v.validate("echo it's fine", "cmd").risks, [])
        self.assertEqual(v.validate("echo it's a 'test'", "cmd").risks, [])

    def test_high_risk_categories_are_detected(self) -> None:
        cases = [
            ("del /q sample.txt", "cmd", "delete"),
            ("Set-Content -Path note.txt -Value changed", "powershell", "overwrite"),
            ("echo changed > note.txt", "cmd", "overwrite"),
        ]
        for command, shell, category in cases:
            with self.subTest(command=command):
                risks = self.validator.validate(command, shell).risks
                self.assertIn(category, [risk.category for risk in risks])

    def test_format_and_permission_commands_are_high_risk_when_allowed(self) -> None:
        self.validator.allowed.update({"format", "icacls"})
        self.validator.policy.restrict_paths_to_workspace = False
        format_risks = self.validator.validate("format D: /q", "cmd").risks
        self.assertIn("format", [risk.category for risk in format_risks])
        permission_risks = self.validator.validate("icacls file.txt", "cmd").risks
        self.assertIn("permission", [risk.category for risk in permission_risks])

    def test_every_chain_segment_must_be_allowed(self) -> None:
        with self.assertRaises(PermissionDenied):
            self.validator.validate("dir & calc", "cmd")
        with self.assertRaises(PermissionDenied):
            self.validator.validate("Get-ChildItem; Invoke-Expression bad", "powershell")

    def test_nested_shell_inline_code_and_script_blocks_are_blocked(self) -> None:
        with self.assertRaises(PermissionDenied):
            self.validator.validate("cmd /c dir", "cmd")
        with self.assertRaises(PermissionDenied):
            self.validator.validate("python -c \"print(1)\"", "cmd")
        with self.assertRaises(PermissionDenied):
            self.validator.validate("Get-ChildItem | ForEach-Object { $_ }", "powershell")

    def test_absolute_path_outside_workspace_is_blocked(self) -> None:
        with self.assertRaises(PermissionDenied):
            self.validator.validate(f'type "{self.outside}"', "cmd")

    @unittest.skipUnless(os.name == "nt", "Windows process execution test")
    def test_command_execution_and_declined_redirection(self) -> None:
        executor = CommandExecutor(self.config, self.workspace, lambda _description, _risks: True)
        result = executor.execute("echo hello", "cmd")
        self.assertEqual(result.exit_code, 0)
        self.assertIn("hello", result.stdout)
        powershell_result = executor.execute("Write-Output hello", "powershell")
        self.assertEqual(powershell_result.exit_code, 0)
        self.assertIn("hello", powershell_result.stdout)

        declined = CommandExecutor(self.config, self.workspace, lambda _description, _risks: False)
        with self.assertRaises(OperationCancelled):
            declined.execute("echo forbidden > should-not-exist.txt", "cmd")
        self.assertFalse((self.root / "should-not-exist.txt").exists())


if __name__ == "__main__":
    unittest.main()

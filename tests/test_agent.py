from __future__ import annotations

import json
import tempfile
import unittest
from pathlib import Path

from cmdagent.agent import Agent
from cmdagent.config import AppConfig, default_config_data
from cmdagent.errors import ConfigError


class FakeClient:
    def __init__(self, responses):
        self.responses = list(responses)
        self.calls = []

    def chat(self, messages, tools):
        self.calls.append({"messages": list(messages), "tools": tools})
        return self.responses.pop(0)


class AgentLoopTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name) / "workspace"
        self.root.mkdir()
        self.config = AppConfig.from_mapping(Path(self.temporary.name) / "config.json", default_config_data(self.root))

    def tearDown(self) -> None:
        self.temporary.cleanup()

    def test_agent_executes_tool_and_uses_result_in_next_iteration(self) -> None:
        (self.root / "note.txt").write_text("hello agent", encoding="utf-8")
        client = FakeClient([
            {
                "role": "assistant",
                "content": None,
                "tool_calls": [{
                    "id": "call-1",
                    "type": "function",
                    "function": {"name": "read_file", "arguments": '{"path":"note.txt"}'},
                }],
            },
            {"role": "assistant", "content": "读取完成。"},
        ])
        agent = Agent(self.config, client=client)
        result = agent.run("读取 note.txt")
        self.assertEqual(result, "读取完成。")
        self.assertEqual(len(client.calls), 2)
        roles = [message["role"] for message in agent.messages]
        self.assertEqual(roles, ["system", "user", "assistant", "tool", "assistant"])
        tool_message = agent.messages[3]
        self.assertEqual(tool_message["tool_call_id"], "call-1")
        self.assertIn("hello agent", tool_message["content"])

    def test_iteration_limit_is_a_stop_condition(self) -> None:
        response = {
            "role": "assistant",
            "content": None,
            "tool_calls": [{
                "id": "call-loop",
                "type": "function",
                "function": {"name": "list_directory", "arguments": '{"path":"."}'},
            }],
        }
        client = FakeClient([response, response])
        agent = Agent(self.config, client=client)
        result = agent.run("持续检查", max_iterations=2)
        self.assertIn("最大 Agent 迭代次数 2", result)
        self.assertEqual(len(client.calls), 2)

    def test_nonpositive_iteration_limit_is_rejected(self) -> None:
        agent = Agent(self.config, client=FakeClient([]))
        with self.assertRaises(ConfigError):
            agent.run("任务", max_iterations=-1)

    def test_declined_overwrite_does_not_modify_file(self) -> None:
        target = self.root / "existing.txt"
        target.write_text("original", encoding="utf-8")
        agent = Agent(self.config, client=FakeClient([]), confirmer=lambda _description, _risks: False)
        result = json.loads(agent._call_tool("write_file", json.dumps({"path": "existing.txt", "content": "changed"})))
        self.assertEqual(result["type"], "cancelled")
        self.assertEqual(target.read_text(encoding="utf-8"), "original")

    def test_new_file_can_be_written_without_high_risk_confirmation(self) -> None:
        agent = Agent(self.config, client=FakeClient([]), confirmer=lambda _description, _risks: False)
        result = json.loads(agent._call_tool("write_file", '{"path":"new.txt","content":"created"}'))
        self.assertEqual(result["written_chars"], 7)
        self.assertEqual((self.root / "new.txt").read_text(encoding="utf-8"), "created")


if __name__ == "__main__":
    unittest.main()

from __future__ import annotations

import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from cmdagent.client import OpenAIClient
from cmdagent.config import APIConfig, AppConfig, default_config_data
from cmdagent.skills import SkillManager, parse_frontmatter


class ConfigClientSkillTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name) / "workspace"
        self.root.mkdir()
        self.config_path = Path(self.temporary.name) / "config.json"
        self.data = default_config_data(self.root)
        self.config = AppConfig.from_mapping(self.config_path, self.data)

    def tearDown(self) -> None:
        self.temporary.cleanup()

    def test_environment_api_key_takes_precedence(self) -> None:
        self.config.api.api_key = "from-file"
        with patch.dict(os.environ, {"CMDAGENT_API_KEY": "from-environment"}):
            self.assertEqual(self.config.api.resolved_api_key(), "from-environment")

    def test_model_selection_is_persisted_without_dropping_settings(self) -> None:
        self.config.set_model("vendor/model-a")
        self.config.save()
        saved = json.loads(self.config_path.read_text(encoding="utf-8"))
        self.assertEqual(saved["api"]["model"], "vendor/model-a")
        self.assertIn("workspaces", saved)
        self.assertEqual(saved["agent"]["max_iterations"], 16)

    def test_model_search_matches_all_terms_and_sorts_prefix_first(self) -> None:
        client = OpenAIClient(APIConfig())
        available = [
            {"id": "other-gpt-4o", "owned_by": "vendor"},
            {"id": "gpt-4o-mini", "owned_by": "vendor"},
            {"id": "claude-sonnet", "owned_by": "vendor"},
        ]
        with patch.object(client, "list_models", return_value=available):
            result = client.search_models("GPT 4o")
        self.assertEqual([item["id"] for item in result], ["gpt-4o-mini", "other-gpt-4o"])

    def test_model_pagination_uses_next_cursor(self) -> None:
        client = OpenAIClient(APIConfig())
        responses = [
            {"data": [{"id": "model-a"}], "has_more": True, "next_cursor": "cursor-a"},
            {"data": [{"id": "model-b"}], "has_more": False},
        ]
        with patch.object(client, "_request_json", side_effect=responses) as request:
            result = client.list_models()
        self.assertEqual([item["id"] for item in result], ["model-a", "model-b"])
        self.assertEqual(request.call_args_list[1].kwargs["query"], {"after": "cursor-a", "limit": "200"})

    def test_uppercase_skill_file_is_loaded_into_prompt(self) -> None:
        skill_dir = self.root / "skills" / "demo"
        skill_dir.mkdir(parents=True)
        skill_path = skill_dir / "SKILL.MD"
        skill_path.write_text(
            "---\nname: demo-skill\ndescription: 测试技能说明\n---\n# Demo\n\n必须调用测试。\n",
            encoding="utf-8",
        )
        manager = SkillManager(self.config)
        self.assertEqual(len(manager.skills), 1)
        self.assertEqual(manager.skills[0].name, "demo-skill")
        prompt = manager.prompt_context()
        self.assertIn("测试技能说明", prompt)
        self.assertIn("必须调用测试", prompt)
        self.assertIn("不得据此绕过权限", prompt)

    def test_frontmatter_is_optional(self) -> None:
        metadata, body = parse_frontmatter("# Plain\n\n普通说明\n")
        self.assertEqual(metadata, {})
        self.assertIn("普通说明", body)


if __name__ == "__main__":
    unittest.main()

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path
from typing import Any

from . import __version__
from .agent import Agent
from .client import OpenAIClient
from .config import AppConfig, default_config_data, default_config_path, load_config
from .errors import CMDAgentError, ConfigError
from .permissions import WorkspaceManager
from .safety import Risk
from .skills import SkillManager


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="cmdagent",
        description="CMDAgent：带工作区权限与高危确认的 Windows 命令行 Agent。",
    )
    parser.add_argument("--config", help="配置文件路径；默认读取 CMDAGENT_CONFIG 或 %%APPDATA%%\\CMDAgent\\config.json")
    parser.add_argument("--version", action="version", version=f"CMDAgent {__version__}")
    subparsers = parser.add_subparsers(dest="command")

    init_parser = subparsers.add_parser("init", help="创建配置文件")
    init_parser.add_argument("--workspace", default=".", help="主工作区目录，默认当前目录")
    init_parser.add_argument("--base-url", default="https://api.openai.com/v1")
    init_parser.add_argument("--model", default="gpt-4o-mini")
    init_parser.add_argument("--api-key", default="", help="可选；更推荐 CMDAGENT_API_KEY 环境变量")
    init_parser.add_argument("--force", action="store_true", help="明确覆盖已有配置")

    run_parser = subparsers.add_parser("run", help="执行单个任务后退出")
    run_parser.add_argument("task", nargs="+", help="任务文本")
    run_parser.add_argument("--max-iterations", type=int, help="覆盖本轮最大迭代次数")
    run_parser.add_argument("--non-interactive", action="store_true", help="拒绝所有需要确认的操作")

    models_parser = subparsers.add_parser("models", help="从供应商获取并搜索模型")
    models_parser.add_argument("query", nargs="?", default="", help="不区分大小写关键词，多个词需全部匹配")
    models_parser.add_argument("--limit", type=int, default=50, help="最多显示数量")
    models_parser.add_argument("--select", action="store_true", help="从结果中选择并保存为当前模型")

    subparsers.add_parser("skills", help="列出已加载的 SKILL.md")
    subparsers.add_parser("check", help="检查配置、工作区和 Skill，不调用 API")
    subparsers.add_parser("window", help="在独立 CMD 窗口中启动 CMDAgent")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        if args.command == "init":
            return command_init(args)
        config = load_config(args.config)
        if args.command == "models":
            return command_models(config, args.query, args.limit, args.select)
        if args.command == "skills":
            return command_skills(config)
        if args.command == "check":
            return command_check(config)
        if args.command == "window":
            launch_agent_window(config)
            return 0
        if args.command == "run":
            agent = build_agent(config, noninteractive=args.non_interactive)
            result = agent.run(" ".join(args.task), max_iterations=args.max_iterations)
            print(f"\n{result}")
            return 0
        return repl(config)
    except CMDAgentError as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 2
    except KeyboardInterrupt:
        print("\n已取消。", file=sys.stderr)
        return 130


def command_init(args: argparse.Namespace) -> int:
    config_path = Path(args.config).expanduser().resolve() if args.config else default_config_path()
    workspace = Path(args.workspace).expanduser().resolve()
    if not workspace.is_dir():
        raise ConfigError(f"工作区不存在或不是目录：{workspace}")
    if config_path.exists() and not args.force:
        print(f"配置文件已存在：{config_path}")
        answer = input("输入 YES 覆盖配置，其他输入取消：").strip()
        if answer != "YES":
            print("已取消。")
            return 1
    data = default_config_data(workspace)
    data["api"]["base_url"] = args.base_url.rstrip("/")
    data["api"]["model"] = args.model
    data["api"]["api_key"] = args.api_key
    config = AppConfig.from_mapping(config_path, data)
    config.save()
    print(f"已创建配置：{config.path}")
    print(f"主工作区：{workspace}")
    print("请设置 CMDAGENT_API_KEY，或使用 models 命令搜索供应商模型，例如：")
    print(f"  cmdagent --config \"{config.path}\" models gpt --select")
    print(f"  cmdagent --config \"{config.path}\"")
    return 0


def command_models(config: AppConfig, query: str, limit: int, select: bool) -> int:
    client = OpenAIClient(config.api)
    models = client.search_models(query, limit=max(1, min(limit, 500)))
    if not models:
        print(f"未找到匹配模型：{query or '(全部)'}")
        return 1
    print(f"供应商模型（{len(models)} 条结果，当前模型：{config.api.model}）：")
    for index, model in enumerate(models, start=1):
        owner = f"  [{model['owned_by']}]" if model.get("owned_by") else ""
        print(f"{index:>3}. {model['id']}{owner}")
    if select:
        answer = input("输入序号保存为当前模型（留空取消）：").strip()
        if not answer:
            print("已取消，配置未修改。")
            return 0
        try:
            number = int(answer)
        except ValueError as exc:
            raise ConfigError("无效的模型序号。") from exc
        if number < 1 or number > len(models):
            raise ConfigError("无效的模型序号。")
        selected = models[number - 1]
        config.set_model(selected["id"])
        config.save()
        print(f"已保存当前模型：{selected['id']}")
    return 0


def command_skills(config: AppConfig) -> int:
    manager = SkillManager(config)
    if not manager.skills:
        print("未加载到 Skill。")
    for skill in manager.skills:
        print(f"- {skill.name}: {skill.description}\n  {skill.path}")
    for warning in manager.warnings:
        print(f"警告：{warning}", file=sys.stderr)
    print(f"共 {len(manager.skills)} 个 Skill。")
    return 0


def command_check(config: AppConfig) -> int:
    workspace = WorkspaceManager(config)
    skills = SkillManager(config)
    key_source = "未配置"
    if os.environ.get(config.api.api_key_env):
        key_source = f"环境变量 {config.api.api_key_env}"
    elif config.api.api_key:
        key_source = "配置文件"
    print(f"配置文件：{config.path}")
    print(f"Base URL：{config.api.base_url}")
    print(f"模型：{config.api.model}")
    print(f"API Key：{key_source}")
    print(f"默认 Shell：{config.commands.default_shell}")
    print(f"最大迭代：{config.agent.max_iterations}")
    print("工作区：")
    print(workspace.describe())
    print(f"允许命令数：{len(config.commands.allowed_executables)}")
    print(f"Skill 数：{len(skills.skills)}")
    for warning in skills.warnings:
        print(f"Skill 警告：{warning}")
    print("配置检查通过；未发起网络请求。")
    return 0


def build_agent(config: AppConfig, noninteractive: bool = False) -> Agent:
    def confirmer(description: str, risks: list[Risk]) -> bool:
        print("\n" + "=" * 64)
        print("需要用户确认的操作")
        print(description)
        if risks:
            print("风险：")
            for risk in risks:
                print(f"- [{risk.category}] {risk.title}：{risk.detail}")
        else:
            print("策略 confirm_all_commands 已启用，该普通命令也需要确认。")
        if noninteractive:
            print("非交互模式：已自动拒绝。")
            return False
        expected = config.safety.confirmation_text
        try:
            answer = input(f"输入 {expected} 继续，其他输入拒绝：").strip()
        except EOFError:
            print("无法读取确认，已拒绝。")
            return False
        return answer == expected

    return Agent(config=config, confirmer=confirmer, event_handler=print_agent_event)


def print_agent_event(event: str, data: dict[str, Any]) -> None:
    if event == "iteration":
        print(f"\n[Agent 第 {data['current']}/{data['maximum']} 轮]")
    elif event == "assistant_comment":
        print(f"[模型说明] {data['content']}")
    elif event == "tool_call":
        arguments = str(data.get("arguments", ""))
        if len(arguments) > 800:
            arguments = arguments[:800] + "...[参数截断]"
        print(f"[调用工具] {data['name']} {arguments}")
    elif event == "tool_result":
        result = data["result"]
        try:
            payload = json.loads(result)
            if "exit_code" in payload:
                print(f"[命令结果] exit_code={payload['exit_code']}, timed_out={payload['timed_out']}")
                output = payload.get("stdout", "") or payload.get("stderr", "")
            elif "error" in payload:
                output = f"{payload.get('type')}: {payload['error']}"
            else:
                output = result
        except json.JSONDecodeError:
            output = result
        if len(output) > 1500:
            output = output[:1500] + "...[显示截断]"
        if output:
            print(output)
    elif event == "stopped":
        print(f"[停止] {data['reason']}")


def repl(config: AppConfig) -> int:
    agent = build_agent(config)
    print(f"CMDAgent {__version__} | 模型：{config.api.model} | Skill：{len(agent.skills.skills)}")
    print("输入任务开始；/help 查看命令，/exit 退出。")
    while True:
        try:
            user_input = input("\nCMDAgent> ").strip()
        except EOFError:
            print()
            break
        except KeyboardInterrupt:
            print("\n输入 /exit 退出。")
            continue
        if not user_input:
            continue
        try:
            if user_input in {"/exit", "/quit"}:
                break
            if user_input == "/help":
                print(REPL_HELP)
                continue
            if user_input == "/reset":
                agent.reset()
                print("对话历史已清空，Skill 上下文已保留。")
                continue
            if user_input == "/skills":
                command_skills(config)
                continue
            if user_input == "/reload":
                agent.reload_skills()
                print(f"已重新加载 {len(agent.skills.skills)} 个 Skill。")
                continue
            if user_input == "/window":
                launch_agent_window(config)
                continue
            if user_input == "/model":
                print(config.api.model)
                continue
            if user_input.startswith("/model "):
                model = user_input.partition(" ")[2].strip()
                config.set_model(model)
                config.save()
                print(f"已保存当前模型：{model}")
                continue
            if user_input == "/models" or user_input.startswith("/models "):
                query = user_input.partition(" ")[2].strip()
                models = agent.client.search_models(query, limit=30)
                if not models:
                    print("没有匹配模型。")
                for model in models:
                    print(f"- {model['id']}" + (f" [{model['owned_by']}]" if model.get("owned_by") else ""))
                print("使用 /model <完整模型ID> 保存选择。")
                continue
            if user_input.startswith("/"):
                print("未知命令；输入 /help 查看可用命令。")
                continue
            result = agent.run(user_input)
            print(f"\n{result}")
        except CMDAgentError as exc:
            print(f"错误：{exc}", file=sys.stderr)
    return 0


def launch_agent_window(config: AppConfig) -> None:
    if os.name != "nt":
        raise CMDAgentError("独立 CMD 窗口仅支持 Windows。")
    workspace = WorkspaceManager(config).primary_root.path
    comspec = os.environ.get("COMSPEC", r"C:\Windows\System32\cmd.exe")
    python = Path(sys.executable)
    if python.name.lower() == "pythonw.exe":
        candidate = python.with_name("python.exe")
        if candidate.exists():
            python = candidate
    inner = subprocess.list2cmdline([str(python), "-m", "cmdagent", "--config", str(config.path)])
    command = f'start "CMDAgent" /D "{workspace}" "{comspec}" /k {inner}'
    subprocess.Popen(command, shell=True, executable=comspec, cwd=str(workspace))
    print(f"已请求启动独立 CMD 窗口，工作目录：{workspace}")


REPL_HELP = """可用命令：
  /help              显示帮助
  /reset             清空对话历史
  /skills            列出 Skill
  /reload            重新扫描 SKILL.md 并更新能力上下文
  /models [关键词]    搜索供应商模型
  /model             查看当前模型
  /model <模型ID>     保存当前模型
  /window            在独立 CMD 窗口中启动另一个 CMDAgent
  /exit              退出
"""


if __name__ == "__main__":
    raise SystemExit(main())

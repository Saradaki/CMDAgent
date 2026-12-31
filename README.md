# CMDAgent

**Windows 原生命令行 AI 编程助手** —— 用自然语言驱动 CMD / PowerShell：模型负责规划、写命令、调工具，CMDAgent 负责在工作区边界和权限审批下把事做完。

[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-Windows%2010%20%2F%2011-0078D6.svg)](#运行环境)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C.svg)](native/CMakeLists.txt)
[![Release](https://img.shields.io/badge/release-v0.4.3-orange.svg)](https://github.com/Saradaki/CMDAgent/releases)


## 一些必要的特殊说明
作者只是一个学生党，只有放假有时间更新，欢迎大家积极提出issues和改进意见

## 简介

CMDAgent 是运行在 Windows 终端里的命令行 AI Agent，交互体验参考 Claude Code / Codex CLI。它通过 OpenAI 兼容接口（OpenAI、DeepSeek、OpenRouter、本地 Ollama 等）多轮调用工具，直接读写文件、搜索代码、执行 CMD / PowerShell 命令，并把每一次高风险操作交给你确认；文件改动可撤销，会话可恢复，上下文可压缩。

仓库包含两套独立实现：

| 实现 | 位置 | 技术栈 | 状态 |
| --- | --- | --- | --- |
| **原生版（主推）** | [`native/`](native/) | C++20 / Win32 / WinHTTP，无第三方运行时依赖 | v0.4.3，持续更新，提供编译成品下载 |
| **Python 版** | [`cmdagent/`](cmdagent/) | Python 3.10+，纯标准库 | v0.1.0，早期参考实现 |

## 特性（原生版）

- **原生轻量**：单文件 `CMDAgent.exe`（约 3 MB），直接依赖 Windows 自带 `KERNEL32` / `USER32` / `WINHTTP` / UCRT，不需要 .NET、Node 或 Python 运行时；发行包另附内置 Python 3.15 供模型执行脚本。
- **为 Windows 终端打造**：模型直接编写并执行 CMD 或 PowerShell 命令，实时回传退出码、stdout、stderr 和耗时；支持 `Ctrl+C` 随时打断；优先在 Windows Terminal 窗口中运行；长输入按终端宽度显式折行，不会每按一个键就多出一个新行。
- **完整的工具集**：`read_file`（分页）、`write_file`、`edit_file`（精确替换 / 全部替换）、`list_directory`、`make_directory`、`glob`、`grep`、`run_command`、`ask_user`（向用户提问并等待回答）、`web_fetch`（读取网页/在线文档，自动重定向、识别编码并提取 HTML 正文）、`download_file`（Agent 直接下载模型 / 工具 / 文档到工作区，二进制安全、支持重定向与大小限制），以及通过 MCP 接入的外部工具。
- **可控的权限模型**：`ask`（默认，按规则放行 + 高风险确认）、`smart`（先让审批模型判断）、`full`（完全权限）三种模式；审批支持本次 / 本会话 / 永久允许；有工作区边界保护，越界路径和破坏性操作必须确认。
- **多模型供应商**：每个供应商是独立配置对象（自己的 Base URL、API Key、模型列表、超时等），统一以 `[供应商名] 模型名` 展示，会话内可随时切换；裸模型名只作用于当前供应商，不会再被自动归到其他供应商（切换供应商需显式写 `[供应商] 模型` 或 `供应商:模型`）；`/provider` 面板支持键盘 ↑/↓ 选择（选中行红色高亮），按 Enter 直接修改；支持 `reasoning_effort` 思考强度（`/effort`、`/dealful` 或消息末尾 `-high`）。
- **会话与记忆**：会话自动保存，支持 `--continue` / `--resume`、`/sessions`、`/export`、`/compact`、`/undo`；自动读取项目根部的 `CMDAGENT.md` / `AGENTS.md` 作为项目记忆，`/init` 可让模型生成。
- **Skill 与 MCP**：支持 `SKILL.md` 技能包（`/skill add`、`/skill new`）；MCP 客户端同时支持 stdio 与 Streamable HTTP/HTTPS（`/mcp add` 提供逐项向导）。
- **可编辑提示词与角色系统**：`Prompt\` 目录下的 `system.md`、`smart_approval.md`、`compact.md` 可以直接修改，`/prompt reload` 立即生效；`Prompt\roles\<角色名>\` 支持自定义角色，`system.md` 作为系统提示词、`tone.md` 作为独立语气文件随用户消息发送，用 `/role` 切换、`/role add <名称>` 新建；内置角色 **「极简模式」** 针对本地部署 / 小参数 LLM 优化（短回答、少工具调用、小范围读取、能默认就不追问），可编辑但不可删除。
- **Base URL 防呆与配置自愈**：忘记写 `http://` / `https://` 时自动补全（公网默认 `https://`，本机/内网默认 `http://`）；非法地址会被明确拒绝并保留原配置，写盘前再次校验，旧配置里缺少协议的地址也会自动修复，不再因为一个地址写错导致整个 `Data` 无法使用。
- **终端体验**：流式输出、思考过程展示、彩色界面（尊重 `NO_COLOR`）、多行输入显式折行、拖入文件自动转为 `@"路径"` 引用并随消息发送、输入历史与 Tab 补全、每轮 token 用量明细、`/doctor` 环境自检。
- **设置菜单**：交互会话输入 `/settings`（别名 `/prefs`）打开全屏设置菜单，↑/↓ 选择设置项，←/→ 修改或切换分类（选中行红色高亮），修改后立即写入配置文件。分类为「偏好设置」（思考过程显示、辅助命令新窗口、自动保存会话、默认 Shell）与「模型运行设置」（当前供应商、当前模型、本对话思考强度、权限模式、最大输出 Token、请求超时）。

## 下载安装

前往 **[Releases](https://github.com/Saradaki/CMDAgent/releases)** 下载最新版本（当前源码版本 `v0.4.3`；源码仓库不包含编译成品，编译成品只放在对应版本的 Release 附件中，若附件尚未上传可按下方「从源码构建」自行生成），解压到任意目录后直接运行：

```powershell
.\CMDAgent.exe
```

发行包为便携布局，解压后的目录结构：

```text
CMDAgent.exe      主程序（64 位 x64，仅可在 64 位 Windows 10/11 上运行；已彻底舍弃 32 位）
LICENSE           MIT License
Python\           内置 Python 3.15.3（32 位，含 pip 与标准库）
Prompt\           可编辑的提示词模板
Data\             首次运行后生成：配置、会话、Skill、输入历史
Temp\             运行期临时文件
```

首次启动会在终端展示《最终用户许可协议（EULA）》，输入“同意”或 `AGREE` 后进入。非交互环境请加 `--accept-eula`。

> 编译成品只放在 GitHub Releases，源码仓库不包含任何 exe / dll 等二进制文件。需要从源码构建请看下文。

### 运行环境

- Windows 10 / 11（仅 x64；Windows 11 ARM64 通过系统 x64 仿真运行）。已彻底舍弃 32 位，不再支持 32 位 Windows。
- 推荐安装 [Windows Terminal](https://aka.ms/terminal)（未安装时回退到 Windows PowerShell 窗口）
- 可访问模型供应商 API 的网络环境

## 快速开始

**1. 配置模型供应商**

首次运行后，在交互会话里输入 `/setup`，按提示填写供应商名称、Base URL、API Key 和模型；也可以直接编辑 `Data\native-config.json`（字段说明见 [`native/README.md`](native/README.md#多模型供应商)）。API Key 可以留空并改用环境变量（例如 `OPENAI_API_KEY`、`DEEPSEEK_API_KEY`），避免写入配置文件。

**2. 开始对话**

```powershell
CMDAgent                                      # 启动交互式会话
CMDAgent run "列出项目里的 Python 文件并统计行数"   # 执行单个任务后退出
CMDAgent models                               # 浏览并切换全部供应商的模型
CMDAgent sessions                             # 列出已保存的会话
CMDAgent init                                 # 创建配置文件
CMDAgent doctor                               # 环境、配置与 API 连通性自检
```

交互会话里的快捷输入：

```text
!git status            直接在工作区执行本地命令（不经过模型）
@src\main.cpp          在消息中引用工作区文件，自动附带内容（也可直接把文件拖进终端窗口）
# 记录：内网 API 地址用 https://...   把文字追加到项目记忆 CMDAGENT.md
帮我优化这段代码 -high  在消息末尾追加思考强度（auto/minimal/low/medium/high/xhigh/max）
```

**3. 常用交互命令**

| 命令 | 作用 |
| --- | --- |
| `/help` | 查看全部命令 |
| `/status` | 会话、模型、权限、工作区、MCP 与用量概况 |
| `/model`、`/models [关键词]` | 查看 / 分页浏览并切换模型 |
| `/provider [名称\|序号]` | 查看 / 切换 / 新增 / 删除 / 编辑模型供应商（交互面板 ↑/↓ 选择、红色高亮，Enter 编辑；也可 `/provider edit <名称\|序号>`） |
| `/setup` | 修改当前供应商的地址、Key 与模型 |
| `/mode [ask\|smart\|full]` | 查看 / 切换权限模式 |
| `/settings`（`/prefs`） | 打开设置菜单：↑/↓ 选择，←/→ 修改；含「偏好设置」与「模型运行设置」 |
| `/effort [强度\|auto]` | 查看 / 设置本对话的思考强度 |
| `/add-dir <目录>` | 临时追加一个读写工作区 |
| `/sessions`、`/resume <编号\|ID>`、`/new` | 管理会话 |
| `/compact`、`/context`、`/usage` | 压缩上下文、查看上下文占用与 token 用量 |
| `/undo` | 撤销最近一轮对话对文件的创建 / 覆盖 / 编辑 |
| `/init` | 让模型分析项目并生成 `CMDAGENT.md` |
| `/skill add <路径>`、`/skill new [名称]` | 管理 Skill |
| `/mcp add` | 快速添加 MCP 服务（stdio 或 Streamable HTTP） |
| `/role [名称]`、`/role add <名称>` | 查看 / 切换 / 新建角色（`system.md` 进系统提示词，`tone.md` 随用户消息发送；内置 `极简模式`） |
| `/doctor` | 逐供应商检查 Key 与 API 连通性 |
| `/prompt reload` | 重新加载 `Prompt\` 下的提示词模板 |
| `/exit` | 退出（自动保存会话） |

完整命令与快捷键列表见 [`native/README.md`](native/README.md#交互命令)。

## 权限与安全

| 模式 | 行为 |
| --- | --- |
| `ask`（默认） | 允许列表内的常见只读 / 开发命令、无害的 Python 内联计算、MCP 工具、工作区内的常规文件写入直接放行；删除、格式化、权限修改、系统级操作、未知程序、嵌套 Shell、越界路径等需要确认 |
| `smart` | 需要授权时先调用审批模型判断，允许则执行，拒绝或不可用时再询问你 |
| `full`（`--yolo`） | 跳过所有审批，请仅在隔离环境或完全信任任务时使用 |

- 审批提示按键：`y` 仅本次、`s` 本会话始终允许、`a` 永久允许（写入配置）、`n` 拒绝。
- 规则语法：`cmd:<程序名>`、`path:<read|write>:<目录>`、`overwrite:<绝对路径>`、`mcp:<服务名>/<工具名>`，在 `permissions.always_allow` 中配置。
- 默认只允许读写工作区目录内的文件，越界访问必须单独授权。
- **API Key 只保存在本机**：`Data\native-config.json` 已列入 `.gitignore`，不会随仓库分发；**不要把 `native\bin\Data\` 或自己的配置文件打包上传**。

## 从源码构建

### 原生版（C++20）

需要 CMake ≥ 3.20 和 C++20 编译器（MSVC 2022 或更高版本）：

```powershell
cmake -S native -B native/build
cmake --build native/build --config Release
ctest --test-dir native/build --output-on-failure
```

构建产物位于 `native/build/bin/CMDAgent.exe`（64 位 x64）。没有 MSVC 时可用 zig（0.13+）自带的 clang 编译，具体命令、x64 构建与测试程序构建方法见 [`native/README.md`](native/README.md#构建)。

第三方依赖仅包含随仓库提供的头文件库 `nlohmann/json`（`native/third_party/`），其余均使用 Windows 系统库。

### Python 版

需要 Python 3.10+：

```powershell
python -m venv .venv
.\.venv\Scripts\Activate.ps1
pip install -e .

cmdagent init                 # 生成配置（默认 %APPDATA%\CMDAgent\config.json）
$env:CMDAGENT_API_KEY = "sk-..."   # 推荐用环境变量提供 Key
cmdagent                      # 启动交互会话
```

子命令：`cmdagent run "<任务>"`、`cmdagent models [关键词] [--select]`、`cmdagent skills`、`cmdagent check`、`cmdagent window`。配置示例见 [`config.example.json`](config.example.json)。

运行测试：

```powershell
python -m unittest discover -s tests
```

## 仓库结构

```text
.
├── native/                 原生 C++20 / Win32 版（主推，v0.4.3）
│   ├── include/cmdagent/   头文件（配置、权限、安全、MCP、HTTP 等）
│   ├── src/                实现源码
│   ├── tests/              原生单元测试（native_tests.cpp）
│   ├── qa/                 QA 模拟服务（mock_server.py、mock_mcp_stdio.py）
│   ├── third_party/        nlohmann/json（仅头文件）
│   ├── README.md           原生版完整文档
│   └── QA.md               QA 用例与通过标准
├── cmdagent/               Python 版（v0.1.0）
├── skills/                 示例 Skill（project-guide）
├── tests/                  Python 单元测试
├── config.example.json     Python 版配置示例
├── pyproject.toml          Python 包定义
├── LICENSE                 MIT License
└── README.md
```

## 文档

- [`native/README.md`](native/README.md) —— 原生版完整说明：构建、运行、交互命令、多供应商配置、权限模式与规则、MCP、Skill、内置 Python、数据目录等
- [`native/QA.md`](native/QA.md) —— QA 测试用例表与模拟服务使用方法
- [`config.example.json`](config.example.json) —— Python 版配置示例

## 参与贡献

欢迎提交 Issue 和 Pull Request。建议流程：Fork → 新建 `feature/xxx` 或 `fix/xxx` 分支 → 提交改动 → 发起 Pull Request。

提交前请确认：

- 已运行相关测试（原生版 `ctest`，Python 版 `python -m unittest discover -s tests`）
- 没有把编译产物（exe、dll、obj、pdb、`native/bin/`、`native/build/`）、用户数据（`Data/`）或任何 API Key / `.env` 提交进仓库
- 提交信息尽量遵循 `feat:` / `fix:` / `docs:` / `refactor:` / `chore:` 前缀

## AI生成声明
本仓库包含AI生成的内容，除本项目构想和开发规划工程规范由作者设计以外，代码都是AI写的。

## 许可证

本项目采用 **MIT License** 开源，Copyright (c) 2026 Saradiki，完整条款见 [`LICENSE`](LICENSE)。使用本软件即表示你已阅读并同意首次启动展示的 EULA；如不同意，请停止使用并删除本软件。

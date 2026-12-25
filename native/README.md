# CMDAgent Native

Windows 原生命令行 AI 编程助手（C++20 / Win32，无第三方运行时依赖，仅使用系统 WinHTTP）。
通过 OpenAI 兼容接口（OpenAI、OpenRouter 等）多轮调用工具完成任务，交互体验参考 Claude Code / Codex CLI。

## 相比 0.1.0 的改进

- **会话历史**：对话自动保存到 `<Data 目录>/sessions/<时间戳>.json`，支持 `--continue` / `--resume <编号|ID>`、`/sessions`、`/resume`、`/history`；最近使用的模型也记在配置的 `api.recent_models` 中。
- **工作区不再卡死**：默认工作区自动探测项目根；越界路径/只读目录写入可以在提示中**单次 / 本会话 / 永久**授权；`/add-dir <目录>` 和 `--add-dir` 可临时追加工作区；配置里不存在的工作区会自动回退并提示。
- **工具更全**：`read_file`（支持 `offset` / `limit` / `max_chars` 分页）、`write_file`、`edit_file`（精确替换，支持 `replace_all`）、`list_directory`、`make_directory`、`glob`（`*`、`**`、`?`）、`grep`（正则 + `include` 过滤）、`run_command`。
- **上下文与记忆**：自动读取项目根下的 `CMDAGENT.md` / `AGENTS.md` 注入系统提示（`/init` 可让模型生成）；历史过长自动裁剪；`/compact` 把当前对话压缩成摘要。
- **权限更灵活**：`ask`（询问）/ `smart`（智能审批）/ `full`（完全权限）三种模式；审批提示支持单键选择 `y` 仅本次、`s` 本会话始终允许、`a` 永久允许（写入配置）、`n` 拒绝（可选填原因反馈给模型）。智能审批先调用审批模型判断，允许则直接执行，拒绝或不可用时再询问用户；`permissions.smart_model` 可指定独立的审批模型。
- **完全权限模式**：`--yolo`（或 `--mode full`、`/mode full`）跳过所有命令与路径审批。
- **模型列表翻页**：`/models [关键词]` 和 `models` 子命令在终端中提供分页浏览器（`n` 下一页、`p` 上一页、`/关键词` 筛选、`r` 刷新、输入序号切换、`q` 取消），`/model` 可快速切换最近使用的模型。
- **交互体验重做**：欢迎横幅、彩色输出（支持 `NO_COLOR` / `--no-color`）、等待动画、流式输出（正文与思考过程区分显示）、工具调用与结果摘要美化、单键审批提示、Ctrl+C 取消当前任务（再按一次强制退出）、`/status`、`/help` 等斜杠命令。
- **流式与兼容性**：默认使用 SSE 流式请求；供应商不支持流式时自动回退到普通 JSON 重试；`/models` 自动跟随 `next_cursor` / `after` 翻页拉全量列表。

## 构建

已安装 CMake + MSVC 时：

```powershell
cmake -S native -B native/build
cmake --build native/build --config Release
ctest --test-dir native/build --output-on-failure
```

无 MSVC 时可用 zig 自带 clang（仓库根目录的 `.tools/zig-package/ziglang/zig.exe`，0.13+）：

```powershell
$zig = ".tools\zig-package\ziglang\zig.exe"
$root = "native"
$src = @("common","config","skills","permissions","safety","executor","client","agent","session","cli","bootstrap","main")
foreach ($name in $src) {
  & $zig c++ -std=c++20 -O2 -c "-I$root\include" "-I$root\third_party" "$root\src\$name.cpp" -o "$root\build\obj2\$name.obj"
}
Push-Location "$root\build\obj2"
& $zig c++ -o ..\..\bin\CMDAgent.exe @($src | ForEach-Object { "$_.obj" }) -lwinhttp -luser32 -municode
Pop-Location
```

测试程序：`native/tests/native_tests.cpp` 使用与库源码相同的源码列表（不含 `main.cpp` 与 `-municode`）链接，例如：

```powershell
& $zig c++ -std=c++20 -O2 -c "-Inative\include" "-Inative\third_party" native\tests\native_tests.cpp -o native\build\obj2\native_tests.obj
Push-Location native\build\obj2
& $zig c++ -o ..\..\bin\cmdagent_native_tests.exe @($lib | ForEach-Object { "$_.obj" }) native_tests.obj -lwinhttp -luser32
Pop-Location
```

## 运行

```text
CMDAgent [选项]                    启动交互式会话
CMDAgent run <任务...> [选项]      执行单个任务后退出
CMDAgent models [关键词] [选项]    浏览/切换供应商模型（交互终端下支持翻页）
CMDAgent sessions                  列出已保存的会话
CMDAgent init [选项]               创建配置文件
CMDAgent skills | check | window   其它子命令
```

常用选项：

| 选项 | 说明 |
| --- | --- |
| `--config <文件>` | 指定配置文件（默认 `%APPDATA%\CMDAgent\Data\native-config.json`） |
| `--mode <ask\|smart\|full>` | 权限模式（默认取配置 `permissions.mode`，缺省为 `ask`） |
| `--yolo` | 等同 `--mode full`，跳过所有审批 |
| `--reasoning <on\|off>` | 是否展示模型思考过程（CoT），默认取配置 `ui.show_reasoning`（缺省 `on`）；`--no-reasoning` 等同 `off` |
| `--add-dir <目录>` | 额外授权一个工作区目录（可重复，仅本次运行） |
| `--continue`, `-c` | 继续当前目录最近的会话（清屏并展示完整聊天记录后继续） |
| `--resume <编号\|ID>` | 恢复指定会话（清屏并展示完整聊天记录后继续） |
| `--max-iterations <N>` | `run` 模式覆盖本轮最大迭代次数 |
| `--non-interactive` | 自动拒绝需要授权的操作（适合脚本/管道） |
| `--no-color` | 关闭彩色输出 |

## 交互命令

```text
/help                      帮助
/status                    会话、模型、权限、工作区、项目上下文与用量
/models [关键词]           分页浏览并切换供应商模型
/model [序号|模型ID]       查看/切换最近使用的模型
/mode [ask|smart|full]     查看/切换权限模式
/reasoning [on|off]        查看/切换思考过程（CoT）是否展示，并写入配置
/permissions [操作]        查看规则；clear-session / clear-always / remove <序号>
/add-dir <目录>            临时追加读写工作区
/sessions                  列出已保存会话
/resume <编号|ID>          清屏并载入会话，打印完整聊天记录后继续
/new | /clear              清屏并开始新会话
/history                   查看当前会话的用户消息
/compact [要求]            把当前对话压缩成摘要
/init                      让模型分析项目并生成 CMDAGENT.md
/skills                    列出 Skill
/reload                    重新加载 Skill 与项目说明
/setup                     设置 API 地址、Key 与模型
/window                    在新窗口启动另一个 CMDAgent
/exit | /quit              退出（自动保存会话）
```

快捷键：任务执行中按 `Ctrl+C` 取消当前任务（再按一次强制退出）；在输入提示符处按 `Ctrl+C` 退出。

## 权限模式与规则

| 模式 | 行为 |
| --- | --- |
| `ask`（默认） | 允许列表内的安全命令直接放行；风险命令、未知程序、嵌套 Shell、内联代码、越界路径逐个询问 |
| `smart` | 需要授权时先让审批模型输出 `{"allow":bool,"reason":str}`；允许直接执行，拒绝或不可用再询问用户 |
| `full` | 所有命令与路径访问直接执行，不再询问（`--yolo`） |

规则语法（`permissions.always_allow` 与会话规则共用）：

- `cmd:<程序名>`：允许以该程序开头的命令段（如 `cmd:git`、`cmd:whoami`），仍需通过路径检查
- `path:<read|write>:<目录>`：允许读取 / 写入该目录及子目录（`write` 同时包含 `read`）
- `overwrite:<绝对路径>`：允许无确认覆盖该文件

审批提示按键：`y` 仅本次、`s` 本会话始终允许、`a` 永久允许（写回配置文件）、`n` 拒绝；拒绝时可选填原因，原因会作为工具结果反馈给模型。

## 配置说明（新增字段）

```jsonc
{
  "api": { "recent_models": ["..."], "model": "..." },
  "agent": { "max_history_chars": 200000 },
  "permissions": { "mode": "ask", "smart_model": "", "always_allow": [] },
  "context": { "files": ["CMDAGENT.md", "AGENTS.md"], "max_file_chars": 8000 },
  "session": { "persist": true, "dir": "sessions" },
  "ui": { "show_reasoning": true }
}
```

缺失的新配置段会自动使用默认值，旧配置文件无需手动迁移。`permissions.mode` 可取 `ask` / `smart` / `full`（或别名 `default` / `auto` / `yolo`）。`ui.show_reasoning` 控制是否在终端展示思考过程（`true` 展示 / `false` 不展示）；也可以用 `--reasoning on|off` 临时覆盖，或在会话里用 `/reasoning on|off` 切换并写回配置。

载入已有会话（`--continue` / `--resume` / `/resume`）时会先清屏（`ESC[2J` + 清回滚缓冲），重新打印横幅，再把该会话的完整聊天记录（全部用户消息与助手回复正文）输出到窗口后继续对话；`/new`、`/clear` 同样会清屏后开始新会话。

## 数据与临时文件目录

应用主目录默认是 `%APPDATA%\CMDAgent`（可用环境变量 `CMDAGENT_HOME` 覆盖，没有 `APPDATA` 时回退到 exe 所在目录），其下固定分为两个文件夹：

| 目录 | 内容 |
| --- | --- |
| `Data\` | 用户数据：配置文件 `native-config.json`、会话目录 `sessions\`（`session.dir` 相对于配置文件所在目录解析） |
| `Temp\` | 临时文件：保存配置、保存会话、写入/编辑工作区文件时用于原子替换的暂存文件（`GetTempFileNameW` 生成），替换完成后立即清理，启动时自动确保目录存在 |

旧版布局（主目录下直接放 `native-config.json`、`sessions\` 和 `native-config.json.bak*`）会在首次启动时自动迁入 `Data\`，已有同名文件不覆盖；也可以直接用 `--config <文件>` 把配置放到任意位置。

## 测试

`native/tests/native_tests.cpp` 覆盖配置与旧配置兼容、工作区与命令校验、权限规则与持久化、智能审批（允许 / 拒绝 / 回退）、Agent 工具循环与流式回调、文件工具分页与编辑、glob/grep、历史裁剪与 `/compact`、命令执行（CMD / PowerShell / 完全权限 / 越界 cwd）、会话存储、Data/Temp 目录布局与旧布局迁移。
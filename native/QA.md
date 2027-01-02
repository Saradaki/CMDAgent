# CMDAgent Native 0.5.1-Pre2 完整 QA 测试文档

- 被测版本：`CMDAgent Native 0.5.1-Pre2`（发布文件：`native\bin\CMDAgent.exe`，64 位 x64；Search 运营商模板/免 Key、MCP 每轮连通性巡检与 15 秒节流重连、角色 Minimal 与数字编号、`/Update` 独立窗口更新）
- 随包运行时：`native\bin\Python\python.exe`（Python 3.15.3，64 位，含 pip）
- 文档更新：2027-01-02
- 适用范围：原生 Windows 版 CMDAgent（`native` 目录）；不包含仓库根目录旧版 Python 实现
- QA 辅助工具：`native\qa\mock_server.py`（模型 API + HTTP MCP 模拟）、`native\qa\mock_mcp_stdio.py`（stdio MCP 模拟）

---

## 1. 最低软件环境（结论）

| 项目 | 最低要求 / 支持范围 | 说明 |
| --- | --- | --- |
| 操作系统 | **Windows 10 / 11（仅 x64）**，建议 Windows 10 1809 或更高 | Windows 11 ARM64（系统 x64 仿真）可用；**32 位 Windows、Windows 7 / 8 / 8.1 不支持**，这些系统缺少系统 UCRT 及部分 Windows 8+ API，可能无法启动或行为异常 |
| 程序架构 | 发布版为 **64 位 x64**（已彻底舍弃 32 位） | 仅可运行在 64 位 Windows 10/11；源码也只支持 x64 构建（CMake 与 static_assert 在 32 位工具链下报错） |
| 系统组件 | Windows 自带 `KERNEL32.dll`、`USER32.dll`、`WINHTTP.dll` 与系统 UCRT | 不需要安装 Visual C++ 运行库，不需要管理员权限 |
| 终端 | 可交互控制台；推荐 Windows Terminal 或 Windows 10 1511+ 新版 conhost | 支持 VT 时显示彩色界面；旧控制台自动回退纯文本，不会输出乱码转义码 |
| PowerShell | Windows PowerShell 5.1（Windows 10 自带） | 用于 `powershell` shell 模式的命令执行；没有 PowerShell 时 `cmd` 模式仍可用，但依赖 PowerShell 的用例不适用 |
| Python | 随包 `Python\`（3.15.3 32 位，约 53 MB） | **无需系统安装 Python**；只拷贝 exe 而不带 `Python\` 时程序仍可对话/执行 cmd，但 Python 能力与 `doctor` 会提示缺失 |
| Node.js | 非必需 | 仅在添加基于 `npx` 的 stdio MCP 服务时需要，由用户自行安装；HTTP MCP 与内置 Python 均不依赖 Node.js |
| 磁盘 | 约 70 MB 以上可用空间 | exe 约 2.8 MB + Python 约 53 MB + Data/Temp/Prompt 增长（会话、历史、Skill） |
| 目录权限 | `CMDAgent.exe` 所在目录可写（或通过 `CMDAGENT_HOME` 指向可写目录） | `Data`、`Temp`、`Prompt` 需要可写；工作区目录需要读写权限 |
| 网络 | 能访问模型 API 与 MCP 服务 URL | 系统时间/根证书异常、代理或 TLS 拦截会导致 HTTPS 失败；程序不会跳过证书校验；离线可启动但不能请求模型 |
| 硬件 / 内存 | 能运行 64 位 Windows 10 的机器即可；建议 4 GB 及以上内存 | 64 位进程地址空间充足；已对读取/输出/HTTP 响应设置内存上限，处理超大文件、超长上下文或超大命令输出时按上限截断 |
| 显示 / 编码 | 建议终端窗口宽度 ≥ 80 列；UTF-8 输入法正常 | 中文、路径含空格可用；控制台代码页由程序切换为 UTF-8；极窄窗口或超长单行可能影响输入行重绘 |

**一句话结论：最低 64 位 Windows 10 即可，无需安装 Python、Node.js 或 VC++ 运行库；32 位 Windows、Windows 7/8 不支持。**

---

## 2. 测试前准备

### 2.1 便携目录结构

```text
native\bin\
  CMDAgent.exe          主程序（64 位 x64）
  LICENSE               MIT License 完整条款（Copyright (c) 2026 Saradaki）
  Python\python.exe     内置 Python 3.15.3
  Data\                 用户数据：native-config.json、sessions\、skills\、history.txt、eula.json
  Temp\                 运行期临时文件
  Prompt\               可编辑提示词：system.md、smart_approval.md、compact.md
native\qa\
  mock_server.py        本地模拟模型 API + Streamable HTTP MCP 服务
  mock_mcp_stdio.py     本地 stdio MCP 模拟服务
```

### 2.2 推荐隔离测试（避免污染真实 Data）

在 PowerShell 中临时指定数据目录后启动；关闭该窗口后环境变量失效：

```powershell
$env:CMDAGENT_HOME = "G:\2026-12-25-15-16-47\native\qa-test-home"
.\native\bin\CMDAgent.exe
```

说明：
- `CMDAGENT_HOME` 只改变 `Data`、`Temp`、`Prompt` 的位置；内置 Python 仍固定从 `CMDAgent.exe` 同级的 `Python\` 查找。
- 需要测试"全新安装"时，删除该隔离目录即可；不要直接删除真实 `native\bin\Data`，除非你确定要清空自己的数据。
- **首次启动 EULA**：全新隔离目录第一次启动会先显示《CMDAgent 最终用户许可协议（EULA 1.0）》，交互终端需输入 `同意` 或 `AGREE` 才会继续（接受记录写入 `Data\eula.json`，之后不再询问；`/clear-data` 或删除该文件可重新测试）。
- **非交互/自动化测试**：管道、重定向等 stdin 非控制台环境下首次运行不会等待输入，需显式追加 `--accept-eula`（表示已阅读并同意），或在交互终端先接受一次。例如：`echo "/exit" | .\native\bin\CMDAgent.exe --no-bootstrap --accept-eula`。
- 准备测试真实供应商时，请自行准备可用的 API Key，不要把密钥写入测试报告或截图。

### 2.3 启动本地 QA 模拟服务（无需真实 API Key）

打开**另一个** PowerShell 窗口（保持运行，不要关闭）：

```powershell
cd G:\2026-12-25-15-16-47
.\native\bin\Python\python.exe native\qa\mock_server.py 8765
```

看到以下输出说明启动成功（端口被占用时换一个端口，例如 8766，并同步修改下文 URL）：

```text
QA mock server 已启动：
  模型 Base URL : http://127.0.0.1:8765/v1
  MCP URL       : http://127.0.0.1:8765/mcp
按 Ctrl+C 停止。
```

然后在 CMDAgent 中把 mock 配置成一个供应商（在交互会话中输入）：

```text
/provider add
```

依次填写：
- 供应商名称：`mock`
- API Base URL：`http://127.0.0.1:8765/v1`
- API Key：任意非空文本，例如 `qa-test-key`（模拟服务不校验）
- 预置模型：`mock-chat,mock-fast,mock-tools`（或留空后执行 `/models` 动态获取）
- 是否设为当前供应商：`y`
- 再执行 `/model [mock] mock-chat`

> 如果 `/provider add` 的具体提问顺序与你的构建略有差异，按屏幕提示填写即可；也可以直接编辑隔离目录下的 `Data\native-config.json`。

模拟服务触发词：
- 发送包含 **“慢”** 的任务：每 0.5 秒返回一段，约 15 秒，用于测试 `Ctrl+C` 打断。
- 发送包含 **“工具”** 的任务：模型第一次返回调用 `mcp__remote__echo`（需先添加名为 `remote` 的 HTTP MCP 服务）。
- 发送包含 **“过期工具”** 的任务：调用 `mcp__remote__expire`，触发服务端 404，验证客户端自动重新 `initialize` 并重试。
- 发送包含 **“计算”** 的任务：调用 `run_command` 执行 `python -c "print(40+2)"`，用于验证默认权限下无害 Python 内联计算直接放行（不弹审批，工具结果含 `42`）。
- 发送包含 **“待审批”** 的任务：调用 `run_command` 执行 `cmd /c echo nested`（嵌套 Shell）或批量删除，用于验证审批面板与 `y/s/a/n`；管道/脚本测试时在下一行输入 `y` 即可。
- 发送包含 **“cmd原生”** 的任务：模型调用 `run_command(shell="cmd")` 自动执行 `echo CMD-NATIVE-OK`，用于验证原生 CMD 自动编写并执行（预期输出 `CMD-NATIVE-OK`、退出码 0）。
- 发送包含 **“ps原生”** 的任务：模型调用 `run_command(shell="powershell")` 自动执行 `Write-Output 'PS-NATIVE-OK'`，用于验证原生 Windows PowerShell 自动编写并执行（预期输出 `PS-NATIVE-OK`、退出码 0）。
- 其他普通消息：返回普通流式回复，带思考过程与用量。
- 所有 `/v1/chat/completions` 请求都会在 mock 窗口打印一行日志：`[模型] chat stream=True reasoning_effort='high' 用户消息='...'`；未发送该字段时显示 `reasoning_effort='(未发送)'`，用于核对 0.4.2 及以后版本的思考强度请求负载。

### 2.4 测试记录模板

| 用例编号 | 测试项 | 测试环境/数据 | 步骤摘要 | 实际结果 | 结论（通过/失败/阻塞） | 缺陷编号/备注 |
| --- | --- | --- | --- | --- | --- | --- |
| 示例 | ENV-01 版本检查 | Win11 26200 / x86 | 运行 `--version` | CMDAgent Native 0.4.3 | 通过 |  |

---

## 3. P0 冒烟测试（约 10 分钟）

按顺序执行，全部通过才进入详细用例：

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| SMOKE-01 | 运行 `.\native\bin\CMDAgent.exe --version` | 输出 `CMDAgent Native 0.4.3`，并显示 `Copyright (c) 2026 Saradaki 版权所有 · MIT License` |
| SMOKE-02 | 在隔离目录运行 `.\native\bin\CMDAgent.exe doctor` | 系统显示 `Windows 11 (Build 26200)` 或 `Windows 10`；显示 `64 位程序`；内置 Python 显示 `3.15.3 / 32-bit`；未配置 Key 的远程供应商跳过连通性测试且不长时间卡住 |
| SMOKE-03 | 全新隔离目录首次启动，阅读 EULA 后输入 `同意`（随后输入 `AGREE` 同样可测）；观察欢迎横幅 | EULA 1.0 显示版权与三项声明；接受后记录 `Data\eula.json`；横幅显示“原生 Win32”“内核 原生 C++/Win32 · 直接调度 CMD / PowerShell · WinHTTP 流式直连 · 单文件轻量快速”与 `© 2026 Saradaki 版权所有 · MIT License`；`模型 [mock] mock-chat` 只显示一次供应商前缀 |
| SMOKE-04 | 在输入行连续键入 `a`、`b`、`c` | 字符出现在同一行；每按一个字符不会换到下一行（输入行修复回归） |
| SMOKE-05 | 按退格键删除 `c`，按 ↑/↓ 翻历史 | 删除正确；历史命令可回填、光标位置正确 |
| SMOKE-06 | 输入 `/status` 回车 | 显示会话、模型、权限、工作区、MCP、思考过程、面板设置等，无异常 |
| SMOKE-07 | 输入 `/mcp add` 回车 | 进入“MCP 快速添加向导”，逐项提示名称、连接方式等，不直接报参数错误 |
| SMOKE-08 | 按 `Ctrl+C`（空输入行）或 `/exit` | 正常退出，不崩溃；回到命令行 |
| SMOKE-09 | 重新启动，输入 `/sessions` 或 `/history` | 上次会话/历史可见 |
| SMOKE-10 | 输入 `慢` 触发慢流，约 1 秒后按 `Ctrl+C` | 1 秒左右回到输入行并提示已取消；可继续输入下一条命令；历史不损坏 |

---

## 4. 详细功能用例

### 4.1 ENV：环境、启动与最低版本

| 编号 | 前置条件 / 步骤 | 期望结果 |
| --- | --- | --- |
| ENV-01 | 运行 `CMDAgent.exe --version`、`--help` | 版本号正确；帮助列出主要子命令与选项，无乱码 |
| ENV-02 | 运行 `doctor`（隔离目录，无 Key） | 正确显示 Windows 版本（Win11 Build≥22000 显示 Windows 11，其余 Windows 10）；显示 64 位；内置 Python 探测成功；无 Key 的远程供应商显示“跳过”，停留不超过 10 秒/供应商 |
| ENV-03 | 设置环境变量 `NO_COLOR=1` 或传 `--no-color` 启动 | 不出现 ANSI 转义字符（例如 `←[36m`），输出可读 |
| ENV-04 | 在 Windows Terminal、传统 conhost、重定向输出三种环境分别启动 | 前两者彩色/纯文本回退正常；重定向（非 TTY）输出纯文本、不弹新窗口、不阻塞等待按键 |
| ENV-05 | 把整个发布目录复制到含中文和空格的路径（如 `D:\测试 目录\CMDAgent 发布\`）后运行 `doctor` 与普通对话 | 启动正常；内置 Python、工作区、配置文件路径显示正确；中文路径不乱码 |
| ENV-06 | 只复制 `CMDAgent.exe` 到空目录（不带 `Python\`、`Data\`、`Prompt\`）运行 | 自动创建 Data/Temp/Prompt；`doctor` 标出内置 Python 缺失但不崩溃；`/status` 显示 Python 未内置；cmd 模式仍可对话 |
| ENV-07 | 检查 exe 导入表（可选，使用 QA 工具或 PE 查看器） | 仅依赖 `KERNEL32`、`USER32`、`WINHTTP` 及系统 `api-ms-win-crt-*`；不依赖 VC++ 运行库 DLL |
| ENV-08 | 在 Windows 10 实机或虚拟机运行 `doctor` + 冒烟测试 | 与 Windows 11 行为一致；若系统版本低于 Windows 10，`doctor` 给出“低于最低支持版本”告警 |
| ENV-09 | 使用只读目录作为 `CMDAGENT_HOME` 启动（可选） | 无法写配置/日志时给出明确错误或提示，不静默丢失用户数据（不崩溃） |
| ENV-10 | 系统时间明显错误 / 断网环境运行 `doctor`（可选） | `doctor` 在 10 秒左右返回失败信息，不挂死；可正常退出 |

### 4.2 UI：输入行与终端界面

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| UI-01 | 连续输入 `a b c d`、中文“你好世界”、emoji（可选） | 逐字符显示在同一行；不换行；中文/emoji 不破坏行内容 |
| UI-02 | 使用 `←` `→` `Home` `End` `Delete` 移动/删除 | 光标移动与删除位置正确；在行中间输入会插入到光标处，不跳到末尾 |
| UI-03 | 使用 `Backspace` 删除中文或 emoji | 一次删除完整字符，不留下半个乱码 |
| UI-04 | 使用 `↑`/`↓`、`Ctrl+P`/`Ctrl+N` 浏览历史 | 可翻出历史命令；编辑一半按 ↑ 再按 ↓ 能恢复未提交的草稿 |
| UI-05 | 输入 `/he` 后按 `Tab`，输入 `/m` 后按 `Tab` | 唯一匹配 `/help` 自动补全；多匹配时展示候选列表并在下方重绘提示符 |
| UI-06 | 使用 `Ctrl+A`、`Ctrl+E`、`Ctrl+U`、`Ctrl+K`、`Ctrl+W`、`Ctrl+L` | 分别到达行首、行尾、删至行首、删至行尾、删除前一个词、清屏并重绘输入行 |
| UI-07 | 输入超长文本（超过一屏宽度，可选） | 至少不崩溃、不丢字符；输入与回车能正常提交（已知边界：超宽单行回退重绘可能不如短行精致，记录现象即可） |
| UI-08 | 执行 `/exit` 后重新启动，按 ↑ | 历史命令保留（`Data\history.txt`，最多 500 条） |
| UI-09 | 运行中触发等待动画（发送慢任务） | 显示思考/等待状态及“Ctrl+C 取消”提示；取消后动画停止、光标回到正常输入行 |
| UI-10 | 分别测试普通模式（ask）与完全权限模式（full） | 提示符颜色/符号有区分（`❯`/`▶` 与 `[full]`）；不出现重复的 `[供应商]` 前缀 |
| UI-11 | 在输入行按 `Ctrl+C`（空行） | 输出 `^C` 并退出程序；不会卡住 |
| UI-12 | 在输入行按 `Ctrl+Z`（空行）或 `Ctrl+D`（空行） | 正常退出；有内容时 `Ctrl+D` 删除光标处字符，`Ctrl+Z` 不清空已有内容 |

### 4.3 MOD：模型供应商与模型列表

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| MOD-01 | 使用 mock 服务依次配置两个供应商（`mock` 与另一个端口或同样地址但名称 `mock2`） | 配置都写入 `providers`，各自有独立 `base_url`、`api_key`、`models`；切换后互不覆盖 |
| MOD-02 | `/provider`（无参数）或新窗口面板查看列表 | 显示供应商名称、地址、当前标记；`[供应商名]` 显示正常，无重复前缀 |
| MOD-03 | `/provider mock` 切换；当前供应商没有模型时再切换 | 显示 `[mock] (未指定模型)`；询问为什么时不会借用其他供应商模型名；发送任务前提示先选择模型 |
| MOD-04 | `/provider add` 输入 API Key 后观察是否还追问环境变量 | 填了 Key 就不再要求输入环境变量 Key；只有留空时才询问环境变量名 |
| MOD-05 | 执行 `/models`（交互终端） | 聚合显示所有供应商模型；分页键 `n`/`p`、`r` 刷新、`/关键词` 筛选、序号切换、`q` 退出均正常；选中模型后停留在面板内可连续切换，`q` 才退出；用 mock 可看到 `mock-chat/mock-fast/mock-tools` |
| MOD-06 | 执行 `/models fast` | 只显示匹配 `fast` 的模型；显示 `[mock] mock-fast` 格式 |
| MOD-07 | 管道模式：`echo "/models" \| CMDAgent.exe`（或输入多行命令重定向） | 非交互模式只打印当前页并立即返回，不进入翻页等待，不吞后续命令 |
| MOD-08 | `/model [mock] mock-fast`、`/model mock:mock-fast`、`/model mock-fast` 三种写法 | 都切换到 `[mock] mock-fast`；无效供应商或无效模型给出明确错误，不崩溃 |
| MOD-09 | 修改配置文件把某供应商 `api_key` 留空并设置 `api_key_env`，再设置同名系统环境变量 | Key 留空时读取环境变量；`api_key` 非空时优先用配置文件值，不被同名环境变量覆盖 |
| MOD-10 | 删除当前供应商 `/provider remove mock`（保留至少一个其他供应商） | 自动切到剩余第一个供应商并恢复其自己的 `last_model`；`recent_models` 中 `[mock] ...` 条目被清理 |
| MOD-11 | `/provider rename mock mocknew` | 当前供应商名、`recent_models` 前缀同步更新；重名或非法名称被拒绝 |
| MOD-12 | `/setup` 修改 Base URL/Key/模型并保存 | 当前会话下一次请求立即生效；`/status` 显示新配置；配置文件中 `api` 快照与 `providers` 一致 |
| MOD-13 | 在 mock 服务停止时执行 `/models` | 显示该供应商请求失败提示，但仍展示预置模型；不崩溃，可切换回其他可用供应商 |
| MOD-14 | `/provider` 交互面板连续执行 `s` 切换、Enter 编辑、`a` 新增、`d` 删除 | 每次操作完成后面板自动重绘并保持打开，不需要重复输入命令；只有 `q`/Esc 才退出 |
| MOD-15 | `/model` 面板连续切换两个模型；`/setup` 保存后输入 `r` 再修改 | `/model` 选择后留在面板内可继续切换，`q`/回车退出；`/setup` 输入 `r` 继续修改，回车退出 |

### 4.4 PERM：权限、审批与工作区

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| PERM-01 | `/mode` 查看；`/mode ask`（默认） | 显示当前模式及三种模式说明 |
| PERM-02 | 在 ask 模式让模型写入工作区外路径或执行高风险命令（如 `del /s /q build`、`setx`、越界写文件） | 弹出授权面板，包含操作详情、风险原因、选项 `y` 本次 / `s` 本会话 / `a` 永久 / `n` 拒绝；普通 CMD/PowerShell、未知低风险程序、环境变量读取不弹审批 |
| PERM-03 | 选择 `y` 后同会话再次执行同类操作 | 本次放行；再次执行仍会询问（单次授权不持久） |
| PERM-04 | 选择 `s` 后同会话再次执行；退出重开新会话测试 | 仅当前会话内免询问；新会话恢复询问 |
| PERM-05 | 选择 `a` 后检查 `/permissions` 与配置文件，再测试 `remove` / `clear-always` | 永久规则写入配置；`/permissions` 可见且可删除/清空 |
| PERM-06 | 选择 `n`，填写拒绝原因 | 不执行操作；原因回传给模型；命令/工具结果中体现拒绝 |
| PERM-07 | `/mode smart` 并触发需要审批的操作 | 先尝试智能审批（无审批模型时回退询问）；审批提示显示智能审批建议 |
| PERM-08 | `/mode full` 或启动参数 `--yolo` / `--mode full` | 提示进入完全权限模式（黄色提醒）；命令和越界路径操作不再询问；重启后默认模式按配置恢复 |
| PERM-09 | `/add-dir <目录>` 追加工作区后重启或 `/resume` 同一会话 | 新目录在当前会话与恢复会话中仍为授权工作区；`/clear` 或新会话恢复到配置默认工作区 |
| PERM-10 | 工作区目录不存在时启动 | 提示原路径不存在并临时切换到项目根；配置更新后后续启动正常 |
| PERM-11 | 审批面板按单键 `y/s/a/n`、按 `Ctrl+C`、输入非法字符 | 合法键立即生效；`Ctrl+C` 可退出审批且不误执行；非法字符提示重新输入 |
| PERM-12 | 执行 `!dir`（`!` 本地命令直达） | 直接执行本地命令，不走模型也不触发审批；输出退出码与耗时 |
| PERM-13 | 默认 ask 模式输入 `/permissions` | 明确显示“默认放行：MCP 工具=直接通过；工作区已有文件覆盖=直接通过”，以及规则语法和两个确认开关说明 |
| PERM-14 | 默认 ask 模式发送包含“计算”的任务（mock 会调用 `python -c "print(40+2)"`） | 不弹审批直接执行，工具结果 `exit_code=0`、`stdout` 含 `42`，模型总结计算完成 |
| PERM-15 | 让模型执行 `python -c "import os; os.system('dir')"` 或 `python -c "import shutil; shutil.rmtree('victim')"` | 仍命中 `inline_code` 弹出审批；拒绝后不执行。普通 `python -c "import os; print(os.listdir('.'))"`、`open('x.txt','w')` 默认直接执行 |
| PERM-16 | 默认 ask 模式发送“请调用工具”（`remote` 已添加且 `confirm_mcp_tools` 未开启） | 不弹审批，直接调用 MCP 并返回 `HTTP-ECHO: hello` |
| PERM-17 | 将 `permissions.confirm_mcp_tools` 与 `permissions.confirm_overwrite` 设为 `true` 后分别重试 MCP 工具调用与覆盖已有文件 | MCP 调用弹出审批（`y/s/a/n` 规则生效）；覆盖已有文件弹出 `overwrite` 审批，拒绝后原文件不变 |
| PERM-18 | 默认配置下让模型 `write_file` 覆盖/追加工作区已有文件；再用 shell 执行 `echo x > out.txt`、`Set-Content -Path out.txt -Value y` | 均直接执行无需审批；`/undo` 可恢复被覆盖文件；写入工作区外路径仍触发越界授权 |
| PERM-19 | ask 模式执行 `Get-ChildItem \| ForEach-Object { $_.Name }`、`$files = Get-ChildItem -Name`；再执行 `Get-ChildItem \| ForEach-Object { Remove-Item $_.FullName }` | 前两条直接执行不弹审批；含 `Remove-Item` 的脚本块弹出审批 |
| PERM-20 | 批量删除工作区文件（`del /s /q build`、`Remove-Item -Recurse build`、`Remove-Item *.tmp`）与执行 `git reset --hard`；再执行单文件删除 `del /q x.txt`、`setx` / `reg add` | 批量删除、系统/环境变量/注册表修改仍弹高风险审批，拒绝后文件/仓库未修改；单文件删除在工作区内默认直接执行 |
| PERM-21 | 旧版默认配置（`allowed_executables` 恰为旧默认 62 项）首次用 0.4.2（或此前旧版）启动；以及自定义过允许列表的配置启动 | 旧默认列表自动升级，`whoami`、`Get-Process`、`python3` 等直接放行；自定义列表保持不变 |
| PERM-22 | 用管道/重定向输入执行需要审批的操作（如 mock 触发词“待审批”，stdin 非控制台） | 不挂起等待按键；自动拒绝并提示“非交互模式（stdin 不是交互控制台）已自动拒绝；可预置 always_allow 规则或使用 --mode full”；操作未执行，随后可正常 `/exit` |
| PERM-23 | ask 模式执行 `curl.exe -I https://example.com/`、`C:\Windows\System32\curl.exe --version` | 可执行文件名自动规范化为 `curl`，直接执行且不弹审批（mock 触发词“curl测试”可在非交互下验证） |
| PERM-24 | ask 模式执行 `cmd /c dir`、`powershell -NoProfile -Command "Write-Output hello"`、`powershell -File script.ps1`；再执行 `cmd /c del /s /q build`、`powershell -Command "Remove-Item -Recurse build"` | 前三条安全内部命令直接放行；后两条递归/批量删除弹出审批 |
| PERM-25 | ask 模式执行 `reg query HKCU\Software\Test`、`sc query wuauserv`、`taskkill /PID 999999`；再执行 `taskkill /F /IM lsass.exe`、`reg delete`、`sc stop` | 仅查询/普通开发进程直接放行；关键系统进程、注册表删除和服务状态修改弹审批 |
| PERM-26 | 读取工作区外文件（`read_file`、`list_directory`、`glob`、`grep`）与在任意目录执行只读 `run_command` | 默认直接执行无需授权；写入工作区外路径仍需要授权 |
| SEARCH-01 | 配置 `search.provider=deepseek`、`api_key`（或 `DEEPSEEK_API_KEY`）后执行 `/search 关键词` 或在对话中让模型使用 `web_search` | 请求 `POST /v1/tools/search` 携带 Bearer Key、query/count/need_content/stream；返回标题、url、snippet、summary 等，并附“不可信内容”提示 |
| SEARCH-02 | 将搜索端点指向返回 `text/event-stream` 的 SSE 服务（多帧 data / [DONE]、data.results 嵌套结果） | 自动解析多帧结果，返回 `streamed=true` 与合并后的 results；`/search status` 显示已配置 |
| SEARCH-03 | 搜索端点返回 302 重定向、HTTP 500、超深嵌套 JSON、非 http(s) 结果链接；配置请求头含 CRLF 或 `Host` | 302 被拒绝且错误中不出现 API Key；500/深嵌套返回明确错误；非 http(s) 链接被过滤；配置阶段拒绝非法请求头 |
| SEC-01 | 默认配置下 `web_fetch` / `download_file` 访问 `127.0.0.1`、`localhost`、`169.254.169.254`、`10.x`、`192.168.x`、`[::1]`、带用户名密码 URL | 返回 SSRF/URL 安全错误且不发起请求、不落盘；设置 `safety.allow_private_network=true` 才允许内网测试服务器 |
| SEC-02 | 向 `http_request` 传入含 `\r\n` 的请求头或 `Host`/`Content-Length`/`Transfer-Encoding` | 直接报“请求头包含非法字符或受保护头”，不发送请求 |
| PRE2-01 | `/search templates` 与配置 `search.provider="DeepSeek 搜索"` / “深度求索” / “维基百科” | 列出 9 个模板；别名解析为 deepseek/wikipedia 并写回规范 ID；未知服务商报错并列出模板 |
| PRE2-02 | 配置免 Key 模板（维基百科默认端点、SearXNG 自建端点、DuckDuckGo）不设置任何 API Key 执行 `/search` 或 `web_search` | `search_is_configured` 为 true，直接请求成功并解析对应响应格式（维基 query.search/清理 HTML、SearXNG /search JSON、DuckDuckGo RelatedTopics） |
| PRE2-03 | 配置 Serper / Brave / Exa 模板执行 `web_search` | Serper 用 X-API-KEY + q/num；Brave 用 GET + X-Subscription-Token 并解析 web.results；Exa 用 x-api-key + numResults/contents；均不混用 Bearer |
| PRE2-04 | MCP 服务 `ping` 正常/失败；失败后 15 秒内再次调用 `refresh_connectivity()`；再手动 restart | 正常保持 running；失败标记“连通性检测失败”并清空工具；15 秒内不重复 initialize；restart 可立即恢复 |
| PRE2-05 | MCP 服务名填“文件系统”“数据库”及工具名“读取”；配置非法名称（双向控制字符、斜杠、换行）或受保护头 Host | 中文名称合法并生成互不碰撞的 ASCII 工具名（英文 mcp__hub__echo 保持不变）；非法名称/头被 ConfigError 拒绝；HTTP 拒绝非本机带请求头的明文地址 |
| PRE2-06 | `/role` 列表、`/role 2`、`/role remove <编号>`；旧 `Prompt\roles\极简模式` 目录与旧配置 active；创建 `.hidden`、`CON.txt`、`123`、`bad\u202Erole`、`日本語ロール` | 列表带 [1][2] 编号；编号切换/删除正常；旧目录迁移为 Minimal 并保留修改；旧名映射 Minimal；非法名称拒绝；中文/日文等其他语言名称可用 |
| PRE2-07 | 在副本目录运行 `CMDAgent panel update --check` / mock feed 更新；正常 `/Update` | 跳过 draft、包含 prerelease、优先 win64 zip；下载校验大小、zip 防路径遍历、x64 PE 校验；保留 Data/Temp/Prompt；替换主程序后 `--version` 自检、失败回滚；`/Update` 始终在独立新窗口运行 |

### 4.5 AG：Agent 核心、流式、输出规范、取消

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| AG-01 | 配置 mock 供应商后发送“你好” | 流式返回“这是 QA 模拟模型的普通回复。”；显示思考过程（当 `/reasoning on`）与正文；不输出原始 JSON |
| AG-02 | `/reasoning off` 后发送“你好”；再 `/reasoning on` | off 时不显示思考过程；on 时恢复显示；状态持久化到配置 |
| AG-03 | 查看输出格式（普通回复、工具调用结果、列表等） | 普通回复、列表等用纯文本+换行；不出现未渲染的 `#` 标题、`**加粗**`、代码围栏、反引号；仅表格允许 Markdown 管道表格 |
| AG-04 | 每轮任务结束后观察用量；执行 `/usage` 与 `/cost` | 每轮显示请求次数、输入/输出/合计 tokens、耗时、上下文消息数；`/usage` 与 `/cost` 显示累计与最近一轮一致 |
| AG-05 | 发送“请调用工具”（需先添加 `remote` HTTP MCP） | 模型发起 `mcp__remote__echo` 调用；工具结果显示 `HTTP-ECHO: hello`；第二轮总结包含工具返回；总用量约 2 次请求/320 tokens |
| AG-06 | 发送“再来一次过期工具” | 客户端收到 404 后自动重新 `initialize`（mock 日志出现 `qa-sess-2`）并重试 `tools/call` 成功；最终收到 `expired-then-ok` |
| AG-07 | 发送包含“慢”的任务，等待出现第一段输出后按一次 `Ctrl+C` | 约 0.1–1 秒内取消并回到输入行；输出“已取消”；不退出程序 |
| AG-08 | 取消后立即发送下一条普通消息 | 会话历史仍合法（不出现未回应的 tool_calls 导致 400）；新消息正常请求并得到回复；上下文消息数合理增加 |
| AG-09 | 在 `run` 子命令执行慢任务时按 `Ctrl+C`（需要能向控制台发送中断，或用脚本模拟 CTRL_BREAK） | 退出码 130；输出取消提示；进程及时结束，不残留模型请求 |
| AG-10 | 任务执行中连按两次 `Ctrl+C` | 第一次取消当前任务；第二次强制结束当前任务/进程（视实现可能直接终止），不出现挂死 |
| AG-11 | 发送消息包含 `@文件路径` 或 `@目录`（支持带空格路径 `@"..."`） | 自动附带文件/目录内容并受 `context.max_file_chars` 截断；不存在路径有提示 |
| AG-12 | 输入 `#记住：这个项目用 zig 编译`，再查看项目记忆与 `/reload` | 内容追加到项目 `CMDAGENT.md` 的“用户记忆”小节；当前会话立即生效 |
| AG-13 | 让模型写入或编辑工作区文件后执行 `/undo` | 恢复该轮对话产生的文件创建/覆盖/编辑；再执行一次无变化时给出提示 |
| AG-14 | `/copy` 复制最后一条助手回复；`/export [路径]` 导出会话 | 剪贴板内容为最后回复；导出文件为 Markdown，包含模型、时间与完整对话 |
| AG-15 | 长对话后执行 `/context` 与 `/compact` | `/context` 显示系统提示、历史、项目说明、Skill 占用；`/compact` 生成摘要并显示压缩用量 |
| AG-16 | 执行 `/init` | 模型分析项目并生成 `CMDAGENT.md`（使用真实模型或明确知道 mock 只返回固定文本，不把 mock 输出当作真实项目分析） |

### 4.6 DAT：会话、数据目录、提示词、清空数据

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| DAT-01 | 首次启动观察 `CMDAGENT_HOME` 下目录 | 自动生成 `Data\native-config.json`、`Data\sessions\`、`Data\skills\`、`Temp\`、`Prompt\` 默认模板 |
| DAT-02 | 进行一轮对话后退出，`/sessions` 查看；重启带 `--continue` 或 `/resume <编号>` | 会话文件保存；恢复时先清屏，再打印欢迎横幅与完整历史对话后再回到输入行 |
| DAT-03 | `/new` 或 `/clear` | 清屏并开始新会话，历史清空；Skill、项目上下文与默认工作区保留 |
| DAT-04 | 修改 `Prompt\system.md` 加入自定义文字，执行 `/prompt reload` 后发送消息（观察请求或行为） | 新系统提示立即生效；`/prompt` 显示模板目录与说明；重启后修改不丢失 |
| DAT-05 | 删除 `Prompt\system.md` 后启动 | 自动重新生成默认模板；已有其他模板文件不被覆盖 |
| DAT-06 | `/history` | 显示当前会话用户消息列表，不包含内部系统提示 |
| DAT-07 | 在隔离目录执行 `/clear-data`，在第一/二层输入 `n` 或在第三层输错短语 | 任一层未通过均不删除任何数据，提示已取消 |
| DAT-08 | 在隔离目录执行 `/clear-data`，依次输入 `y`、`y`、`DELETE ALL USER DATA`（精确大写） | 删除并重建空的 `Data\`、`Temp\`；不删除 `Prompt\`、`Python\`、可执行文件；程序立即退出，下次启动重新生成默认配置 |
| DAT-09 | 旧版布局（`native-config.json`、`sessions\` 直接在软件目录）首次启动新版 | 自动迁移到 `Data\`；已有同名文件不覆盖；迁移后正常使用 |
| DAT-10 | 在 `Data` 写入大量会话/历史（可选） | `/sessions` 列表仍可用；应用退出不影响已有文件完整性 |

### 4.7 SK：Skill 与提示词

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| SK-01 | `/skills`、`/skill path` | 显示当前 Skill 列表（空则提示未加载）与用户 Skill 目录 `Data\skills` |
| SK-02 | `/skill new qa-demo` | 在 `Data\skills\qa-demo\SKILL.md` 生成模板；`/skills` 能看到 `qa-demo` |
| SK-03 | 编辑模板后执行 `/skill reload` 或 `/reload` | Skill 描述/内容更新并注入后续系统提示 |
| SK-04 | 从目录执行 `/skill add <含 SKILL.md 的目录>`；重名不加 `--force`；加 `--force` | 正确安装到 `Data\skills\<名称>\`；重名提示；`--force` 覆盖 |
| SK-05 | `/skill remove qa-demo` | 从 `Data\skills` 删除并重新加载，`/skills` 中消失 |
| SK-06 | 安装不存在的路径或不含 SKILL.md 的目录 | 回报明确错误，不崩溃、不影响已有 Skill |

### 4.8 MCP：快速添加向导、HTTP / stdio、管理

> 需要先在另一个窗口启动 `native\qa\mock_server.py 8765`。

#### 4.8.1 MCP 快速添加向导（新功能，重点测试）

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| MCP-01 | 交互会话输入 `/mcp add` 回车 | 进入“MCP 快速添加向导”，逐项提示：第 1 步名称 → 第 2 步连接方式 → 第 3 步 URL 或启动命令 → … → 确认摘要；输出有颜色时标题/提示清晰 |
| MCP-02 | 向导添加 HTTP：名称 `remote` → 方式 `1` → URL `http://127.0.0.1:8765/mcp` → 请求头 `n` → 超时直接回车 → 确认 `y` | 显示摘要（地址、超时 30 秒，不显示请求头值）；保存并连接成功，发现 3 个工具；`/mcp list` 显示 `[HTTP] remote [运行中 · 3 个工具]` |
| MCP-03 | 向导添加 HTTP（带请求头）：名称 `remote` → 方式直接回车（默认 1）→ URL → 请求头 `y` → 输入 `X-QA-Token: secret` → 下一行直接回车结束 → 超时直接回车 → 确认回车 | 请求头提示“值已隐藏”；连接成功；mock 窗口日志显示 `token=secret`；`/mcp tools` 可见 `mcp__remote__whoami`（可用模型触发或人工查看配置确认 header 保存） |
| MCP-04 | 向导测试单步输入名称+值：请求头 `y` → 名称输入 `X-QA-Token` → 值输入 `secret`；环境变量同理 `KEY=VALUE` 或分两行 | 两种输入方式都能正确保存；摘要只显示键名，隐藏值 |
| MCP-05 | 向导中输入非法 URL（`ftp://x`、`abc`、带空格），或名称留空，或重复名称 `remote` | 向导不退出，提示原因并要求重新输入；不会写入错误配置 |
| MCP-06 | 向导最后确认时输入 `n` | 输出“已取消，未保存任何配置”；`/mcp list` 不出现该服务；配置文件无残留 |
| MCP-07 | 向导任意步骤输入 `:cancel` 或 `:q` | 立即取消并提示未保存；回到输入行 |
| MCP-08 | 向导添加 stdio：`/mcp add qastdio`（预填名称）→ 方式 `2` → 启动命令 `"G:\...\native\bin\Python\python.exe" "G:\...\native\qa\mock_mcp_stdio.py"` → 工作目录回车 → 环境变量 `n` → 超时回车 → 确认 `y` | 连接到 `qa-mock-stdio`，发现 2 个工具 `echo`、`add`；配置 `transport=stdio`、command/args 正确拆分（带空格的引号路径不拆坏） |
| MCP-09 | 向导添加 stdio 时可选工作目录填 `.` 或某目录、环境变量填 `QA_VAR=hello`、超时填 `45` | 配置中 cwd、env、timeout 正确；启动成功；摘要显示工作目录、`QA_VAR（值已隐藏）`、45 秒 |
| MCP-10 | 只输入 `/mcp add testonly` 然后 `:cancel` | 进入向导显示“服务名称：testonly”，后续取消不保存 |
| MCP-11 | 管道输入 `/mcp add` 然后按向导顺序提供完整回答（自动化脚本可选） | 支持逐行读取；输入结束时未完成的向导显示取消提示，不会崩溃或挂死 |
| MCP-12 | 向导添加启动失败的 HTTP（如 `http://127.0.0.1:1/mcp`，超时 3 秒） | 服务已保存并提示启动/握手失败，给出检查与 `/mcp restart` / `/mcp remove` 提示；不会崩溃；`/mcp list` 显示 `未启动` 与错误原因 |

#### 4.8.2 MCP 管理与调用

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| MCP-13 | `/mcp list`、`/mcp tools`、`/mcp tools remote` | 正确显示传输徽标 `[HTTP]`/`[stdio]`、运行状态、工具数量；`tools` 列出 `mcp__<服务>__<工具>` 与描述；筛选生效 |
| MCP-14 | `/mcp disable remote` → `/mcp list` → 再 `/mcp enable remote` | disable 后运行停止并持久化（`enabled=false`），list 显示已禁用；enable 后重新连接并恢复工具；系统提示词刷新 |
| MCP-15 | `/mcp restart remote`、`/mcp restart` | 重启成功并重新发现工具；无运行服务时提示没有服务 |
| MCP-16 | `/mcp remove remote`、`/mcp remove qastdio` | 删除并停止子进程/HTTP 会话（mock 日志出现 `DELETE`）；配置中移除；`/mcp list` 不再显示 |
| MCP-17 | 在 full 模式发送“请调用工具”（`remote` 已添加） | 调用 HTTP MCP 成功，返回 `HTTP-ECHO: hello`；用量显示 2 次请求 |
| MCP-18 | 默认 ask 模式且 `confirm_mcp_tools=false` 时发送“请调用工具”；再将 `permissions.confirm_mcp_tools` 设为 `true` 后重发 | 默认不弹审批直接调用并返回 `HTTP-ECHO: hello`；开启后调用前弹审批面板，`y/s/a/n` 规则作用于 `mcp:<服务>/<工具>` 或 `mcp:<服务>`，拒绝后模型收到拒绝结果，不实际调用 |
| MCP-19 | 发送“过期工具”（full 模式） | 第一次 `tools/call` 返回 404；客户端重新 `initialize` 获得新 `Mcp-Session-Id` 并重试成功；最终返回 `expired-then-ok` |
| MCP-20 | 检查配置文件 `mcp.servers` | 保存的字段与向导/高级命令一致；不包含明文密码泄漏到日志；headers/env 值正确；重启 CMDAgent 后自动启动已启用服务 |
| MCP-21 | 高级一行写法回归：`/mcp add hub2 --url http://127.0.0.1:8765/mcp --header "X-QA-Token: secret" --timeout 10`；`/mcp add fs npx ...`（可仅解析配置，不一定连接） | 原有命令行解析仍正常；错误参数给出提示；`--transport sse` 被拒绝并提示已废弃 |
| MCP-22 | 输入 `/mcp help` | 用法中明确显示 `/mcp add` 向导用法和高级一行用法 |

### 4.9 PY：内置 Python 与模型使用约束

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| PY-01 | `doctor` 查看内置 Python | 显示 `3.15.3 / 32-bit` 与 `native\bin\Python` 路径 |
| PY-02 | 会话内执行 `!python --version` 与 `!python -c "import sys; print(sys.executable)"` | 使用内置 Python（优先于系统 PATH 中的 Python），版本 3.15.3，路径为 `<exe目录>\Python\python.exe` |
| PY-03 | 执行 `!echo %CMDAGENT_PYTHON%`（cmd）或 `!$env:CMDAGENT_PYTHON`（PowerShell） | 输出指向内置 `python.exe` 的绝对路径 |
| PY-04 | 执行 `!python -m pip --version`（可选） | pip 可用（版本随 Python 3.15 安装） |
| PY-05 | 阅读或通过真实模型测试提示词：简单文件读写、目录列出任务 | 模型优先使用内置文件工具/cmd/PowerShell，不滥用 Python；复杂计算才使用 Python；系统提示词包含对应约束 |
| PY-06 | 删除或重命名 `Python\` 目录后启动并运行 `!python --version` | `doctor` 标出内置 Python 缺失；不崩溃；若系统 PATH 有 python 则可用系统版本，否则给出命令失败提示；系统提示告知模型未检测到内置 Python |

### 4.10 EDGE：异常与边界条件

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| EDGE-01 | `native-config.json` 写坏（非法 JSON）后启动 | 给出清晰配置错误提示并非静默覆盖；不损坏原文件（必要时提示备份/恢复） |
| EDGE-02 | 未配置 API Key 发送模型请求 | 提示缺少 Key 与配置方法（`/setup`），不崩溃；不会带空 Authorization 发起无效网络等待 |
| EDGE-03 | 模型 URL 指向不可达主机 / 超时 | 返回明确网络错误（含 URL/原因），不长时间挂死（遵循配置 timeout）；可继续下一轮 |
| EDGE-04 | 在 `/mcp add` 向导中长时间不输入（可选） | 正常等待用户输入，CPU 不持续高占用（人工观察即可） |
| EDGE-05 | 向导中粘贴超长 URL、超长命令或包含引号的参数 | 引号不配对时提示重新输入；超长内容截断前不崩溃；命令拆分符合预期 |
| EDGE-06 | 端口 8765 已被占用，启动 mock_server.py 8765 | 启动失败并提示端口占用；改用 8766 正常启动，文档 URL 同步修改后可连通 |
| EDGE-07 | 控制台窗口很窄（如 40 列）运行向导与普通输出 | 文本自动折行，不崩溃；提示符仍可输入（超宽输入行重绘的观感问题单独记录） |
| EDGE-08 | 中文输入法、粘贴多行文本、含特殊符号 `$`、`%`、`&` 的命令 | 输入不乱码；`!` 命令原样传给 shell；参数不会被错误拆分（引号保护） |
| EDGE-09 | 运行中关闭网络（或停止 mock 服务）后再发送消息 | 请求失败信息清晰，不崩溃；恢复服务后下一轮可继续 |
| EDGE-10 | `/clear-data` 进行到一半输入 `Ctrl+C` 或关闭窗口 | 数据未被删除；重新启动正常 |
| EDGE-11 | 同时运行两个 CMDAgent 实例访问同一 `Data`（可选） | 配置保存使用原子替换；若出现配置竞争/覆盖，记录为已知限制；不崩溃、不丢失正在进行的会话文件 |

### 4.11 LIC & NATIVE：版权许可、首次 EULA 与原生 Windows 执行

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| LIC-01 | 运行 `CMDAgent.exe --version` 与 `--help` | `--version` 显示 `0.4.3` 与 `Copyright (c) 2026 Saradaki 版权所有 · MIT License`；`--help` 标题为“原生 Win32 命令行 AI Agent（直接执行 CMD / PowerShell）”，含 `--accept-eula` 选项说明与底部版权声明 |
| LIC-02 | 检查软件目录 `LICENSE` 文件（及 `native\LICENSE`） | 包含标准 MIT License 正文与 `Copyright (c) 2026 Saradaki` |
| LIC-03 | 在全新隔离目录首次启动，EULA 界面输入非同意内容（如 `no` 或直接回车） | 提示“未接受 EULA，已退出。”，退出码 3；不生成 `Data\eula.json`，不继续创建配置/进入会话 |
| LIC-04 | 全新隔离目录首次启动，EULA 界面输入 `同意`（再分别用 `AGREE` 复测） | 接受成功；生成 `Data\eula.json`，含 `version: 1`、`accepted: true`、`accepted_at`、`license: "MIT"`、`copyright` 含 `Saradaki`；随后正常进入欢迎横幅 |
| LIC-05 | 已接受后再次启动 | 不再显示 EULA，直接进入欢迎横幅 |
| LIC-06 | 全新隔离目录用管道首次运行：不带 `--accept-eula` 执行 `echo "/exit" \| CMDAgent.exe --no-bootstrap`；再带 `--accept-eula` 重试 | 不带参数时打印 EULA 与提示并以退出码 3 退出、不挂起；带 `--accept-eula` 时记录接受、提示“已接受 EULA（--accept-eula）”、正常执行并退出 0；之后不带参数再次启动可直接进入 |
| LIC-07 | 接受 EULA 后执行 `/clear-data` 完成三层核验；重新启动 | `Data\eula.json` 随 Data 清空被删除；重新启动再次要求接受 EULA |
| LIC-08 | 欢迎横幅、`--help`、`--version` 视觉检查 | 明确显示原生 Win32、原生 C++/Win32 内核、直接调度 CMD / PowerShell、WinHTTP 流式直连、单文件轻量快速，以及 Saradaki 版权与 MIT 许可；不出现虚假“基于 PowerShell 运行时”等表述 |
| NATIVE-01 | 用真实模型或 mock 让模型执行 CMD 命令（如 `echo hello-cmd`）与 PowerShell 命令（如 `Get-ChildItem \| Select-Object -First 3 Name` 或 `Write-Output "hello-ps"`）；使用 mock 时分别发送 **“cmd原生”**、**“ps原生”** | 模型自行调用 `run_command(shell="cmd"/"powershell")` 并执行，返回 `exit_code: 0` 与对应 stdout（mock 预期分别含 `CMD-NATIVE-OK`、`PS-NATIVE-OK`）；PowerShell 走系统 Windows PowerShell 5.1 绝对路径；无需用户手工复制命令 |
| NATIVE-02 | 用 `!` 本地直达执行 `!cmd /c ver`、`!powershell -NoProfile -Command "$PSVersionTable.PSVersion.ToString()"`（可选） | 直接由当前控制台执行并返回输出；不经过模型、不触发命令审批 |
| NATIVE-03 | 启动计时与依赖观察（可选）：在普通机器上连续启动 `--version` 或进入主界面 | 启动迅速、无明显运行时加载延迟；任务管理器/PE 导入表确认原生 exe 仅依赖系统 DLL，不加载 .NET / Node / Python 运行时（内置 Python 仅作为子进程按需调用） |
| NATIVE-04 | Windows 11 已安装 Windows Terminal 时，**直接双击** `native\bin\CMDAgent.exe`（或从 Win+R 直接输入路径启动） | 首次/全新目录直接打开的是 **Windows Terminal 窗口**（标签页标题 `CMDAgent`，运行 Windows PowerShell + CMDAgent），而不是独立的经典 Windows PowerShell / conhost 蓝底窗口；可正常看到 EULA（全新目录）或欢迎横幅；`CMDAgent` 进程退出后 PowerShell 仍保持在同一 Windows Terminal 标签页内 |
| NATIVE-05 | 从已有 PowerShell / CMD / Windows Terminal 标签页中运行 `CMDAgent.exe` | 不新开窗口，直接在当前标签页内运行（`GetConsoleProcessList` 数量大于 1）；`--no-bootstrap` 与 `CMDAGENT_NO_BOOTSTRAP=1` 同样内联运行 |
| NATIVE-06 | 在未安装 Windows Terminal 的 Windows 10 上双击；或临时把 `wt.exe` 改名为不可用后双击；或执行 `/window` | 自动回退到 Windows PowerShell 新控制台窗口（不影响使用，不崩溃）；有 Windows Terminal 时 `/window` 与 `window` 子命令也优先新建 Windows Terminal 窗口 |
| NATIVE-07 | 把发布目录复制到含空格、单引号、中文或分号的路径（如 `D:\QA 测试\O'Brien;X\CMDAgent 发布\`）后，隔离 `CMDAGENT_HOME` 并直接双击 | Windows Terminal 窗口正常启动并进入 CMDAgent；配置、工作区（当前目录）与 CMDAGENT_HOME 指向正确，不出现 wt 参数错误窗口，路径不被分号截断 |

### 4.12 RES：思考强度（reasoning_effort）

> 使用 `mock_server.py`：每次请求会在 mock 控制台打印 `reasoning_effort=...`；未设置时打印 `'(未发送)'`，可直接核对请求体。

| 编号 | 步骤 | 期望结果 |
| --- | --- | --- |
| RES-01 | 全新隔离配置（未设置任何默认强度）启动 CMDAgent | 欢迎横幅“模型”一行显示 `[供应商] 模型 · 思考强度 auto（可用 auto/minimal/low/medium/high/xhigh/max）`；`/status`、`/model` 与模型面板同样在模型名后显示可用思考强度 |
| RES-02 | 启动 mock 服务并让 `mock-chat` 直接回复“你好”（未设置默认强度） | mock 日志该条请求为 `reasoning_effort='(未发送)'`；请求体不包含 `reasoning_effort` 字段（与旧行为兼容） |
| RES-03 | 输入 `/dealful mock-chat high`；再输入 `/dealful mock-fast low`；查看配置 JSON；输入 `/dealful`；输入 `/dealful mock-chat auto` | 提示已设置模型默认强度并写入供应商 `[qa]` 的独立 JSON：`providers[qa].reasoning_defaults` 为 `{"mock-chat":"high","mock-fast":"low"}`，不修改其他供应商、不改 `models` / `last_model`；`/dealful` 列出两条默认；`auto` 清除 `mock-chat` 条目并提示当前生效 `auto` |
| RES-04 | 设置 `/dealful mock-chat high` 后发送“hello”；再 `--model mock-fast`（或 `/model mock-fast`）启动/切换并发送“hello2” | 活跃模型默认立即生效：mock 日志第一条 `reasoning_effort='high'`，切换后第二条 `reasoning_effort='low'`；横幅/`/status` 显示对应模型默认强度 |
| RES-05 | 在 `/model mock-fast`（默认 `low`）下发“hello3 -max”；再发下一条“again”不加后缀 | 第一条消息显示“本对话思考强度已切换为：max”，mock 日志 `reasoning_effort='max'`；第二条“again”仍发送 `max`（从现在起本对话持续生效） |
| RES-06 | 上一步后发“last -auto”；再发“normal”；再执行 `/effort high`、`/effort auto`、`/effort bogus` | `-auto` 后恢复模型默认 `low` 且生效提示显示 `low`；`normal` 与之后请求为 `low`；`/effort high` 使后续为 `high`；`/effort auto` 清除覆盖回到 `low`；非法强度提示可用档位且不改变状态 |
| RES-07 | 只输入 `-high` 回车；再输入“检查” | 只提示强度已切换，不发送空消息（mock 无新增请求）；“检查”请求为 `reasoning_effort='high'`；随后 `/new`（或 `/clear`）后横幅/`/effort` 恢复模型默认 |
| RES-08 | 分别发送 `foo-bar-high`、`正常内容 -unknown` | 不被误识别为强度，消息正文按原文发送给模型；mock 日志用户消息包含完整原文；不出现意外的 `reasoning_effort` 切换 |
| RES-09 | 在对话中发送 `ending -xhigh`，`/exit`；检查 `Data\sessions\<id>.json`；再以 `--continue` 启动；再 `run --continue "继续"` | 会话 JSON 的 `reasoning_effort` 为 `xhigh`；`--continue` 先清屏并回放完整历史，横幅显示 `思考强度 xhigh（... · 会话覆盖）`，`/status` 来源为会话覆盖；`run --continue` 的 mock 请求携带 `xhigh`；执行 `/new` 后清空覆盖 |
| RES-10 | 存在会话覆盖时用 `/model` 切换到另一模型；再 `/provider` 切换供应商；再从 `/models` 面板返回 | 切换后当前对话仍保持会话覆盖（请求体仍带覆盖值）；无会话覆盖时按新供应商自己的 `reasoning_defaults` 解析，未配置为 `auto`；辅助面板关闭返回后不丢失覆盖 |
| RES-11 | 手工把某供应商 `reasoning_defaults` 改成非法值（如 `"highh"` 或 `"high"` 外的对象类型）后启动；再恢复正确配置 | 配置校验报错并指出 `reasoning_defaults` 非法（不会静默忽略）；修正后正常加载；旧版无 `reasoning_defaults` 的配置自动按空表处理（`auto`） |
| RES-12 | `/reasoning on` / `/reasoning off`；查看 `/help`；Tab 补全输入 `/eff`、`/deal` | `/reasoning` 只控制 CoT 展示不改变思考强度；`/help` 含 `/effort`、`/dealful`（别名 `/default`）与 `-<思考强度>` 说明；Tab 补全出现 `/effort`、`/dealful`、`/default` |

---

## 5. 端到端手工脚本（可直接照着输入）

### 5.1 向导添加 HTTP MCP 并调用工具

1. 启动模拟服务窗口：`.\native\bin\Python\python.exe native\qa\mock_server.py 8765`
2. 在隔离环境启动 CMDAgent，配置 mock 供应商（见 2.3），执行 `/mode full`。
3. 在 CMDAgent 输入 `/mcp add`，按以下顺序逐行回车：

```text
remote
1
http://127.0.0.1:8765/mcp
y
X-QA-Token: secret

（空行，结束添加请求头）
（空行，超时默认 30 秒）
y
```

4. 期望看到：`✓ 已添加并保存 MCP 服务：remote`、`✓ 连接成功，发现 3 个 MCP 工具。`
5. 输入 `/mcp list`：显示 `[HTTP] remote [运行中 · 3 个工具] HTTP(S) http://127.0.0.1:8765/mcp`
6. 输入任务：`请调用工具`
7. 期望看到：`mcp__remote__echo({"text":"hello"})` → `HTTP-ECHO: hello` → 最终回复“工具返回已收到：...” → 用量约 `2 次请求 · 合计 320 tokens`。模拟服务窗口显示 `tools/call`、`session=qa-sess-1`、`token=secret`。

### 5.2 向导添加 stdio MCP

1. 输入 `/mcp add qastdio`
2. 连接方式输入 `2`
3. 启动命令输入（路径按你的实际位置；含空格加双引号）：

```text
"G:\2026-12-25-15-16-47\native\bin\Python\python.exe" "G:\2026-12-25-15-16-47\native\qa\mock_mcp_stdio.py"
```

4. 工作目录直接回车（使用当前主工作区）
5. 是否需要环境变量输入 `n`
6. 超时直接回车
7. 确认输入 `y`
8. 期望看到：`✓ 已添加并保存 MCP 服务：qastdio`、`✓ 连接成功，发现 2 个 MCP 工具。`；`/mcp tools qastdio` 显示 `mcp__qastdio__echo` 与 `mcp__qastdio__add`。

### 5.3 Ctrl+C 打断

1. 在 full 模式确保 mock 供应商可用。
2. 输入包含“慢”的任务（例如 `慢任务测试`）。
3. 等待输出第一段“慢速片段 0”后按 `Ctrl+C`。
4. 期望：很快输出取消提示并回到输入行；随后输入“你好”可以正常获得回复，用量正常显示。

### 5.4 清空用户数据（仅在隔离目录执行）

1. 设置 `CMDAGENT_HOME` 到隔离目录并启动。
2. 输入 `/clear-data`。
3. 第 1 层输入 `y`，第 2 层输入 `y`，第 3 层精确输入 `DELETE ALL USER DATA`。
4. 期望：程序提示已清空并退出；`Data`、`Temp` 目录存在且为空；`Prompt`、`Python`、`CMDAgent.exe` 仍在；再次启动生成默认配置。

---

## 6. 通过标准与回归要求

- **P0 通过标准**：第 3 节冒烟 10 项 + 第 4 节中 MCP-01/02/08/13/16/17/18/19、PERM-13/14/16/18/20、LIC-01/03/04/06/08、NATIVE-01/04/05、UI-01/02、AG-04/05/07/08、ENV-01/02/05、DAT-07/08 全部通过。
- **不允许的缺陷**：
  - 输入行逐字符换行、按键无响应、向导崩溃；
  - 数据目录被误删（除三层核验通过的 `/clear-data`）；
  - 取消任务后会话历史损坏导致后续请求全部失败；
  - MCP 向导保存错误配置、泄漏请求头/环境变量值到屏幕或日志；
  - 非交互管道模式下命令挂死、吞命令。
- **每次发版回归范围**：第 3 节全部；第 4 节 MCP、UI、ENV、AG 取消、DAT 清空数据相关用例；其余用例按改动范围抽测并在测试记录中注明。
- **缺陷记录建议**：记录用例编号、系统版本、终端类型、是否隔离目录、复现步骤、实际输出、期望输出、模拟服务日志（如有）。

---

## 7. 常见问题排查

| 现象 | 排查 |
| --- | --- |
| mock 服务启动报端口占用 | 换端口：`mock_server.py 8766`，并把供应商 Base URL 与 MCP URL 中的端口同步改为 8766 |
| `/mcp add` 向导连接失败 | 检查 URL 是否含 `/mcp`、mock 窗口是否仍在运行；本地地址是否被代理软件接管；超时是否过短；查看 `/mcp list` 的错误原因 |
| stdio MCP 启动失败 | 用相同启动命令在 PowerShell 手动运行看是否报错；`npx` 方式需要系统已安装 Node.js；引号路径必须成对；可先试 QA 内置 Python 模拟脚本 |
| 模型请求失败 | `doctor` 查看该供应商 Key 与连通性；检查 Base URL 是否以 `/v1` 结尾（mock 为 `http://127.0.0.1:8765/v1`）；检查系统代理/证书/时间 |
| 中文乱码或显示方块 | 使用 Windows Terminal 或新版 conhost；`chcp 65001`；避免在极旧控制台运行；`doctor` 可确认是否为纯文本回退 |
| 输入行显示异常 | 先用 `--no-color` 启动确认是否终端对 ANSI VT 支持不完整；记录终端名称、窗口宽度与版本 |
| 想回到干净状态 | 使用隔离 `CMDAGENT_HOME` 新目录；或在隔离目录通过三层核验 `/clear-data`；不要直接删真实 Data |

---

## 8. 已知限制

- 发布 exe 为 64 位 x64，地址空间充足；已对读取/输出/HTTP 响应设置内存上限，超大上下文/超大文件场景按上限截断而非耗尽内存。
- Windows 7 / 8 / 8.1 不支持（系统 UCRT 与部分 API 缺失）。
- MCP Streamable HTTP 支持静态 URL 与自定义请求头，不含 OAuth 浏览器授权流程；HTTPS 依赖系统证书库，不跳过证书校验。
- stdio MCP 服务进程本身及其依赖（Node.js、Python 包等）由用户环境提供，程序不自动安装 npx 包。
- `/mcp add` 向导不自动探测并拉取远程工具列表预览，只在保存后尝试连接并提示发现的工具数量。
- 超长单行输入在窄窗口下的折行重绘属于已知边界，不影响提交；按常规宽度使用即可。
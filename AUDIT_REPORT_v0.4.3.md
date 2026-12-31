# CMDAgent v0.4.3 全面审计报告

- 审计对象：`https://github.com/Saradaki/CMDAgent.git`，本地 HEAD = `2bd5514`（v0.4.3），与 `origin/main` 一致。
- 审计范围：C++ 原生版（`native/`，主产品）全部 16 个源文件 + 16 个头文件 + 测试；Python 参考实现（`cmdagent/`）全部模块。
- 审计方法：逐行通读 → 用 zig 0.13 重新编译当前源码 → 跑通全部 23 组原生测试与 21 个 Python 测试 → 编写两轮静态校验探针（`native/build/audit043/probe.cpp`、`probe2.cpp`，只调用校验器分析路径，不执行危险命令）+ Python 校验探针实证。
- 基线：v0.4.1 的 `SECURITY_REPORT.md` 所列 F-01~F-04 高危已在 `b7ada30` 修复并经探针确认；本报告聚焦**残留绕过、新功能缺陷、兼容性与体验**。
- 结论：现有测试全绿，但**仍存在可静默绕过审批的高危路径**（见 S1~S5），以及一批兼容性/编码/体验问题。下文每条含【位置】【现象/证据】【影响】【建议修复】。 severity：🔴严重 / 🟠高 / 🟡中 / ⚪低。

> 证据标记：`A#`/`B#`/`P#` 为第一轮探针项，`P1~P30`（第二轮）见 `probe2.cpp`，`D#`/`E#`/`F#`/`G#`/`H#` 为专项探针。所有 SILENT 表示校验器未产生任何 issue/risk（即默认静默放行）。

---

## A. 安全残留（原生版校验器/边界）

### 🔴 S1 cmd 成对撇号隐藏命令链
- 位置：`native/src/safety.cpp` `split_command_chains` / `tokenize`（把 `'` 一律当引号）。
- 现象：cmd 中单引号是** literal 字符**，不是引号；校验器却按引号配对，导致 `&` 被吞进“引号内”而不分段。
- 证据：第二轮 `P1` `echo a'b & del victim.txt'c` → **SILENT**。更干净的形式 `echo a'b & del victim.txt & echo 'c` 同理：cmd 实际执行 `del victim.txt`，校验器只看到一段 `echo`。
- 影响：模型可构造含成对撇号的命令，静默执行删除/任意链式命令，绕过允许列表与高危审批。
- 修复：cmd 模式下引号字符仅 `"`，转义仅 `^`；`'` 按普通字符处理（PowerShell 模式保留 `'` 引号语义）。

### 🟠 S2 pythonw / py.exe / python3 / python3.exe 内联代码绕过
- 位置：`safety.cpp:421-426` `inline_options` 映射只含 `python/python.exe/py/node/node.exe`；而 `config.cpp:355` 默认允许列表已加入 `python3/python3.exe/py.exe/pythonw/pythonw.exe`。
- 现象：`is_python_executable` 认得这些变体并算出 `harmless_python=false`，但随后 `inline_options.find` 找不到 → 直接 return，不产生 issue。
- 证据：`A5/A6/A7` `pythonw -c "import os; os.remove('x')"`、`py.exe -c …`、`python3 -c …` 均 **SILENT**（对照 `A22` 普通 `python -c` 被 FLAGGED）。
- 影响：`pythonw.exe` 随附 Python 一起分发、`py.exe` 是标准启动器，均可无窗口执行任意代码，完全绕过内联审批。
- 修复：把上述变体补进 `inline_options`；或改为“`is_python_executable && !harmless` 一律标 inline_code”，不再依赖映射查表。

### 🟠 S3 根相对路径 `/Windows/...` 被一律跳过
- 位置：`safety.cpp:789` `if (token.starts_with("/")) continue;`。
- 现象：PowerShell 与 cmd 都把 `/xxx` 解释为**当前盘根相对路径**（如 `/Windows/win.ini` = `C:\Windows\win.ini`），但校验器把所有 `/` 开头 token 当开关跳过。
- 证据：`A8` `Get-Content /Windows/win.ini`、`A9` `Select-String -Path /Windows/win.ini`、`A10` `type /Windows/win.ini` 均 **SILENT**（对照 `A21` `..\secret.txt` 被 FLAGGED）。
- 影响：静默读取工作区外任意文件并送入模型。
- 修复：`/` 开头 token 若具备路径形状（含后续 `/`、`.`、盘符语义）按路径检查；仅对已知短开关（`/s` `/q` 等）跳过。

### 🟠 S4 curl 非 http 协议：file:// 任意文件读 + gopher/dict SSRF
- 位置：`safety.cpp:719` `if (candidate.value.find("://") != npos) return;`（URL 一律跳过）。
- 证据：`A11` `curl file:///C:/Windows/win.ini`、`A12` `curl -o out.txt file:///…`、`P29` `curl gopher://127.0.0.1:6379/_INFO`、`P30` `curl dict://…` 均 **SILENT**；`A18` `git clone file:///C:/Users/me/private-repo`  likewise。
- 影响：`curl`/`git` 默认允许；`file://` 读任意本地文件（密钥/源码），`gopher/dict` 探测内网服务，均无审批。
- 修复：仅放行 `http://`/`https://`；`file://` 转本地路径走边界检查；其余协议要求审批。`git clone` 的 URL 同样处理。

### 🟠 S5 脚本块 .NET 方法白名单不全
- 位置：`safety.cpp:62-160` `contains_risky_script_block` 的 `risky_identifiers` 集合。
- 现象：集合含 `writealltext/delete/copy` 等，但漏 `move`、`moveto`、`appendtext`、`replace`、`open`、`create`、`getresponse` 等。
- 证据：`A14` `… { [IO.File]::AppendText('C:\x.txt') }`、`P3` `[IO.File]::Move('a.txt','C:\out\b.txt')`、`P4` `[IO.Directory]::Move(...)` 均 **SILENT**（`A13` 含 `$_` 的 MoveTo 因 dynamic_path 被拦，属侥幸）。
- 影响：脚本块内用 .NET 静态方法越界写/移动/下载，绕过审批。
- 修复：脚本块内凡出现 `::` 静态调用或 `.Method(` 形式默认要求审批（纯属性访问除外）；或补全危险方法集并加 `move/appendtext/replace/open/create` 等。

### 🟡 S6 `python -m` 任意模块执行
- 位置：`safety.cpp` 内联检查只覆盖 `-c/--command`，未覆盖 `-m`。
- 证据：`A15` `python -m http.server 8000`（把工作区暴露到所有网卡）、`P5` `python -m pip install evilpkg`（setup.py 任意代码）均 **SILENT**。
- 修复：`-m` 列入需审批参数（可保留少数只读模块白名单，如 `-m json.tool`）。

### 🟡 S7 `git config --global/--system` 持久化
- 证据：`A16` `git config --global core.sshCommand evil` **SILENT**（写用户全局 git 配置，可致后续仓库操作执行任意命令）。
- 修复：`git config` 带 `--global/--system` 标 system 风险并要求审批。

### 🟡 S8 `Get-CimInstance Win32_Process` 命令行信息泄漏
- 证据：`A19` `Get-CimInstance Win32_Process | Select-Object CommandLine` **SILENT**（默认允许 Get-CimInstance；可读其它进程命令行，可能含 API Key）。
- 修复：对 `Win32_Process` 的 `CommandLine` 查询提示风险；或文档明示并建议收窄允许列表。

### 🟡 S9 `@文件` 引用无工作区边界
- 位置：`cli.cpp:1712` `expand_file_mentions`（`normalized_path` + `fs::exists` + `read_text_file`，无 `check_path`）。
- 现象：`@C:\Users\me\.ssh\id_rsa`、`@../../secret` 会把任意存在文件内容附进提示词发给模型；README 声称“自动附上**工作区内**文件”。拖拽路径（`auto_attach_dropped_paths`，cli.cpp:1777）转成 @ 后同样越界。
- 修复：@ 引用走 `workspace.check_path`，越界拒绝或显式确认；目录列举同理。

### 🟡 S10 `/export` 无边界且静默覆盖
- 位置：`cli.cpp:1883` `export_conversation`（`normalized_path` + `write_text_file`）。
- 现象：`/export C:\anywhere\x.md` 可写任意路径，覆盖已有文件无确认。
- 修复：限制工作区或越界确认；覆盖前提示。

### 🟡 S11 会话 ID 路径穿越
- 位置：`native/src/session.cpp` `load/save`（直接 `directory_ / (id + ".json")`，无 id 校验）。
- 证据：`E1` `store.load("..\\outside")` 读到会话目录外文件 → **YES**。 crafted 会话文件 `id="..\..\evil"` 经 `find→load` 触发。
- 修复：id 仅允许 `[0-9A-Za-z_-]`，拒绝分隔符与 `..`。

### 🟡 S12 会话恢复信任工作区（F-08 残留）
- 位置：`cli.cpp:3347` `restore_session_workspaces`（无确认恢复会话内 workspaces，含 `write:true` 的任意目录）。
- 修复：恢复新增/越界根时提示确认。

### ⚪ S13 `allow_nested_shell=true` 失效
- 位置：`config.cpp:373` 默认 blocked 含 cmd/powershell/pwsh/wsl/bash/sh；`safety.cpp` blocked 检查先于 nested 检查。
- 证据：`C1` 开启 `allow_nested_shell` 后 `cmd /c dir` 仍 `blocked_executable`。
- 修复：开启时从 blocked 移除 shell 项，或文档说明需同时调整 blocked。

### ⚪ S14 grep 跟随文件符号链接（F-05 残留）
- 位置：`agent.cpp` `grep_files` 递归中 `it->is_regular_file()` 跟随文件 symlink → 读工作区外目标内容（目录 symlink 默认不递归，但文件 symlink 会读）。
- 修复：逐条目检测 reparse point，不跟随或重新做边界检查。

### ⚪ S15 `robocopy /MIR` 仅标 overwrite
- 位置：`safety.cpp` `classify_risks`。证据 `A17` 仅 `risk:overwrite`。
- 影响：/MIR 会删除目标多余文件；默认 overwrite 在 confirm_categories 内会弹，但用户关闭 overwrite 确认后静默删除，且 /undo 不覆盖命令写。
- 修复：/MIR 标 delete。

### ⚪ S16 进程树终止可靠性（F-07 残留）
- 位置：`executor.cpp`：`AssignProcessToJobObject` 失败被忽略；job 无效时超时/取消无法杀树，`stdout_reader.join()` 可能永久阻塞。
- 修复：job 失败回退 TerminateProcess + 子进程枚举；join 加超时。

### ⚪ S17 输出/读取无内存上限（F-07 残留）
- 位置：`executor.cpp` `read_pipe`、`agent.cpp` `read_file`（先全量读再切片）、`http.cpp`（响应全量缓冲，默认 64MB、下载 200MB）。32 位构建易 OOM。
- 修复：流式读取 + 上限截断。

### ⚪ S18 环境变量全量继承（F-04 残留，架构）
- 位置：`executor.cpp` `build_environment` 复制所有 env（含密钥）给子进程；`mcp.cpp`  likewise。
- 修复：最小化 env 白名单（PATH/SystemRoot/TEMP 等 + 显式配置项）。

### ⚪ S19 bootstrap `SearchPathW` 当前目录劫持（F-10 残留）
- 位置：`bootstrap.cpp` `find_executable` 用 `SearchPathW(nullptr,…)` 先搜 cwd。
- 修复：用绝对系统路径或全路径 CreateProcess。

### ⚪ S20 Skill 自动加载无确认 + cmd 包装（F-13 残留，设计）
- 位置：`skills.cpp`（Data/skills 与配置路径自动注入系统提示）；`mcp.cpp` `join_server_command`（npx/uvx 经 cmd /c）。
- 修复：首次启用确认；stdio 直接 CreateProcess 避免 cmd 解析。

### ⚪ S21 HTTP 无整体超时 / SSRF 防护（F-06 残留）
- 位置：`http.cpp`（receive 超时按次重置，慢速服务器可长期挂起，无整体 deadline）；`agent.cpp` download/web_fetch 无内网 IP 拦截、允许 https→http 降级。
- 修复：整体 deadline；可选内网拦截；禁止协议降级。

### ⚪ S22 `validate_download_url` 前缀误判
- 位置：`agent.cpp:130` `lower.starts_with("localhost")` / `"10."` → `localhost.evil.com`、`10.example.com` 被当本地默认 http。
- 修复：精确 host 匹配。

### ⚪ S23 请求头未校验 CRLF（F-09 残留）
- 位置：`client.cpp:253` extra_headers 直接拼接；api_key/头值未拒绝 `\r\n`。
- 修复：拒绝含 CRLF 的头名/值。

---

## B. 功能缺陷与兼容性

### 🟠 F1 空 tools 仍发 `tool_choice:auto` → OpenAI 400
- 位置：`client.cpp:220`（恒发 `tool_choice`，tools 为空时不发 tools）。
- 证据：`D1` YES。影响 `/compact`（`agent.cpp` compact 用空 tools）与 smart 审批 judge（`permissions.cpp` judge_action 空 tools）→ 严格 OpenAI 兼容供应商返回 400，功能不可用。
- 修复：tools 为空时不发 `tool_choice`/`tools`。

### 🟠 F2 `max_tokens`/`temperature` 恒发 → o 系列 / gpt-5 400
- 位置：`client.cpp:220-223`。证据 `D2/D3` YES。
- 影响：o1/o3/gpt-5 等要求 `max_completion_tokens` 且拒绝非默认 temperature → 400，无回退。
- 修复：按模型族选择参数；或捕获 400 后自动回退（max_tokens→max_completion_tokens、去掉 temperature）重试一次。

### 🟡 F3 `reasoning_effort` max/xhigh/minimal 原样下发
- 位置：`client.cpp` + `reasoning.cpp`（档位含 minimal/xhigh/max）。证据 `D4` YES。
- 影响：多数供应商只认 none/low/medium/high → 400。
- 修复：按供应商映射或仅下发标准值；非法档位前置提示。

### 🟡 F4 本地供应商必须填 Key
- 位置：`client.cpp:234` chat() 无条件要求非空 key（无 loopback 豁免）。
- 影响：Ollama/LM Studio 等本地无 key 服务被拒，必须填假 key。
- 修复：loopback base_url 豁免 key 要求。

### 🟡 F5 流式重试重复输出
- 位置：`client.cpp` request_chat：失败重试时终端已显示的部分文本不清理、无重试提示 → 重复/乱码。
- 修复：重试前通知并重置渲染缓冲。

### 🟡 F6 read_file GBK 乱码
- 位置：`agent.cpp` read_file 用 `read_text_file` 原样返回 + dump replace；web_fetch 有 charset 处理但 read_file 没有。
- 证据：`H1` YES。Windows 中文 GBK 源码/文本全乱码。
- 修复：read_file 用 `bytes_to_utf8` 启发式（与命令输出一致）。

### 🟡 F7 edit_file/write_file 剥离 BOM
- 位置：`agent.cpp` atomic_write 不保留原 BOM。证据 `H2` YES。
- 影响：UTF-8 BOM 的 .ps1 编辑后 BOM 丢失 → PowerShell 5.1 按 ANSI 读中文 → 乱码/解析错。
- 修复：检测并保留原 BOM。

### 🟡 F8 heal_workspace_paths 静默改写配置
- 位置：`cli.cpp:1313`：工作区盘暂时不可用（U 盘/网络盘）→ 永久替换为 detect_project_root 并 persist。
- 修复：仅临时替换 + 警告，不 persist，或询问。

### 🟡 F9 reload_config_values 权限不同步
- 位置：`cli.cpp:3279`：辅助窗口改配置后 `PermissionManager.mode_/always_rules_` 未刷新 → 模式/永久规则脱节。
- 修复：reload 后同步 permissions.set_mode 与 always_rules。

### 🟡 F10 `run --resume` 不恢复工作区
- 位置：`cli.cpp:4778+` run_task_command 恢复消息但不恢复 session workspaces（repl 会）→ /add-dir 丢失。
- 修复：统一恢复逻辑。

### ⚪ F11 save() 旧记录 title 非字符串抛异常
- 位置：`session.cpp:138` `record.at("title").get<std::string>()` 在 try 外。证据 `E2` type_error.302。
- 修复：title 类型容错。

### ⚪ F12 new_id 同秒碰撞
- 位置：`session.cpp` new_id 秒级时间戳。证据 `E3` YES（CLI 用 unique_session_id 缓解，API 本身仍可覆盖）。
- 修复：加随机后缀。

### ⚪ F13 Skill CRLF frontmatter 被忽略
- 位置：`skills.cpp` parse_frontmatter 仅认 `---\n`。证据 `F1` NO。Windows 编辑器 CRLF 保存 → name/description 丢失。
- 修复：兼容 `\r\n`。

### ⚪ F14 truncate_text 切断 UTF-8
- 位置：`common.cpp:141` `substr(0,max_bytes)` 切半字符（探针 G1 检测法有误，代码确认会切）。
- 修复：按字符边界截断（复用 utf8_prefix）。

### ⚪ F15 /provider rename 成功消息显示错名
- 位置：`cli.cpp:3935` 打印 `config.api.provider`（当前激活）而非被改名者。
- 修复：用目标名。

### ⚪ F16 init --provider 自定义名不在 providers 列表
- 位置：`cli.cpp` init_command：api.provider 设为自定义名但 providers 仅默认 openai → 配置不一致。
- 修复：同步创建 provider 条目。

### ⚪ F17 多处 stoul 仅 is_digits 未限范围
- 位置：`cli.cpp`（3837/3876/3901/3944/4007 等）：超长数字串 out_of_range（repl try 兜底显示错误，体验差）。
- 修复：范围校验。

### ⚪ F18 list_models 类型容错 / 排序不一致
- 位置：`client.cpp`：has_more 非 bool 抛 type_error；filter 纯字母序（Python 版有前缀优先）。
- 修复：类型容错 + 排序对齐。

### ⚪ F19 glob_match 递归深栈 / 大小写仅 ASCII
- 位置：`agent.cpp` glob_match（std::function 递归，长路径深栈）；list_directory 先收集全部再 limit。
- 修复：迭代化 + 上限。

### ⚪ F20 grep 正则灾难性回溯无超时
- 位置：`agent.cpp` search_file：`(a+)+$` 类模式长行挂起，Ctrl+C 不中断循环。
- 修复：regex 超时 / 循环内取消检查。

### ⚪ F21 Spinner::set_label 数据竞争
- 位置：`cli.cpp`：主线程写 label_、spinner 线程读 → std::string UB。
- 修复：互斥/原子。

### ⚪ F22 download_file 覆盖无 /undo
- 位置：`agent.cpp`：overwrite=true 静默覆盖且不记 checkpoint；web_fetch/download 全量内存。
- 修复：checkpoint + 流式。

### ⚪ F23 版本号/署名硬编码不一致
- 位置：`http.cpp` UA "CMDAgent/0.3"、`agent.cpp` UA "0.4.3"、Python client "0.1"；版权 "Saradiki" vs 仓库作者 "Saradaki"。
- 修复：集中版本常量 + 统一署名。

### ⚪ F24 Get-PSVersion 无效 cmdlet 在允许列表
- 位置：`config.cpp:363`（不存在该 cmdlet，应为 `$PSVersionTable`）。
- 修复：移除或改说明。

### ⚪ F25 MCP 增删改忽略 persist() 返回值
- 位置：`mcp.cpp` add_server/remove_server/set_enabled：persist 返回 false（如别处 base_url 非法）时仍报成功 → 重启丢配置。
- 修复：检查返回值并报错。

### ⚪ F26 MCP stdio stderr→NUL 丢诊断 / read_buffer 无上限
- 位置：`mcp.cpp` spawn（stderr 丢弃，启动失败难排查）；read_line read_buffer 无上限（恶意服务可撑爆内存）。
- 修复：捕获 stderr 尾部 + 缓冲上限。

### ⚪ F27 MCP 协议版本不一致
- 位置：`mcp.cpp` stdio initialize 用 2024-11-05，HTTP 用 2025-06-18。
- 修复：统一/协商。

### ⚪ F28 project_context 只读第一个文件
- 位置：`agent.cpp`：CMDAGENT.md 与 AGENTS.md 只取先存在者，README 暗示两者。
- 修复：文档对齐或合并。

### ⚪ F29 trim_history 省略计数不更新
- 位置：`agent.cpp`：多次裁剪后“更早的 N 条”N 不累加。
- 修复：累计更新。

### ⚪ F30 expand_file_mentions 邮箱误报
- 位置：`cli.cpp:1712`：消息含 `user@domain.com` → 提示“未找到引用文件”。
- 修复：@ 后需路径形状/存在才提示。

### ⚪ F31 quote_windows_path 尾部反斜杠转义
- 位置：`bootstrap.cpp`/`executor.cpp`：路径以 `\` 结尾且含空格/引号时闭合引号被转义。
- 修复：尾部反斜杠加倍。

### ⚪ F32 Python executor 解码冲突
- 位置：`cmdagent/executor.py:108` encoding=locale（中文 Windows=cp936）但设 PYTHONIOENCODING=utf-8 → python 中文输出乱码。
- 修复：统一 utf-8 启发式。

### ⚪ F33 Python Ctrl+C 子进程孤儿 / 功能缺口
- 位置：`cmdagent/cli.py`/`executor.py`：KeyboardInterrupt 不杀子进程；无会话/undo/流式。
- 修复：kill 树；文档定位为参考实现或对齐功能。

### ⚪ F34 Python models --select 负序号选错
- 位置：`cmdagent/cli.py:124` `int(answer)-1` 负值索引到倒数模型。
- 修复：范围校验。

---

## C. 体验（UX）

### 🟡 U1 多行粘贴被逐行提交
- 位置：`cli.cpp` read_repl_input：raw 模式把粘贴中的 `\r` 当提交 → 多行提示词拆成多条消息。
- 修复：bracketed paste / 粘贴检测合并为一条。

### 🟡 U2 切 full 模式无确认
- 位置：`cli.cpp` /mode full 与 /settings 方向键切 full 立即生效（settings 还 persist），误触即全权限。
- 修复：full 需显式确认（输入 YES）。

### 🟡 U3 /mode 仅本次 vs /settings 持久化不一致
- 修复：统一语义并提示作用域。

### 🟡 U4 默认 confirm_categories 含 overwrite → 频繁弹窗
- 位置：`config.cpp:933` 默认 {delete,overwrite,format,permission,system}；工作区内常规 copy/move/set-content 都弹 → 用户易烦而切 full（安全降级）。与 README“常规覆盖免审批”表述不符。
- 修复：默认不含 overwrite（工作区内常规覆盖免审），或提供“本会话允许该类”快捷项。

### 🟡 U5 setup API Key 明文回显
- 位置：`cli.cpp` interactive_setup（提示“输入可见”）。肩窥风险。
- 修复：掩码输入。

### 🟡 U6 辅助窗口打开时主窗口 Ctrl+C 无响应
- 位置：`bootstrap.cpp` run_in_new_window `WaitForSingleObject(INFINITE)`；首次 Ctrl+C 被处理器吞掉但等待不中断。
- 修复：可中断等待（WaitForMultipleObjects + cancel event）。

### ⚪ U7 模型分页器用 n/p 文本命令
- 位置：`cli.cpp` browse_models：非方向键导航，/keyword 与斜杠命令易混。
- 修复：方向键导航。

### ⚪ U8 输入历史文件无限增长 / 多行不入历史
- 位置：`cli.cpp` save_input_history 只追加，load 仅内存裁剪。
- 修复：保存时裁剪。

### ⚪ U9 emoji/组合字符宽度不准 → 光标错位
- 位置：`cli.cpp` wchar_display_cells（emoji 按 1 宽，实际多 2）。
- 修复：wcwidth 表。

### ⚪ U10 /dealful 疑似拼写错误别名
- 位置：`cli.cpp` slash_completions。
- 修复：改 /default 或移除。

### ⚪ U11 设置菜单偏好页渲染 2 空行
- 位置：`cli.cpp` run_settings_menu：item_count=6 但 tab0 仅 4 项。
- 修复：按 tab 动态行数。

### ⚪ U12 run_command 预览只显示 stdout 或 stderr 之一
- 位置：`cli.cpp` render_tool_result：两者都有时 stderr 隐藏。
- 修复：两者都显示。

### ⚪ U13 非 VT 旧控制台输入不换行
- 位置：`cli.cpp`：长行显示错乱。
- 修复：降级提示。

### ⚪ U14 未知 CLI 选项静默当任务文本
- 位置：`cli.cpp` parse_options：`--modle` 拼错无提示。
- 修复：未知 `--` 选项报错。

### ⚪ U15 /undo 仅覆盖工具改动
- 位置：`cli.cpp`/`agent.cpp`：命令写文件不可撤销，README 表述易误解。
- 修复：文档明确或命令写也 checkpoint。

### ⚪ U16 版权署名不一致（同 F23）

### ⚪ U17 帮助/面板默认新窗口弹出
- 位置：`cli.cpp` command_window=true 默认 → 打断终端流。
- 修复：默认内联或首次询问。

### ⚪ U18 ask_user 超长数字答案 out_of_range
- 位置：`cli.cpp` console_questioner stoul（不崩溃但报错体验差）。
- 修复：范围校验。

---

## D. Python 参考实现安全残留

> Python 版校验器仍停留在 v0.4.1 修复前状态（原生已修，Python 未同步）。实证（临时工作区 + 校验器探针）：

- 🔴 P-S1 env 泄漏：`echo %OPENROUTER_API_KEY%` 展开真实密钥、无风险标记 → **SILENT**（`safety.py` 无 environment_access 扫描）。
- 🔴 P-S2 `$()` 子表达式删除：`Write-Output $(Remove-Item x)` → **SILENT**（无子表达式检查）。
- 🟠 P-S3 根相对路径：`type /Windows/win.ini` → **SILENT**（`_validate_paths` 跳过 `/` 开头）。
- 🟠 P-S4 成对撇号藏链：`echo a'b & del victim.txt'c` → **SILENT**（同 S1）。
- 🟡 P-S5 单引号误拒：`echo it's a 'test'` → REJECTED（合法 cmd 被拒）。
- 说明：Python `~` 越界写实际**安全**（`WorkspaceManager.resolve` 调 expanduser），与原生一致，无需修。
- 其余 Python 问题见 F32/F33/F34/F23。

---

## 修复批次建议（供勾选）

- **批次 1｜严重/高危安全绕过**：S1 S2 S3 S4 S5 + P-S1 P-S2 P-S3 P-S4（建议优先，含回归测试）。
- **批次 2｜中危边界/持久化**：S6 S7 S8 S9 S10 S11 S12 S13 S14 S15。
- **批次 3｜API 兼容性（高/中）**：F1 F2 F3 F4 F5。
- **批次 4｜编码与数据完整性**：F6 F7 F8 F9 F10 F11 F12 F13 F14 F25。
- **批次 5｜高价值体验**：U1 U2 U3 U4 U5 U6。
- **批次 6｜低危加固与打磨**：S16~S23、F15~F34、U7~U18（可按需挑选）。

> 说明：批次 1/2 会改变校验器行为（更严格），可能让少数 previously-silent 命令开始弹审批——这是预期收紧。每项修复建议附原生回归测试；Python 侧若定位为参考实现，可只同步 P-S1~S4 与 F32。

## 附录：探针证据摘要

第一轮（probe.exe）：SILENT=16 / FLAGGED=20。关键 SILENT：A5/A6/A7（python 变体内联）、A8/A9/A10（根相对路径）、A11/A12（curl file://）、A14（File.AppendText）、A15（python -m http.server）、A16（git config --global）、A18（git clone file://）、A19（CIM CommandLine）、C1（allow_nested_shell 失效）。专项：D1~D4（请求体兼容）、E1（会话穿越）、E2（title 异常）、E3（同秒碰撞）、F1（CRLF frontmatter）、H1（GBK 乱码）、H2（BOM 剥离）。

第二轮（probe2.exe）：P1（成对撇号藏链 SILENT）、P3/P4（.NET Move SILENT）、P5（python -m pip SILENT）、P29/P30（curl gopher/dict SILENT）；P10~P26 经典 LOLBin 均 not_allowed（默认安全）；P6/P7/P8/P9/P27/P28 对照均正确 FLAGGED。

构建与测试：zig 0.13 编译当前源码成功；原生 23 组测试全过；Python 21 测试全过。产物位于 `native/build/audit043/`（CMDAgent.exe、cmdagent_native_tests.exe、probe.exe、probe2.exe）。
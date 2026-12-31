# CMDAgent v0.4.3 修复说明（x64-only）

本文件记录在 v0.4.3（基线 `2bd5514`）之上完成的一轮全面修复，配套审计见 `AUDIT_REPORT_v0.4.3.md`。
本轮按用户三条硬约束执行：

1. **拖入文件 / @引用 / 导出任意路径可用**，不新增工作区死限制；
2. **不改动审批机制**（审批弹窗、模式、`confirm_categories` 默认、full / 会话恢复确认均保持原样）；
3. **先做 64 位、彻底舍弃 32 位**，在 x64 上修 bug 并排查内存放大引入的新问题，最后提交 GitHub。

---

## 一、64 位迁移（彻底舍弃 32 位）

- `native/CMakeLists.txt`：`project()` 后加入 `CMAKE_SIZEOF_VOID_P EQUAL 8` 守卫，32 位工具链直接 `FATAL_ERROR`。
- `native/include/cmdagent/common.hpp`：加入 `static_assert(sizeof(void*) == 8, ...)`，源码层面拒绝 32 位编译。
- `native/README.md` 构建命令统一 `-target x86_64-windows-gnu`，CMake 加 `-A x64`；删除 x86 交叉编译说明；源文件清单补回遗漏的 `reasoning.cpp`。
- `README.md` / `native/QA.md` / `CMDAgent-介绍视频台词.txt`：所有“32 位 / x86”位数表述改为 x64-only。
- 实测产物 PE 头 `machine = 0x8664`（x64），约 2.9 MB。
- 说明：**内置 Python 仍为 32 位二进制资产**（未替换），可被 x64 主程序正常跨架构调用；文档已如实区分“主程序 x64”与“内置 Python 32 位”。

## 二、内存放大专项排查（x64）

x64 解除 2 GB 地址空间上限后，重点核对大输入是否会耗尽内存。结论：各入口均已有上限，无 OOM 风险。

| 入口 | 上限 | 位置 |
| --- | --- | --- |
| `read_file` | 256 MB（超出报错并提示改用 grep） | `agent.cpp` |
| `grep` 单文件 | 跳过 > 2 MB 文件 | `agent.cpp` |
| HTTP 响应体 | 64 MB（`max_body_bytes`，超出报错） | `http.cpp` |
| 命令输出 | 64 MB（`kOutputCap`，截断并提示） | `executor.cpp` |
| MCP 读缓冲 | 16 MB | `mcp.cpp` |
| SSE 缓冲 | 8 MB | `client.cpp` |
| 目录 / glob 条目 | 50000 项 | `agent.cpp` |

同时核对 `size_t→int`、`DWORD` 截断：上述上限均远小于 4 GB，相关窄化转换安全；行数计数受文件大小上限约束，不会溢出。

## 三、已修复问题（按类别）

### 安全 / 校验器解析（修好后危险命令走现有审批，未改审批机制）
- S1–S7、S15：cmd 单引号不当引号、cmd `^` / ps `` ` `` 转义、未引号子表达式、敏感环境变量读取、根相对路径、`git config --global/--system`、`robocopy /MIR|/PURGE`、危险 .NET 静态方法、`python -m` 等绕过点全部正确标记。
- S11：会话 ID 校验（仅 alnum/`-_.`，禁 `..` 与分隔符，≤128），防 load/save 路径穿越。
- S14：glob/grep 跳过符号链接文件。
- S16：命令进程 Job 对象 + `kill_tree` 终止进程树，stop 原子置位后 join。
- S17：`read_pipe` 改 `PeekNamedPipe` 轮询 + 64 MB 上限 + 截断标记。
- S18：可选环境变量白名单（`restrict_environment`，**默认关**）。
- S19：`find_executable` 改 System32 / WindowsPowerShell / Windows 目录 + PATH 显式查找，弃 `SearchPathW(nullptr)`。
- S21：重定向禁止 HTTPS→HTTP 降级（回环除外）；HTTP 接收加整体 deadline。
- S22：`validate_download_url` 精确 host 判本地。
- S23：`api_key` / `extra_headers` CRLF 注入防护。

### 功能
- F1：空 tools 不发 `tool_choice`。
- F2/F3：`request_chat` 参数兼容回退（`max_tokens→max_completion_tokens`、按需移除 `temperature`/`reasoning_effort`，重试一次）。
- F4：本地回环 base_url 豁免 API Key 校验。
- F5：重试前提示“[响应中断，正在重试…]”。
- F6/S17：`read_file` 支持 UTF-16 LE/BE BOM 解码 + 256 MB 上限。
- F7：`edit_file`/`write_file` 覆盖保留 UTF-8 BOM；checkpoint 用原始字节。
- F8：`heal_workspace_paths` 临时替换不写回磁盘。
- F10：`/task` 恢复会话工作区。
- F11：会话 JSON 字段容错。
- **F12（回归测试新发现并修复）**：`new_id` 原仅秒级时间戳 + 4 位 hex（16 bit），同秒批量创建必碰撞；改为**进程内单调原子序号 + 8 位 hex + 时间戳**，2000 次创建零碰撞。
- F13：`parse_frontmatter` 兼容 `---\r\n`（CRLF）。
- F14：`truncate_text` 按完整 UTF-8 字符边界截断。
- F15：`/provider rename` 成功消息用新名。
- F18：`list_models` 类型容错 + 前缀优先排序。
- F19：`glob_match` 改迭代 DP（防递归爆栈）；`list_directory` 50000 项上限。
- F20：grep 加取消检查。
- F22：`download_file` 覆盖前记录 checkpoint。
- F23：版本号统一 `kAppVersion="0.4.3"`（UA / clientInfo / CLI / Python `__version__`）。
- F25：MCP add/remove/set_enabled 检查 `persist()` 失败报错。
- F26：MCP stderr 管道 + 尾部捕获，退出错误带 stderr。
- F27：MCP `protocolVersion` 统一 `2025-06-18`。
- F28：`project_context` 合并所有说明文件。
- F29：`trim_history` 省略计数累计。
- F30：`expand_file_mentions` 仅对“像路径”的 token 报 missing。
- F31：Windows 参数/路径尾部反斜杠加倍。
- F32（Python）：`Popen` 改字节 + utf-8 优先/locale 回退解码。
- F33（Python）：`KeyboardInterrupt` 终止进程树并抛 `OperationCancelled`。
- F34（Python）：`models --select` 序号范围校验。

### 体验
- U5：API Key 输入掩码（关 `ENABLE_ECHO_INPUT`）。
- U6：新窗口启动改 100 ms 轮询 + 可取消（弃 `INFINITE`）。
- U8：输入历史多行折叠单行 + 去重 + 裁剪 1000 行。
- U9：宽字符显示宽度补组合/零宽/emoji。
- U11：设置菜单按实际项数渲染。
- U12：`run_command` 结果同时显示 stdout 与 stderr。
- U14：未知 `--` 选项抛 `ConfigError`。
- U15：`/undo` 帮助文本澄清“不含 run_command 等命令副作用”。
- U16：署名统一 `Saradaki`。
- U17：命令窗口默认内联（`command_window=false`）。
- U18/F17：数字解析改 `selection_index`/`safe_stoul`，越界友好报错。

## 四、按约束跳过 / 保留的项

- **S9/S10**（@/拖拽/导出边界）：按用户“任意路径可用”设计意图**保留不改**。
- **S8、S12、S13、U2/U3/U4、F9**：涉及审批触发或审批 UX/松绑，按“不要动审批”**跳过**。
- **S20**：保留 `.cmd/.bat` 的 cmd 包装。
- **F16**：经核查已由 `from_json` 旧版 api 合并逻辑自动处理，无需改。
- **U1/U7/U10/U13**：多行粘贴、分页按键重设计、拼写别名、旧控制台提示属增强/ cosmetic，非 bug，本轮未做以避免引入新风险。

## 五、验证

- x64 全量编译：17 个源文件 + main + native_tests 全部 exit 0、无 error。
- 原生测试：全部通过（含新增 `v0.4.3 regressions` 组：git config / robocopy / .NET 静态方法 / python -m / cmd 单引号 / UTF-8 截断 / CRLF frontmatter / 2000 会话 ID 唯一）。
- Python 测试：22 项全部通过（含新增 `test_v043_safety_regressions`）。
- 产物 PE 架构确认 x64（`0x8664`）。
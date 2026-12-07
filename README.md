# turbo-agent

极简、高效的本地 LLM 编码代理（类 Claude Code），C++17 实现，兼容 OpenAI Chat
Completions 与 Anthropic Messages API。

它不加载模型、不做推理，只负责 agent 循环：把任务拆成工具调用，直到完成。
默认连接本机 llama-server，也可以连接兼容的外部 API。

## 架构

```
src/
  main.cpp           入口：参数解析、UTF-8 命令行、TUI/纯文本 REPL
  agent.cpp          agent 循环：SSE、tool_calls、工具执行、快速分流、图片
  context.cpp        独立上下文/会话模块：raw history、压缩上下文、token、存储
  prompts.cpp        从 exe 旁 prompts/ 或 TURBO_PROMPTS_DIR 读取提示词
  server_control.cpp /power、/vision、/shutdown 的服务器控制
  policy.cpp         确定性安全审批策略
  http.cpp           ApiClient（OpenAI/Anthropic）+ WinHTTP 网页抓取
  tools.cpp          文件、命令、网页、git、图片、截图、todo 等工具
  model_download.cpp ModelScope GGUF 下载器（可选目标）
  slot.h             插槽框架契约：本地/API/进程/其他，上下文与插槽分离
  ui/                TUI 显示层：输入、渲染、滚动、diff、审批弹窗
  httplib.h          cpp-httplib（header-only）
  json.hpp           nlohmann/json（header-only）
```

## 前置条件

- Windows 10/11
- xmake + MSVC
- 已运行的 llama-server（需支持 tool calling，通常带 `--jinja`），或兼容 API
- 可选：本地模型目录；包启动器可用 `model-download.exe` 从 ModelScope 下载

## 构建

```bat
cd turbo-agent
xmake -y
build\windows\x64\release\turbo-agent.exe
```

运行：

```bat
turbo-agent [options] [--task "one-shot task"]
```

常用参数：

```text
--url HOST:PORT     服务器地址（默认读取包配置；否则 127.0.0.1:9001）
--protocol NAME     openai | anthropic（默认 openai）
--model NAME        模型别名（默认读取配置）
--effort LEVEL      off | low | high | xhigh（默认 high）
--cwd DIR           工作目录（默认当前目录）
--sessions-dir DIR  会话存储目录（默认 <cwd>/.turbo-agent/sessions）
--approval MODE     auto | ask | yolo（默认 auto）
--temp T            采样温度
--max-tokens N      单次完成上限
--budget N          上下文 token 预算
--keep N            压缩时保留的近期消息数
--max-iters N       工具循环上限
--timeout N         命令超时秒数
--image PATH        给下一个任务附加图片
--skills DIR        按需技能目录
--task-file F       从 UTF-8 文件读取一次性任务
--env-script F      为命令应用环境脚本（如 vcvars64.bat）
--no-env            跳过 MSVC 环境自动探测
--warmup            后台预热 prompt cache
--no-warmup         关闭预热
--warmup-only       只预热后退出
--no-fast           关闭首条快速分流
--fast-parallel     正式任务立即并行启动
--plain             强制纯文本输出
--no-color          关闭 TUI 颜色
--verbose           输出原始 SSE
```

## REPL 命令

```text
/help /new /resume /compact /tokens /compressions /history
/save [path] /load [path] /model NAME /sys TEXT
/effort LEVEL /power [fast|daily|redblue] /vision [on|off]
/approval MODE /image PATH /undo /copy
/status /serverlog [lines] /thinking /shutdown /exit
```

输入 `/` 会弹出命令列表。列表可见时，即使命令只输入了一半，只要仍是有效前缀、
没有按 Esc 取消，按 Enter 就执行当前高亮的命令。`/power`、`/effort`、`/approval`
这类带交互选项的命令会先展开为完整命令并显示选项，用方向键选择，再按一次 Enter
应用当前选项。

## 上下文与会话

上下文由 `context` 模块独立管理：

- **raw history**：完整原始消息，永不因压缩删除；
- **derived compression**：按预算选择的派生上下文，记录 `method`、`max_tokens`、
  `source_end`、token 数和压缩后的消息；
- `/resume` 恢复完整 raw；只有 raw 超出预算时才使用压缩视图；
- `/new [title]` 保存当前会话并开启新对话；
- `/resume` 列出会话，`/resume 1|ID|标题片段` 继续；
- `/compact` 在接近预算时创建派生压缩，`/compressions` 查看元数据；
- 会话默认保存在 `<cwd>/.turbo-agent/sessions/<id>.json`，任务结束、压缩、
  `/new`、`/resume` 和退出时自动保存。

压缩方式使用枚举：`summary`（默认）、`window`、`structured`、`custom`。
原始上下文与压缩上下文同时保留在会话文件中。

## 安全审批（默认 auto）

工具执行前做确定性静态检查：系统/用户目录读写、工作区外修改、文件删除需要确认：

```text
[y] 允许一次   [a] 本次会话始终允许   [r] 本轮全自动   [n] 拒绝
```

- `[y]`：只批准当前这一次操作；
- `[a]`：当前会话内同一审批键不再询问；
- `[r]`：当前任务剩余的所有确认自动通过；任务结束后恢复询问。严重风险操作
  仍然会被拒绝并写入日志；
- `[n]` 或 Esc：拒绝当前操作。

选择后输出中会显示 `[已选择] ...`，明确本次实际生效的选项。

### 完全跳过审批（YOLO）

需要完全不需要命令确认时，使用 `yolo` 审批模式：

```bat
ta --approval yolo
start-agent.bat --approval yolo
turbo-agent.exe --approval yolo ...
```

也可以在交互界面中随时切换：

```text
/approval yolo     YOLO：不弹任何确认，严重风险操作也会执行
/approval auto     恢复默认静态策略
/approval ask      所有写操作都要求确认
```

YOLO 模式不提供任何拦截或沙箱，敏感操作（确认/严重风险级）仍会记录到
`.turbo-agent/approvals.log`。请只在信任任务内容时使用。

`format`、`diskpart`、`bcdedit`、注册表 HKLM/HKCR/HKU 修改、递归删除系统/用户目录、
关机、结束关键进程等直接拒绝并写入 `.turbo-agent/approvals.log`。

`/undo` 恢复上一个任务通过文件工具修改的文件。静态策略是启发式护栏，不是
操作系统沙箱。可靠性包括原子写入、CRLF/LF 兼容编辑、Job Object 进程树结束、
HTTP 退避重试、预算耗尽强制收尾，以及 `AGENTS.md`/`CLAUDE.md` 自动加载。

## 内置工具（17 个）

| 工具 | 说明 |
|---|---|
| read_file | 带行号读取文本，跳过二进制 |
| write_file | 原子创建/覆盖，自动建父目录，显示 diff |
| append_file | 分块追加，显示 diff |
| edit_file | 精确替换，兼容 CRLF/LF，显示 diff |
| list_dir | 列目录 |
| find_files | 按 `*`/`?` 递归查找 |
| search_text | 递归文本搜索，跳过 VCS/build |
| run_command | cmd.exe 执行，捕获输出和退出码 |
| web_fetch | 网页转纯文本，分页读取 |
| web_search | Bing 搜索，返回标题/URL/摘要 |
| git | status/diff/log；显式 paths + message 的 commit |
| list_windows | 列出可见窗口标题，供截图定位 |
| screenshot | 全屏/窗口截图，附加给视觉模型，临时 PNG 删除 |
| view_image | 按路径或 URL 加载图片 |
| load_skill | 按需读取项目工作流技能 |
| todo_write | 更新任务计划 |
| todo_read | 读取任务计划 |

文件工具成功后显示带旧/新行号的 diff：删除行红色背景、新增行绿色背景，保留
3 行上下文，最多 120 行。视觉模型可配合 `--image`、`/image`、`@image:path`、
`view_image` 使用；服务端加载 mmproj 后 `/props` 返回 `vision=true`。

## 快速首回应

交互式会话的首条任务会先走一个短的结构化分流请求：

- 返回 JSON：`mode=answer|ack|wait|step`、`final`、`text`、`capabilities`；
- `answer + final`：直接作为最终回答，不再发起正式任务；
- `ack/wait/step`：先给出简短状态，再执行正式工具循环；
- `capabilities` 用于只发送完成任务所需的工具 schema，缩短正式 prompt；
- 快速请求使用短提示词、无工具、`reasoning_effort=off`；
- 一次性 `--task` 默认不使用快速预览。

## TUI

- 独立输入框，支持多行输入、历史记录和斜线命令；
- 正文、思考、工具、成功/警告/错误分色；
- 思考内容可 `Ctrl+O` 展开/收起，并在最新输出下方保留一行空行；
- 状态行上下各固定一行空行；
- 工具调用和文件 diff 显示前保留一行空行；
- 鼠标滚轮、`PageUp`/`PageDown` 回滚历史；右侧显示应用内滚动条，位置与滚轮同步，
  可用鼠标左键拖动；`Shift+拖动` 选择文本；
- `Ctrl+Y`/`F2`/`/copy` 复制完整 transcript；
- `/shutdown` 先停止服务器再退出；`/exit` 只退出客户端。

## 服务器模式（本地包）

本地包提供三个模式，由服务器配置控制：

| 模式 | 槽位 | 上下文 | 说明 |
|---|---|---|---|
| low (`fast`) | 1 | 64K | 低占用，默认关闭 vision |
| daily | 1 | 128K | 日常默认 |
| redblue | 2 | 2×128K | 双会话/并发 |

`/power` 切换模式，`/vision on|off` 覆盖识图开关，`/shutdown` 停止服务器。
端口、地址、模型文件和别名读取 `server/config/common.env`，客户端和服务器
启动时都使用同一份配置。

## 模型自动下载

包内 `server/model-download.exe` 可在模型缺失时从 ModelScope 的 Unsloth GGUF
仓库下载：

- 8 路 HTTP Range 并行；
- 稀疏临时文件 + `.partN` 断点续传；
- 下载完成后才改名为正式 `.gguf`；
- `--check` 只检查，`--clean` 清理未完成临时文件。

详细配置见 `doc/MODEL-DOWNLOAD.md`。

## 性能要点

- 生成速度约 **16.5–18.5 token/s**（IQ3_XXS，纯 CPU，随温度/负载波动）；
- prompt 处理约 113 token/s；
- `cache_prompt: true`；HTTP 不使用 keep-alive，避免半开连接中断流；
- 启动时自动探测 MSVC（vswhere → vcvars64）并注入本进程环境，后续命令继承；
- 实测：IQ3 创建并运行 hello.py 30.3 s；calc 11/11 通过 218.2 s（8 次工具调用）；
  Q2 历史 calc low 202 s / high 231 s。

## 测试

```bat
xmake build context-tests
xmake build policy-tests
xmake build diff-tests
xmake build ui-tests
xmake build tools-tests
```

## 已知边界

- 管道输入中文（PowerShell 5 默认 ASCII 管道）可能损坏；控制台交互输入正常；
- `run_command` 使用 cmd.exe；需要 PowerShell 语法时让模型显式调用 PowerShell；
- `auto` 审批是静态启发式护栏，不是操作系统沙箱；
- `/undo` 只覆盖文件工具写入，`run_command` 的副作用不在检查点内。

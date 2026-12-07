# turbo-agent

极简、高效的本地 LLM 编码代理(类 Claude Code),C++ 实现,兼容 OpenAI 与 Anthropic Messages API。

不加载模型、不做推理,只负责 agent 循环:把任务拆成工具调用,直到完成。
直接利用服务端原生 tool calling: OpenAI `/v1/chat/completions` 或 Anthropic `/v1/messages`。

## 架构

```
src/
  main.cpp   入口:参数解析、UTF-8 命令行、REPL
  agent.cpp  agent 循环:SSE 流式解析、tool_calls 聚合、工具执行、上下文压缩、todo 计划
  http.cpp   ApiClient(cpp-httplib,持久连接流式) + web_fetch(WinHTTP,支持 https)
  tools.cpp  工具实现:文件读写/编辑/查找/搜索、命令执行、网页抓取
  httplib.h  cpp-httplib 0.51(header-only)
  json.hpp   nlohmann/json 3.11(header-only)
```

## 前置条件

- llama-server 已运行(如 `F:\models\run-llm-cpu.bat`,默认 `127.0.0.1:9001`,需带 `--jinja` 以启用 tool calling)
- xmake + MSVC(构建)

## 构建与运行

```
cd turbo-agent
xmake -y
build\windows\x64\release\turbo-agent.exe
```

```
turbo-agent [options] [--task "one-shot task"]
  --url HOST:PORT   server address        (default 127.0.0.1:9001)
  --protocol NAME   API protocol          (openai or anthropic; default openai)
  --skills DIR      on-demand skills dir  (default .turbo-agent/skills)
  --model NAME      model alias           (default qwen3-coder, 自动校验并回填)
  --temp T          temperature           (default 0.2)
  --max-tokens N    completion cap        (default 8192)
  --budget N        context token budget  (default 16000, 超出自动压缩历史)
  --keep N          recent msgs kept on compact (default 6)
  --max-iters N     tool loop cap         (default 32)
  --timeout N       command timeout sec   (default 120)
  --cwd DIR         working directory     (default current)
  --env-script F    env script for all commands (default: auto-detect vcvars64)
  --no-env          skip MSVC environment auto-detection
  --approval MODE   auto|ask|yolo (default auto)
  --no-fast         disable context-aware fast previews
  --fast-parallel   start formal task immediately (preview may run slower)
  --warmup          enable background prompt-cache warmup
  --warmup-only     warm prompt cache and exit
  --image PATH      attach image to next task (vision model)
  --fast-url H:P    dedicated fast-reply server (default: same server)
  --verbose         print raw SSE lines
```

REPL 命令:`/help /new /compact /tokens /history /save [f] /load [f] /model NAME /sys TEXT /effort LEVEL /approval MODE /image PATH /undo /status /serverlog /thinking /exit`

## 安全审批（默认 auto）

工具执行前做确定性静态检查：系统/用户目录读写、工作区外修改、文件删除需要
`[y] 允许一次 / [a] 本次会话始终允许 / [n] 拒绝`；`format`、`diskpart`、
`bcdedit`、注册表 HKLM/HKCR/HKU 修改、递归删除系统/用户目录、关机、结束关键
进程等直接拒绝并写入工作区 `.turbo-agent/approvals.log`。`/undo` 恢复上一个
任务通过文件工具修改的文件。静态策略是启发式护栏，不是操作系统沙箱。

可靠性：文件写入原子替换；`edit_file` 兼容 CRLF/LF；`run_command` 超时/取消
用 Job Object 结束进程树；HTTP 429/5xx 短退避重试；预算耗尽强制收尾；
自动加载 `AGENTS.md`/`CLAUDE.md`。

## 内置工具(17 个；视觉不可用时仅提供其余 14 个)

| 工具 | 说明 |
|---|---|
| read_file | 带行号读文件(自动跳过二进制) |
| write_file | 创建/覆盖文件（原子写入，自动建父目录，显示 diff） |
| append_file | 分块追加，用于大文件（显示 diff） |
| edit_file | 精确匹配替换（自动兼容 CRLF/LF，显示 diff） |
| list_dir | 列目录 |
| find_files | 按 `*`/`?` 通配符递归找文件 |
| search_text | 递归全文搜索(跳过 .git/build 等) |
| run_command | cmd.exe 执行命令,捕获输出与退出码(GBK 自动转 UTF-8) |
| web_fetch | 网页转纯文本，默认 16KB 窗口；用 next_offset/offset 继续读取，单次最大 32KB |
| web_search | Bing 搜索，返回标题/URL/摘要 |
| git | status/diff/log；显式 paths + message 的 commit |
| list_windows | 列出可见顶层窗口标题，供截图定位 |
| screenshot | 捕获全屏/指定窗口并附加给视觉模型；临时 PNG 自动删除 |
| view_image | 按路径或 http(s) URL 加载图片并附加 |
| load_skill | 按需读取项目工作流程技能 |
| todo_write | 任务计划,完整结果保留在对话历史并同步到 UI；不改写 system 前缀 |
| todo_read | 读取当前任务计划 |

文件工具成功后显示带旧/新行号的 diff（删除红底、新增绿底，3 行上下文，
最多 120 行）。`--image` / `/image` / `@image:path` / `view_image` 支持视觉模型附件；
服务端加载 mmproj 后 `/props` 为 vision=true。`list_windows` + `screenshot`
支持模型自主截图迭代，截图编码后临时文件立即删除。每次正式用户输入默认运行
上下文感知的快速预览（结构化 answer/ack/wait/step），使用近期对话与当前 todo 的
轻量快照，避免为快速回答预先读取完整正式 prompt。正式上下文通过分页、来源裁剪和
压缩单独控制；`fast-url` 可使用独立服务器。
临时预览不写入历史或会话、不裁剪正式工具。
当 `answer + final=true` 表示短回答已完整解决问题时，直接结束，省略冗余正式请求，
并把该回答作为 assistant 消息写入历史，供后续追问使用；其余情况继续正式流程。
`--no-fast` 关闭，`--fast-parallel` 让正式请求立即并行启动；Harness² 内部 rollout
不启用预览。`--warmup` 可选预热 prompt cache，`--no-warmup` 关闭；`--warmup-only` 手动。

## TUI 输入与思考

- 思考内容默认多行展开，`Ctrl+O` 收起/展开。
- `Enter` 提交；`Ctrl+J`、`Shift+Enter` 或 `Alt+Enter` 插入换行。
- 输入框最多显示四行，超出后随光标滚动；上下键优先在多行内容中移动。
- 支持 bracketed paste：外部多行文本在同一个输入缓冲区中保留，不会按行拆成多个任务。
- 使用独立 TUI alternate screen，滚轮回滚由应用统一管理，退出后恢复原控制台；
  不混用宿主终端原生滚动条。
- `Esc` 打断正在执行的任务并提示；退格支持普通、DEL 和 BS 编码。
- 等待首个模型响应时状态显示“酝酿中”。

## Harness 技能

项目可在 `.turbo-agent/skills/<name>/SKILL.md` 放置按需工作流程。启动时只注入技能名称；任务匹配时 agent 调用 `load_skill` 读取内容，避免每轮都把完整技能占用上下文。也可用 `--skills DIR` 指定目录。`.turbo-agent/skills/windows-cpp-validation/SKILL.md` 提供 Windows C++ 建置和退出码验证范例。

提示词可通过 `%TURBO_PROMPTS_DIR%` 或 exe 旁 `prompts/` 覆盖：`agent.md`（主提示词，支持 `{{CWD}}`）、`fast.md`（每次输入的展示预览）、`compact.md`（续作摘要，支持 `{{TRANSCRIPT}}`）和 `wrapup.md`（轮次预算收尾）。缺失文件使用内置版本。

## 递归 Harness 引擎(harness2)

`--harness2` 启动 Harness^2 风格的递归 harness 精炼循环，把"代理周围的系统"(提示词、护栏、记忆、工具指导、技能、脚本)当作可编辑文件树来优化。完整证据落盘在 `.turbo-agent/h2/<task-id>/`，可复查每一步决策。

Harness 树(可编辑面，`省略即继承`，删除文件即移除组件):

```
.turbo-agent/harness/
  systemprompt.md    工作约定(always-on)
  guardrails.md      硬性约束与验证步骤(always-on)
  memory.md          长期记忆(always-on)
  tool_guidance.md   工具使用指导(always-on)
  skills/<name>/SKILL.md   按需技能，首行须为 description:，名字须出现在 always-on 文本中
  scripts/<name>     可执行辅助脚本
```

四个 always-on 文件合计上限 8000 字符(最贵的选项，优先用命名组件)。

一轮任务(`--harness-k 1`)的流程：

1. **base rollout**：用当前 harness 树跑一遍任务，记录轨迹(`[ASSISTANT]/[ACTION]/[OBSERVATION]` 语法)与产出物；
2. **Propose**：INV(代理怎么工作)与 DOM(领域知识)两个编辑会话，在证据目录中**就地编辑 `harness/`**——磁盘上的编辑就是提案，回复只给 `<notes>`(每个改动指认轨迹时刻)；无效提案(如缺 description、缺触发行、always-on 超限)会收到错误消息并重试一次，再失败则继承基线；
3. **Probe**：两个候选 harness 各自物化到隔离工作区跑一遍；
4. **Compose**：组合会话看到 base + 全部候选的树/diff/轨迹/产出物，权衡证据(base 中重复失败才是真属性；单 rollout 弱证据须指认时刻；空产出编辑默认 UNSAFE)，MERGE/整体采纳/KEEP_BASE 皆合法；
5. **Blind select**：base 与组合产出匿名化(C1/C2/...)混池，按 DELIVERY->CONFORMANCE->FIDELITY->CONSISTENCY->OPERATIONAL FITNESS->FINISH 顺序盲选一个交付——选中 base 是完全合法的结果；
6. **Reflect + library**：`<edits>`(每组件 verdict: helped/hurt/no observed effect/confounded) + `<experience>`(cue/lesson/evidence/confidence)，只有完整经验才入库 `.turbo-agent/library/<domain>/`(INDEX.md + 每个任务的完整 harness 树)，后续任务的编辑会话可通过 `context/library/` 复制复用。

`--harness-k K --harness-mode parallel|sequential`:parallel 探针 2k 个候选 + k 个独立组合；sequential 做 k 轮，每轮编辑基线前移为上一轮 checkpoint。两种模式预算恒等：4k 次 rollout、3k 个改进会话。

```
turbo-agent --url 192.168.1.5:8080 --protocol openai --model qwen3.8-flash-next-unsloth-ud-q4_k_xl \
  --cwd <项目> --harness2 --harness-k 1 --harness-mode parallel \
  --harness-domain coding --harness-task-id <任务名> --task-file task.txt
```

运行结束后：采纳的工作区改动已应用；采纳的 harness 树物化到 `.turbo-agent/harness/`(下次启动自动注入系统提示，harnessing 级递归闭环)；证据、盲选理由、经验与总结在 `.turbo-agent/h2/<task-id>/` 与 `.turbo-agent/library/`。

## Strata 与能力验证

Strata 同时提供 OpenAI 和 Anthropic Messages API。使用相同模型和任务切换协议：

```
turbo-agent --url 192.168.1.5:8080 --protocol openai --model qwen3.8-flash-next-unsloth-ud-q4_k_xl --task "修复 parser 并建置测试"
turbo-agent --url 192.168.1.5:8080 --protocol anthropic --model qwen3.8-flash-next-unsloth-ud-q4_k_xl --task "修复 parser 并建置测试"
```

能力回归案例：在隔离副本中要求修复 `2+3x` 和 `2+3)` 被部分解析却以成功退出的问题；验收条件是 `2+3*4` 输出 14 且退出码为 0，两个非法输入退出码非 0，并保留括号、空白和除零行为。运行前后对照时保持模型、任务和初始文件一致，同时记录建置失败重试、工具调用与独立测试结果。协议互通只证明 API 可用，不等同于 agent 能力提升。

`bench/` 目录提供可复现的 harness2 对照协议：`calc`(修复带部分解析缺陷的计算器)、`ledger`(带引号 CSV 与负数贷方的账本汇总)、`ratelimit`/`cachelru`(限流器与 TTL+LRU 缓存的设计任务)，每个用例都有独立评分器 `check.py`(评分前才进入工作区，agent 只看任务文本)。`bench\run_case.ps1 -Case <用例> -Mode base|h2` 自动完成运行与评分，结果在 `bench\runs\<用例>-<模式>\`。

## 性能要点

- system 前缀在任务中保持稳定；工具 schema 按视觉能力提供。实际 prompt/completion
  token 可通过 `/status` 查看，IQ3 CPU 历史实测 prompt 处理约 113 token/s。
- 生成速度约 **16.2–16.7 token/s**（IQ3_XXS 纯 CPU）；agent 自身开销约 1–2 s，
  占任务墙钟 0.8–4.4%，不是瓶颈。
- `cache_prompt: true`；HTTP 不使用 keep-alive，避免半开连接导致流式中断。
- 已完成任务中的大段 `web_fetch`/`read_file` 结果，在下一次用户输入后仅从模型视图
  省略并保留可重读来源；raw 历史不变。工具 schema 也计入上下文预算。
- 启动时自动探测 MSVC(vswhere -> vcvars64)并应用到本进程环境,后续 run_command
  子进程天然继承 cl/ninja/cmake,零每命令开销;无 VS 时静默跳过。
- 实测：IQ3 hello.py 30.3 s；IQ3 calc 11/11 218.2 s（8 次工具调用）；
  Q2 历史 calc low 202 s / high 231 s。

## 已知边界

- 管道喂中文(PowerShell 5 默认 ASCII 管道)会变问号;控制台交互输入(ReadConsoleW)正常
- run_command 用 cmd.exe;需要 PowerShell 语法的任务请让模型写 `powershell -Command "..."`

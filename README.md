# turbo-agent

极简、高效的本地 LLM 编码代理（类 Claude Code），C++17 实现，兼容 OpenAI Chat
Completions 与 Anthropic Messages API。

它不加载模型、不做推理，只负责 agent 循环：把任务拆成工具调用，直到完成。
默认连接本机 llama-server，也可以连接兼容的外部 API。

## 架构

```
src/
  main.cpp           入口：参数解析、UTF-8 命令行、TUI/纯文本 REPL
  agent.cpp          Agent 生命周期、会话/上下文查询、能力刷新
  agent_chat.cpp     单次流式请求与 token 预算
  agent_tools.cpp    工具执行、审批门、审批审计日志
  agent_task.cpp     正式任务循环、预算收尾、终止状态
  agent_fast.cpp     display-only 快速分流
  agent_harness.cpp  harness2 任务入口
  agent_util.cpp     提示词/schema/文件系统等共享实现细节
  context.cpp        独立上下文/会话模块：raw history、压缩上下文、token、存储
  context/store.*    按 id 持有/共享 context::Manager
  prompts.cpp        从 exe 旁 prompts/ 或 TURBO_PROMPTS_DIR 读取提示词
  server_control.cpp /power、/vision、/shutdown 的服务器控制
  policy.cpp         确定性安全审批策略
  http.cpp           ApiClient（OpenAI/Anthropic）+ WinHTTP 网页抓取
  tools.cpp          文件、命令、网页、git、图片、截图、todo 等工具
  model_download.cpp ModelScope GGUF 下载器（可选目标）
  core/              语义契约：Task/Event/Result/Artifact、审批契约、EventBus、EndpointRegistry
  say/               NLSay 脚本运行时：agent 脚本、slot manager、环境上下文、
                     热加载与事件 sink；`SayTaskExecutor` 是默认 shell 流程
  runtime/           AgentEndpoint；AgentSession/SlotPool/TaskRunner/LocalSlot；
                     Local/Process/Http 执行适配与 observer 桥接
  orchestration/     FlowPlan/FlowEngine/StepExecutor/Router/Scheduler/
                     SingleAgentFlow；TaskGroup 并行 fan-out/join
  presentation/      ViewModel/Projection/PlainView/EventLog/ArtifactStore
  persistence/      RunStateStore：原子 state、事件日志、artifact、run lock
  app/               组合根：FlowTaskExecutor（单 Agent）；FrameworkRuntime（多 Agent/Slot）
  workspace/         git worktree 生命周期；GitRepo 结构化 git 事务
  slot.h             旧插槽框架草稿（新契约见 core/ + runtime/）
  ui/                TUI 显示层：输入、渲染、滚动、diff、审批弹窗
  web/blueprint.html 多槽迭代的网页蓝图控制台（单文件，无外部依赖）
  httplib.h          cpp-httplib（header-only）
  json.hpp           nlohmann/json（header-only）
```

## Agent 内核与流程

新内核把「Agent 执行」「编排」和「显示」拆成独立契约：

- `src/core/`：`Task`、`Event`、`Result`、`Artifact`、`AgentCaps`、审批
  `ApprovalRequest/Decision`、`EventBus`、`EndpointRegistry`。只依赖
  nlohmann/json，不依赖 UI、Win32、HTTP、policy 或具体 Agent。
- `src/runtime/`：`LocalAgentEndpoint`、`ProcessAgentEndpoint`、`HttpAgentEndpoint`
  统一实现 `AgentEndpoint`；`LocalAgentEndpoint` 在边界处把 core 审批契约转换为
  policy 类型，`LegacyObserverAdapter` 负责旧 observer 兼容。
- `src/orchestration/`：`FlowPlan` / `FlowEngine` / `StepExecutor` /
  `AgentStepExecutor`、`Router`、`Scheduler`，以及 `SingleAgentFlow`。
- `src/presentation/`：`TranscriptProjection` + `DisplayPolicy` 产出 `ViewModel`；
  `PlainViewModelView` 是无终端依赖的消费者；`EventLog`/`ArtifactStore` 提供审计
  与内容引用。
- `src/app/`：`FlowTaskExecutor` 是 shell 唯一的执行入口；头文件用 pimpl 隐藏
  Agent/runtime/orchestration，只暴露 prompt、cancel 和 ViewModel 回调。
- `src/context/store.*`：按 id 持有 `context::Manager`，`Agent` 可绑定外部 context。
- `src/workspace/`：git worktree 生命周期，供并行 worker 使用。
- `tools::Context`：每个 Agent 独立持有 workspace/cancel/checkpoint；文件、命令、
  git 和 /undo 不再依赖进程级全局状态。

构建目标按边界拆分：`ta-core`、`ta-presentation`、`ta-orchestration` 是默认构建的
静态库，不链接 UI/HTTP/具体 Agent；`turbo-agent` 链接全部。`xmake build arch-tests`
会静态检查 core/presentation/orchestration 没有反向 include Agent、policy、HTTP
或 UI，并检查 shell 头文件不泄漏 Agent/runtime。

所有执行路径（TUI、plain REPL、one-shot、harness2）现在都经过同一个内核：

```text
shell -> FlowTaskExecutor -> SingleAgentFlow -> AgentEndpoint
      -> core::Event -> EventBus -> TranscriptProjection -> ViewModel (TUI)
      -> LegacyObserverAdapter -> PlainObserver (plain/one-shot)
```

`--flow single` 仅为兼容旧脚本保留；流程内核始终启用。plain 模式保留原有行式
输出（含 reasoning/diff），TUI 使用 ViewModel。

默认 shell 已接入 NLSay 流程层：`app::SayTaskExecutor` 用 `scripts/default_agent.nl`
驱动 agent/slot 流程，并把原 `FlowTaskExecutor` 注册为 `native` slot。默认脚本
只调用一次 `agent_task(prompt)`，所以工具循环、审批、diff 和 TUI/plain 输出与
之前一致；修改脚本即可改变外层流程。详见 `docs/SAY-RUNTIME.md`。

### Duel 模式

`--duel` 启动脚本化的多槽 / 4 agent 竞争开发机制：1 个 assistant + 3 个
developer，开发 agent 在独立 git worktree 中 yolo 执行。实现按完成顺序两两
配对互评：最先完成的两个互评，奇数个等待下一次完成。互评后**不再由 judge 选一个
赢家**，而是由 assistant 的 synthesis 上下文在一个干净的 synthesis worktree 中
同时读取 A、B 和当前主线，合并双方优点、修复双方和主线的弱点、删除坏内容，
生成一份新的综合实现。synthesis 提交后由 pre-verify 节点检查这棵**尚未提交到
主线**的精确树，明确 `VERDICT=KEEP` 后才 CAS 主线；随后再做一次合并后确认，
确认失败则回滚。clean-side 和 solo 也走同一个 synthesis 流程。

节点可以有角色/视角，但身份由上下文决定：同一个 developer 在 `work` 上下文是
功能开发者，在 `review` 上下文是校验者，在 `self` 上下文做自检，然后回到
`work`。节点角色只影响实现视角和 review lens，不会把某个节点变成“纯验证员”或
“另一个交付物”。所有启用的 developer 必须竞争**同一个用户可见交付物和同一套
验收标准**；文件布局和实现架构可以不同（除非任务明确要求特定文件）。plan 只给
各节点分配不同实现思路；requirements 不会把 plan 的角色分工/架构选择转成
per-agent 要求。默认视角是 Architect / Minimalist / Detailer；旧版
`dev3=verifier` 默认蓝图会在加载时迁移为 Detailer。

编排策略全部在 `scripts/duel/*.nl`：assistant 先 `project_bootstrap`（非 git
目录自动 `git init`，无 commit 时把现有文件提交为初始 commit，空目录用
`--allow-empty`），再按 blueprint 生成开发脚本、分配工作区。轮次没有固定上限，
只有连续若干批没有任何主线更新（`idle_limit`，默认 0：只由 `/stop` 结束；正数表示连续多少批无更新后停止）、
`--duel-max-rounds N`（0 = 无限）、`--duel-target-promotions N`（成功 CAS
次数达到 N 后停止，0 = 无限）或用户停止时才结束。`__tick__` 返回进度。
C++ 只暴露无策略的项目、工作区、槽位、上下文和字符串原语。

槽位可以全部指向同一个远端 llama-server/Strata 兼容服务：`--url HOST:PORT` +
`--duel-slots N` 会创建 N 个共享该端点的槽位（服务端负责并发上限，例如 5）。
`--duel-max-rounds` / `--duel-target-promotions` 用于可复现的集成测试；默认仍是无限迭代。

assistant 在 plan 之后把用户要求抽取成结构化 REQUIREMENTS（HARD/SOURCE/
FACTUAL/FORMAT/FORBIDDEN/ACCEPTANCE，带全局或节点 scope），保存在
`run_dir/requirements.json`。实现、互评、synthesis、verify 都引用对应的稳定
digest；synthesis 后的整棵树按全局+节点 requirements 做合规检查，HARD 失败不
合并并把意见反馈到下一轮。这样后续迭代不会被评审反馈带偏。

质量验证全部由 agent 上下文完成：互评、synthesis、pre/post verify 可以自行决定
读 diff、运行候选、跑测试/浏览器或调用其它工具，没有预置的“检查脚本”。
`compliance_check` 只接受精确的 `VERDICT=PASS`/`VERDICT=REJECT`，verify 只接受
精确的 `VERDICT=KEEP`/`VERDICT=ROLLBACK`；verify 必须确认新树在至少一个
具体维度上比上一代主线更好（新能力、修缺陷、更强校验、新测试通过、可测的性能/
可访问性提升），相等或纯改写不保留。`EVIDENCE=` 是提示词要求，但不会用
子串误判（例如 “无 HARD FAIL” 不会被当成 REJECT）。缺失或含糊按“保留主线/拒绝”
处理，失败则 `project_rollback` 退回上一提交并打 `ta/duel/rollback/<short>` 标签。

蓝图节点可以声明 `caps`（模型/工具/vision/上下文/网络等能力要求）；assistant
可用 `slot_add` 动态增加 local/network model slot，`slot_remove` 默认 drain
等待当前任务完成，`agent_remove` 删除节点对应 agent。N 个 agent 共享 M 个 slot
时由 SlotManager 排队，新增 slot 会唤醒等待者；脚本在下一次运行/下一批热
更新，运行中的调用不会被中断。

`developer.nl` 是非自定义节点脚本的来源，模板变化会通过 `blueprint.json` 中的
`template_hash` 自动重新生成对应脚本，不需要手工删除蓝图。

Duel 运行期间可以把任意**干净**的 worktree 切到 `ta/main` 作为主线视图：
finalize 成功后会把该 worktree 同步到新主线（`read-tree`，保留 untracked/
ignored 文件；新增路径冲突会拒绝并返回 `mainline_view_blocked`）。如果视图有
未提交的 tracked 修改，promote 返回 `mainline_view_dirty`；存在 index.lock/
未完成 merge、rebase 等操作时返回 `mainline_view_operation`。先 commit/stash、
完成或 abort 操作，或切回 `master`；视图刷新失败时主线仍然前进，但 promote 返回
`mainline_view_refresh_failed`（`after`/`tag` 有效），修复视图后再继续。只想只读查看时，`git switch --detach ta/main` 也始终安全。`project_synthesis_*` / `project_finalize` 的失败原因、本次只迭代 2 轮的定位与
恢复步骤见 [`docs/DUEL-ROUNDS.md`](docs/DUEL-ROUNDS.md)。

终端里按 **Ctrl+G** 打开本地网页蓝图控制台：展示 assistant / dev / mainline
节点与派发、两两互评、合并、同步边；节点卡片显示当前环节和输出摘要。点击节点
可编辑标题、角色、槽位、节点提示词和 NL 脚本，也可添加/删除节点。蓝图保存在
`run_dir/blueprint.json`，assistant 在下一批开始重新读取并 `agent_reload`，
因此改动在下一步生效。页面资源在 `web/blueprint.html`。

```bat
turbo-agent --duel --duel-repo D:\work\project ^
  --duel-mainline ta/main ^
  --duel-gate "cmake --build build" --duel-gate "ctest --test-dir build" ^
  --task "实现功能 X"

REM 5 个槽位共用一个远端 llama-server/Strata 端点，只跑 2 个 batch 做验证
turbo-agent --duel --duel-repo D:\work\mini ^
  --duel-slots 5 --duel-max-rounds 2 ^
  --url 192.168.1.10:9005 --model qwen4-35b-a3b ^
  --task "Create counter.html ..."
```

不带 `--task` 会进入 `duel>` 交互循环；`/status`、`/exit` 可用。

```bat
turbo-agent
turbo-agent --task "解释这个项目" --plain
turbo-agent --task "..." --plain --harness2
```

## 版本与自动更新

当前客户端版本见 `turbo-agent --version`（本包为 **0.6.0**）。版本号优先读取
`turbo-agent.exe` 同目录的 `VERSION` 文件首行，文件不存在或内容无效时使用编译时
内置版本。发布包会附带匹配的 `VERSION`；把它改成较低版本（例如 `0.6.0`）即可
反复测试 `ta update` / `/update`，无需重新编译，更新器会再用 release 中的版本
文件覆盖它。删除 `VERSION` 可回退到内置版本。更新器默认复用 Windows 的
Internet 代理设置；如果已设置 `HTTPS_PROXY` 环境变量，则优先使用该代理。

```bat
ta update          :: 下载并安装 GitHub 最新 release
```

运行中的客户端可输入 `/update`：停止本地服务器、退出客户端并启动更新器。
更新前显示当前/最新版本，下载时显示百分比；更新完成后以绿色显示新版本号，
不会自动重启。更新器按正在运行的 `turbo-agent.exe` 所在目录替换文件，并删除
临时下载/解压残留。GitHub release 资产格式为
`turbo-agent-<version>-win64.zip`，解压后直接包含客户端文件。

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
--flow NAME         兼容参数（single；流程内核始终启用）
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
--say-script F      NLSay agent flow script（默认 scripts/default_agent.nl）
--no-color          关闭 TUI 颜色
--verbose           输出原始 SSE
```

## REPL 命令

```text
/help /new /resume /compact /tokens /compressions /history
/save [path] /load [path] /model NAME /sys TEXT
/effort LEVEL /power [fast|daily|redblue|duel] /vision [on|off]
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
| screenshot | 全屏/窗口截图；命名窗口优先用 Windows Graphics Capture，可在后台或被其他窗口遮挡时抓取，附加给视觉模型，临时 PNG 删除 |
| view_image | 按路径或 URL 加载图片 |
| load_skill | 按需读取项目工作流技能 |
| todo_write | 更新任务计划 |
| todo_read | 读取任务计划 |

文件工具成功后显示带旧/新行号的 diff：删除行红色背景、新增行绿色背景，保留
3 行上下文，最多 120 行。视觉模型可配合 `--image`、`/image`、`@image:path`、
`view_image` 使用；服务端加载 mmproj 后 `/props` 返回 `vision=true`。

## 快速首回应

交互式会话的首条任务会先走一个短的结构化分流请求：

- 返回 JSON：`mode=answer|ack|wait|step`、`final`、`text`；
- `text` 字段在 JSON 仍在流式生成时就增量显示，不再等完整响应一次出现；
- `answer + final`：直接作为最终回答，不再发起正式任务；
- `ack/wait/step`：先给出简短状态，再执行正式工具循环；
- 深度思考由快速模型按语义判断：用户明确要求仔细/深入思考、逐步推理或完整分析时，
  快速模型返回 `wait`/`final=false`，只做确认，正式任务继续；
- 快速通道按语义判断是否需要正式执行：依赖未知当前状态、查询、修改、执行或验证时
  返回 `ack`，说明下一步；提示词不列工具清单，也不列领域白名单；
- 快速请求使用短提示词、无工具、`reasoning_effort=off`；
- 一次性 `--task` 默认不使用快速预览。

## TUI

- 独立输入框，支持多行输入、历史记录和斜线命令；
- 正文、思考、工具、成功/警告/错误分色；
- 思考内容可 `Ctrl+O` 展开/收起，并在最新输出下方保留一行空行；
- 多槽迭代模式下 `Ctrl+G` 打开网页蓝图控制台（节点、边、提示词/脚本编辑）；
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
| duel (`3槽迭代`) | 3 | 3×128K q4 KV + vision | 助理 + 3 开发按完成顺序两两互评；输入进入 Duel 流程 |

`/power` 切换模式，`/vision on|off` 覆盖识图开关，`/shutdown` 停止服务器。
选择 `3槽迭代` 后，输入框内容交给脚本化 Duel；默认项目是当前工作目录，
可以是空目录、非 git 目录或没有 commit 的仓库——assistant 在第一次输入时
自动 `git init`、创建初始 commit 和 `ta/main`。已有仓库的未提交改动不会被
迭代；需要先 commit（worktree 从 `HEAD` 创建）。自动初始化会拒绝驱动器根/
用户目录根、bare 仓库和超过 5000 个未跟踪文件的快照；子目录会成为嵌套仓库。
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

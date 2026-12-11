# Turbo-Agent 上下文 / 插槽架构

本文是框架级设计说明，目标是把「上下文」和「对话插槽」彻底解耦：
上下文可以完整保留、派生压缩、重新组织；插槽可以是本地 llama-server、
外部 API、独立进程或未来的其他执行方式。绑定关系由配置/调度层决定，
上下文文件本身不绑定任何插槽。

## 0. Agent Kernel

新的目标是让 UI 只做壳：发出用户意图，消费 `ViewModel`；agent 的轮转、分配、
过程事件和结果全部由内核契约描述。当前已落地第一层骨架：

```
┌──────────────────────────────────────────────┐
│ Shell / TUI（ViewModel 消费者）                │
├──────────────────────────────────────────────┤
│ presentation: TranscriptProjection / Policy   │
├──────────────────────────────────────────────┤
│ orchestration: FlowPlan / Engine / Router      │
├──────────────────────────────────────────────┤
│ runtime: Local / Process / Http endpoints     │
├──────────────────────────────────────────────┤
│ core: Task / Event / Result / EventBus        │
└──────────────────────────────────────────────┘
```

依赖方向：

- `core/` 只依赖 nlohmann/json；
- `presentation/` 只依赖 core；
- `orchestration/` 只依赖 core 接口；
- `runtime/` 把具体 `Agent` 适配成 `AgentEndpoint`；
- 只有 `app/`/`main.cpp` 负责组装。

xmake 中 `ta-core`、`ta-presentation`、`ta-orchestration` 是独立静态库，
`turbo-agent` 才链接全部，UI/HTTP/具体 Agent 不会进入内核库。

### 0.1 统一契约

```cpp
Task   { id, run_id, agent_id, role, prompt, workspace, context_id, input }
Event  { event_id, run_id, task_id, agent_id, role, seq, timestamp,
         kind, payload, tags }
Result { task_id, status, ok, summary, output, artifacts, diagnostics, metrics }
```

事件类型：`TaskAccepted`、`StateChanged`、`MessageDelta`、`ReasoningDelta`、
`ToolCall`、`ToolResult`、`ArtifactCreated`、`ApprovalRequested`、
`ApprovalResolved`、`Metric`、`Diagnostic`、`TaskFinished`。

payload 是语义 JSON，不含 ANSI/颜色/按钮文案。显示层通过
`TranscriptProjection` + `DisplayPolicy` 决定显示什么、怎么显示。

### 0.2 当前能力

- TUI 默认任务路径：`Agent -> core::Event -> TranscriptProjection -> ViewModel ->
  AgentUi`；plain flow 使用 `PlainViewModelView`。输入/命令/审批仍在 shell 层。
- `LocalAgentEndpoint` 包装现有 `Agent`；`ProcessAgentEndpoint` 支持独立 CLI
  agent（JSON task/result 文件）；`HttpAgentEndpoint` 支持远程 HTTP agent。
- 每个 `Agent` 持有独立 `tools::Context`（workspace/cancel/checkpoint），
  `agent-workspace-tests` 验证两个 Agent 在同进程并行写不同 workspace。
- `context::Store` 按 id 持有 `context::Manager`，`Agent(..., context::Manager*)`
  可绑定外部 context。
- `FlowPlan` / `FlowEngine` / `StepExecutor` / `AgentStepExecutor` / `Router` /
  `Scheduler`：支持依赖排序、步骤输出展开、能力匹配。
- `runtime::AgentSessions` / `SlotPool` / `TaskRunner` / `LocalSlot`：逻辑 Agent
  与执行 Slot 解耦；本地 Slot 按 `Task.workspace` 构造 Agent 并绑定外部 context；
  同一 Agent 串行，不同 Agent 可共享 Slot。
- `orchestration::TaskGroup`：通用 fan-out/join，不含轮次或评审语义。
- `workspace::GitRepo`：base/worktree/commit/diff/merge/abort/conflict/
  update-ref CAS/tag；`WorkspaceManager` 保留兼容入口。
- `persistence::RunStateStore`：原子 state、events.ndjson、artifact、run lock
  （含 stale-lock 回收）。
- `core::ToolPolicy` / `Task.output_schema` / `core::structured_output`：
  只读/写根、工具 schema 过滤、结构化输出校验。
- `app::FrameworkRuntime`：从 JSON 注册多 Agent/多 Slot 的组合根；普通单 Agent
  路径仍走原 `FlowTaskExecutor`。
- `src/say/`：内置 NLSay（C++20 静态库 `ta-say`）；`say::Runtime` 提供独立
  agent 脚本/环境上下文、slot manager、`agent_task`/`slot_run`/`emit` 绑定与
  文件热加载；`app::SayTaskExecutor` 将原 `FlowTaskExecutor` 作为 `native`
  slot 接入默认脚本，普通输出保持不变。详见 `docs/SAY-RUNTIME.md`。
- 构建目标：`ta-runtime`、`ta-workspace`、`ta-persistence`、`ta-say` 与既有
  `ta-core`/`ta-presentation`/`ta-orchestration` 分离；`arch-tests` 覆盖新层。
- 测试覆盖：core/flow/flow-engine/plain-view/tool-context/agent-workspace/
  process-endpoint/workspace/observability/http-agent/framework。

### 0.3 尚未完成

- ApprovalService/UserIntent 全面接管 TUI；`AgentUi` 仍保留旧 observer 代码，
  命令仍直接操作 `Agent`。
- 专用 `FanOutVerifyFlow` / 并发 DAG / Scheduler 接入 FlowEngine；当前 FlowEngine
  是顺序依赖执行。框架层已有 `TaskGroup`/`SlotPool`，功能层可在此之上实现。
- Duel 功能层（Spec/Review/Gate/Merge/DuelEngine）尚未实现；框架已提供
  `TaskRunner`、`GitRepo`、`ToolPolicy`、`OutputSchema`、`RunStateStore`。
- Process/HTTP agent 协议的 schema 版本、鉴权/TLS、NDJSON 流式事件。
- 多视图/审计 UI、配置驱动 FlowPlan、LLM triage、远程 agent 插件注册。
- context binding 尚未接到 CLI/app 组合根（`FrameworkRuntime` 已提供多 Agent
  组合根，普通 REPL 仍走单 Agent 路径）。

## 1. 分层

```
┌──────────────────────────────────────────────────────────────┐
│ UI 层：TUI / plain / web                                      │
│ 只消费统一事件：正文、思考、工具、状态、会话信息              │
└───────────────────────────────┬──────────────────────────────┘
                                │ AgentObserver
┌───────────────────────────────▼──────────────────────────────┐
│ Agent Runtime：任务循环、工具调用、审批、diff、预算            │
│ 不决定“用哪个上下文/哪个插槽”，只消费 ContextView + Slot      │
└───────────────┬───────────────────────────────┬──────────────┘
                │                               │
┌───────────────▼──────────────┐   ┌────────────▼──────────────┐
│ Context Store                │   │ Slot Layer                │
│ raw + derived compressions   │   │ local / API / process /   │
│ session persistence          │   │ other adapters            │
└──────────────────────────────┘   └────────────────────────────┘
```

关键点：

- **ContextView** 是“本次模型请求实际看到的 messages”，由 Context Store 按预算选择。
- **Slot** 是“谁来执行这次请求/任务”，可以是本地服务器、API 或子进程。
- Agent 只接收 `(ContextView, Slot)`；两者可以独立替换、组合、绑定。
- UI 只订阅事件，不感知上下文变体或插槽类型。

## 2. Context 数据模型

### 2.1 原始上下文（raw）

完整消息序列，永不因为压缩而删除。包括 user / assistant / tool / system
消息和 todo 状态。`/resume` 默认恢复的就是 raw。

### 2.2 派生压缩上下文（compression）

由 raw 计算得到的一份独立消息序列，保留在会话文件中：

```json
{
  "id": "cmp-20261206-073854-4765",
  "method": "summary",
  "max_tokens": 8192,
  "source_end": 12,
  "tokens": 286,
  "created": "2026-12-06T07:38:54",
  "history": [ ... ]
}
```

字段：

| 字段 | 含义 |
|---|---|
| `method` | 压缩方式枚举的序列化值，默认 `summary` |
| `max_tokens` | 该压缩上下文允许的最大长度上限（token） |
| `source_end` | 生成时覆盖到的 raw 历史下标；之后新增的 raw 消息会追加到 view 尾部 |
| `tokens` | 该压缩消息序列的估算 token |
| `history` | 压缩后的消息序列（summary + 保留的最近消息） |

压缩方式枚举（`src/context.h`）：

```cpp
enum class CompressionKind {
    Summary,    // LLM 摘要 + 最近消息（当前默认）
    Window,     // 确定性滑动窗口
    Structured, // 按任务/决策/工具结果重新组织
    Custom,     // 未来插件/插槽提供的扩展
};
```

未知的 `method` 加载为 `Custom`，同时保留原始字符串，便于向后兼容。

### 2.3 ContextView 选择算法

```text
view(extra_system_and_todo, budget):
    raw_tokens = estimate(raw + extra)
    if budget <= 0 or raw_tokens <= budget:
        return source_pruned(raw)       # 原始消息优先；已完成任务的大段来源读取仅保留引用
    for compression in compressions (newest first):
        messages = compression.history + raw[compression.source_end ..]
        if estimate(messages + extra) <= budget:
            return messages             # 使用派生上下文 + 新消息
    return raw with fitted=false        # 需要 Agent 创建新压缩
```

这满足：

- `/resume` 恢复完整 raw；
- 只有接近/超过当前预算才使用压缩；
- raw 和所有 compression 同时存在；
- 具体哪一份被使用由 budget 和绑定策略决定。
- `source_pruned` 只影响模型视图：任务已回答且出现后续用户输入时，大段网页/文件读取
  结果可替换为可重读的来源引用；raw 永不修改，当前任务仍看到完整工具结果。

### 2.4 会话文件 v2

```json
{
  "version": 2,
  "id": "...",
  "title": "...",
  "created": "...",
  "updated": "...",
  "tokens": 1124,
  "todos": [],
  "history": [ ... raw ... ],
  "compressions": [ ... ]
}
```

v1 的 `{todos,history}` 仍可加载；v2 增加 `compressions`，raw 不变。

## 3. 生命周期流程

### `/new`

```text
UI /new [title]
  → ContextStore.begin_session(title)
      → 若当前 raw 非空：save 当前会话（raw + compressions）
      → 新建 id/title/path，清空 raw/todos/compressions
  → Agent 重置 fast/图片/统计
  → TUI 清屏
```

### `/resume`

```text
UI /resume
  → 列出 session metadata（raw 消息数、raw token、标题、更新时间）
UI /resume 1|ID|标题片段
  → 先解析为具体文件（防止保存当前会话后序号漂移）
  → 保存当前会话
  → 加载目标：raw + 全部 compressions
  → 选择 view：raw 放得下就用 raw，否则用压缩
```

### 一次任务

```text
task text
  → 可选快速预览（轻量近期上下文；最终答案入史，临时预览不入史）
  → 选择 slot/binding（当前：本地服务器；未来：API/process）
  → ContextStore.view(budget=slot.context_limit / agent budget)
  → Agent.run_task(view, slot)
      → 工具循环 / API 请求 / 进程调用
      → 新消息只追加到 raw
  → 保存 raw + 新产生的 compressions
  → 统一 observer 事件到 UI
```

### 压缩触发

```text
before each model request:
  view = ContextStore.view(extra, budget)
  if view.fitted: use it
  else:
    plan = plan_compaction(raw, keep_recent)
    summary = summarize(plan.transcript)  # 当前只实现 Summary
    add_compression(kind=Summary,
                    max_tokens=compression_limit,
                    source_end=len(raw),
                    history=summary + raw[cut..])
    raw remains unchanged
```

注意：Agent 的 `compact()` 不再删除 raw；它只追加一份 compression。

## 4. Slot 模型

`src/core/contract.h` 定义当前的 `AgentEndpoint` 运行时契约；`src/slot.h` 保留为
旧插槽/绑定数据模型，尚未接入调度器。

| 类型 | 说明 | 执行方式 |
|---|---|---|
| `LocalServer` | 本机 llama-server，当前最多 2 个逻辑槽 | 本机 HTTP，Agent 工具循环 |
| `Api` | 外部 OpenAI / Anthropic 兼容接口 | 本项目发起网络请求，Agent 工具循环 |
| `Process` | `agy -p` 等本地第三方进程 | 系统写输入/读输出，进程独立完成任务，统一展示 |
| `Other` | 预留（MCP、远端沙箱、专用适配器） | 由插件实现 Adapter |

### 4.1 LocalServer

- 一个 llama-server 通过 `--parallel 2` 暴露两个逻辑槽；
- 当前 `/power` 的 `双路` 就是这种模式；
- 两个槽共享同一模型和 KV 池，`/slots` 的 `is_processing` 可用于调度和提示抑制；
- 本地槽不直接绑定某个 context；每次请求选择一份 ContextView。

### 4.2 API Slot

配置字段：

```text
id, kind=api, protocol=openai|anthropic
base_url, api_key, model
context_limit, max_output_tokens, priority
```

要点：

- 协议适配沿用现有 `ApiClient` 的 OpenAI / Anthropic 两种格式；
- API 模式下由本项目完成完整任务流程（工具调用、审批、diff、上下文压缩），
  网络连接、重试、代理、key 都由本项目负责；
- `context_limit` 是该插槽的预算来源，Context Store 据此选择 raw/compression；
- API key 只从配置读取，不写日志，不进 session 文件。

### 4.3 Process Slot

典型配置：

```json
{
  "id": "agy-local",
  "kind": "process",
  "command": "agy",
  "args": ["-p", "{prompt}"],
  "input": "stdin_json",
  "output": "stdout_json",
  "timeout_sec": 900,
  "context_limit": 128000
}
```

系统与进程的输入/输出契约（建议）：

输入（stdin JSON 或临时文件）：

```json
{
  "version": 1,
  "task": "用户任务原文",
  "cwd": "D:\\work\\project",
  "context_id": "20261206-...",
  "messages": [ ... ContextView ... ],
  "budget": 128000
}
```

输出（stdout JSON 或结果文件）：

```json
{
  "version": 1,
  "status": "ok",
  "answer": "最终答复",
  "usage": {"prompt_tokens": 1234, "completion_tokens": 567}
}
```

进程适配器负责：

1. 构造输入 envelope；
2. 启动子进程，设置工作目录和超时；
3. 捕获 stdout/stderr（stderr 作为 notice/诊断，不进入最终答案）；
4. 解析结果，映射为统一 `Result` / observer 事件；
5. 失败、超时、非法 JSON 时给出可读错误，不污染 raw 会话。

进程模式是“独立完成完整任务”，不要求支持工具调用；如果进程需要工具，
由进程自己处理。Turbo-Agent 只负责输入、输出、展示和会话持久化。

### 4.4 Other

预留给未来外部模式；通过实现同一个 `Adapter` 接口接入。不在本期实现。

## 5. 绑定与调度

上下文和插槽分离，配置示例：

```json
{
  "slots": [
    {"id": "local-0", "kind": "local", "context_limit": 131072},
    {"id": "local-1", "kind": "local", "context_limit": 131072},
    {"id": "api-openai", "kind": "api", "protocol": "openai",
     "base_url": "https://api.example.com/v1", "api_key": "...",
     "model": "my-model", "context_limit": 200000},
    {"id": "agy", "kind": "process", "command": "agy",
     "args": ["-p", "{prompt}"], "context_limit": 128000}
  ],
  "bindings": [
    {"slot": "local-0", "context": "current", "compression": "auto"},
    {"slot": "agy", "context": "current", "compression": "auto"}
  ]
}
```

调度策略（建议顺序）：

1. 过滤 `enabled=false`、不健康、超时的槽；
2. 根据任务所需能力（工具/视觉/上下文长度）过滤；
3. 按 `priority`、当前负载、预算选择；
4. `compression=auto` 时由 ContextView 按该槽 `context_limit` 选择 raw 或压缩；
5. 指定 `compression_id` 时强制使用该派生上下文；
6. 执行结果和新增消息统一写回 raw context，不写回 compression。

## 6. 当前实现与后续

### 已实现

- Agent Kernel：core 契约/EventBus/EndpointRegistry、Local/Process/HTTP endpoint、
  SingleAgentFlow、FlowPlan/FlowEngine/StepExecutor/Router/Scheduler。
- 执行隔离：每个 Agent 的 `tools::Context` 独立持有 workspace/cancel/checkpoint。
- UI：`TranscriptProjection`/`DisplayPolicy`/`PlainViewModelView`；TUI 默认走 ViewModel。
- Context：`context::Store` + Agent 外部 context 构造。
- Workspace：`workspace::WorkspaceManager` git worktree 生命周期。
- 审计：`EventLog` NDJSON、`ArtifactStore` 内容引用。
- 原有 context/session、压缩、审批、TUI、服务器模式保持。

### 下一步

1. ApprovalService + UserIntent：把 `AgentUi` 的旧 observer/命令代码移出 shell；
2. `FanOutVerifyFlow`（N worker → verifier → merge）并接入 Scheduler/worktree；
3. 配置驱动 FlowPlan、LLM triage、远程 agent 协议 schema/鉴权；
4. 多视图/审计 UI、事件日志接入任务生命周期；
5. context binding 接入 CLI/app（task/session 显式绑定）。

## 7. 设计约束

- 原始上下文是唯一事实来源；压缩是派生数据，不覆盖 raw。
- 压缩必须记录方式和长度上限；新增方式时扩展枚举和适配器，不改变会话格式。
- 预算按“槽的 context_limit / Agent budget”计算，而不是全局固定值。
- 外部 API key 只存在配置/进程环境，不进 session、不进日志、不进 UI 事件。
- 进程槽的命令执行需要审批和超时；默认不自动信任任意命令。
- 当前本地槽上限为 2；外部槽数量由配置和资源决定，调度器负责并发上限。

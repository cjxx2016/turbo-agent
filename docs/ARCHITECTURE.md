# Turbo-Agent 上下文 / 插槽架构

本文是框架级设计说明，目标是把「上下文」和「对话插槽」彻底解耦：
上下文可以完整保留、派生压缩、重新组织；插槽可以是本地 llama-server、
外部 API、独立进程或未来的其他执行方式。绑定关系由配置/调度层决定，
上下文文件本身不绑定任何插槽。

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

`src/slot.h` 定义了框架契约。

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

- `context::Manager` 独立模块：raw history、todos、compressions、token 估算、
  session 持久化、view 选择、Summary 压缩。
- `/new`、`/resume`、自动保存、会话列表、标题、`/status` 会话/上下文信息。
- raw 保留，压缩上下文带 `method/max_tokens/source_end/tokens`。
- 本地 llama-server 的 1/2 槽模式（低占用/日常/双路）和 `/slots` 活动检测。
- `src/slot.h` 的框架契约。

### 下一步（按优先级）

1. `SlotConfig` 加载（本地/server/slots.json 或独立配置），`/slots` 查看；
2. API Adapter：给 `ApiClient` 增加 base_url/key/model/context_limit，复用
   Agent 工具循环；
3. Process Adapter：stdin/stdout JSON envelope、超时、stderr 映射、统一展示；
4. Scheduler + Binding：按任务能力/预算/负载选择槽和 ContextView；
5. `/bind` / `/unbind`，以及指定 compression 的调试命令；
6. 第三种外部 Adapter 接口的插件注册。

## 7. 设计约束

- 原始上下文是唯一事实来源；压缩是派生数据，不覆盖 raw。
- 压缩必须记录方式和长度上限；新增方式时扩展枚举和适配器，不改变会话格式。
- 预算按“槽的 context_limit / Agent budget”计算，而不是全局固定值。
- 外部 API key 只存在配置/进程环境，不进 session、不进日志、不进 UI 事件。
- 进程槽的命令执行需要审批和超时；默认不自动信任任意命令。
- 当前本地槽上限为 2；外部槽数量由配置和资源决定，调度器负责并发上限。

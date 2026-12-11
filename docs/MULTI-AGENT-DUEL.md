# 多 Agent 能力：框架支持改造评估

## 0. 当前实现状态

> 2026-12 更新：脚本层已落地。`scripts/duel/assistant.nl` + `developer.nl`
> 通过 `SayDuelRuntime` 实现 3 槽 / 4 agent、空项目 bootstrap、独立上下文、
> 互评/选优/合并/同步；C++ 只保留无策略的项目与槽位原语。详见
> `docs/SAY-RUNTIME.md`。下面的 F1–F10 是更底层通用框架的改造记录。

本次框架支持改造已落地，功能层（Spec/Review/DuelEngine/UI）仍未实现。

已落地代码：

| 能力 | 代码 | 测试 |
|---|---|---|
| 逻辑 Agent + 上下文 | `src/runtime/agent_session.*` | `framework-tests` |
| Slot 容量/租约/亲和/能力过滤 | `src/runtime/slot_pool.*` | `framework-tests` |
| TaskRunner + 每 Agent 串行 | `src/runtime/pool_task_runner.*` | `framework-tests` |
| 本地 Slot 按 Task.workspace 构造 Agent | `src/runtime/local_slot.*` | `framework-tests`（mock 模型） |
| 并行 fan-out/join | `src/orchestration/task_group.*` | `framework-tests` |
| Git worktree/commit/diff/merge/CAS/tag | `src/workspace/git_repo.*` | `framework-tests`（临时 repo） |
| 工具策略 / 只读根 / 审批 | `src/core/contract.h`、`src/tools.*`、`src/agent_tools.cpp`、`src/agent_util.cpp` | `framework-tests` |
| 结构化输出校验 | `src/core/structured_output.*` | `framework-tests` |
| Run state / journal / lock / stale lock | `src/persistence/run_state_store.*` | `framework-tests` |
| 多 Agent/多 Slot 组合根 + JSON 配置 | `src/app/framework_runtime.*` | `framework-tests` |
| 事件 slot 身份 | `src/core/contract.h`、`src/presentation/event_json.cpp`、`src/runtime/legacy_observer_adapter.cpp` | 现有 event/projection tests |

构建边界：新增 `ta-runtime`、`ta-workspace`、`ta-persistence` 静态库；`arch-tests` 覆盖新层。

验证命令：

```bat
xmake build -y turbo-agent
xmake build -y framework-tests
xmake build -y arch-tests
build\windows\x64\release\framework-tests.exe
build\windows\x64\release\arch-tests.exe
```

## 0. 范围

本次不是实现多 Agent 互评、选优、合并、收敛这些功能，而是把 turbo-agent 改造成**能承载这些功能的框架**。

框架支持 = 运行时 seam + 通用能力 + 扩展点。

功能实现（不在本次） = Spec/Review/Gate/Merge 的具体 schema、DuelEngine 状态机、pairing/convergence 策略、`/duel` UI、评审质量调优。

判断标准只有一个：**后续功能实现能否只写新模块，不再改 core/runtime/git/tool 基础层。**

## 1. 当前框架缺口

| # | 缺口 | 代码证据 | 缺失的框架能力 |
|---|---|---|---|
| 1 | Agent / Slot / Context / Workspace 绑死 | `LocalAgentEndpoint` 持有一个 `Agent`，busy 即拒绝；`Agent` 构造时固定 workspace（`src/runtime/local_agent_endpoint.cpp:140-159`，`src/agent.cpp:23-37`） | 无法让同一个 Agent 换 workspace/context；无法让多个 Agent 共享 slot |
| 2 | `Task.workspace` / `Task.context_id` 未落地 | `LocalAgentEndpoint::start` 只执行 `agent_->run_task(actual.prompt)`（`src/runtime/local_agent_endpoint.cpp:184-200`） | Task 只是提示词载体，不是完整执行描述 |
| 3 | 编排是顺序、阻塞、失败即中止 | `FlowEngine::run` 逐个执行；`SingleAgentFlow` 在 `future.get()` 阻塞（`src/orchestration/flow_engine.cpp:15-53`，`src/orchestration/single_agent_flow.cpp:42-69`） | 没有并行 fan-out / join / cancel / timeout 的通用执行原语 |
| 4 | Scheduler 只是能力选择，未接入执行 | `CapabilityScheduler::choose` 只返回 endpoint id；`AgentStepExecutor` 不调用 Scheduler（`src/orchestration/scheduler.h:24-46`，`src/orchestration/agent_step_executor.cpp:26-47`） | 没有 slot 容量、租约、队列、亲和性 |
| 5 | Git 只有 worktree create/remove | `WorkspaceManager` 固定 `ta/<id>`，基于 repo HEAD（`src/workspace/workspace_manager.cpp:21-72`） | 没有 base ref、commit、diff、merge、abort、update-ref、tag、conflict |
| 6 | 没有工具/审批策略 | `AgentConfig.tools_enabled` 只是 bool；`build_tools_schema(bool include_vision)` 不区分读写；审批是单路同步 | 无法做“评审只读、实现只写自己 worktree” |
| 7 | 没有结构化输出契约 | `Agent::chat` 不发送 response format；`Result.output` 是任意 JSON，没有 schema 校验 | 功能层无法可靠要求 Spec/Review JSON |
| 8 | 没有通用 run 状态/恢复 | 只有 stage 级 `EventLog`；无 run state、lock、resume | 长任务无法暂停/恢复/幂等 |
| 9 | 组合根只有一个 local endpoint | `FlowTaskExecutor` 固定创建一个 `"local"` endpoint（`src/app/task_executor.cpp:22-32`） | 无法注册多个 Agent/Slot，无法做 N:M 映射 |
| 10 | Process/HTTP slot 的 workspace/caps 语义不清 | Process/HTTP endpoint 的 workspace 由 config 固定，未声明是否支持调用方 git 分支 | 无法判断一个 slot 能否承担候选实现 |
| 11 | 多 Agent 事件有 lane，但 UI 消费是单路 | `ViewModel::AgentLane` 已存在；`AgentUi::render_view_model` 把所有 lane 写进同一条 transcript（`src/ui/agent_ui.cpp:610+`） | 事件身份可用，但缺少“框架级”的多 lane 消费边界；功能层需要自己的 view |
| 12 | 缺依赖方向保护 | 现有 `arch-tests` 只覆盖 core/presentation/orchestration | 新 runtime/git 能力可能反向依赖 Agent/UI |

## 2. 框架支持改造项

一次性交付以下改动；它们是能力层，不是功能层。

### F1. 运行时 seam

新增：

- `AgentSession`：agent_id、`context::Manager*`、AgentProfile、每 Agent 串行 mutex。
- `Slot`：执行一个 `AgentTask`；`SlotInfo` 带 capacity/caps/workspace_mode。
- `SlotPool`：容量、租约、排队、软/硬亲和、健康检查。
- `TaskRunner`：`Result run(const AgentTask&)` + 异步 submit + cancel + timeout。
- `LocalSlot`：每个任务按 `task.workspace` 构造 `Agent`，绑定 `session.context`；任务结束销毁 Agent，context 保留。
- `ProcessSlot` / `HttpSlot`：复用现有 endpoint，声明 `workspace_mode=slot_owned` 和 `caps.git=false`。

扩展点：功能层可以“N 个 Agent 在 M 个 Slot 上跑任务”，不需要知道 Agent 内部。

### F2. Task / Result / Event 契约补齐

- `Task` 增加：`slot_id`、`workspace`（已有）、`context_id`（已有）、`tool_policy`、`output_schema`、`timeout_ms`、`budget`、`tags`。
- `Result` 增加：`slot_id`、`workspace`、`branch`、`head_commit`、`structured_output`、`artifacts`。
- `Event` 保证携带逻辑 `agent_id`、`slot_id`（payload/tags）、`task_id`、`run_id`；不新增功能专用 EventKind。
- `TaskRunner` 负责把 workspace/context/tool policy/output schema 传给 slot。

扩展点：功能层可以在 Task 里带 Spec/Review prompt 和 JSON schema，框架不需要知道它们的含义。

### F3. 通用并行执行

新增 `TaskGroup` / `ParallelExecutor`：

- 提交 N 个 `AgentTask`；
- 等待全部完成或任一失败；
- 每任务独立结果、超时、取消；
- 事件按 task/agent 路由；
- 不包含轮次、评审、收敛语义。

扩展点：功能层用它实现“N 个实现并行”“N 个评审并行”，再在上层做 barrier 和状态机。

### F4. Git 基础设施

新增 `GitRepo`：

- `resolve_ref` / `head` / `is_ancestor`；
- `worktree_add(base, branch, path)` / `worktree_add_detached(base, path)` / `worktree_remove`；
- `commit_all(worktree, message)`；
- `diff(base, head)` / `diff_stat` / `name_status`；
- `merge(worktree, commit)` / `merge_abort` / `conflicts`；
- `update_ref_cas(ref, new_commit, old_commit)`；
- `tag(name, commit)`；
- `worktree_list` / `is_clean`。

`WorkspaceManager` 改为薄封装或委托 `GitRepo`；现有 workspace 测试保留。

扩展点：功能层决定分支拓扑和合并策略；框架只提供可靠操作。

### F5. 工具/审批策略

新增 `ToolPolicy`：

```cpp
struct ToolPolicy {
    bool allow_write = true;
    bool allow_run = true;
    bool allow_web = true;
    bool allow_git_write = true;
    std::vector<std::string> read_roots;
    std::vector<std::string> write_roots;
};
```

改造：

- `build_tools_schema(policy, vision)` 按策略过滤工具；
- `tools::Context` 增加 read/write roots，路径解析时校验；
- `Agent` 的审批 handler 可按 Task 传入，支持 `run_scoped`（根内自动允许，根外拒绝）；
- 评审任务：`allow_write=false`、`allow_run=false`、`allow_git_write=false`，read_roots 包含 peer worktree。

扩展点：功能层可以直接表达“评审只读”“实现只写自己的候选 worktree”。

### F6. 结构化输出

- `Task.output_schema`：JSON schema 文本/对象。
- `AgentConfig` 增加 `response_format` / `system_prompt_append`。
- `Agent::chat` 可选发送 `response_format`（服务端支持时）；不支持时仍用 prompt 降级。
- `TaskRunner` 在任务结束后解析并校验 `Result.output`；校验失败返回结构化错误，功能层决定重试。
- 不在框架里定义 Spec/Review 的具体 schema。

扩展点：功能层定义自己的 JSON schema；框架只负责传输、解析、校验、错误返回。

### F7. 持久化 / 审计 seam

- `RunStateStore` 接口：`load/save/append_event/lock/artifact_dir`。
- 文件实现：原子 `state.json`、`events.ndjson`、`artifacts/`、`run.lock`；提供 stale-lock 检测。
- `ArtifactStore` 复用；增加按 run 的 artifact 根。
- 不定义 RunState 的业务字段；只提供泛型 JSON 存取和锁。

扩展点：功能层定义 RunState schema，框架负责落盘/恢复/审计。

### F8. 组合根与多端点

- `AgentRegistry` / `SlotRegistry`：注册多个 AgentSession / Slot。
- `FlowTaskExecutor` 改为可注入 `TaskRunner`；默认仍构造原 single-agent 路径，保持兼容。
- `main.cpp` 增加 `--runtime-config`（可选），从 JSON 注册多个 slot/agent；不实现 `/duel` 命令。
- Process/HTTP slot 增加 `workspace_mode`、`caps.git` 字段。

扩展点：功能层的 DuelService 直接使用 registry/slot pool，不再改 main 的单 Agent 假设。

### F9. 多 Agent 事件身份

- `TranscriptProjection` 已按 `agent_id` 分 lane；保持。
- 确保 `Event` 的 `agent_id` 是逻辑 Agent，不是 slot id；`slot_id` 单独携带。
- 增加 `TaskId`/`SlotId` 到 lane 的可选字段；不改 `AgentUi` 的单 Agent 渲染。
- 功能层可写自己的 RunView；框架只保证事件不丢身份。

### F10. 构建与依赖保护

- 新静态库：`ta-runtime`（slot/agent session）、`ta-workspace`（GitRepo）、`ta-persistence`（RunStateStore）。
- `ta-orchestration` 只依赖 core + ports；不得 include agent/runtime/git/ui。
- 扩展 `arch-tests` 覆盖新层。
- 新增测试 target：runtime/slot、task-group、git-repo、tool-policy、output-schema、run-store、composition。

## 3. 明确不在本次

以下都是功能层，框架只需提供扩展点，不在本次实现：

- Spec/Review/Gate/Merge 的具体 JSON schema 和 prompt；
- DuelEngine 状态机、pairing、pair decision、convergence；
- 主线比较、候选选优、合并策略；
- `/duel` 命令、RunView、多视图 UI；
- 真实模型评审质量调优、多轮收敛验证；
- 隐藏测试、研究简报、评审审计；
- 自动 push、删除历史、改写用户工作区。

## 4. 一次性任务评估

### 4.1 规模

| 层 | 改动 | 规模量级 |
|---|---|---|
| core | Task/Result/Event 扩展；ToolPolicy/OutputSchema 类型 | 300–500 行 |
| runtime | AgentSession / Slot / SlotPool / TaskRunner / LocalSlot / ProcessSlot / HttpSlot | 1000–1500 行 |
| orchestration | TaskGroup / ParallelExecutor；registry 接线 | 400–600 行 |
| workspace | GitRepo + WorkspaceManager 委托 | 800–1000 行 |
| tooling | 工具 schema 过滤、read/write roots、审批策略 | 500–700 行 |
| persistence | RunStateStore 文件实现、lock、artifact 根 | 400–600 行 |
| app | 多端点组合根、runtime config | 300–500 行 |
| tests | runtime/task-group/git/tool-policy/schema/store/composition | 1500–2500 行 |
| build/docs | xmake、arch-tests、文档 | 200 行 |

合计约 **5–7k 行新增/改动（含测试）**，12–18 个新文件，10–15 个现有文件改动。

### 4.2 单次验收

1. **现有测试全过**：flow/flow-engine/agent-workspace/workspace/arch/core 等原路径不变。
2. **Agent/Slot 分离**：两个 AgentSession 各自 context/workspace，在 2 个 slot 上并行跑；`Task.workspace`/`context_id` 生效；同一 Agent 不并发。
3. **N:M 调度**：10 agents / 3 slots 最大并发 ≤3；3 agents / 1 slot 排队完成。
4. **TaskGroup**：N 个任务 fan-out/join；单任务失败/超时/取消不拖垮其他任务。
5. **GitRepo**：临时 repo 上完成 base/worktree/commit/diff/merge/abort/update-ref/tag/conflict；CAS 失败可测。
6. **ToolPolicy**：评审任务 schema 不含 write/run/git 写；写 peer worktree 被拒绝；实现任务只能写自己的根。
7. **OutputSchema**：合法/非法 JSON 都被正确解析/拒绝，错误可返回给调用方。
8. **RunStateStore**：原子保存、锁、stale-lock、artifact 读取；进程重启后可 load。
9. **组合根**：注册多个 local/process/http slot，能力过滤正确；普通单 Agent 路径不受影响。
10. **依赖方向**：arch-tests 确认 orchestration/core 不依赖 Agent/runtime/git/UI。

### 4.3 主要风险

| 风险 | 影响 | 处理 |
|---|---|---|
| 改 Agent/LocalAgentEndpoint 回归普通单 Agent 路径 | 高 | 保留原 `SingleAgentFlow` 路径；新增 slot 适配层；原测试必须全过 |
| 工具 schema/路径策略改动面大 | 高 | ToolPolicy 默认全开；逐步替换调用点；review 只读用独立测试验证 |
| Windows git 事务/路径/冲突 | 高 | GitRepo 用 argv 调 git；临时 repo 集成测试；长路径检查 |
| Agent 构造/context 生命周期 | 中 | AgentSession 持 context；每任务构造 Agent；同 Agent 串行 |
| 事件并发/lane 身份 | 中 | EventBus 已线程安全；事件补 slot_id；不做 UI 多视图 |
| 范围蔓延到功能层 | 中 | 本次只交付 F1–F10；Spec/Review/DuelEngine 不在验收内 |

### 4.4 结论

**作为一次性框架支持改造：可行，风险中高，但不是完整功能实现。**

交付后，功能层应当能够只新增 `duel/` 模块（Spec/Review/DuelEngine/UI），使用现有 `TaskRunner`、`SlotPool`、`GitRepo`、`ToolPolicy`、`OutputSchema`、`RunStateStore`，**不再修改 core/runtime/git/tool 基础层**。

如果功能实现仍需要回头改这些基础层，说明本次框架改造没有达标；这是本次任务的验收核心。

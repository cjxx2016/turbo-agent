# Say Runtime（NLSay 流程层）

## 定位

`src/say/` 把 NLSay 脚本系统内置到 turbo-agent：

- **Agent** = 一个独立 `NL::Script` + 一个独立 `NL::BasicEnvironment` 上下文树。
- **Slot** = 真实可执行的 AI 接口。当前内置 `native` slot；`SlotManager` 支持按 id/可用性获取。
- **Flow** = 脚本人写的 `start()`，通过宿主绑定调用 slot、读写上下文、发事件。
- 脚本可实时修改：每次运行前按文件 mtime 检查并热加载（挂起脚本拒绝重载）。

## 当前接入方式

`app::SayTaskExecutor` 包住原来的 `FlowTaskExecutor`：

```text
Shell -> SayTaskExecutor -> NLSay default_agent.nl
                              -> agent_task(prompt)  [host binding]
                              -> native slot -> FlowTaskExecutor
                              -> Agent loop / tools / TUI / plain observer
```

默认脚本（`scripts/default_agent.nl`）：

```text
start(prompt)
    let result = agent_task(prompt)
    return result
end
```

因此：
- 普通任务的模型请求、工具循环、审批、diff、TUI/Plain 输出仍由原 `FlowTaskExecutor` 完成，**外部表现不变**。
- Agent/slot/上下文/流程由 Say 层持有；修改脚本即可改变外层流程。
- 若脚本文件缺失或加载失败，`SayTaskExecutor` 自动退化为直接调用原执行器。

## 脚本绑定

| 绑定 | 作用 |
|---|---|
| `agent_task(prompt)` | 在 agent 的 preferred slot（未设则任意可用 slot）上执行任务 |
| `slot_acquire(priority)` | 显式获取并持有 slot，返回 slot id；高优先级会标记低优先级租约待回收 |
| `slot_run(slot_id, prompt)` | 在已持有的 slot 上执行；未持有时自动获取/释放 |
| `slot_valid(slot_id)` | 当前租约是否仍有效（高优先级申请后可能为 false） |
| `slot_release(slot_id)` | 显式释放租约 |
| `slot_run(prompt)` | 在任意可用 slot 上自动获取/释放执行 |
| `slot_list()` | 返回 slot id 数组 |
| `agent_create(id, source[, preferred_slot[, caps]])` | 从脚本动态创建一个 agent 及其独立上下文；preferred_slot 是亲和提示，忙时可改用其他空闲槽（agent:slot 不要求 1:1）；caps 是该 agent 的能力要求 |
| `agent_set_caps(id, caps)` | 设置 agent 的 slot 能力要求（与 slot caps 匹配） |
| `agent_list()` / `agent_has(id)` | agent 管理 |
| `agent_reload(id, source)` | 替换运行中以外的 agent 脚本（下一次输入生效） |
| `agent_remove(id[, drain])` | 删除 agent；drain=1 等待运行中的任务结束，默认 1 |
| `slot_acquire(priority[, required_caps])` | 获取满足 required_caps 的 slot；没有匹配时排队，新增 slot 后唤醒 |
| `slot_remove(id[, drain])` | 动态移除 slot；drain=1 先等待当前 owner 完成，默认 1 |
| `slot_status()` | 返回 slot 的 id/kind/owner/context/busy/priority/caps |
| `call_agent(agent_id, prompt)` | 同步调用另一个 agent 脚本（递归自调用会拒绝） |
| `call_agent_safe(agent_id, prompt)` | 同 `call_agent`，但返回 `{ok, text, error}`，失败不终止调用者 |
| `task_start(ids, prompts)` | 启动 N 个 agent 任务并立即返回 token，不等待完成 |
| `task_next(token)` | 阻塞到下一个任务完成，返回 `{done, agent, ok, text, error}`；按完成顺序 |
| `task_release(token)` | 等待剩余任务并释放批次、清理并发标记 |
| `task_run(ids, prompts)` / `parallel_agents` | 同步便利接口：启动并等待全部完成，返回完成顺序数组 |
| `emit(type, payload)` | 向宿主事件 sink 发 JSON 事件 |
| `log(text)` | 发日志事件 |
| `cancelled()` | 当前 runtime 是否被取消 |
| `sleep_ms(ms)` | 脚本等待（用于轮询/触发式流程） |
| `context_create/switch/list/current/delete` | agent 的命名上下文；`slot_run` 会把当前上下文名传给 slot |
| `env_*` | NLSay 内建环境树/属性操作 |

`host_call(name, ...)` 是固定宿主接口的入口。Duel 只注册无策略原语，所有“何时/对谁/如何”决策都在 NL：

| host | 作用 |
|---|---|
| `project_bootstrap()` | 幂等：非仓库则 `git init`；无 HEAD 则提交现有文件（空目录用 `--allow-empty`）；确保 mainline；忽略 `.turbo-agent/` |
| `workspace_alloc(agent[, branch[, base]])` | 为 agent 分配/复用 git worktree，返回 `{path, branch}` |
| `workspace_path/ list()` | 查询已分配工作区 |
| `project_diff(agent)` | `git add -A` 后返回候选相对 mainline 的 diff |
| `project_synthesis_prepare()` | 从当前主线 reset 一个干净的 synthesis worktree，返回 `{before, path}`；assistant 的 `synthesize` context 在这里编辑 |
| `project_synthesis_commit(before, round)` | 接受未提交编辑或 agent 自己提交的 commit，跑可选 gate；返回 `{commit, reason}`，**不移动 mainline** |
| `project_finalize(before, commit, round, agent)` | view 复查 → mainline CAS → tag → 视图刷新；返回 `{after, tag, reason}` |
| `workspace_sync(agent)` / `workspace_reset(agent)` | 把 mainline 合入候选；冲突时返回 `{ok:false, conflict:true}`，reset 为硬重置+clean |
| `project_status()` | mainline、head、workspaces 状态 |
| `script_source(name)` | 读取脚本目录内的模板（供 assistant 生成 agent 脚本） |
| `str_replace/contains/find/substr/len/find_any/after_last/token_after_last` | 脚本侧字符串工具；`token_after_last` 用于精确解析 `WINNER=`/`VERDICT=`/`SYNTHESIS=` |
| `idle_limit()` / `max_rounds()` | service 配置的批次无更新上限 / 总批次上限；0=无限（默认） |
| `requirements_reset(task)` | 开始一个新任务的 requirement 集合 |
| `requirements_import(json_text)` | 解析并保存结构化 requirement；返回 `{count,error}`（可用字段访问） |
| `requirements_list/for/digest/digest_all/count` | 查询全部/某 agent 的 requirement 及稳定 digest |
| `blueprint_add/update/remove` | assistant 动态增删改蓝图节点（和网页共用同一个 store） |
| `slot_add(spec)` / `slot_update(spec)` | 通过宿主工厂创建/更新 slot；spec 可为 JSON 对象或 JSON 字符串，含 id/kind/host/port/model/caps/tools；返回 `"ok"` 或 `"error: ..."` |
| `slot_remove(id[, drain])` | 同脚本绑定，移除 slot |

### 结构化需求与合规

assistant 在 plan 之后抽取 **REQUIREMENTS**：每条带 `id`、`kind`（HARD/SOURCE/FACTUAL/FORMAT/FORBIDDEN/ACCEPTANCE）、`text`、`hard`、`scope`/`agents`。需求保存在 `run_dir/requirements.json`，每个新输入由 service 重置；节点实现、互评、synthesis 都会拿到对应的稳定 digest，而不是只依赖一次性 plan。synthesis 看到原始 `TASK`、双方 requirements 和当前主线；synthesis commit 后执行 `compliance_check`：
- 任一 HARD 项失败 → 不合并主线，把合规意见写回双方 `PEER_FEEDBACK`，下一轮继续；
- clean-side/solo 也要过合规；
- 合规失败是 `requirements_failed`，可重试，不计为基础设施 fatal；连续 `idle_limit` 次无合并才停止。

### 槽位能力与生命周期

`SlotSpec` 是通用 JSON：`id`、`kind`（local/network/remote）、`host`、`port`、`protocol`、`model`、`tools`、`n_ctx`、`caps` 等。当前 `SayDuelRuntime` 的工厂支持 local/network model slot（同一 LocalAgentSlot 工具循环，可指向不同模型端点）；HTTP/process **远程 agent 端点**还没有接入 Say slot。`caps` 做子集匹配（支持布尔/整数等价和 `min_*` 数值下限）；没有匹配时任务排队，`slot_add` 会唤醒。

- `slot_add`/`slot_remove` 可以在运行中调用；remove 默认 drain：标记 retiring，拒绝新租约，等当前 owner 释放后移除。
- `agent_remove` 同样支持 drain；运行中的调用不会被中断，任务结束后删除。
- N 个 agent / M 个 slot 由 SlotManager 排队；`task_start/next` 按完成顺序消费。当前每个 task 仍是一个线程（N 很大时线程数=N），但不会因为 N>M 本身死锁；如果未来脚本“持有 slot 再同步等待另一个 slot/agent”，需要避免这种嵌套等待。
- 新增 slot 会立即唤醒等待者；移除最后一个 slot 时，等待者会等待下一次 `slot_add`（或取消），不会静默丢任务。

### 热更新边界

- agent 脚本：下一次 `run_agent` 前检查 mtime；正在运行的调用跑完旧版本，下一次用新版本；`agent_reload` 对运行中的 agent 返回失败。
- assistant 脚本：下一次输入或 `__tick__` 时检查 mtime。
- 蓝图节点/脚本：assistant 每批 `ensure_nodes()`，下一批 `agent_reload`/`agent_create` 生效；网页增删改 same store。
- slot：`slot_add`/`slot_remove` 立即可用（remove drain）；任务继续或排队。
- agent 删除：`agent_remove` drain；网页删除节点也会尝试 drain 对应 agent。


`say::Runtime` 还提供：

```cpp
runtime.add_slot("local", "local", [](const std::string& agent_id,
                                      const std::string& context,
                                      const std::string& prompt,
                                      std::string& err) {
    // call a real local/remote AI interface
    return result;
});
runtime.add_agent("reviewer", script_source, script_path, err, "local");
runtime.set_event_sink([](const nlohmann::json& event) { /* web/UI later */ });
std::string answer = runtime.run_agent("reviewer", prompt);
```

多个 agent 各自持有独立 `BasicEnvironment`；每个命名 context 在 `LocalAgentSlot` 中有独立的模型会话（`agent@context`），因此 work/cross-review 不会互相污染。`SlotManager` 负责可用性/互斥/排队。

## 热加载

- `SayTaskExecutor` 默认读取 `TURBO_SAY_SCRIPT` 或 `<cwd>/scripts/default_agent.nl`。
- 文件存在时，`say::Runtime` 每次 `run_agent` 检查 mtime；变化则重新解析。
- 重载失败保留旧脚本并发出 `script_error` 事件；挂起脚本不重载。
- 修改脚本后无需重启客户端，下一次任务生效。

## 多槽 / 4 Agent 脚本机制

`app::SayDuelRuntime` + `scripts/duel/` 实现了完整的脚本化机制：

- **assistant**（`assistant.nl`）是唯一的策略层：接收输入、`project_bootstrap`、
  为每个开发视角生成独立脚本、分配工作区、按完成顺序组织两两互评、在 synthesis
  worktree 中综合 A/B/主线、提交并验证、同步候选、响应 `__tick__`。
- **3 个 developer**（`developer.nl` 模板 + `{{AGENT}}/{{ROLE}}` 替换）不是三种
  固定职能，而是三个实现视角（architect / minimalist / detailer）。身份由
  context 决定：`work` = 功能开发者，`review` = 校验者；没有独立自评环节，
  互评就是第一次外部评估；`{{ROLE}}` 只影响实现策略和 review lens，不会把节点变成纯验证员或另一种交付物。
- 每个 developer 有 `work` / `review` 两个 context；assistant 有
  `plan` / `requirements` / `synthesize` / `compliance` / `verify` / `default`。
  `LocalAgentSlot` 按 `agent@context` 保存独立模型会话；workspace 也按 context
  解析，`assistant@synthesize` 编辑 synthesis worktree，而不是助理自己的 worktree。
- 每个模型请求都走 `ask()`：`slot_acquire` → `slot_run` → `slot_release`。
  助理用优先级 10，开发用 1；slot 被更高优先级回收后，下一次请求会重新获取。
  `agent_create` 的 preferred slot 只是亲和提示：该槽忙时会落到任意空闲槽，因此
  N 个 agent 可以共享 M 个 slot；显式 `slot_run("s1", ...)` 仍严格绑定。
- 两两互评后，assistant 用 `synthesize` context 在干净的 synthesis worktree
  （从当前主线 reset）中直接读取 A/B worktree、diff、review、主线、TASK/PLAN/
  requirements，合并双方优点、修复弱点、删除坏内容，生成一份新实现；不再用
  git merge 选一个 winner。synthesis 后由 pre-verify 做一次合并验收；synthesis 必须输出 `SYNTHESIS=READY` 或 `SYNTHESIS=MAINLINE`；EVIDENCE
  由独立 pre-verify 负责，synthesis 本身的证据是可选的。模型忘了标记时 assistant
  会追问一次协议行。
- `project_synthesis_commit` 接受未提交编辑或模型自己提交的 commit，**不移动
  主线**；compliance 后用 `project_finalize` CAS，再做合并后确认；失败回滚。
  模型不应自行 `git commit`，host 会提交。
- 每个批次开始前对候选做 best-effort `workspace_sync`（冲突用 `-X ours` 保留
  候选侧），让下一个 synthesis 读取到接近主线的候选。主线更新不再用
  `-X theirs/-X ours` 自动决定内容。
- 实现并发运行：`task_start` 启动本批开发，`task_next` 按**完成顺序**逐个取回。
  最先完成的两个一到齐就立即互评，**不等第三个**；第三个继续跑，完成后再与下一批
  第一个完成者配对。每完成一对：双方拿到 diff/文件清单 → 互评（只做 diff 级优缺点/增删改，
  不读整文件、不跑浏览器）→ assistant synthesis → compliance → pre-verify → CAS → post-verify →
  `sync_pair` 只同步这一对（第三个仍在写它的 worktree，不能被碰）。
- 轮次**没有固定上限**：`while 1` 持续配对，只有用户取消、`--duel-max-rounds N` / `--duel-target-promotions N`
  （测试/运维上限，0 = 无限）或连续 `idle_limit` 批没有主线更新时才结束。
  `idle_limit` 默认 0，表示永不自动停止（只由 `/stop` 结束）。`no_changes`、
  `requirements_failed`、`synthesis_mainline`、`proposal_rejected` 是候选级结果，
  计入 idle；基础设施失败显式停止。定位与恢复见 `docs/DUEL-ROUNDS.md`。
- **主线视图**：干净 worktree checkout `ta/main` 是支持的。finalize 成功后会对仍
  在该 ref 的 worktree 执行 `read-tree -u -m <before> <after>`，视图跟随新主线；
  tracked 修改返回 `mainline_view_dirty`，index.lock/未完成 merge 等返回
  `mainline_view_operation`，新增路径与 untracked/ignored 文件冲突返回
  `mainline_view_blocked`。刷新失败时主线已前进，但 finalize 返回
  `mainline_view_refresh_failed`（`after`/`tag` 仍有效）。
- 候选 diff 在进入互评/synthesis 前会用 `clip` 裁剪（互评 40K/24K 字符、
  synthesis 每份 30K、review 12K），并有 `project_diff_stat` 文件清单。
- 定时线程调用 `__tick__`；assistant 在该路径返回项目/agents/slots 状态并发出
  `tick` 事件，不改写 agent 集合。
- `DuelProject` 只做无策略 git 事务：bootstrap、worktree、diff、synthesis
  prepare/commit、finalize、gate、CAS、tag、rollback、sync/reset。

**空项目 / 无 commit**：`project_bootstrap` 由 assistant 在第一次输入时调用。目录不是仓库就 `git init`；没有 HEAD 就把现有文件（遵守 `.gitignore`）提交为初始 commit，空目录用 `--allow-empty`；随后按 `--duel-base`（默认 HEAD）创建 mainline。因此 `/power` 不再要求“至少一个 commit”。安全边界：拒绝在驱动器根目录/用户目录根初始化、拒绝超过 5000 个未跟踪文件的自动快照、拒绝 bare 仓库；父仓库内的子目录会作为嵌套仓库（状态里 `nested_repo=true`）。已有 commit 的仓库：worktree 从 `HEAD` 创建，未提交改动不会被迭代（先 commit 再输入）。工作区复用前会校验它是本仓库注册的 worktree、`show-toplevel` 等于自身且分支匹配，避免误用主工作区。

终端 `/power` 中选择 **3槽迭代** 会重启服务器到 `duel` 模式（`PARALLEL=3`, `CTX_PER_SLOT=131072`，q4_0 K/V，每槽开启 vision），并把后续输入框内容交给 Duel；默认仓库是当前工作目录，因此请在目标 git 仓库中启动，或用 `--cwd` 指定。再次 `/power daily` 会离开 Duel 并恢复普通流程。内存/速度实测见 `docs/PERF-3X128K.md`。

CLI 也可以直接启动：

```bat
turbo-agent --duel --duel-repo D:\work\project ^
  --duel-mainline ta/main ^
  --duel-gate "cmake --build build" --duel-gate "ctest --test-dir build" ^
  --task "实现功能 X"
```

也可以不带 `--task` 进入 `duel>` 交互循环，`/status` 查看状态，`/exit` 退出。

测试 `duel-agent-tests` 使用真实 git、真实本地 Agent slot（yolo）和 mock 模型，覆盖空目录 bootstrap、无 commit 仓库、4 agents / 可配置 slots、动态创建、完成顺序两两互评、synthesis、pre/post verify、gate、CAS、mainline 更新、`/power` 模式切换和 tick；`say-tests` 覆盖脚本层的主线推进、并发完成顺序、异常恢复、synthesis worktree、agent 自提交/未提交两种形态、干净主线视图 refresh、dirty 视图拒绝和 untracked 路径冲突拒绝。

## 网页蓝图控制台

终端里按 **Ctrl+G**（仅 3 槽迭代激活时）会打开本地蓝图面板；服务随 duel 启动，
监听 `127.0.0.1` 的自动端口，页面 URL 会显示在 TUI 里。

- 图展示 `assistant → dev 节点`（派发）、节点两两互评（双向 review 边）、
  `assistant → mainline`（合并）以及 `mainline → 节点`（同步）；节点卡片显示
  当前状态、环节、槽位和最近输出摘要。
- 点击节点：可编辑标题/角色/槽位、**节点提示词** 和 **NL 脚本**，并查看最近
  请求、最近输出、错误。保存后写入 `run_dir/blueprint.json`。
- “添加节点”会从 `developer.nl` 模板生成独立 NL 脚本；“删除”只是从蓝图移除，
  当前批次结束后不再参与（工作树保留）。
- `assistant.nl` 在**每一批开始**重新读取 `blueprint_nodes()`，对新节点
  `agent_create`、对已有节点 `agent_reload` 并按 `slot` 调 `agent_set_slot`；
  因此网页的增删改都在**下一步/下一批**生效，运行中的批次不受影响。
- 蓝图节点是数据，不是 C++ 策略：C++ 只提供 store、Web API、动态数组、
  `task_*`、`agent_set_slot` 等固定接口；配对/评审/合并仍在 NL。

HTTP API（同源）：

```text
GET  /api/state          节点、槽位、assistant、pair、pending、round、edges
POST /api/nodes          添加节点（id/title/role/slot/prompt[/script]）
POST /api/nodes/update   修改节点（id + 字段，或 regenerate=true）
POST /api/nodes/delete   删除节点（id）
```

## 当前边界

- 默认脚本把“单 Agent 工具循环”作为一个 `native` slot 操作；内层工具循环还没有拆成细粒度脚本绑定。这样做是为了保证与改造前完全一致。
- 尚未把 `runtime::SlotPool` 的 local/remote/process 端点自动注册为 Say slots；`say::Runtime::add_slot` 已是接入点。
- `call_agent` 是同步嵌套调用；`task_start/next/release` 是固定的异步任务接口：C++ 只负责启动任务、按完成顺序交回结果、释放；配对/评审/合并策略全部在 NL。`task_run`/`parallel_agents` 是同步 join 便利接口。并行 worker 不应回调正在等待它们的 assistant（会锁住其 agent mutex），当前脚本没有这种调用。
- 宿主绑定抛异常会让 NLSay 的中途栈帧失效；`Runtime` 在捕获后会用最近一次 source 重建该 agent 的 Script/Context（保留命名环境和 context 对象），下一次运行从干净的入口开始。`say-tests` 覆盖了该恢复路径。
- N 槽 + 1 助理 + 3 开发、真实本地/远端 Agent slot（yolo）、Git worktree/synthesis/CAS 已可运行；`--duel-slots N` 让 N 个槽共享 `--url` 的 llama-server/Strata 端点（服务端限制并发，例如 5）。运行时可继续 `slot_add`/`slot_remove`。
- `project_synthesis_prepare/commit/finalize` 是固定事务（reset→agent edit/commit→gate→verify→CAS→tag）；脚本决定何时、由谁、是否 sync/reset。模型忘记 `SYNTHESIS=` 标记时会追问一次，仍缺失则保留主线。
- 新建 worktree 不会初始化 submodule，也不会补齐被 `.gitignore` 的依赖/构建产物；gate 需要自包含，或由脚本在开发前执行项目自己的准备命令。
- `parallel_agents` 的 worker 会并发触发 `slot_result` 等事件；`set_event_sink` 的回调必须线程安全（TUI 的 `show_system` 通过事件队列投递，plain 模式用 `fprintf`）。
- 删除 NLSay context 只删除脚本环境；该 `agent@context` 的模型会话仍保留，重新创建同名 context 会延续旧对话。
- 互评目前是自由文本 prompt；synthesis 通过 `SYNTHESIS=`/`EVIDENCE=` 最终 token 解析，verify 通过 `VERDICT=` 解析；尚未强制逐条 AC schema，但要求至少一条具体 EVIDENCE。
- `__tick__` 当前返回状态，不会自行改写 agent 集合；下一次用户输入会重新生成并 `agent_reload` 开发脚本。
- 网页蓝图控制台已接入 `set_event_sink`（见上节）；`tick` 只刷新状态，不会自行改写 agent 集合。
- `say` 静态库以 C++20 编译；`turbo-agent` 仍为 C++17，NLSay 头文件不暴露给 shell。

## 验证

```bat
xmake build -y ta-say
xmake build -y say-tests
xmake build -y turbo-agent
build\windows\x64\release\say-tests.exe
```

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
| `agent_create(id, source[, preferred_slot])` | 从脚本动态创建一个 agent 及其独立上下文；preferred_slot 是亲和提示，忙时可改用其他空闲槽（agent:slot 不要求 1:1） |
| `agent_list()` / `agent_has(id)` | agent 管理 |
| `agent_reload(id, source)` | 替换运行中以外的 agent 脚本（下一次输入生效） |
| `call_agent(agent_id, prompt)` | 同步调用另一个 agent 脚本（递归自调用会拒绝） |
| `call_agent_safe(agent_id, prompt)` | 同 `call_agent`，但返回 `{ok, text, error}`，失败不终止调用者 |
| `parallel_agents(ids, prompts)` | 每个 agent 一个线程并发执行并 join，返回 `[{agent, ok, text, error}]`；助理用它让 3 个开发真正占用 3 个 slot |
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
| `project_promote(agent, round[, message])` | 提交候选 → integration worktree 合并 → 跑 gate → mainline CAS → tag；返回 `{ok, reason, before, after, tag}`，`reason=no_changes` 表示候选干净 |
| `workspace_sync(agent)` / `workspace_reset(agent)` | 把 mainline 合入候选；冲突时返回 `{ok:false, conflict:true}`，reset 为硬重置+clean |
| `project_status()` | mainline、head、workspaces 状态 |
| `script_source(name)` | 读取脚本目录内的模板（供 assistant 生成 agent 脚本） |
| `str_replace/contains/find/substr/len/find_any` | 脚本侧字符串工具（NLSay 本身没有字符串库） |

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

多个 agent 各自持有独立 `BasicEnvironment`；每个命名 context 在 `LocalAgentSlot` 中有独立的模型会话（`agent@context`），因此 work/self-review/cross-review 不会互相污染。`SlotManager` 负责可用性/互斥/排队。

## 热加载

- `SayTaskExecutor` 默认读取 `TURBO_SAY_SCRIPT` 或 `<cwd>/scripts/default_agent.nl`。
- 文件存在时，`say::Runtime` 每次 `run_agent` 检查 mtime；变化则重新解析。
- 重载失败保留旧脚本并发出 `script_error` 事件；挂起脚本不重载。
- 修改脚本后无需重启客户端，下一次任务生效。

## 3 槽 / 4 Agent 脚本机制

`app::SayDuelRuntime` + `scripts/duel/` 实现了完整的脚本化机制：

- **assistant**（`assistant.nl`）是唯一的策略层：接收输入、`project_bootstrap`、为每个开发角色生成独立脚本、分配工作区、按完成顺序组织两两互评、选择候选、合并 mainline、同步候选、响应 `__tick__`。
- **3 个 developer**（`developer.nl` 模板 + `{{AGENT}}/{{ROLE}}` 替换）有不同的独立机制：architect 先建模再改、minimalist 最小改动、verifier 从验收/边界/测试出发。assistant 可在后续输入中重新生成并 `agent_reload` 它们。
- 每个 developer 有 `work` / `review` 两个 context；assistant 有 `plan` / `judge` / `default`。`LocalAgentSlot` 按 `agent@context` 保存独立模型会话。
- 每个模型请求都走 `ask()`：`slot_acquire` → `slot_run` → `slot_release`。助理用优先级 10，开发用 1；slot 被更高优先级回收后，下一次请求会重新获取。`agent_create` 的 preferred slot 只是亲和提示：该槽忙时会落到任意空闲槽，因此 N 个 agent 可以共享 M 个 slot；显式 `slot_run("s1", ...)` 仍严格绑定。
- 实现并发运行；`parallel_agents` 按**完成顺序**返回结果。最先完成的两个 agent 立即互评；奇数个 agent 等待，下一批最先完成的 agent 与它互评。每完成一对：双方各自拿到自己和对方的 diff/文件清单 → 互评 better/deficient/wrong/remove/missing → judge 选优 → `project_promote` 合并并跑 gate → `workspace_sync` 把新主线同步给所有候选（冲突则 `workspace_reset`）。
- 轮次**没有固定上限**：`while 1` 持续配对，只有用户取消、或连续 `idle_limit` 批没有任何候选更新时才结束。`idle_limit` 默认 2；改成 0 表示永不自动停止（只由 `/stop` 结束）。
- 候选 diff 在进入互评/judge 前会用 `clip` 裁剪（互评 40K/24K 字符、judge 每份 32K、评审 8K），并有 `project_diff_stat` 文件清单，既避免撑爆 128K 槽，又尽量让 judge 看到完整场景。
- 定时线程调用 `__tick__`；assistant 在该路径返回项目/agents/slots 状态并发出 `tick` 事件，不改写 agent 集合。
- `DuelProject` 只做无策略 git 事务：bootstrap、worktree、diff、diff --stat、integration merge、gate、CAS、tag、sync/reset。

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

测试 `duel-agent-tests` 使用真实 git、真实本地 Agent slot（yolo）和 mock 模型，覆盖空目录 bootstrap、无 commit 仓库、4 agents / 3 slots、动态创建、完成顺序两两互评、judge、gate、CAS、mainline 更新、`/power` 模式切换和 tick；`say-tests` 覆盖脚本层的主线推进、并发完成顺序、异常恢复与工作区生成。

## 当前边界

- 默认脚本把“单 Agent 工具循环”作为一个 `native` slot 操作；内层工具循环还没有拆成细粒度脚本绑定。这样做是为了保证与改造前完全一致。
- 尚未把 `runtime::SlotPool` 的 local/remote/process 端点自动注册为 Say slots；`say::Runtime::add_slot` 已是接入点。
- `call_agent` 是同步嵌套调用；`parallel_agents` 是真正的 fan-out/join。并行 worker 不应回调正在等待它们的 assistant（会锁住其 agent mutex），当前脚本没有这种调用。
- 宿主绑定抛异常会让 NLSay 的中途栈帧失效；`Runtime` 在捕获后会用最近一次 source 重建该 agent 的 Script/Context（保留命名环境和 context 对象），下一次运行从干净的入口开始。`say-tests` 覆盖了该恢复路径。
- 3 槽 + 1 助理 + 3 开发、真实本地 Agent slot（yolo）、Git worktree/merge/gate/CAS 已可运行；远程/API/process slot 通过 `say::Runtime::add_slot` 接入，CLI 当前默认注册 3 个本地 slot。
- `project_promote` 是一个固定事务（commit→merge→gate→CAS→tag）；脚本决定何时、由谁、是否 sync/reset。它只拒绝“候选无改动”，不会自动改写脚本策略。
- 新建 worktree 不会初始化 submodule，也不会补齐被 `.gitignore` 的依赖/构建产物；gate 需要自包含，或由脚本在开发前执行项目自己的准备命令。
- `parallel_agents` 的 worker 会并发触发 `slot_result` 等事件；`set_event_sink` 的回调必须线程安全（TUI 的 `show_system` 通过事件队列投递，plain 模式用 `fprintf`）。
- 删除 NLSay context 只删除脚本环境；该 `agent@context` 的模型会话仍保留，重新创建同名 context 会延续旧对话。
- 互评目前是自由文本 prompt；judge 通过 `str_find_any` 解析模型返回的候选 id，尚未强制逐条 AC/证据 schema。
- `__tick__` 当前返回状态，不会自行改写 agent 集合；下一次用户输入会重新生成并 `agent_reload` 开发脚本。
- 尚未实现网页界面；`set_event_sink` 是未来 UI 的事件入口。
- `say` 静态库以 C++20 编译；`turbo-agent` 仍为 C++17，NLSay 头文件不暴露给 shell。

## 验证

```bat
xmake build -y ta-say
xmake build -y say-tests
xmake build -y turbo-agent
build\windows\x64\release\say-tests.exe
```

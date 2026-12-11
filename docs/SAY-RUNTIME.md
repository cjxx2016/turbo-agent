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
| `agent_create(id, source[, preferred_slot])` | 从脚本动态创建一个 agent 及其独立上下文 |
| `agent_list()` / `agent_has(id)` | agent 管理 |
| `agent_reload(id, source)` | 替换运行中以外的 agent 脚本 |
| `call_agent(agent_id, prompt)` | 同步调用另一个 agent 脚本（递归自调用会拒绝） |
| `emit(type, payload)` | 向宿主事件 sink 发 JSON 事件 |
| `log(text)` | 发日志事件 |
| `cancelled()` | 当前 runtime 是否被取消 |
| `sleep_ms(ms)` | 脚本等待（用于轮询/触发式流程） |
| `env_*` | NLSay 内建环境树/属性操作 |

`say::Runtime` 还提供：

```cpp
runtime.add_slot("local", "local", [](const std::string& prompt, std::string& err) {
    // call a real local/remote AI interface
    return result;
});
runtime.add_agent("reviewer", script_source, script_path, err, "local");
runtime.set_event_sink([](const nlohmann::json& event) { /* web/UI later */ });
std::string answer = runtime.run_agent("reviewer", prompt);
```

多个 agent 各自持有独立 `BasicEnvironment`；脚本可用 `slot_run("slot-id", prompt)` 明确选择插槽。`SlotManager` 负责可用性/互斥/排队。

## 热加载

- `SayTaskExecutor` 默认读取 `TURBO_SAY_SCRIPT` 或 `<cwd>/scripts/default_agent.nl`。
- 文件存在时，`say::Runtime` 每次 `run_agent` 检查 mtime；变化则重新解析。
- 重载失败保留旧脚本并发出 `script_error` 事件；挂起脚本不重载。
- 修改脚本后无需重启客户端，下一次任务生效。

## 3 槽 / 4 Agent 脚本机制

`app::SayDuelRuntime` + `scripts/duel/` 已实现可运行的真实机制：

- 1 个 `assistant` agent，负责接收用户输入、动态创建 3 个 `dev` agent、分配 `s0/s1/s2` 槽、组织两轮互评和主线更新、响应 `__tick__` 定时检查。
- 3 个开发 agent 的脚本由助理按 `developer.nl` 模板为每个 agent 生成（`{{AGENT}}` 替换后 `agent_create`）。
- 每个开发 agent 用 `slot_acquire(1)` 持有槽，完成后 `slot_release`；助理计划阶段用 `slot_acquire(10)` 高优先级。
- 3 个 slot 是真实的本地 Agent slot：`LocalAgentSlot` 在候选 worktree 中以 yolo 模式运行原生 Agent 工具循环；每个 agent 有独立 context。
- `DuelProject` 提供真实 Git：candidate worktree、commit、diff、integration merge、gate、mainline CAS、tag、candidate sync。
- 助理每轮收集候选 diff，组织环形互评，再让 judge slot 选择候选；`duel_commit(agent, round)` 合入 mainline。
- 定时线程调用 `__tick__`，`duel_tick` 返回 agents/slots/mainline 状态；用户输入继续提交给 assistant。

终端 `/power` 中选择 **3槽迭代** 会重启服务器到 `duel` 模式（`PARALLEL=3`, `CTX_PER_SLOT=65536`），并把后续输入框内容交给 Duel；默认仓库是当前工作目录，因此请在目标 git 仓库中启动，或用 `--cwd` 指定。再次 `/power daily` 会离开 Duel 并恢复普通流程。

CLI 也可以直接启动：

```bat
turbo-agent --duel --duel-repo D:\work\project ^
  --duel-mainline ta/main ^
  --duel-gate "cmake --build build" --duel-gate "ctest --test-dir build" ^
  --task "实现功能 X"
```

也可以不带 `--task` 进入 `duel>` 交互循环，`/status` 查看状态，`/exit` 退出。

测试 `duel-agent-tests` 使用真实 git、真实本地 Agent slot（yolo）和 mock 模型，验证 4 agents / 3 slots、动态创建、两轮互评、judge、gate、CAS、mainline 更新和 tick。

## 当前边界

- 默认脚本把“单 Agent 工具循环”作为一个 `native` slot 操作；内层工具循环还没有拆成细粒度脚本绑定。这样做是为了保证与改造前完全一致。
- 尚未把 `runtime::SlotPool` 的 local/remote/process 端点自动注册为 Say slots；`say::Runtime::add_slot` 已是接入点。
- `call_agent` 是同步嵌套调用；同一线程内的自递归会被拒绝。多线程同时让 A→B 与 B→A 互相调用需要上层调度器串行化，当前 shell 是单线程执行。
- 3 槽 + 1 助理 + 3 开发、真实本地 Agent slot（yolo）、Git worktree/merge/gate/CAS 已可运行；远程/API/process slot 通过 `say::Runtime::add_slot` 接入，CLI 当前默认注册 3 个本地 slot。
- 互评目前是自由文本 prompt；judge 通过统一 `slot_run` 选择候选，尚未强制逐条 AC/证据 schema。
- `__tick__` 当前返回状态，不会自行改写 agent 集合；用户输入会作为新一轮任务复用/驱动现有 agent。
- 尚未实现网页界面；`set_event_sink` 是未来 UI 的事件入口。
- `say` 静态库以 C++20 编译；`turbo-agent` 仍为 C++17，NLSay 头文件不暴露给 shell。

## 验证

```bat
xmake build -y ta-say
xmake build -y say-tests
xmake build -y turbo-agent
build\windows\x64\release\say-tests.exe
```

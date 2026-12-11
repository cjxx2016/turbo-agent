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
| `slot_run(prompt)` | 在任意可用 slot 上执行任务 |
| `slot_run(slot_id, prompt)` | 指定 slot 执行 |
| `slot_list()` | 返回 slot id 数组 |
| `call_agent(agent_id, prompt)` | 同步调用另一个 agent 脚本（递归自调用会拒绝） |
| `emit(type, payload)` | 向宿主事件 sink 发 JSON 事件 |
| `log(text)` | 发日志事件 |
| `cancelled()` | 当前 runtime 是否被取消 |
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

## 当前边界

- 默认脚本把“单 Agent 工具循环”作为一个 `native` slot 操作；内层工具循环还没有拆成细粒度脚本绑定。这样做是为了保证与改造前完全一致。
- 尚未把 `runtime::SlotPool` 的 local/remote/process 端点自动注册为 Say slots；`say::Runtime::add_slot` 已是接入点。
- `call_agent` 是同步嵌套调用；同一线程内的自递归会被拒绝。多线程同时让 A→B 与 B→A 互相调用需要上层调度器串行化，当前 shell 是单线程执行。
- 尚未实现网页界面；`set_event_sink` 是未来 UI 的事件入口。
- `say` 静态库以 C++20 编译；`turbo-agent` 仍为 C++17，NLSay 头文件不暴露给 shell。

## 验证

```bat
xmake build -y ta-say
xmake build -y say-tests
xmake build -y turbo-agent
build\windows\x64\release\say-tests.exe
```

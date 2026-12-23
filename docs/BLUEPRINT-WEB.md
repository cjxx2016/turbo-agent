# 蓝图与网页控制台（Blueprint / Web Console）

蓝图是一份持久化的多 Agent 编排配置：
`<run_dir>/blueprint.json`（默认 `<repo>/.turbo-agent/duel/blueprint.json`）。
它描述开发者节点、全局变量、节点提示词模板、模型端点/能力等级分配以及节点间的
执行顺序。网页控制台有两种启动方式：

- **交互式控制台（TUI / `--plain`）**：`ConsoleWeb` 始终可用，按 **Ctrl+G**（`--plain`
  或任意模式可使用 `/web`，别名 `/blueprint`）即可首次启动并在浏览器打开
  `http://127.0.0.1:<随机端口>/`；无需先进入 3 槽迭代模式。`ConsoleWeb` 持有持久化
  的 `BlueprintStore`，进入 `/power 3槽迭代` 后与 `SayDuelRuntime` **共享同一份蓝图
  配置**，页面 URL 不变并平滑切换到实时 Duel 状态。
- **独立 `--duel` 命令行模式**：`SayDuelRuntime` 自动启动自己的网页控制台，
  启动日志打印 `[duel] web console: ...`。

页面是控制台显示能力的**超集**：除蓝图编排（节点/变量/模型端点/调度）外，还提供
「控制台」页签显示实时会话转录、状态快照、服务器日志以及模型/上下文/上下文预算/
权限/vision 等元信息（TUI 通过 `AgentUi::transcript_text()` / `console_meta()` 暴露；
`--plain` 模式提供状态与元信息，不保留 TUI 转录）。

## 1. 节点字段

| 字段 | 说明 |
|---|---|
| `id` | 节点标识（字母/数字/`_`/`-`，不能是保留名 `assistant/mainline/judge/integration`） |
| `title` | 显示标题 |
| `description` | 人类可读描述（也可在提示词中用 `{{description}}` 引用） |
| `role` | 角色/视角（architect、minimalist、detailer…；影响脚本生成与默认能力等级） |
| `slot` | 偏好本地槽位（亲和提示，如 `s0`；槽位忙时可回退到其它满足能力约束的槽位） |
| `endpoint` | 指定模型端点 id；空 = 自动（按能力等级与负载选择） |
| `min_tier` | 最低能力等级 0..5（0 = 任意；见 `docs/ENDPOINTS.md` 第 2 节） |
| `enabled` | 是否参与本次迭代；停用的节点不会被创建/启动 |
| `run_mode` | `parallel`（默认，可与其它就绪节点并行）或 `sequential`（等待蓝图顺序中它之前的节点完成） |
| `after` | 前置依赖节点 id 列表（这些节点完成后才启动本节点） |
| `prompt` | 节点提示词模板，支持 `{{变量}}`（见第 2 节）；`node_prompt(id)` 返回展开结果 |
| `script` | NLSay 脚本；默认由 `scripts/duel/developer.nl` 模板按 id/role 生成 |
| `custom_script` | 是否为用户自定义脚本（模板变更时不会覆盖） |
| `caps` | 额外能力约束（对象），如 `{"needs_vision": true}` |
| `requirements` | 节点附加要求列表（参与 requirements 合规摘要） |

### 调度语义

`assistant.nl` 会同时创建并启动所有启用节点的开发者循环；节点间顺序由开发者脚本
进入循环前的 `host_call("duel_wait_deps", agent)` 门控：

1. 每个启用节点的依赖集合 = 显式 `after` 列表 + `run_mode=sequential` 时蓝图中位于
   它之前的所有启用节点（停用/未知依赖视为已满足）；
2. 节点在开始第 0 轮迭代前阻塞等待：所有依赖节点各自完成第一轮迭代
   （`duel_node_iteration_done`）或退出（`duel_node_exited`）后才继续；
3. 没有依赖的节点立即并行开始；未参与依赖关系的并行节点互不阻塞；
   运行被取消/`duel_fail` 时等待立即返回并结束；
4. 依赖关系在保存/导入时校验：不能依赖自己、不能引用不存在的节点、不能成环。

每个节点的实际槽位约束 = `min_tier`（→ `caps.tier >= min_tier`）+ `endpoint`
（→ `caps.endpoint == endpoint`）+ 节点 `caps`。例如：`endpoint: "deepseek", min_tier: 4`
的节点只会申请 DeepSeek 端点中等级 ≥4 的槽位。

## 2. 变量与提示词展开

### 2.1 全局变量

保存在蓝图的 `variables` 中：`{name, value, description}`。

- 命名：字母或 `_` 开头，仅字母/数字/`_`，最长 48；大小写敏感；
- 保留名（不能作为变量名）：`task, round, repo, mainline, agent, role, title, slot,
  endpoint, min_tier, node, AGENT, ROLE, sid`；
- 在节点提示词、脚本或任意文本中用 `{{name}}` 引用；
- 变量值本身也可以包含 `{{...}}`，递归展开深度上限 8（防止循环）。

### 2.2 内置变量

- 全局：`{{task}}`（当前任务）、`{{round}}`（迭代计数）、`{{repo}}`（仓库路径）、
  `{{mainline}}`（主线 ref）；
- 节点字段：`{{agent}}`/`{{id}}`、`{{title}}`、`{{role}}`、`{{slot}}`、`{{endpoint}}`、
  `{{min_tier}}`、`{{description}}`、`{{run_mode}}`（也支持 `{{node.title}}` 等写法）。

未定义变量在展开结果中保持原样，并在 `preview_prompt` 的 `undefined` 列表中返回；
`used` 列出实际解析到的变量。

### 2.3 预览 API

`POST /api/prompt/preview`

```json
{"id": "dev1", "prompt": "可选：临时文本", "node": {"title": "...", "role": "...", "endpoint": "...", "min_tier": 3}}
```

返回：

```json
{"ok": true, "expanded": "...", "undefined": ["foo"], "used": ["task", "theme"]}
```

## 3. 模型分配与端点

网页「模型」页签展示 SlotManager 的端点与能力等级定义，支持：

- 查看本地可控服务与所有远端 API：健康状态、模型、能力等级、忙/总槽数、客户端上下文
  （自动低于服务端，并标注）、tools/vision、优先级、标签、密钥环境变量；
- 探测全部 / 单个探测；
- 新增/编辑远端端点、启用/停用、删除（本地端点不能删除）；
- 编辑本地端点连接/上下文/控制脚本，或直接「重启本地服务 / 停止」；
- 在节点抽屉中为每个节点选择「模型端点」与「最低能力等级」。

端点保存后立即写回端点配置文件并更新 SlotManager；若端点连接/槽数变化且旧 Say 槽位
空闲，会热更新给 Duel 使用，繁忙时在返回 `warnings` 中说明并保留下一次启动生效。
端点字段与能力等级详见 `docs/ENDPOINTS.md`。

## 4. 导入 / 导出

- `GET /api/export`（或 `/api/blueprint/export`）：
  `{"version":2,"variables":[...],"nodes":[...]}`。自定义脚本一并导出；模板生成脚本
  不导出，导入时按角色重新生成。
- `POST /api/import`：`{"doc": {...}, "replace_variables": false}`。
  节点按 id upsert（存在则更新、不存在则新增），变量默认按名称合并/更新
  （`replace_variables=true` 时整体替换）。返回
  `{"ok":true,"report":{"added","updated","skipped","variables","warnings"}}`；
  导入时会清理未知/自依赖并校验依赖关系。

## 5. 网页控制台功能与操作

布局：顶部状态栏（任务、轮次、主线、配对、等待、槽位占用）+ 左侧四个页签
（节点 / 变量 / 模型 / 控制台）+ 中间实时编排图 + 右侧节点编辑器抽屉。

- **节点页签**：按蓝图顺序列出节点（状态点、标题、等级/端点/顺序/依赖徽章），
  ↑↓ 调整顺序（`POST /api/nodes/reorder`），点击选中并打开右侧抽屉；
- **编排图**：Assistant → 各节点 → Mainline，按依赖波次自动分列；实时边：
  调度（思考中高亮流动）、`after` 依赖（紫色虚线）、互评（琥珀色双向）、合并（绿色）；
  节点卡片可拖动并自动记住位置（localStorage），「自动布局」恢复默认；
  实时显示最近提示/输出预览与状态；
- **节点抽屉**：标题、角色、描述、模型端点、最低能力等级、执行方式（并行/顺序）、
  偏好槽位、启用开关、前置依赖勾选、提示词模板（带 `{{变量}}` 快捷插入与实时展开预览、
  未定义变量红色提示）、保存/复制/删除；可展开高级 NLSay 脚本编辑（复制、按角色重生成）；
  底部显示运行状态、最近请求/输出/错误；
- **变量页签**：增删改变量（名称/值/说明）、保存/还原；只读内置变量与节点字段说明；
- **模型页签**：端点卡片与能力等级定义（见第 3 节）；
- **控制台页签**：显示运行状态、模型/端点/上下文/预算/power/effort/approval/vision
  元信息、实时会话转录（自动跟随底部、可回到底部）和服务器日志最近 80 行；
- **导入 / 导出**：粘贴 JSON 导入、读取当前导出、下载 `blueprint-export.json`；
- **深链**：`/?select=dev1&tab=eps` 可直接打开指定节点抽屉与页签；
- 快捷键：`Esc` 关闭弹窗/抽屉，`Ctrl+S` 保存当前节点；**Ctrl+G** 在 TUI 任意时刻
  启动/重新打开本页面（窗口焦点不在输入框时；`/web` 在 TUI 与 plain 均可用）。

## 6. Web API 摘要

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/` | 控制台页面（`web/blueprint.html`） |
| GET | `/api/health` | `{"ok":true}` |
| GET | `/api/state` | 运行快照：节点/状态、assistant、pair、round、任务、槽位、变量、内置变量、端点、图边 |
| GET | `/api/endpoints` | 等级表 + 端点列表 + local id |
| POST | `/api/endpoints/save` | `{"endpoint":{...}}` 新增/更新端点 |
| POST | `/api/endpoints/delete` | `{"id":"..."}` |
| POST | `/api/endpoints/probe` | `{"id":"..."}` 或 `{}` |
| POST | `/api/local/control` | `{"action":"restart"|"stop"|"probe", "mode"?, "vision"?}` |
| POST | `/api/nodes` | 新增节点（字段同节点表） |
| POST | `/api/nodes/update` | `{"id":"...", ...字段}`；`regenerate:true` 按角色重生成脚本；`script` 非空为自定义脚本，空字符串恢复模板 |
| POST | `/api/nodes/delete` | `{"id":"..."}` |
| POST | `/api/nodes/reorder` | `{"ids":["dev1",...]}` |
| GET | `/api/variables` | 变量 + 内置变量 + 保留名 |
| POST | `/api/variables` | `{"variables":[{"name","value","description"}]}` 整体替换 |
| POST | `/api/prompt/preview` | 提示词展开预览 |
| GET | `/api/state` 的 `console` 字段 | 交互式控制台的实时转录/状态/日志/元信息 |
| GET | `/api/export` | 导出蓝图 |
| POST | `/api/import` | 导入蓝图 |
| POST | `/api/assistant` | 保存主助理配置 `{title?, prompt?, script?, console_script?}`；提示词与流程脚本均真实生效（空脚本恢复默认） |
| POST | `/api/console/input` | `{text}` 把真实任务/指令提交到交互式控制台执行（等同终端输入） |
| POST | `/api/nodes/message` | `{id, text}` 向指定节点发送真实调整消息（下一次迭代注入） |

## 7. 脚本侧接口

`SayDuelService` 为 NLSay 脚本额外暴露：

- `blueprint_nodes()`（仅含所有节点，脚本按 `enabled` 过滤）
- `node_prompt(id)`（已展开变量）、`node_prompt` 使用的模板由 Web 编辑
- `blueprint_add/update/remove`、`blueprint_var(name)`、`blueprint_variables()`
- `project_features_check(scope, compare)`（见 `docs/DUEL-ROUNDS.md` 第 9 节）

## 8. safe defaults / 兼容性

- 旧版 `blueprint.json`（仅有 `id/title/role/slot/prompt/script/...`）可无损加载，
  新字段使用默认值：`endpoint=""`、`min_tier=0`、`run_mode="parallel"`、`after=[]`；
- 旧版 `slot: "s0"` 继续作为本地槽位亲和提示；
- 模板 `developer.nl` 变化时非自定义脚本会自动重新生成；
- 保留原有 `dev3 verifier` 节点的迁移逻辑。


## 9. 真实架构蓝图、动态节点、图形化控制流程（2026-12-22 重构）

### 9.1 模式与动态节点：默认仅主助理，3槽迭代严格手动激活

- 控制台启动（`Ctrl+G` / `/web`）默认是**控制台 / 单助理模式**：页面只显示主助理
  agent 与真实工作目录 Git 仓库文件夹，不会因为 `blueprint.json` 里存有开发者
  模板就自动进入 3 槽迭代，也不会在看到任务前显示开发者节点。
- 3 槽迭代必须由用户显式激活：CLI `--power N` / `--duel-developers N`，或在控制台/
  网页主对话中输入 `/power 3槽迭代`（`/power N`）。激活前 `GET /api/state` 的
  `design_nodes` 只是**迭代模板**（侧栏折叠显示）；激活后先出现主助理 + Git 资源，
  直到任务开始、`assistant.nl` 的 `ensure_nodes` 调用 `agent_create` 时才**动态创建**
  真实开发者 agent（`nodes` 才出现，且带 `materialized:true`）。
- 激活 3 槽迭代前会校验已配置可用槽位总数 > 3（不依赖/不重启本地服务，见
  `docs/ENDPOINTS.md`）。
- 真实 git 资源由运行中的 `DuelProject` 提供：`project` 字段包含 `repo`、
  `mainline_ref`、`mainline_commit`、`workspaces`（每个 agent 的真实 worktree
  路径与分支）；`workspace_alloc` 与 `dev_commit` 等操作会把结果写回节点
  `workspace_path / workspace_branch / workspace_commit`。

### 9.2 架构图：agent 节点与 Git 资源节点分离

- **Agent 节点**（主助理、动态创建的开发者）与**资源节点**严格区分：
  - Git 仓库 = 文件夹图标（`kind:"git_repo"`）；
  - 每个开发者 worktree = 文件夹图标（`kind:"worktree"`）；
  - 主线分支 = 分支图标（`kind:"branch"` / `mainline`）。
- 节点/连线全部来自真实运行数据：
  - `assistant → 开发者`：分配/启动边；`assistant → 仓库`：项目/初始化/分配工作区；
  - `开发者 → 其 worktree 文件夹`：git 操作/commit/验证/合并操作（按当前
    `current_op` 显示并高亮）；`worktree → 仓库`：工作树关系；
  - `开发者 ↔ 开发者`：结对互评（`pair` 状态：等待配对/互评中/互评完成）；
  - `开发者 → 主线`：评估/更新主线（`project_adopt/finalize/synthesis_*` 时高亮）；
  - `仓库 → 主线`：主线 ref；模板 `after` 依赖也显示为依赖边。
  - 每条边有中文标签与实时流动动画，卡片显示真实阶段、当前操作、控制流程行号。
- NLSay 运行时对所有 `host_call` 发出 `host_op`（start/done + 精简 args/summary）
  事件；`agent_create/agent_reload/agent_remove` 发出 agent 生命周期事件。
  BlueprintServer 根据这些事件更新节点 `stage/current_op/last_op/workspace_*`、
  activity（`op/op_done/op_error/agent/input/...`）、`pair` 与 `mainline` 提交。
- 任意节点/资源可点击打开抽屉独立观察：agent 显示状态/阶段/当前操作/控制流程
  行号/活动记录，并可从「向该节点发送调整」真实注入下一次迭代；资源节点显示
  路径/分支/commit 及与它相关的真实 git 操作记录。

### 9.3 主对话入口

- 左侧「主对话」页签与主助理抽屉提供输入框；`POST /api/console/input {text}`
  把任务/指令提交到真实交互式控制台队列（TUI 通过 `AgentUi::enqueue_input` 回显
  并排队，`--plain` 通过独立输入队列），与终端输入完全等价（含 `/power 3槽迭代`
  等 slash 命令），并实时显示控制器转录、状态与服务器日志。
- 主助理配置（标题、系统提示补充、控制流程脚本）通过 `POST /api/assistant` 保存
  到 `blueprint.json` 的 `assistant` 字段：
  - `prompt` 在下一次任务前经 `Agent::set_system_prompt_append()` 应用到真实控制台
    Agent，同时通过 `blueprint_assistant_prompt` 注入 duel 的规划/策略/briefing；
  - `console_script` 覆盖控制台模式主助理的 NLSay 流程（默认
    `scripts/default_agent.nl`，`SayTaskExecutor::set_script_source` 在每次任务前
    重新加载）；`script` 覆盖 3 槽迭代模式的 `scripts/duel/assistant.nl`
    （`SayDuelService::submit` 前检测并 reload）；空字符串恢复默认文件。
- 主助理的控制流程图同样可观察/编辑：控制台模式显示 default_agent.nl 的 step
  行号高亮，duel 模式显示 assistant.nl 的 step 行号高亮。

### 9.4 图形化控制流程图（Unreal Blueprint 风格）

- 不再以“逐行代码列表”为主视图：架构图中双击任意 agent（或抽屉「查看控制流程」/
  底部「控制流程」/深链 `/?flow=dev1`、`/?flow=assistant`）打开**图形化控制流程画布**。
- 转换规则（与 NL 脚本源码 1:1，保留源行号）：
  - 每条可执行语句 → 独立节点卡片（模型调用/宿主调用/槽位任务/IO/数据/返回）；
  - `if` → 条件节点 + 右侧绿色 `then` pin 与红色 `else` pin 分支子图；
  - `while/for/forin` → 循环节点 + `body` pin、`done` 退出 pin 与从循环体末端回到
    `back` pin 的回路连线；
  - `func` 定义拆分为独立分区（顶部函数跳转下拉可快速定位），`start` 为入口节点；
  - 注释默认隐藏，可在工具栏勾选显示；长字符串在节点上截断显示，完整文本保留在
    tooltip 与编辑弹窗中。
- 实时执行观察：`say::Runtime` 的语句级 `statementObserver` 发出 `step` 事件
  （含 `agent_id/context/line`），前端按 `active_line` 高亮当前节点与进入该节点的
  连线（块头节点显示 `in-scope` 范围高亮），切换到新步骤时自动滚动到画面中心；
  工具栏实时显示“第 N 行：语句”。
- 直接编辑与扩展：
  - 节点双击或 `✎` 编辑语句/条件；`＋` 在当前节点后插入；`✕` 删除步骤或整块；
  - `if` 节点提供 `＋ then 分支` / `＋ else 分支` / `＋ 块内`，循环节点提供
    `＋ 循环/分支体内添加`；工具栏 `＋ 顶层步骤`；
  - 模板包括普通语句、`host_call(...)`、`ask(...)`、`let ...`、`if/else/end`、
    `while`、`forin`、`func`、空白；编辑后仅更新草稿，点击「保存流程」写回：
    - 普通节点 → `POST /api/nodes/update {id, script}`（真实脚本，下一次任务/迭代生效）；
    - 主助理 → `POST /api/assistant {script}`（duel）或 `{console_script}`（控制台），
      「恢复默认流程」把对应字段置空；
  - 画布支持拖动平移、`Ctrl+滚轮` 或按钮缩放（25%–220%）、「适应」窗口、函数跳转，
    并保留滚动位置；轮询刷新不会打断编辑草稿。

### 9.5 控制台网页稳定性

- `BlueprintServer::snapshot()` 先在锁内复制实时遥测（agents/pair/pending/mainline），
  **释放锁后**再调用状态回调，避免与运行线程的 `host_call/step` 事件产生锁反转；
  JSON 输出使用 UTF-8 容错序列化并在 `/api/state` 外层捕获异常。
- `AgentUi::transcript_text()` 改为读取渲染线程维护的转录缓存，不再在每次
  `/api/state` 轮询时向 UI 渲染队列投递 Copy 事件并阻塞 HTTP 工作线程；HTTP 服务器
  设置了读写/keep-alive 超时，监听线程异常退出后 `Ctrl+G` / `/web` 可重新启动服务。

### 9.6 控制流程可读性增强：合并顺序步骤、折叠方法、总览缩放、函数说明、调用栈与变量

- **下拉菜单不再被轮询打断**：`/api/state` 轮询刷新时若用户正在操作“跳转到函数…”
  下拉框（`document.activeElement` 为 `#flow-func-jump`）或其他输入控件，流程图暂停重建
  DOM，只更新右侧调用栈/变量面板；下拉列表不会在约 2 秒后自动收起。
- **顺序步骤合并**：默认启用“合并顺序步骤”，相邻的普通语句会被合并成一个
  “顺序步骤 · N 步”节点（每行保留源行号/类型/文本/编辑/插入/删除/函数说明按钮）。
  - 默认最多展示 3 行并给出“▸ 展开全部 N 步”入口；点击标题栏或底部可展开/折叠完整
    列表（`flowSeqExpanded`）；执行中的行始终出现在当前可见窗口并高亮；
  - 可通过工具栏复选框关闭合并，回到逐语句节点。
- **子方法默认折叠**：所有 `func` 方法默认只显示紧凑方法头卡片（两列网格，显示签名、
  行范围与“▶ 展开方法”），不再一次性展开全部方法体：
  - 点击“展开方法”/“折叠方法”、双击方法头后的操作按钮或“跳转到函数…”可单独展开；
  - 工具栏提供“展开全部方法”“折叠全部方法”；
  - 函数执行时即使保持折叠，方法头也会继承活跃范围高亮并显示当前行。
- **分支布局紧凑化**：`if/else`、`while/for/forin` 的信号体改为在条件节点下方按小幅缩进
  垂直展开，而非每个嵌套层级都向右增加一整列；脚本宽度大幅收窄，配合折叠后可读性更高。
- **缩放与总览**：
  - 打开流程图时自动按“可见宽度”适配缩放（保持可读下限），不再一打开就是巨大表格；
  - 工具栏与右下角浮动条提供 `－ / 100% / ＋ / 适应`、缩放滑块；支持 `Ctrl+滚轮`、
    画布空白处拖动平移、键盘 `+` `-` `0`（适应）`1`（100%）；
  - 左下角提供**流程总览缩略图**（`#flow-minimap`），显示所有节点、当前高亮节点与
    视口矩形，点击缩略图任意位置可直接跳转；流程图视图会进入全宽模式（隐藏侧栏/抽屉），
    避免画布被挤压。
- **内置函数 / 宿主函数中文说明与跳转**：
  - 内置 `BUILTIN_DOCS` 字典收录 NLSay 内置函数（`task_start/task_next/task_release/agent_task/slot_*/agent_*/context_*/env_*/...`）
    与宿主函数（`host_call("workspace_alloc"/"dev_commit"/"project_*"/"duel_pair_*"/"mainline_*")` 等）的中文说明、签名、返回值与参数语义；
  - 每个调用节点/顺序行显示可点击函数标签（宿主/内置/自定义 func），点击打开说明弹窗；
    弹窗列出当前节点流程中的全部调用位置（行号 + 代码片段），点击可展开所属方法/顺序组并
    滚动定位；工具栏“函数说明”可搜索全部内置/宿主函数；
  - 节点中的自定义 `func` 调用标签可直接跳转到对应方法定义。
- **实时调用栈与变量**：
  - `NL::Context` 新增 `callStack`（`CallFrame{name, call_line, def_line}`）与
    `currentStatementLine`，`FunctionNode::call` 通过 RAII 维护调用栈；
  - `say::Runtime` 在每条语句 `step` 与 `host_op` start/done 事件中附带 `stack`、
    `variables`、`current_line`：变量包括 `env_set` 环境变量与各词法作用域（从内到外，
    标注 `env/global/local N`、类型与截断后的值预览）；
  - 流程图右侧固定“执行调用栈 / 变量”面板（可折叠，支持变量名筛选），点击栈帧可跳转到
    对应方法；节点抽屉与主助理抽屉也显示同一份实时调用栈/变量；蓝图状态快照包含节点
    `stack`、`variables`、`current_line` 字段。

### 9.7 主图关系可观察、可交互、可编辑（关系 / 编排）

- **转换条件可见**：
  - 主图顶部新增阶段条：`规划/策略 → 分配/启动 → 开发/提交 → 验证门禁 → 结对/互评 → 主线更新`，
    自动根据 assistant/开发者当前 stage/current_op 高亮当前阶段；点击阶段可查看该阶段的
    关系说明与触发规则；
  - 所有关系边可点击（透明加宽判定路径 `.edge-hit`），打开“关系检查器”：显示 from→to、
    关系类型、当前活跃/未触发状态及实时原因、完整“何时转换/触发条件”说明、对应的
    NL 控制流程调用位置（行号列表，点击直接打开流程图并展开定位），以及“在控制流程中
    查看/编辑”“配置来源/目标节点”按钮；
  - 依赖边（`after`）在检查器中可直接删除；所有配置关系会真实写回 `blueprint.json`。
- **关系 / 编排面板**（主图右下角按钮或阶段说明进入）：
  - **当前关系与触发条件**：列出全部关系及当前活跃状态/原因，一键打开关系检查器；
  - **新建/删除前置依赖**：选择来源节点与目标节点即可添加 `after` 依赖（`update_node`
    真实写入；流程启动时由 `developer.nl` 的 `duel_wait_deps` 实际等待）；列表展示并可删除；
  - **Agent 能力与环节配置**：以表格集中修改每个迭代模板节点的启用、模型端点、
    最低能力等级、偏好槽位、执行模式（parallel/sequential），批量保存真实写回；
    每行还提供“流程”（打开控制流程图）与“完整配置”（打开抽屉编辑提示词/角色等）。
- **动态表现力**：
  - Agent 卡片副标题直接展示能力摘要（端点 · 能力等级 · 并行/顺序 · 依赖）；
  - 选中任意节点会高亮其相连节点与关系边（`.related`），便于沿链路观察；
  - 连线标签按当前操作动态变化（如 `git commit` / `验证候选` / `合并 / 主线操作`），
    活跃关系带流动动画，未触发关系保持静态虚线/细线。


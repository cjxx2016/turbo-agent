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

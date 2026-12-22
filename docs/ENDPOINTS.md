# 端点配置、能力等级与槽位管理器（SlotManager）

客户端启动时只读取一份清晰的端点配置，把「本地可控服务」与「所有远端 API 服务」
统一交给 **SlotManager** 管理：

- 客户端最多只能有一个 `kind: "local"` 的本地可控服务（保留原有的重启/停止能力）；
- 远端 API（Kimi / DeepSeek / OpenCode / 任意 OpenAI 或 Anthropic 兼容服务）可以有任意多个；
- 每个端点都描述：连接方式（端口/类型/API 根路径）、模型、可用槽数、能力等级、
  客户端最大上下文（自动严格低于服务端上下文）；
- SlotManager 提供**查询**（`query` / `to_json` / 脚本 `manager_query`）和**申请**
  （`acquire` / 脚本 `manager_acquire`），申请时可以指定想要的能力等级（`min_tier`）
  以及端点/工具/视觉/上下文等约束。

## 1. 配置文件

### 1.1 位置与优先级

1. 命令行 `--endpoints FILE`
2. 环境变量 `TURBO_AGENT_ENDPOINTS`
3. `<repo>/.turbo-agent/endpoints.json`（`--duel` 时为 `--duel-repo`）
4. `<cwd>/.turbo-agent/endpoints.json`
5. `<cwd>/endpoints.json`
6. `<exe 所在目录>/endpoints.json`

找不到配置文件时，客户端会从原有启动参数（`--url/--model/--protocol` 等）生成一个
`local` 端点，行为与旧版一致；Web 控制台首次保存端点时会在
`<repo 或 cwd>/.turbo-agent/endpoints.json` 创建该文件。

示例见 `docs/endpoints.example.json`（仓库内工作配置 `.turbo-agent/endpoints.json`
针对本机 9005 端口 5 槽测试环境）。

### 1.2 结构

```json
{
  "version": 1,
  "local": {
    "id": "local",
    "label": "本地 llama-server",
    "enabled": true,
    "protocol": "openai",
    "scheme": "http",
    "host": "127.0.0.1",
    "port": 9005,
    "base_path": "/v1",
    "model": "qwen4-35b-a3b-ud-q4_k_xl",
    "reasoning_effort": "high",
    "temperature": 0.2,
    "slots": 5,
    "tier": 4,
    "context": 240000,
    "server_context": 0,
    "max_output": 32768,
    "tools": true,
    "vision": false,
    "priority": 10,
    "tags": ["local", "llama"],
    "control": {
      "restart_script": "",
      "stop_script": "",
      "mode": "duel",
      "pass_mode": true,
      "timeout_sec": 240
    }
  },
  "endpoints": [
    {
      "id": "deepseek",
      "label": "DeepSeek",
      "kind": "api",
      "enabled": true,
      "protocol": "openai",
      "scheme": "https",
      "host": "api.deepseek.com",
      "port": 443,
      "base_path": "/v1",
      "api_key_env": "DEEPSEEK_API_KEY",
      "model": "deepseek-chat",
      "slots": 4,
      "tier": 4,
      "context": 128000,
      "server_context": 128000,
      "max_output": 16384,
      "tools": true,
      "vision": false,
      "priority": 4,
      "tags": ["remote", "deepseek"]
    }
  ]
}
```

### 1.3 字段说明

| 字段 | 说明 |
|---|---|
| `id` | 唯一标识（字母/数字/`_`/`-`/`.`）；`local` 保留给本地端点 |
| `kind` | `local`（唯一、客户端可控制）或 `api`（远端 API） |
| `enabled` | 停用后不参与槽位申请与探测，但保留在配置中 |
| `protocol` | `openai`（`/chat/completions`）或 `anthropic`（`/messages`） |
| `scheme`/`host`/`port`/`base_path` | 连接信息；也可用 `base_url`/`url` 一次性给出（会覆盖这四项） |
| `model` | 请求使用的模型名 |
| `api_key_env` / `api_key` | 密钥来源：优先 `api_key`（支持 `${ENV}` 展开），否则读取环境变量；`api_key` 永远不会出现在 API/日志序列化结果里 |
| `slots` | 可用并发槽数（本地探测到 `total_slots` 时会取二者较小值） |
| `tier` | 能力等级 1..5（也接受 `basic/standard/advanced/expert/flagship` 或中文名，见第 2 节） |
| `context` | 客户端最大上下文（0 表示使用服务端窗口）；**始终自动低于服务端上下文** |
| `server_context` | 服务端/模型窗口声明值；本地端点在启动探测时用 `/props` 的 `n_ctx` 覆盖它 |
| `max_output` | 期望最大输出（`max_tokens`）；0 时按上下文自动推导 |
| `tools` / `vision` | 该端点是否支持工具调用 / 视觉输入（决定节点能力约束与 `view_image` 可用性） |
| `priority` | 同等级时的优先级（越大越优先） |
| `tags` | 标签，可用于查询/申请过滤 |
| `reasoning_effort` | 空字符串表示远端不发送该字段（本地默认沿用基础配置） |
| `temperature` | `< 0` 表示沿用基础配置 |
| `control` | 仅 `local` 使用：本地服务控制句柄，见 1.5 |

上下文规则（`EndpointSpec::effective_context()`）：

```
limit    = server_context - 1024        // 服务端窗口未知时 limit 不限
effective = min(context, limit)          // context<=0 时直接使用 limit
```

即客户端上下文永远比服务端窗口至少低 1024 token，并额外受 `context` 上限约束。
例如服务端 `n_ctx=262144`、配置 `context=240000` → `240000`；若只配
`context=300000` → 自动降到 `261120`。

### 1.4 启动流程

1. 解析命令行（`--endpoints FILE`、`--endpoint ID`、`--duel` 等）；
2. `init_endpoint_runtime()` 读取配置或从原有参数生成 `local` 端点，交给
   `SlotManager`；
3. 本地端点同步探测：`GET /props` 获取 `n_ctx`、`total_slots`，`GET /health`；
   `update_probe()` 写入 `server_context` / `probed_slots` 并重新钳制客户端上下文；
4. 启用的远端端点在后台线程探测 `GET <base>/models`（带鉴权头），结果写入健康状态；
5. 交互式主 Agent 使用选中的端点（默认 `local`，`--endpoint ID` 可指定远端）生成
   `AgentConfig`（连接、模型、上下文、预算、tools/vision、`remote_api=true`）；
6. `--duel` 或 `/power duel` 时，`SayDuelRuntime` 按 SlotManager 中每个启用端点的
   `slots_total` 注册 Say 槽位：
   - 本地端点：槽位 id `s0, s1, ...`（`--duel-slots N` 可进一步限制上限）；
   - 远端端点：槽位 id `<endpoint-id>-0, <endpoint-id>-1, ...`；
   - 每个 Say 槽位执行时都会 `SlotManager::acquire()` 租约、执行后 `release()`，
     因此 Web 控制台、脚本 `manager_acquire` 与 Duel 槽位共用同一份容量计数。

远端 API 采用 OpenAI/Anthropic 兼容流式请求：`https` 走 WinHTTP（系统 TLS/代理），
`http` 走 cpp-httplib；远端请求不会发送本地专用的 `cache_prompt`，也不会探测
`/props`、`/health`。

### 1.5 本地服务控制（重启/停止）

`local.control` 描述原项目中的本地服务控制能力：

| 字段 | 说明 |
|---|---|
| `restart_script` | 重启脚本（如 `switch-mode.bat`）。留空则回退到内置 `server_control::switch_mode(mode)` |
| `stop_script` | 停止脚本（如 `stop-server.bat`）。留空则回退到 `server_control::stop_server()` |
| `mode` | 重启时传给脚本的模式（如 `duel`/`daily`/`redblue`/`fast`） |
| `pass_mode` | 是否把 `mode` 作为参数传给 `restart_script`（默认 true） |
| `stop_arg` | 传 `"port"` 时把端点端口作为停止脚本参数 |
| `timeout_sec` | 重启后等待健康检查的超时（10..1800，默认 240） |

调用方式：Web 控制台 `POST /api/local/control`，请求体
`{"action":"restart"|"stop"|"probe","mode":"duel","vision":0}`；脚本输出写入
`<script>.control.log`。重启/停止后自动重新探测端点并刷新槽位元数据
（如果连接/槽数变化且旧槽位空闲，会热更新 Say 槽位；繁忙时给出警告并保留旧槽位）。

## 2. 能力等级（Tier）

等级 1..5，定义集中在 `tier_table()`（`src/runtime/slot_manager.cpp`），
Web 控制台与 `/api/endpoints` 直接展示同一份定义：

| 等级 | 名称 | 中文 | 定位 | 典型用途 |
|---|---|---|---|---|
| 1 | `basic` | 基础 | 小参数/本地轻量模型；低成本文本处理 | 预览、摘要、分类、格式化、简单问答 |
| 2 | `standard` | 标准 | 中等编码模型；明确指导下工作 | 单文件修改、脚本、文档、小型测试 |
| 3 | `advanced` | 进阶 | 强编码模型；开发者默认档 | 多文件功能实现、代码审查、常规调试、重构 |
| 4 | `expert` | 专家 | 专家级模型；跨模块与综合工作 | 架构设计、困难调试、候选综合/合并、主线评审、验证 |
| 5 | `flagship` | 旗舰 | 最强/最贵模型；最终决策 | 任务规划、目标质量策略、最终仲裁、高难度决策 |

辅助接口：

- `parse_tier(json, fallback)`：接受整数、数字字符串、英文名（含 `low/medium/high/pro/max`
  等别名）与中文名（基础/标准/进阶/专家/旗舰）；
- `tier_for_role(role)`：`assistant/planner/strategy/judge/arbiter → 5`；
  `reviewer/verifier/synthesis/merge/architect → 4`；开发者视角 → 3；
  `tester/doc/summarizer → 2`；`preview/classifier → 1`；
- `tier_table()`：机器可读定义，包含 `summary`、`capabilities`、`use_cases` 等。

### 2.1 节点申请槽位

蓝图节点可设置：

- `endpoint`：指定端点 id（如 `deepseek`、`local`）；空表示自动；
- `min_tier`：最低能力等级 0..5（0 表示不限）；
- `caps`：额外能力约束（如 `{"vision": true}`）。

`assistant.nl` 启动节点时把它们合并为 Say 运行时所需 caps
（`min_tier` → 槽位 `caps.tier >= min_tier`，`endpoint` → 槽位 `caps.endpoint == endpoint`），
`slot_acquire()` 只会拿到满足条件的槽位；没有任何槽位满足时会立即报出清晰错误，
而不是无限等待。SlotManager 申请接口（C++/脚本 `manager_acquire`）在同样约束上
还支持 `max_tier`、`needs_tools`、`needs_vision`、`min_context`、`tag`、
`preferred_id`/`strict_preferred`、`prefer=cheapest|strongest`、`wait_ms`
（`0` 不等待、`>0` 限时等待、`<0` 等到有空槽或取消）。

## 3. SlotManager 接口

`src/runtime/slot_manager.h/.cpp`（`ta-runtime` 静态库，仅依赖 nlohmann/json）：

```cpp
// 查询
std::vector<EndpointInfo> query(const SlotQuery & q) const;
std::vector<EndpointInfo> list() const;
bool get(id, EndpointInfo & out) const;
bool local(EndpointInfo & out) const;
nlohmann::json to_json() const;   // {tiers, endpoints, local}

// 申请 / 释放
bool acquire(const SlotAsk & ask, SlotGrant & grant);
void release(const SlotGrant & grant);

// 配置 / 探测
bool add(const EndpointSpec & spec, std::string & err);
bool upsert(const EndpointSpec & spec, std::string & err);
bool replace_all(const std::vector<EndpointSpec> & specs, std::string & err);
bool remove(id); bool set_enabled(id, enabled);
void update_probe(id, healthy, server_context, total_slots, error);
```

脚本中可使用：

- `manager_state()` → 同 `to_json()`；
- `manager_query({min_tier, max_tier, id, kind, tag, needs_tools, needs_vision, min_context, only_available})`；
- `manager_acquire({min_tier, preferred_id, strict_preferred, needs_tools, needs_vision, min_context, tag, prefer, wait_ms, owner})`
  → `{ok, token, endpoint_id, tier, endpoint}`；
- `manager_release(token)`。

Web 控制台 API：

- `GET /api/endpoints`：等级表 + 端点列表 + 本地端点 id；
- `POST /api/endpoints/save`：`{"endpoint":{...}}` 新增/更新并写回配置文件；
- `POST /api/endpoints/delete`：`{"id":"..."}` 删除远端端点（本地端点不能删除，只能停用）；
- `POST /api/endpoints/probe`：`{"id":"..."}` 或 `{}`（探测全部启用端点）；
- `POST /api/local/control`：`{"action":"restart"|"stop"|"probe", ...}`。

## 4. 命令行

```bat
turbo-agent --endpoints .turbo-agent/endpoints.json --endpoint deepseek --task "..."
turbo-agent --duel --duel-repo D:\work\repo --endpoints .turbo-agent/endpoints.json
```

- `--endpoints FILE`：指定端点配置文件；
- `--endpoint ID`：交互式主 Agent 使用指定端点（默认本地端点）；
- `--duel-slots N`：限制本地端点参与 Duel 的槽位数；不指定时使用端点配置的槽数；
- 交互式控制台中 `/power 3槽迭代`（或 `/power N`）**不会重启本地服务**，也不会调用
  `switch-mode.bat`：只要配置中所有启用端点的可用槽位总数 **大于 3**，就直接使用当前
  已连接的服务启动 3 槽迭代；可用槽位数 ≤ 3 时返回明确提示（需调整端点配置的
  `slots`/启用状态）。
- `--url` / `--protocol` / `--model` / `--temp` / `--effort` / `--max-tokens` /
  `--budget` 显式传入时覆盖配置文件中选中端点的对应字段。

## 5. 示例：本机 5 槽测试环境（9005）

`.turbo-agent/endpoints.json` 已配置：

- `local`：`http://127.0.0.1:9005/v1`，模型 `qwen4-35b-a3b-ud-q4_k_xl`，
  `slots=5`，`tier=4`，`context=240000`（服务端探测 262144 → 自动保持低于服务端）；
- `kimi` / `deepseek` / `opencode` 示例远端端点默认停用，配置好对应
  `KIMI_API_KEY` / `DEEPSEEK_API_KEY` / `OPENCODE_API_KEY`（或 Web 中填写密钥）并启用即可
  参与槽位分配。

## 6. 已知边界

- 远端端点的 `/models` 探测失败（网络/密钥/该 API 不提供列表）会被标记为不健康，
  但在 Web 中仍可查看配置；处理方式同本地：修正配置后重新探测或修改后保存。
- `https` 依赖 Windows 系统证书与代理设置（WinHTTP）；无 OpenSSL 依赖。
- 远端能力（tools/vision）由配置声明，启动探测不会覆盖；请按模型实际能力设置。
- 本地端点只能有一个；如需切换本地服务，修改该条目的 host/port/model/control 即可。

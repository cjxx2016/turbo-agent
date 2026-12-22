# Duel 轮次终止、主线视图与 promote 失败诊断

本文记录 Duel（多槽迭代）的轮次语义、`idle_limit` 的退出条件、
synthesis 更新主线（`project_synthesis_prepare` / `project_synthesis_commit` /
`project_finalize`，以及仅保留给测试/旧调用的 `project_promote` C++ 包装）
失败原因，以及如何在 Duel 运行期间把工作区切到
`ta/main` 查看主线。文末附 2026-12-11 实际运行「只迭代了 2 轮就结束」的
定位。

## 1. 设计语义

- Duel **没有固定轮次上限**。`assistant.nl` 的主循环是 `while 1`。
- 默认结束条件：
  1. 用户取消（`/stop`、`cancelled()`）；
  2. 可选的 `idle_limit`：连续 N 个批次没有任何候选成功更新主线后停止。
     当前默认 `idle_limit = 0`，即**无限**，只由用户 `/stop` 结束；正数才启用
     自动停止（service 配置传入，不硬编码在脚本）。
- “没有更新主线”包括可重试的候选级结果：`no_changes`、
  `requirements_failed`（合规失败）、`merge_conflict`（自动合并仍失败）。
  基础设施/git 状态失败（`mainline_view_*`、`gate_failed`、`commit_failed` 等）
  显式停止，不伪装成 idle。

产生 2026-12-11 日志的旧版（当时 `idle_limit=2`）把 **所有** `promote` 失败都当作
`batch_promoted = 0`，因此 `mainline_checked_out`、`gate_failed` 等基础设施
问题会像“没有改动”一样累计 `idle`，两次后就静默退出。这是当时只走了
2 轮的直接原因之一。

当前版本已经区分：

- `no_changes` → 合法的 idle；
- `mainline_view_dirty` / `mainline_view_blocked` / `mainline_view_unreadable`
  → 显式 `promote_error`，停止循环并显示原因，不计入 idle；
- 视图刷新失败（CAS 后）→ 主线已经前进，但返回
  `mainline_view_refresh_failed`（`after`/`tag` 有效），停止并提示修复；
  修复后重新提交任务即可继续。

## 2. 2026-12-11 实际运行定位（旧版 guard）

运行目录：

```text
D:\models\qwen4-35b-a3b\workspace
```

控制台尾部的关键行：

```text
[duel] assistant batch 2 completed: dev3 -> dev2
[duel] assistant pair review: dev1 vs dev3
[duel] assistant mutual review: dev1 <-> dev3
[duel] assistant judge pair: dev1 vs dev3
[duel] assistant pair dev1 vs dev3 -> dev3 ok=0 mainline=
[duel] assistant batch 2 promoted=1 idle=2 pending=dev2
```

`ok=0 mainline=` 表示旧版 `project_promote` 返回失败；`mainline` 只在成功时
赋值，所以为空。最终 `idle=2` 触发退出。状态里：

```json
"mainline_commit": "75487189dc41266d045af2ae7c16a83ceb7c3c7f",
"merged": 1,
"rounds": 2
```

注意：

- `promoted=1` / `merged=1` 是**累计成功 promote 数**，不是本批次成功数；
- `rounds=2` 是退出时的批次索引（脚本从 0 开始），实际执行了 batch 0/1/2；
- 只有 batch 0 的候选真正进了主线；batch 1、2 的 promote 都失败了。

### 2.1 旧版根因：主线被 checkout 就直接拒绝

旧版 `DuelProject::promote` 在提交候选前有一道保护：如果 `ta/main` 正被
任意 worktree checkout，它拒绝更新 ref，返回
`reason=mainline_checked_out`。原因是直接 `update-ref` 只会移动 ref，不会
更新该 worktree 的 HEAD/index/文件内容。旧逻辑在
`src/app/duel_project.cpp` 的 `promote()` 中：

```text
git worktree list
-> 发现 "branch refs/heads/ta/main"
-> reason = "mainline_checked_out"
-> return false（尚未 commit 候选）
```

本次运行的 reflog：

```text
7548718 HEAD@{2026-12-11 18:14:23 +0800}: checkout: moving from master to ta/main
```

`git worktree list` 也显示根工作区：

```text
worktree D:/models/qwen4-35b-a3b/workspace
HEAD 75487189dc41266d045af2ae7c16a83ceb7c3c7f
branch refs/heads/ta/main
```

因此：

- 18:01 左右 batch 0 的 `dev2` promote 成功，主线变成 `7548718`
  （tag `ta/duel/good/r0-dev2`）；此时根工作区还在 `master`。
- 18:14:23 根工作区被切到 `ta/main`。
- 之后 batch 1、2 的 `project_promote` 都在 commit 之前返回
  `mainline_checked_out`；主线不再前进。
- 旧脚本没有区分失败原因，两次 `batch_promoted=0` 让 `idle` 达到 2，循环退出。

### 2.2 候选工作没有丢失，但也没有提交

失败发生在 `commit_all` 之前，所以候选的改动仍在 worktree 的 index 里：

```text
dev1: M  voxel-pagoda-garden.html
dev2: A  _check.mjs, M  voxel-pagoda-garden.html
dev3: A  pagoda.html
```

`ta/duel/dev3` 的 HEAD 仍是 `1fe7a3c`（把主线 merge 进候选的提交），其 tree
里没有 `pagoda.html`；这证明 promote 没有走到 commit。不要因为
`git diff ta/main...ta/duel/dev3` 为空就认为候选没改动——改动是工作区/
index 状态，不是分支提交。

### 2.3 现在的行为：干净的主线视图可以继续 promote

`ta/main` 是 ref，工作区是某次 checkout 的快照。后台 promote 用
`update-ref` 移动 ref；如果工作区还 checkout 着 `ta/main`，它的 index/
working tree 仍指向旧 commit。旧版因此拒绝；现在改为在 CAS 成功后把该
工作区一起推进：

1. promote 前检查所有 checkout 着 `ta/main` 的 worktree（主线视图）；
2. 视图如果有 **tracked 未提交修改** → `mainline_view_dirty`，不提交候选；
3. 视图干净，或只有未与新增文件冲突的 untracked/ignored 文件 → 继续
   commit/merge/gate/CAS；
4. CAS 成功后，对每个仍在 `ta/main` 的视图执行
   `git read-tree -u -m <before> <merge_head>`；
5. `read-tree` 会更新 index/worktree，但不会像 `reset --hard` 那样覆盖
   untracked 文件；若新增路径与 untracked/ignored 文件冲突，preflight 返回
   `mainline_view_blocked`；
6. 如果 `read-tree` 本身失败（例如 `.git/index.lock`、文件被占用），主线已经
   前进，但 promote 返回 `mainline_view_refresh_failed`（`after`/`tag` 有效）；
   视图暂时落后，按提示修复后再继续。

因此：

- `git switch ta/main`（干净工作区）现在是受支持的查看方式；
- 视图在每次 finalize 后自动跟随新主线；
- 不需要为了让 Duel 继续而切回 `master`；
- 只想只读查看时，`git switch --detach ta/main` 也始终安全（detached HEAD
  不占用 `refs/heads/ta/main`，不会被自动刷新）。

## 2.4 需求切片与合规门

assistant 在 plan 之后调用 requirements 提取模型，把原始 TASK 和启用节点的
`NODE_PROMPT` 拆成结构化条目：

- `kind`：HARD / SOURCE / FACTUAL / FORMAT / FORBIDDEN / ACCEPTANCE；
- `hard`、`scope`/`agents`、`source`；
- 保存到 `run_dir/requirements.json`，每个新输入由 service 重置；
- 实现任务带对应 agent 的 requirements digest；互评同时看双方 digest；
  synthesis 看原始 TASK + 双方 digest + 当前主线，并在综合树中处理双方和主线
  的弱点；
- synthesis commit 后执行 `compliance_check`（@synthesis 使用全局+节点要求）：
  HARD 失败 → `requirements_failed`，不 CAS，合规意见写入双方 `PEER_FEEDBACK`；
  clean-side/solo 也走同一流程。

`requirements_failed` 可重试，不会被当作基础设施 fatal；连续 `idle_limit` 次
没有合并才停止。这样用户要求（例如指定来源、客观真实性、单文件格式、禁止项）
不会只停留在一次性 plan 或实现提示词里。

### 2.5 临时产物忽略与评估证据门槛

- `bootstrap` 把 `.turbo-agent/`、`.turbo-agent-tmp/`、`edgeprofile/`、
  `edge-profile/`、`edge_profile/`、`msedge-profile/`、`msedge_profile/`、
  `playwright-profile/`、`node_modules/`、`__pycache__/`、`.pytest_cache/`、
  `*.log` 写入共享 `info/exclude`，候选/合并提交不会带入浏览器 profile 或测试
  临时目录。提示词也要求临时文件只放系统 temp 或 `.turbo-agent/dev/<agent>/`。
- 空上下文评估报告要求 concise、有界；评估/总评若包含 `INCOMPLETE`、`验证缺失`、
  `未验证`、`无法验证/确认/判断`、`未实际/未运行`、`evidence unavailable` 等
  证据不足标记，脚本把 `FULL_WIN/FULL_LOSS` 安全降级为 `MIXED`（走主线合并而
  不是无条件覆盖/重置），且总评规则明确：当前主线存在 SELF 缺失或削弱的功能
  变更时不得判 `FULL_WIN`。

### 2.5 差异与冲突处理

候选级的差异不是 Duel 级基础设施故障：

- 每个 dev 的候选工作区跨轮保留，继续开发自己的版本；**不再每轮无条件
  workspace_reset 到主线**。只有评估判定为 FULL_LOSS（全败）的候选才会被
  reset/覆盖（两审互评一致全败，或 synthesis 判定候选相对当前主线全败）。
  MIXED（各有优缺点）的候选保留自己的成果，下一轮继续改进弱项。
- `project_diff` / `project_diff_stat` 以候选自己的起始基线（mainline 与候选
  HEAD 的 merge-base）为基准，即 `project_diff_base`。这样即使主线在本轮
  期间被另一对推进，仍在运行或等待配对的候选 diff 只显示它自己的真实增量，
  不会把新主线功能显示成删除。
- 所有完成的候选都必须进入比较/评估，不得因为主线已变化而直接丢弃。候选
  完成时不再强制 `workspace_sync` 合并主线；普通 `workspace_sync` 也移除了
  `-X ours`，冲突时 abort 并返回 `conflict=true`。
- 上一批的奇数候选（pending）继续保留到下一批与完成者配对（“奇数个等待下一次
  完成”）。它的 diff 仍相对自己的起始基线；synthesis/verify 看 `*_BASE` 与
  `CURRENT_MAINLINE`，把候选真实改进合入当前主线。
- 每次互评输出 `COMPARE=<MIXED|YOUR_FULL_WIN|PEER_FULL_WIN>`：MIXED（各有
  优缺点）时把优点融合进主线、缺点写回下一轮；一方 FULL_WIN 且不弱于当前
  主线时可直接采纳覆盖；FULL_LOSS/全败时被更强版本替代覆盖（工作区 reset
  到当前主线）。synthesis 输出
  `COMPARE_RESULT=<MIXED|FULL_WIN_ADOPTED|FULL_LOSS_KEPT|MERGED>` 与
  `FULL_LOSS_CANDIDATES=...`。
- 主线更新不再用 git merge 选一个 winner。synthesis 上下文直接读取 A/B 的
  worktree、起始基线和当前主线，在从当前主线重置的 synthesis worktree 中按
  内容合并/取舍/删除；必须在当前主线交付物上保留全部已有用户可见功能（不得
  用更窄的候选文件整文件覆盖）。
- synthesis 失败、无变化或 pre-verify 拒绝时主线不变，候选 commit 保留；
  意见写回双方 `PEER_FEEDBACK`，继续下一轮。
- verify 的决策规则包含"不得相对上一代主线回退"（No regression）；pre-verify
  必须对旧主线与 synthesis 交付物做功能对照，并运行一次主流程检查。
- C++ 兼容路径 `project_promote` 仍保留旧的 auto-merge（`-X theirs` 再
  `-X ours`）供测试/旧调用，但 NL 流程不使用它。

### 2.6 互评、synthesis 与合并后确认

质量判定不在 C++ 里做，也没有预置的检查脚本。流程是：

1. 两个候选完成互评后，不再由 judge 选一个赢家。assistant 的 `synthesize`
   上下文拿到 A/B 的 worktree 路径、diff、双方 review、当前主线、TASK/PLAN/
   requirements，在一个干净的 synthesis worktree（从当前主线 reset）里直接用
   工具编辑交付物：合并双方优点、修复双方和主线的弱点、删除坏内容。它不能简单
   复制一个候选，也不能把交付物换成测试工具或另一种产品。
2. synthesis 结束时必须给出：
   - `SYNTHESIS=MAINLINE`（主线已经最好，不改）；或
   - `SYNTHESIS=READY`（synthesis 树已修改；EVIDENCE 可选，独立 pre-verify
     会负责证据检查）。
   模型不应自行 `git commit`；host 会提交。若模型忘了最终标记，assistant 会就同一
   synthesis 会话追问一次协议行；仍缺失则按 MAINLINE 保留，不冒险推进。
3. READY 后 `project_synthesis_commit` 接受两种形态：未提交的编辑，或模型已经
   在 synthesis 分支上自行提交的 commit；**不移动主线**；
   然后按全局+节点 requirements 做 compliance，再过 pre-verify：
   - pre-verify 检查 synthesis 的精确树、旧主线和所有候选 worktree，实际运行它
     选择的命令/测试/浏览器；只有新树比旧主线在具体维度上明确更好才 KEEP；
     最终行必须是精确的 `VERDICT=KEEP` 或 `VERDICT=ROLLBACK`；
   - 只有 KEEP 才调用 `project_finalize` 做 view 复查、mainline CAS、tag 和视图
     刷新。拒绝时 `ta/main` 从未移动，候选 commit 保留在 worktree 中。
4. CAS 成功后 assistant 再跑一次 **合并后确认**（同一套 evidence/VERDICT 格式）。
   如果第二次确认返回 ROLLBACK，调用 `project_rollback` 把主线 CAS 回 `before`，
   打 `ta/duel/rollback/<short>` 标签，并把意见写回双方 `PEER_FEEDBACK`。
   因为主线只在 pre-verify KEEP 后才移动，即使第二次确认期间被取消、模型报错或
   回滚失败，`ta/main` 上留下的也是已经被 agent 明确确认过的精确树。
5. clean-side 和 solo 也走同一个 synthesis 流程（一个候选 + 主线），不再使用
   winner-takes-all 的 merge。

节点角色是上下文决定的：同一个 developer 在 `work` 上下文实现完整交付物，在
`review` 上下文互评，在 `self` 上下文自检；节点 role 只影响实现视角和 review
lens，不会让某个节点变成纯验证员或另一种交付物。所有 developer 竞争同一个用户
可见交付物和验收标准；文件布局/架构可以不同（除非任务明确要求同一文件）。

“提交到主线”的完整流程是：互评 → assistant synthesis → requirements 合规 →
对精确 synthesis 树的 agent KEEP → CAS → 合并后再确认。C++ 只提供
prepare/commit/finalize/rollback 这些无策略原语。

## 3. promote 失败原因表

`project_synthesis_prepare` 返回 `{ok, before, path, error}`；
`project_synthesis_commit` 返回 `{ok, commit, reason, error}`；
`project_finalize` 返回 `{ok, reason, error, before, after, tag}`。
C++ 兼容路径 `project_promote` 仍保留给测试/旧调用，但 NL host 不再暴露一步
CAS 的 promote。常见 host reason：

| reason | 含义 | 处理 |
|---|---|---|
| `no_changes` | 候选工作区干净，没有可提交内容 | 合法的 idle，等待下一批 |
| `mainline_view_dirty` | 某个 `ta/main` 视图有 tracked 未提交修改 | commit、`git stash -u`，或把该 worktree 切到别的分支 |
| `mainline_view_blocked` | 新主线要新增的路径与视图中的 untracked/ignored 文件冲突 | 移走/重命名该文件后重试 |
| `mainline_view_unreadable` | `git worktree list` / `git status` / 视图身份检查失败 | 看 `error`；修复 git 状态后重试 |
| `mainline_view_operation` | 视图中存在 index.lock、merge/rebase/cherry-pick/revert/bisect 等未完成操作 | 完成或 abort 该操作；删除残留 index.lock 后重试 |
| `mainline_view_internal` | 候选/integration 等内部 worktree 被切到了 `ta/main` | 把该内部 worktree 切回自己的分支；不要把 agent 工作区当视图 |
| `mainline_view_refresh_failed` | CAS 已成功，但视图 `read-tree` 失败 | 主线已前进；按 `error` 中的命令修复视图后继续 |
| `mainline_moved` | CAS 失败且主线已被其他操作推进 | 重新读取主线后重试 |
| `mainline_update_failed` | CAS 失败但主线未变（ref 锁/权限/hook 等） | 看 `error`；修复后重试 |
| `mainline_unresolved` | 无法解析主线 ref | 检查仓库/mainline 配置 |
| `candidate_unreadable` | 候选 worktree/状态无法读取 | 检查候选 worktree 和 git 状态 |
| `commit_failed` | git commit 失败（身份、钩子、权限等） | 看 `error`；修复后重试 |
| `integration_failed` | integration worktree 创建/reset 失败 | 检查 `.turbo-agent/duel/worktrees/integration` |
| `merge_conflict` | 自动 `-X theirs` 后仍无法合并 | 尝试另一候选；两侧都失败则写回 feedback、继续下一轮，不立即 fatal |
| `gate_failed` | 合并后 gate 命令失败 | 看 `error` 中的 gate 输出 |
| `mainline_checked_out` | **旧版**行为，当前代码不再返回 | 升级客户端；旧版需要把 worktree 切回非 mainline 分支 |

视图刷新失败时 `ok=false`、`reason=mainline_view_refresh_failed`，但
`after`/`tag` 仍然有效（主线已经前进）。这是唯一一种失败但 `after` 非空的
情况；脚本会把它当作硬错误停止，修复视图后再继续。

NL 层还会返回 `synthesis_mainline`（模型判断主线已最好）、
`synthesis_no_changes`（synthesis 树没有变化）、`proposal_rejected`（pre-verify 拒绝）、`rolled_back`
（post-verify 回滚成功）和 `rollback_failed`。前四者主线和候选不变，写入双方
`PEER_FEEDBACK` 并计 idle；`rolled_back` 也计 idle；`rollback_failed` 是硬错误。

## 4. 如何查看、确认与恢复

### 4.1 查看主线

干净工作区直接切：

```bat
cd /d D:\models\qwen4-35b-a3b\workspace
git switch ta/main
```

之后每次 promote 成功，工作区会自动更新到新主线。如果只想看某个历史快照、
不想让后台更新文件，用 detached：

```bat
git switch --detach ta/main
```

也可以完全不切换：

```bat
git show ta/main:voxel-pagoda-garden.html
git log --oneline ta/main
```

### 4.2 确认状态

```bat
cd /d D:\models\qwen4-35b-a3b\workspace
git worktree list
git status --short --untracked-files=no
git reflog --date=iso -10
git log --oneline --all --decorate -20
```

如果 `git status` 在 `ta/main` 视图里显示 tracked 修改，promote 会返回
`mainline_view_dirty`，直到你 commit/stash/切换分支。

### 4.3 恢复

- **视图 dirty**：先 `git stash -u`（或 commit、或 `git switch master`），
  再重新提交任务。
- **视图有未完成操作（`mainline_view_operation`）**：完成或 `--abort` 当前
  merge/rebase/cherry-pick/revert/bisect；如果是残留的 `.git/index.lock`，
  确认没有其他 git 进程后删除。
- **内部 worktree 占用主线（`mainline_view_internal`）**：把该候选/
  integration worktree 切回它自己的分支；不要让 agent 工作区 checkout
  `ta/main`。
- **视图路径冲突**：把 `error` 里指出的 untracked/ignored 文件移走/改名，
  再重试。
- **`mainline_update_failed`**：主线没有移动，通常是 ref 锁/权限/hook 问题；
  看 `error`，修复后重试。
- **刷新失败（`mainline_view_refresh_failed`）**：主线已经前进，视图暂时
  落后。按日志中的命令执行（把 `<before>`/`<after>` 换成实际 hash）：

  ```bat
  git -C "<view-path>" read-tree -u -m <before> <after>
  ```

  不要用 `git reset --hard` 修复：它可能覆盖 untracked 文件。修复后再继续。
- 如果旧版已经因为 `mainline_checked_out` 退出：把根工作区切回 `master`
  后重新输入任务；候选 worktree 中的 staged 改动会保留。

**视图 worktree 不要是 turbo-agent 的安装目录**：自动刷新会改写其中的
tracked 文件，虽然不会覆盖 untracked，但运行中的 exe/脚本不应放在被反复
checkout 的目录里。

## 5. 实现变更

C++（`src/app/duel_project.cpp`）：

- 解析 `git worktree list --porcelain` 的完整块，识别 checkout 着
  `refs/heads/ta/main` 的 worktree，跳过 prunable；
- 提交前和 CAS 前各检查一次视图：路径/仓库身份、symbolic HEAD、
  index.lock/未完成操作、tracked 修改；CAS 前还检查新增/重命名/类型变更路径
  是否与视图中的 untracked/ignored 文件（含 dangling symlink）冲突；
- 候选的 `no_changes` 改为基于 `before...HEAD` 的候选侧 diff，并在候选已
  commit（上一次 promote 在 commit 后失败）时复用 HEAD，避免候选被误判为
  `no_changes` 而“卡住”；`is_clean` 显式使用 `--untracked-files=normal`；
- CAS 成功后用 `read-tree -u -m` 刷新视图；刷新失败返回 false +
  `mainline_view_refresh_failed`，但保留已推进的 `after`/`tag`；
- 原因名：`mainline_view_dirty`、`mainline_view_blocked`、
  `mainline_view_unreadable`、`mainline_view_operation`、
  `mainline_view_internal`、`mainline_view_refresh_failed`、
  `mainline_update_failed`；另有非 git 的 `requirements_failed`
  （合规失败、可重试）；旧名 `mainline_checked_out` 仅用于兼容历史日志。
- `RequirementStore`：`run_dir/requirements.json`，按 agent scope 过滤并生成
  digest；assistant 通过 `requirements_import/for/digest` 使用。
- `BlueprintNode` 增加 `enabled`/`caps`/`requirements`；`slot_add`/`slot_remove`/
  `agent_remove` 提供动态槽位与节点生命周期（remove 默认 drain）。

脚本（`scripts/duel/assistant.nl`）：

- `pair` / `solo` 日志打印 `reason` 和 `error`；
- 非 `no_changes` 失败发出 `promote_error` 并停止，不计入 idle；
- 候选同步 best-effort，失败不再 `reset`，避免丢弃候选未提交的改动；
- 互评前直接对当前主线求 diff。

网页（`src/app/blueprint.cpp`）：

- `promote_error` 显示到 assistant 节点与详情面板。

## 6. 相关代码与验证

- `scripts/duel/assistant.nl`：主循环、配对、`idle_limit`、promote 调用。
- `src/app/duel_project.cpp`：`promote()` 的 git 事务、主线视图检查与刷新。
- `src/workspace/git_repo.cpp`：`is_clean`、`commit_all`、`merge`。
- `tests/say_tests.cpp`：干净视图 refresh、dirty 视图拒绝、untracked 冲突拒绝、
  SayDuelService 端到端视图 promote。
- `docs/SAY-RUNTIME.md`：Duel 脚本绑定与整体流程。

## 7. 通用快速测试套件与运行时冒烟

- 流程管理由 assistant 的 `TEST_SUITE_POLICY` 与 developer 的
  `test_hint()` 贯穿：开发、互评、总评建议、合并各阶段提示词均携带同一份
  测试协议。若 TASK/需求自身规定了测试方案或目录约束，以用户要求为准，助理
  与 agent 再决定如何适配/扩展内部快速套件。
- 标准位置：工作树/仓库根目录 `tests/`，入口 `tests/run.cmd`（cmd 中也可用
  `cmd /d /c tests/run.cmd` 从根目录执行）。入口必须运行全部活跃的按主体功能
  分块的用例，打印逐用例 PASS/FAIL 与汇总，仅全部通过时退出码为 0；用例须
  快速、确定性、本地、直接调用实现接口/导出逻辑，不使用截图或模拟点击；
  `tests/` 是辅助跟踪文件，不破坏 TASK 对交付物本身（如单个自包含文件）的约束。
- 行尾健壮性：测试读取源码/交付物文本时须对 CRLF/LF 不敏感（剥离或规范化回车）；
  DuelProject bootstrap 对新仓库设置本地 `core.autocrlf=false`，避免同一提交在
  工作树（LF）通过、在 Windows checkout/archive（CRLF）失败。Prompts 与
  bootstrap 代码同步约束。
- 套件随迭代演化：新增/修改功能创建或调整对应用例，接口契约变更调整用例，
  移除陈旧用例，修复缺陷补回归用例，禁止删除或弱化失败用例来伪造通过；
  开发完成、评估双方、合并 staging 都要求完整套件通过。
- Host 绑定 `project_run_tests(scope)` 在工作树（agent id 或 `@synthesis`）中
  运行 `tests/run.cmd`（120 秒上限，返回 ok/exists/exit_code/timed_out/output）。
  NL 流程用它做：迭代实现后校验（失败给一次有界修复轮，仍失败则本轮不进入
  主线/互评）、首次/FULL_WIN 主线采纳前校验、合并 staging 提交前校验。
- 网页/HTML 交付物额外保留 `scripts/duel/web_smoke.cjs` 有界 headless Edge
  冒烟（`duel_tool_path` 暴露路径），作为附加运行时检查而非快速套件替代。
  冒烟会在页面脚本执行前注入 `error`/`unhandledrejection` 监听，即使页面
  自己调用 `error.preventDefault()` 并显示 UI 错误层也能捕获（`page_error_event`），
  同时检查点击后是否出现可见错误文案（`visible_error_text`）；点击主按钮后
  不再额外发送 Space（避免把已开始的游戏切到暂停）。
- 工具调用次数不再按上下文或阶段设置硬性轮数上限；效率由提示词约束，仅在
  单次任务达到高时间成本上限时兜底。统一配置为 `AgentConfig::max_task_seconds`
  （CLI `--task-time-limit N`，默认 1800 秒 = 30 分钟，0 表示不限制）；达到时间
  预算后进入 `budget_wrapup()` 有界收尾：降低思考强度、压缩证据摘要并要求模型
  按上下文 `wrapup_hint` 输出最终协议标记，不承担正确性判定。`--max-iters N`
  仅保留为可选的显式硬上限（默认 0 = 不限制），`shared-eval`/`work`/
  `mainline-merge` 等上下文不再使用硬编码轮数预算。
- 停滞兜底（通用）：完全相同参数的工具调用超过 3 次仍被模型反复重发时返回
  纠错提示；继续重发超过 6 次则提前结束该任务并进入 `budget_wrapup()` 有界
  收尾，避免在重复调用上耗尽 30 分钟预算（不是总调用次数上限）。
- 无变化迭代拦截（通用）：`dev_commit` 返回 `changed` 标记；若本轮没有任何
  文件变化，先给一次有界“必须实际实现并编辑交付物/测试”的补做轮，仍无变化
  则跳过该迭代不进入主线/互评。主线采纳（`adopt_candidate`）也拒绝与当前主线
  tree 完全相同的候选，保证每次主线更新计数都对应真实内容变化。
- 兼容模型把工具调用写成文本的情况（通用）：若 OpenAI 兼容服务返回的助手
  content 中没有结构化 `tool_calls`，但包含完整 Qwen 风格
  `<tool_call><function=name><parameter=arg>...</parameter></function></tool_call>`
  块，则在 agent loop 中解析为正常工具调用并继续执行，而不是误当作最终回答。
- 视觉/呈现类任务的实际观察验收（由助理按任务动态规划）：助理战略环节新增
  `VERIFICATION_PLAN` 输出，依据 TASK/USER_GOAL/USER_REQUIREMENTS 决定该任务
  需要什么验收方式；对视觉/美术/渲染/UI/动画/场景类交付物明确要求实际截图观察
  （`scripts/duel/web_shot.cjs` 生成 PNG，再用 `view_image` 查看），并要求开发、
  互评、主线评估、合并各阶段都执行；共享互评新增必填
  `SELF_VISUAL_EVIDENCE`/`PEER_VISUAL_EVIDENCE`，主线评估新增
  `VISUAL_COMPARISON`。运行时指标由增强的 `web_smoke.cjs` 的 `perf` 块
  （load/fps/worstGap/longTasks/heap/renderBytes）提供，严重卡顿直接失败；
  评估/合并必须把性能回退、杂乱/错误方块等可见缺陷视为缺陷，合并变慢或变乱
  未修正必须 `MERGE=FAILED`。

## 8. 助理目标质量策略（动态提示词）

- 助理在提取 USER_GOAL/USER_REQUIREMENTS 与规划后、启动开发者前增加一个通用的
  “目标质量策略师”思考环节（`strategy-<sid>` context），只依据当前任务的
  TASK/USER_GOAL/USER_REQUIREMENTS 推导本任务专属的质量策略，不从其它任务类型
  导入固定检查项；输出 `GOAL_DIMENSIONS`、`EXCELLENCE_BAR`、`EVALUATION_GUIDE`、
  `MERGE_GUIDE`、`ITERATION_GUIDE`，并写入 briefing 的 `GOAL_QUALITY_STRATEGY`。
- developer/evaluator/merge 提示词只保留通用规则并引用 briefing 中对应的动态
  策略（不再把视觉/表现类词或具体状态名写死）：开发按 ITERATION_GUIDE 做高影响
  版本跃迁；评估按 GOAL_DIMENSIONS/EXCELLENCE_BAR 衡量与目标的距离、识别回退并
  产出 3-5 条高影响路线图；主线评估选择 `MERGE_BASE` 并列出保护/移植项；合并
  按 MERGE_GUIDE 完整保留并验证目标维度上的已有优势。
- 合并耗时不能靠放大时间预算解决：所有上下文恢复默认 1800 秒时间预算；合并成本
  通过助理规划的 `ARCHITECTURE_GUIDE`/模块接口约定、互评后双方基线同步到主线，
  以及“可合并性差时强制判胜负而非 MIXED”的判定规则来控制。
- 互评并把结果合入主线后（FULL_WIN 采纳、FULL_LOSS 主线胜出、或 MIXED 合并成功），
  评估方会调用 `workspace_reset` 把参与互评的两个开发者工作树/分支同步为当前主线
  完全相同版本；两人后续都从该最新版本出发，先独立思考再各自迭代，避免分支长期分叉
  与重复大移植。
- 互评与主线评估新增模块化/可移植性评估：`SELF_MODULARITY`/`PEER_MODULARITY`、
  `PAIR_MERGE_DIFFICULTY`、`MERGE_DIFFICULTY`；只有接口清晰、增量能力可干净移植
  (EASY/MEDIUM) 才允许 MIXED/合并；接口纠缠或难度 HARD 时直接判 FULL_WIN/FULL_LOSS。

## 9. 3D 岛屿用例的正向迭代：根因分析与调整（2026-12-21）

3 槽竞争迭代在贪吃蛇（2D canvas + 纯逻辑测试）上基本能稳定正向迭代，但在 3D 岛屿
（three.js / WebGL 单文件大型交付物）上会出现「不前进 / 反复回退 / 最终不如单次实现」
的现象。定位到以下根因并做了对应调整：

### 9.1 根因

1. **无头浏览器无法创建 WebGL 上下文（最直接的门禁失败）**
   - `web_smoke.cjs` / `web_shot.cjs` 以 `--disable-gpu` 启动 headless Edge，且没有
     启用软件 WebGL（SwiftShader）。3D 页面创建 `webgl` 上下文失败并抛异常 /
     `canvas_blank`，而 2D 贪吃蛇只用 `2d` canvas 不受影响。
   - 结果：每个 developer 迭代的 `project_run_smoke` 都失败，进入 repair 后仍失败，
     该轮直接「skipping mainline/pair this iteration」；主线永远不动。
   - `web_shot.cjs` 用 `file://` 打开本地文件，ES modules / importmap / 本地纹理
     fetch 被 CORS 拦截，3D 截图空白或指标失真。
2. **文本模型没有视觉，评估规则变成了「自动否决」**
   - 本地 `qwen4-35b-a3b` 是纯文本模型，`view_image` 不可用；旧提示词要求评估方
     「conservative: do not award FULL_WIN or MIXED to unverified visual changes;
     prefer FULL_LOSS/mainline」，导致几乎所有 3D 视觉改进都无法被采纳，迭代停滞。
   - 同时 `web_shot` 对 3D 页面截不到真实画面，连客观指标都没有。
3. **功能正向性没有硬约束，合并/胜出会丢功能**
   - 只有 `tests/run.cmd` 与通用 smoke 门禁，没有「已交付用户可见功能清单」的
     跨版本继承机制；候选被 FULL_WIN/FULL_LOSS 覆盖、或 MIXED 合并时只参考
     preferred 候选，可能丢掉另一个候选的独特功能/探针。
   - 各路径门禁不一致：`mainline_flow` FULL_WIN 只跑 tests 不跑 smoke/features；
     `merge_into_mainline` 不跑 smoke；pair MIXED 合并只把 preferred worktree
     给合并 worker，peer 的独特能力容易丢失。
4. **软件渲染下的性能阈值误杀**
   - headless 软件 WebGL 帧率比 GPU 低 10–100 倍，旧 `fps < 8` / 卡顿 1500ms /
     加载 20s 阈值会把正常 3D 场景判成性能失败，迫使模型删场景内容来「过门禁」。

### 9.2 调整

1. **浏览器工具适配 3D**
   - `web_smoke.cjs` / `web_shot.cjs` 统一通过 `static_server.cjs` 以 loopback HTTP
     提供交付物（ES modules/本地资源可用），并启用
     `--use-angle=swiftshader --enable-unsafe-swiftshader --ignore-gpu-blocklist`；
   - 返回 `glInfo`（含 SwiftShader 识别）、`softwareGl` 标记、`failedRequests`、
     `features`、`pageErrors`；只有 `console.error/assert` 算错误（warning/log 只作证据）；
   - 软件渲染下放宽帧率（≥1fps）、卡顿（≤6s）与加载（≤45s）阈值；GPU/2D 场景阈值不变；
   - 交互输入演练（拖拽/滚轮/WASD/方向键）以暴露只在输入路径触发的异常。
2. **客观可视化证据取代「无视觉即否决」**
   - `web_shot.cjs` 返回 `glInfo` + 构图指标：`width, height, fgCoveragePct,
     topEdgeFgPct, smallIslands, largestComponentPct, colorBuckets` 与 PNG 路径；
   - 提示词改为：无视觉模型必须记录 PNG 路径 + 指标并声明语义评估 pending/unverified，
     但以「功能/特性探针/性能/渲染指标」作为可比较证据；把空白/近空渲染、
     顶边严重裁切、`smallIslands` 激增（杂乱）、`colorBuckets`/主体占比骤降、
     探针丢失视为回归；仅在存在此类回归时否决，不再因缺少视觉自动否决 3D 改进。
3. **可继承功能清单 `tests/features.json`（正向迭代硬门禁）**
   - 浏览器/UI 交付物维护 `tests/features.json`：`{id, desc, probe}` 数组（或
     `{"features":[...]}`），`probe` 是在页面中求值的 JS 表达式，功能存在且可用时为真；
   - `web_smoke.cjs` 自动发现（或 `--features` 指定）并执行全部探针，
     `feature_probe_failed` 视为失败；主机 `project_run_smoke` 自动传入该清单；
   - `project_features_check(scope, compare)` 主机接口：读取 mainline（git）与候选/
     synthesis/peer worktree 的清单，要求 `scope` 保留 compare 范围内所有 active 探针
     （目标缺失清单而 compare 存在时同样失败）；
   - 门禁接入所有主线移动路径：
     - 首次主线采纳：tests + smoke；
     - `mainline_flow` FULL_WIN：tests + smoke + features⊇mainline；
     - pair `try_mainline_after_pair` FULL_WIN：adopt 前 tests + smoke +
       features⊇mainline，adopt 后 smoke 失败则 rollback；
     - pair/mainline MIXED 合并：staging tests + smoke + features⊇(mainline + 候选)；
   - pair 结论若为 FULL_WIN/FULL_LOSS，但胜者清单缺失败者的 active 探针，自动降级为
     MIXED（保留双方 worktree）走合并流程，避免覆盖丢功能；
   - 合并 worker 在 MIXED pair 时同时获得两个候选 worktree 作为只读来源，并必须
     对双方 `tests/features.json` 取并集；测试/探针不可删除或弱化来伪造通过。
4. **门禁一致化**
   - 所有 adopt/merge/finalize 路径统一 tests + smoke(+features)；
   - 无变化候选仍被拒绝（`no_changes`），每次主线更新都对应真实内容变化；
   - 固定能力需求没有可用槽位时 `say::Runtime::acquire_index` 立即报错（此前 caps
     不匹配时可能永久等待），避免节点因 `min_tier`/`endpoint` 分配错误卡死。
5. **验证方式**
   - 3D 交付物：`node scripts/duel/web_smoke.cjs <html>` 应 `ok:true` 且带
     `glInfo.webgl=true`、`perf.softwareGl=true` 与 `features` 结果；
     `web_shot.cjs <html> <png> 2500` 指标可对比前后版本（示例：voxel 宝塔页
     `fgCoveragePct≈83.6, largestComponentPct≈67, colorBuckets≈250`，空白页则接近 0）；
   - 5 槽测试环境：`--endpoints .turbo-agent/endpoints.json`（9005，5 槽，`context=240000`
     自动低于服务端 262144），Duel 自动注册 `s0..s4` 槽位并由 SlotManager 租约管理。

### 9.3 仍存在的边界

- 纯文本模型无法做真正的语义审美判断：`VISUAL_EVIDENCE` 中语义部分仍是
  pending/unverified；要获得语义视觉评审，可在端点配置中启用带 `vision: true` 的
  远端模型并分配给评审/合并节点（蓝图中按节点指定 `endpoint`/`min_tier`）。
- 单文件大型 3D 交付物的 MIXED 合并仍取决于合并 worker 的工程质量；features/tests
  门禁保证「不丢功能、不坏运行」，但不保证每次合并都能提升美术品质。

// Assistant agent: initial planning/briefing and launch of the independent
// developer loops.
//
// The workflow policy lives here and in developer.nl:
//   - every developer (自己的视角) owns its worktree and keeps iterating;
//   - after each implementation round a developer either locks mainline to
//     compare/merge with it, or pairs with another waiting developer;
//   - blank-context evaluations produce two reports + one total verdict
//     (FULL_WIN / FULL_LOSS / MIXED); mainline is only overwritten on
//     FULL_LOSS evaluation results, never dropped because of a sync issue;
//   - cross-agent coordination (mainline lock, waiter/pair rendezvous,
//     report exchange) is implemented by host primitives in C++.

start(input)
    let sid = host_call("submission_id")
    env_set("sid", sid)

    func ensure_workspace(id)
        let ws_info = host_call("workspace_alloc", id)
        return ws_info["path"]
    end

    func enabled_nodes(nodes)
        let out = array_new()
        forin(node, nodes)
            if node["enabled"] != 0
                out = array_push(out, node)
            end
        end
        return out
    end

    // Merge the node's explicit caps with its endpoint / minimum capability
    // tier so the Say slot pool only hands it endpoints matching the request
    // (min_tier maps to slot caps.tier; endpoint maps to slot caps.endpoint).
    func node_req_caps(node)
        let caps = node["caps"]
        let mt = node["min_tier"]
        if mt <= 0
            mt = 1
        end
        if mt > 5
            mt = 5
        end
        caps["min_tier"] = mt
        let ep = node["endpoint"]
        if host_call("str_len", ep) > 0
            caps["endpoint"] = ep
        end
        return caps
    end

    func ensure_nodes()
        let all_nodes = host_call("blueprint_nodes")
        let nodes = enabled_nodes(all_nodes)
        forin(node, nodes)
            let id = node["id"]
            let src = node["script"]
            let slot = node["slot"]
            let caps = node_req_caps(node)
            if agent_has(id)
                agent_reload(id, src)
                agent_set_slot(id, slot)
                agent_set_caps(id, caps)
            else
                agent_create(id, src, slot, caps)
            end
            ensure_workspace(id)
        end
        return nodes
    end

    func ask_slot(prompt_text, ctx_name)
        context_create(ctx_name)
        context_switch(ctx_name)
        let ask_lease = slot_acquire(10)
        let ask_text = slot_run(ask_lease, prompt_text)
        slot_release(ask_lease)
        context_switch("default")
        return ask_text
    end

    func clip(text, limit)
        let clip_n = host_call("str_len", text)
        if clip_n <= limit
            return text
        end
        let clip_half = limit / 2
        let clip_head = host_call("str_substr", text, 0, clip_half)
        let clip_tail = host_call("str_substr", text, clip_n - clip_half, clip_half)
        let clip_omit = clip_n - limit
        return clip_head + "\n... [truncated " + clip_omit + " chars] ...\n" + clip_tail
    end

    func node_specs(nodes)
        let out = ""
        forin(node, nodes)
            out = out + node["id"] + " [" + node["role"] + "]\n" +
                host_call("node_prompt", node["id"]) + "\n\n"
        end
        return out
    end

    func test_policy()
        return "FAST TEST SUITE POLICY (required process for every agent, generic for any task type):\n" +
            "- Tracked location and entrypoint: every developer maintains a modular test suite in repository/worktree root directory tests/ with entry tests/run.cmd. Run from the worktree root with: cmd /d /c tests/run.cmd. tests/run.cmd must execute ALL active modular test cases/groups, print concise per-case PASS/FAIL lines and a summary, and exit 0 only when every case passes (non-zero on any failure or missing runner). Keep the deliverable artifact's own constraints intact: tests under tests/ are auxiliary tracked files, not part of the shipped artifact (for example a required single self-contained file must stay single and self-contained).\n" +
            "- Direct, fast validation: tests directly call the implementation's functions/interfaces/exported logic or programmatic API. Do NOT use screenshots, simulated mouse clicks, or browser automation as the fast-test mechanism. Keep cases deterministic, local (no network, no package installs; use runtimes already available), and fast (target under ~30 seconds total). Tests must not modify the repo/worktree or leave artifacts there; use system temp (%TEMP%) and clean up.\n Make tests line-ending agnostic: when reading source/deliverable text, strip or normalize carriage returns before matching (for example, normalize CRLF to LF) so the same suite passes in the worktree and in a fresh checkout/archive on Windows." +
            "- Modular suite lifecycle: group cases by main functionality/behavior area in separate small files or clearly separated modules. Each iteration create cases for new/changed main functionality, adjust cases whose contracts/interfaces changed, remove cases for removed/obsolete behavior, and add focused regression cases for every fixed bug. Never delete or weaken a failing test just to make the suite pass. Run the full suite before finishing; if iteration changes are narrow, affected cases may be run while developing but the full suite must pass at completion and before merge.\n" +
            "- Required gates: implementation must pass tests/run.cmd before IMPL_DONE; evaluation must inspect and run both sides' suites (in temp copies if needed) and report files/counts/results, treating a missing/broken/failing suite as a serious defect; merge must combine both sides' tests, keep valid mainline cases, update interface-changed cases, remove only truly obsolete cases, add regression cases for merged fixes, and pass the full suite before MERGE=SUCCESS. Host gates run tests/run.cmd on candidates before mainline adoption and on the merged staging tree before commit.\n" +
            "- Runtime cost and visual/experiential quality (generic for interactive/visual/simulation deliverables): add a fast, deterministic performance/complexity budget case to the fast suite where applicable (for example generation/update time, active entity/mesh/element counts, per-frame work, and caps on redundant/hidden geometry), with thresholds suited to this task; the suite must fail when budgets regress. Use the provided browser smoke check's runtime metrics (load time, frame rate, frame stall, long tasks) as additional evidence, not as the only check. Every iteration must preserve or improve measured runtime smoothness and visual clarity: do not add hidden, duplicate, or noisy low-value elements/clutter that inflate cost or obscure the composition; bound costs with instancing/culling/aggregation/caps. A performance regression, heavy clutter, or unverified smoothness claim is a defect, not a feature.\n" +
            "- For browser/HTML deliverables, the provided bounded headless smoke check remains an additional runtime smoke gate; it supplements and never replaces the fast direct-interface test suite.\n" +
            "- Carried-forward feature manifest (required for browser/UI deliverables): maintain tests/features.json as a JSON array (or {\"features\":[...]}) of entries {id, desc, probe} where probe is a JavaScript expression evaluated in the rendered page by web_smoke.cjs that is truthy while that user-visible feature exists and works (controls, modes, interaction, scene elements, overlays, state). Add a probe for every user-visible capability you add; never delete, retire or weaken an active probe to make a gate pass (retired:true is only for a feature intentionally removed by the user's requirements). Merge workers must union both sides' manifests. Host gates reject candidates that drop an active mainline/peer feature probe, so functional regressions cannot win.\n" +
            "- If USER_REQUIREMENTS or TASK specify their own test plan, test command, or test location, follow those user requirements first; still provide tests/run.cmd as a thin adapter that runs the user's required test command/tests (unless the user explicitly forbids any extra file), and the assistant/agents may decide whether/how to create or extend additional internal modular cases under tests/ without conflicting with the user's plan.\n"
    end

    func engineering_policy()
        return "ENGINEERING & MODULARITY STANDARD (required for all developers; actively checked by evaluators and merge workers):\n" +
            "- Structure every deliverable into clear modules/layers/sections with explicit single responsibilities and boundaries appropriate to the task and deliverable format (for software, separate core logic/state, input/control, presentation/UI, persistence/assets, tests, etc. as applicable).\n" +
            "- Expose small, stable, documented public interfaces/entry points/contracts between modules; keep dependencies directed and avoid hidden global coupling. Isolate each capability behind a clear interface so it can be understood, modified, tested, disabled/enabled, and ported independently.\n" +
            "- Prefer additive, modular changes over entangled rewrites; keep tests modular and tied to the documented interfaces; do not break existing contracts without an explicit compatibility update.\n" +
            "- In completion reports, include MODULE_MAP=<modules/sections + public interfaces/extension points + changes> so reviewers and mergers can assess and port capabilities precisely.\n" +
            "- Keep runtime cost and complexity intentional: bound generated geometry/assets/elements and per-frame work, avoid rendering hidden/unused/duplicate data, and keep the user-facing composition clean and readable instead of filling it with noisy low-value clutter. Isolate performance caps/budgets in config so they can be measured and enforced by tests, and report measured PERF_EVIDENCE.\n"
    end

    func briefing(task_text, node_id)
        return "TASK:\n" + task_text +
            "\nUSER_GOAL (IMMUTABLE):\n" + env_get("user_goal") +
            "\nUSER_REQUIREMENTS (IMMUTABLE, HARD):\n" + host_call("requirements_digest", node_id) +
            "\nAGENT_PLAN_BAR (SECONDARY, ADJUSTABLE):\n" + env_get("agent_plan_bar") +
            "\nAGENT_PLAN (SECONDARY, ADJUSTABLE):\n" + env_get("plan") +
            "\nGOAL_QUALITY_STRATEGY (task-specific; derived by assistant from USER_GOAL/USER_REQUIREMENTS; apply the sections relevant to your role):\n" + env_get("goal_strategy") +
            "\nASSISTANT_OPERATOR_INSTRUCTIONS (from blueprint assistant node):\n" + host_call("blueprint_assistant_prompt") +
            "\nNODE_PROMPT:\n" + host_call("node_prompt", node_id) +
            "\nTEST_SUITE_POLICY (REQUIRED PROCESS):\n" + test_policy() +
            "\nENGINEERING & MODULARITY STANDARD:\n" + engineering_policy()
    end

    if input == "__tick__"
        let tick_st = host_call("project_status")
        tick_st["agents"] = agent_list()
        tick_st["slots"] = slot_list()
        tick_st["stats"] = host_call("duel_stats")
        emit("tick", tick_st)
        return tick_st
    end

    host_call("project_bootstrap")
    ensure_workspace("assistant")
    let initial_nodes = ensure_nodes()
    log("planning the task...")
    let plan_prompt = "ROLE: Planner for the enabled developer nodes.\n" +
        "OPERATOR_INSTRUCTIONS (from blueprint assistant node; follow unless they conflict with TASK):\n" + host_call("blueprint_assistant_prompt") + "\n" +
        "OBJECTIVE: Produce a concise shared implementation approach and acceptance criteria for the single user-visible deliverable. Every enabled node targets the same deliverable and criteria; give each node a distinct implementation perspective relevant to this task (for example core architecture, strongest user-visible quality dimension, innovation/experience, reliability/performance—choose what fits TASK). Never assign a different deliverable, a partial fallback, or a verification-only role. If TASK requires a file or layout, all nodes honor it.\n" +
        "INPUTS:\nNODES:\n" + node_specs(initial_nodes) + "\nTASK:\n" + input + "\n" +
        "Also include a proposed functional decomposition and a fast modular test-suite strategy under tests/ (entry tests/run.cmd): direct interface/function checks, how cases will be created/adjusted/removed across iterations, and how suites will be combined at merge. Do not use screenshots or simulated clicks as the fast-test mechanism. If the user task specifies its own test plan or layout, adapt to that instead.
" +
        "OUTPUT: concise plan covering structure, shared acceptance criteria, per-node perspective, test-suite strategy, and merge risks. Do not write code."
    let plan = ask_slot(plan_prompt, "plan-" + sid)
    let user_goal_prompt = "ROLE: Goal extractor.\n" +
        "RULE: Derive USER_GOAL from TASK only; ignore PLAN. State the single user-visible goal and the user's explicit quality expectations in 1-2 sentences.\n" +
        "INPUT:\nTASK:\n" + input + "\n" +
        "OUTPUT: Exactly USER_GOAL=<...>"
    let user_goal = ask_slot(user_goal_prompt, "usergoal-" + sid)
    env_set("user_goal", user_goal)
    let plan_bar_prompt = "ROLE: Secondary plan extractor.\n" +
        "RULE: From PLAN only, list 3-5 acceptance/quality criteria proposed by the agents. These are AGENT_PLAN_BAR, secondary and adjustable; they must never override USER_GOAL or USER_REQUIREMENTS.\n" +
        "INPUT:\nPLAN:\n" + plan + "\n" +
        "OUTPUT: Exactly AGENT_PLAN_BAR=<...>"
    let plan_bar = ask_slot(plan_bar_prompt, "agentbar-" + sid)
    env_set("agent_plan_bar", plan_bar)
    env_set("plan", plan)
    log("plan ready")
    env_set("task", input)

    log("extracting requirements...")
    let req_prompt = "ROLE: Hard requirement extractor (EXTRACT REQUIREMENTS).\n" +
        "SCOPE: Extract requirements from the USER TASK only. PLAN/AGENT_PLAN_BAR are advisory; never turn plan acceptance criteria, proposed features, architecture, or node strategies into requirements. Preserve only constraints the user explicitly stated: URLs/sources, truthfulness/evidence rules, forbidden actions, output format, acceptance checks, and hard functional requirements. Do not invent standard app features or quality bars; quality expectations belong to USER_GOAL and agent-proposed criteria belong to AGENT_PLAN_BAR/AGENT_PLAN, not hard requirements. Use scope global for all nodes unless the user explicitly assigned a distinct requirement to one node.\n" +
        "INPUTS:\nNODES:\n" + node_specs(initial_nodes) + "\nTASK:\n" + input + "\n" +
        "OUTPUT: ONLY a JSON array of 4-8 grouped items; if the user stated fewer constraints, return only those. Each object: kind (HARD|SOURCE|FACTUAL|FORMAT|FORBIDDEN|ACCEPTANCE), text, hard (boolean), scope (global|agents), agents (array), source."
    let req_json = ask_slot(req_prompt, "requirements-" + sid)
    let req_res = host_call("requirements_import", req_json)
    let req_count = req_res["count"]
    let req_error = req_res["error"]
    log("requirements: " + req_count + " error=" + req_error)
    if req_count == 0 && req_error != ""
        emit("requirements_error", {"error": req_error})
    end

    log("planning goal quality strategy...")
    let strategy_prompt = "ROLE: User-goal quality strategist (assistant thinking step before any development).\n" +
        "OPERATOR_INSTRUCTIONS (from blueprint assistant node; follow unless they conflict with TASK/USER_REQUIREMENTS):\n" + host_call("blueprint_assistant_prompt") + "\n" +
        "OBJECTIVE: Convert TASK + USER_GOAL + USER_REQUIREMENTS into a task-specific quality strategy that later guides developers, evaluators, and merge workers. Derive everything ONLY from this task's user goal/requirements; do not import checklists or assumptions from other task types (do not assume visual/UI, performance, etc. unless this task's goal implies them).\n" +
        "INPUTS:\nTASK:\n" + input + "\nUSER_GOAL:\n" + user_goal + "\nUSER_REQUIREMENTS:\n" + host_call("requirements_digest_all") + "\nPLAN (advisory):\n" + clip(plan, 6000) + "\n" +
        "THINK THROUGH:\n" +
        "- GOAL_DIMENSIONS: 3-6 concrete, observable dimensions/outcomes the user's goal demands. For each define what weak / average / strong / excellent looks like and what evidence or behavior to inspect.\n" +
        "- EXCELLENCE_BAR: what would make a user judge the result truly impressive and truly meeting the request versus merely functional/passing tests; list common average-result failure modes for this task (for example feature-count without depth, shallow quality, regressions on earlier strengths).\n" +
        "- EVALUATION_GUIDE: task-specific instructions for shared pair and mainline evaluators: what to inspect and compare, how to measure distance to goal and distinguish a real regression from a neutral change, how to distinguish substantive goal progress from cosmetic churn or feature counting, how to verify runtime smoothness/performance and clean visual/experiential clarity without clutter or hidden waste, and how to derive a concrete 3-5 item high-impact next-version roadmap.\n" +
        "- MERGE_GUIDE: task-specific merge base/preservation/porting/verification rules: which goal-dimension strengths from either side must never be downgraded or lost (including runtime smoothness/performance and visual clarity), how to choose the merge base, how to port missing strengths completely without hidden/redundant/noisy elements, and which user-observable behaviors, performance metrics or acceptance flows must be verified after porting.\n" +
        "- ITERATION_GUIDE: how each developer should choose work every iteration: target the weakest/highest-impact goal dimensions, deliver substantial observable progress toward the excellence bar (not minor patches, tests-only edits, or superficial additions), and keep earlier strengths intact.\n" +
        "- ARCHITECTURE_GUIDE: task-appropriate baseline structure/framework and modular interface conventions ALL developers must follow so implementations align and can be compared, modified, tested, and ported cleanly; specify concrete module boundaries/layers, public interfaces/entry points/contracts, extension/testability hooks suited to this task and deliverable constraints. Keep practical and concise.\n" +
        "- VERIFICATION_PLAN: decide from TASK/USER_GOAL/USER_REQUIREMENTS what acceptance and improvement verification this task needs and how each role must do it: for visual/aesthetic/rendered/UI/animation/scene deliverables require actual rendered-image observation (capture a screenshot with the provided web_shot helper and inspect it with view_image at development, pair evaluation, mainline assessment, and merge; compare clarity, composition, correctness of depicted elements, and regressions against the excellence bar), plus runtime performance metrics; for interactive/behavioral deliverables require bounded primary-flow and performance checks; for logical/service deliverables require functional tests. For visual deliverables explicitly require: the default/initial view must frame the complete primary subject with margin (no accidental cropping or over-zooming); decorative particles/effects must stay sparse and subordinate (no floating debris/confetti blocks); any camera, particle, or lighting change requires prior-vs-new screenshot comparison plus measured performance; and if a reviewing model lacks image vision it must not claim visual inspection—semantic visual review must be marked unverified/pending and escalated to a visual-capable review gate. State concrete required evidence and pass/fail criteria so agents cannot claim quality without observing the actual result.\n" +
        "Keep it concrete and bounded (<=1600 words). Do not write code.\n" +
        "OUTPUT exactly these labels on separate lines:\nGOAL_DIMENSIONS=<...>\nEXCELLENCE_BAR=<...>\nEVALUATION_GUIDE=<...>\nMERGE_GUIDE=<...>\nITERATION_GUIDE=<...>\nARCHITECTURE_GUIDE=<...>\nVERIFICATION_PLAN=<...>"
    let goal_strategy = ask_slot(strategy_prompt, "strategy-" + sid)
    if !host_call("str_contains", goal_strategy, "GOAL_DIMENSIONS=") || !host_call("str_contains", goal_strategy, "MERGE_GUIDE=") || !host_call("str_contains", goal_strategy, "ITERATION_GUIDE=") || !host_call("str_contains", goal_strategy, "ARCHITECTURE_GUIDE=") || !host_call("str_contains", goal_strategy, "VERIFICATION_PLAN=")
        goal_strategy = ask_slot("PROTOCOL COMPLETION ONLY. Do not call tools. Re-emit the complete task-specific quality strategy using exactly these labels on separate lines, derived from USER_GOAL/USER_REQUIREMENTS: GOAL_DIMENSIONS=..., EXCELLENCE_BAR=..., EVALUATION_GUIDE=..., MERGE_GUIDE=..., ITERATION_GUIDE=..., ARCHITECTURE_GUIDE=..., VERIFICATION_PLAN=... . Keep it concrete and bounded (<=1600 words).", "strategy2-" + sid)
    end
    env_set("goal_strategy", goal_strategy)
    log("goal strategy ready")

    // All enabled developer loops are launched at once. Dependency scheduling
    // (after / run_mode=sequential) is enforced inside each developer script
    // before its first iteration via host_call("duel_wait_deps"): a dependent
    // node waits until each prerequisite has finished its first iteration,
    // without blocking unrelated parallel nodes or the assistant.
    let node_ids = array_new()
    let batch_prompts = array_new()
    forin(node, initial_nodes)
        let nid = node["id"]
        node_ids = array_push(node_ids, nid)
        batch_prompts = array_push(batch_prompts, briefing(input, nid))
    end
    let batch_n = array_len(node_ids)
    if batch_n == 0
        log("no enabled blueprint nodes; stopping")
        let st_empty = host_call("project_status")
        st_empty["rounds"] = 0
        st_empty["merged"] = 0
        st_empty["error"] = "no_enabled_nodes"
        return st_empty
    end

    log("launching developers: " + node_ids)
    let token = task_start(node_ids, batch_prompts)
    let remaining = batch_n
    while remaining > 0
        let item = task_next(token)
        if item["done"] == 1
            break
        end
        remaining = remaining - 1
        if item["ok"]
            log("developer loop finished: " + item["agent"])
        else
            log("developer loop failed: " + item["agent"] + " " + clip(item["error"], 400))
            host_call("duel_fail", "developer task failed: " + item["agent"] + ": " + clip(item["error"], 400))
        end
    end
    task_release(token)

    let st = host_call("project_status")
    let stats = host_call("duel_stats")
    st["rounds"] = stats["mainline_updates"]
    st["merged"] = stats["mainline_updates"]
    st["iterations"] = stats["dev_iterations"]
    st["attempts"] = stats["mainline_attempts"]
    st["merge_failures"] = stats["merge_failures"]
    st["stats"] = stats
    st["error"] = stats["stop_reason"]
    return st
end

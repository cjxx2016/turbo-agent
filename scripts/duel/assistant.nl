// Assistant: round-based tournament scheduler for general tasks.
//
// Each round:
//   1. pick up to (number of available slots) enabled developer nodes in
//      round-robin order; reset their worktrees to the current mainline;
//   2. run them in parallel, each producing one improved candidate version
//      and passing the host test gate (tests/run.cmd, task-specific suite);
//   3. one blank-context judge compares the passing candidates against the
//      current mainline using compact evidence (reports + diffstat + gate
//      results) and either adopts one candidate or keeps mainline;
//   4. carry the judge advice into the next round. Every developer starts
//      from the latest mainline, so adopted versions keep all prior work.
//
// All policy lives in NL; host calls only expose project/workspace/gate
// primitives. Prompts are intentionally compact: work happens in a few
// direct tool calls instead of multi-stage reviews and procedural merges.

start(input)
    let sid = host_call("submission_id")
    env_set("sid", sid)

    func ensure_workspace(id)
        let ws_info = host_call("workspace_alloc", id)
        return ws_info["path"]
    end

    func ensure_nodes()
        let nodes = host_call("blueprint_nodes")
        forin(node, nodes)
            let id = node["id"]
            let src = node["script"]
            let slot = node["slot"]
            let caps = node["caps"]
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

    func sync_all_workspaces()
        let nodes = host_call("blueprint_nodes")
        forin(node, nodes)
            if node["enabled"] != 0
                host_call("workspace_reset", node["id"])
            end
        end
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
        let n = host_call("str_len", text)
        if n <= limit
            return text
        end
        let half = limit / 2
        let head = host_call("str_substr", text, 0, half)
        let tail = host_call("str_substr", text, n - half, half)
        return head + "\n... [truncated " + (n - limit) + " chars] ...\n" + tail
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

    func node_specs(nodes)
        let out = ""
        forin(node, nodes)
            out = out + node["id"] + " [" + node["role"] + "]\n" +
                host_call("node_prompt", node["id"]) + "\n\n"
        end
        return out
    end

    func strategy_prompt(task_text)
        return "ROLE: User-goal quality strategist (assistant thinking step before development).\n" +
            "OBJECTIVE: Convert TASK + USER_GOAL + USER_REQUIREMENTS into a task-specific quality strategy that guides developers, the synthesis evaluator, and later iterations. Derive everything ONLY from this task's user goal/requirements; do not import checklists or assumptions from other task types (do not assume visual/UI/performance unless this task's goal implies them).\n" +
            "TASK:\n" + task_text + "\n" +
            "USER_GOAL:\n" + env_get("user_goal") + "\n" +
            "USER_REQUIREMENTS (HARD):\n" + host_call("requirements_digest_all") + "\n" +
            "OUTPUT exactly these labels on separate lines (concise, total <=700 words):\n" +
            "GOAL_DIMENSIONS=<the 3-5 concrete quality dimensions that define success for this user goal>\n" +
            "EXCELLENCE_BAR=<what a demanding user would rate as clearly strong/excellent vs merely functional>\n" +
            "EVALUATION_GUIDE=<how to compare two versions against the goal dimensions, what evidence counts, what regressions to reject>\n" +
            "MERGE_GUIDE=<how to combine complementary strengths safely while preserving achieved qualities>\n" +
            "ITERATION_GUIDE=<what a substantive next-version improvement should change; avoid tiny patches or goal drift>\n" +
            "ARCHITECTURE_GUIDE=<task-appropriate module/layer boundaries and public interface/extension conventions all developers follow so versions align and port cleanly>\n" +
            "VERIFICATION_PLAN=<what acceptance/quality evidence each role must collect for this task; for visual/UI tasks require rendered observation where possible and objective metrics when the model lacks vision; for performance-sensitive tasks require measured metrics; for logic/service tasks require direct tests>"
    end

    func test_plan_prompt(task_text)
        return "ROLE: Acceptance test planner (assistant stage; no tools).\n" +
            "OBJECTIVE: Derive a task-appropriate executable acceptance test plan ONLY from TASK, USER_GOAL, USER_REQUIREMENTS and GOAL_QUALITY_STRATEGY. Do not import checks from unrelated task types.\n" +
            "TASK:\n" + task_text + "\n" +
            "USER_GOAL:\n" + env_get("user_goal") + "\n" +
            "USER_REQUIREMENTS (HARD):\n" + host_call("requirements_digest_all") + "\n" +
            "GOAL_QUALITY_STRATEGY:\n" + clip(env_get("goal_strategy"), 1600) + "\n" +
            "RULES:\n" +
            "- The plan is implemented as the project's test suite under tests/ with entry tests/run.cmd; tests must run locally and deterministically using runtimes/tools available in the environment.\n" +
            "- Prioritize real behavior, execution paths and observable state transitions over static source-text checks.\n" +
            "- Cover the primary end-to-end user flow/lifecycle (for interactive/game/UI deliverables: entry/start -> active through multiple update ticks/steps -> expected end/restart, plus controls/inputs/state persistence when relevant; for CLI/API/service/library deliverables: real invocation/end-to-end paths), critical edge/failure cases, and likely regression risks.\n" +
            "- Choose the verification harness appropriate to the deliverable type (unit/integration/runtime/DOM-stub/CLI etc.); do not assume every task is a web page or game.\n" +
            "- Each case must state a concrete observable assertion an automated test can check.\n" +
            "OUTPUT exactly:\n" +
            "ACCEPTANCE_TESTS:\n<numbered concrete test cases, <=300 words>"
    end

    func engineering_policy()
        return "ENGINEERING & MODULARITY STANDARD: follow ARCHITECTURE_GUIDE strictly; keep clear module/layer boundaries and stable documented interfaces; isolate new capabilities behind clean interfaces; preserve existing working features; update tests modularly; include MODULE_MAP in your report so capabilities can be compared and ported cleanly.\n" +
            "INTERACTIVE UX ENTRY RULE (when the deliverable has a UI/screen): the initial screen must show an obvious visible clickable primary control (e.g., a Start/Play button or click-anywhere start overlay) AND support a keyboard shortcut; clicking/tapping it must start the primary flow and dismiss the start overlay. Pause/game-over/restart states must also be dismissible by click/tap as well as keyboard. Never ship a start screen that only responds to a hidden keyboard key."
    end

    func plan_prompt(task_text, nodes)
        return "ROLE: Planner for the competing developer agents.\n" +
            "OBJECTIVE: Produce one compact shared plan for the single user-visible deliverable. Every agent targets the same deliverable and acceptance criteria with a distinct implementation perspective; never split the deliverable or assign verification-only roles. Respect explicit file/layout/test constraints in TASK.\n" +
            "NODES:\n" + node_specs(nodes) + "\n" +
            "TASK:\n" + task_text + "\n" +
            "OUTPUT exactly:\n" +
            "USER_GOAL: <one sentence: user-visible goal + explicit quality expectations>\n" +
            "PLAN:\n<concise plan <=180 words: deliverable structure, shared acceptance criteria, per-node perspective, fast test strategy under tests/run.cmd, regression/merge risks. Do not write code.>"
    end

    func req_prompt(task_text)
        return "ROLE: Hard requirement extractor (EXTRACT REQUIREMENTS).\n" +
            "SCOPE: Extract only constraints the user explicitly stated in TASK: output format/layout, forbidden actions or resources, required sources/facts, acceptance checks, hard functional requirements. Do not invent features from the plan or generic quality bars.\n" +
            "TASK:\n" + task_text + "\n" +
            "OUTPUT: ONLY a JSON array of objects {kind, text, hard, scope, agents, source}; use [] if the user stated no hard constraints."
    end

    func dev_job(node, round, task_text, plan, feedback, main_commit, ws, has_main)
        let id = node["id"]
        let role = node["role"]
        let focus = host_call("node_prompt", id)
        let fb = ""
        if host_call("str_len", feedback) > 0
            fb = "\nPREVIOUS ROUND DIGEST (guidance only; verify against current files):\n" + clip(feedback, 1200) + "\n"
        end
        let focus_block = ""
        if host_call("str_len", focus) > 0
            focus_block = "\nNODE_FOCUS:\n" + focus + "\n"
        end
        let goal_block = ""
        if has_main
            goal_block = "STAGE: IMPLEMENTATION. This stage ends after you write the deliverable and tests; host verification runs next, and a separate repair stage handles any concrete gate failure.\n" +
                "GOAL FOR THIS ITERATION: produce a substantive, coherently integrated improved version in your worktree that clearly advances USER_GOAL and GOAL_QUALITY_STRATEGY/ITERATION_GUIDE from your perspective and applies the previous round's evaluation/advice. Preserve all existing working features and HARD requirements; fix weaknesses; follow ARCHITECTURE_GUIDE and keep module interfaces clean. Read the current mainline once. You may either write the complete improved version once with write_file (including all planned changes) or apply targeted edit_file patches—whichever fits the change; avoid re-reading the full file after editing. Aim for multiple visible high-impact improvements; never return only analysis or no-op edits.\n"
        else
            goal_block = "STAGE: IMPLEMENTATION. This stage ends after you write the deliverable and tests; host verification runs next, and a separate repair stage handles any concrete gate failure.\n" +
                "GOAL FOR THIS ITERATION: build a complete, self-contained first version of the deliverable in your worktree meeting TASK, USER_GOAL and HARD requirements from your perspective. Write it once with write_file and make it substantive and user-visible; write tests; never return only analysis or a stub.\n"
        end
        let validation_block = ""
        if has_main
            validation_block = "- Maintain and extend the executable tests under tests/ with entry tests/run.cmd so they cover the ACCEPTANCE TEST PLAN and your changes (deterministic, local; call real implementation/execution paths, not only static source-text checks). Never delete or weaken core tests to fake a pass. Honor any user-specified test plan first.\n"
        else
            validation_block = "- Create an executable test suite under tests/ with entry tests/run.cmd covering the ACCEPTANCE TEST PLAN and core deliverable behaviors (deterministic, local; exercise real behavior/runtime paths, not only static source-text checks). Honor any user-specified test plan first.\n"
        end
        return "ROLE: Developer agent " + id + " (" + role + " perspective).\n" +
            "AGENT=" + id + " ITERATION_ROUND=" + round + "\n" +
            "TASK:\n" + task_text + "\n" +
            "USER_GOAL:\n" + env_get("user_goal") + "\n" +
            "USER_REQUIREMENTS (HARD):\n" + host_call("requirements_digest", id) + "\n" +
            "GOAL_QUALITY_STRATEGY (task-specific; apply relevant sections):\n" + clip(env_get("goal_strategy"), 1400) + "\n" +
            engineering_policy() + "\n" +
            "SHARED_PLAN (secondary, adjustable):\n" + clip(plan, 900) + "\n" +
            "TASK-SPECIFIC ACCEPTANCE TEST PLAN (assigned by assistant for this task; tests/run.cmd must cover these observable behaviors):\n" + clip(env_get("test_plan"), 1300) + "\n" +
            focus_block + fb +
            "BASELINE: current mainline commit " + main_commit + ". Your worktree " + ws + " has been reset to this baseline; build directly on it. Do not run git reset/checkout/restore/clean/stash and do not git commit (the host commits).\n" +
            goal_block +
            "DELIVERABLE & TEST REQUIREMENTS (host will execute tests/run.cmd after this stage; do NOT run it yourself in this stage):\n" +
            validation_block +
            "- Keep temp artifacts only in %TEMP% or .turbo-agent/dev/" + id + "/; do not add node_modules/browser profiles/logs to the worktree.\n" +
            "STAGE EFFICIENCY: Finish the implementation stage in as few tool calls as possible. Read the current deliverable/tests once; implement the improvements (one complete write_file or targeted edit_file patches); update tests; then stop and report. Do not call read_file on the full deliverable again after editing—you already have its content, so finish and report. Do not enter a verify/fix loop here—the host runs tests/run.cmd next and a separate repair stage handles concrete failures. Do not spend turns on todo bookkeeping or unrelated exploration. Do not call web tools or add external resources for a local/offline task.\n" +
            "TEST HYGIENE: Keep the suite executable and reliable; tests must exercise the actual behavior/execution paths described in the ACCEPTANCE TEST PLAN (not just static source-text checks) and assert clearly correct core behavior. Avoid brittle assertions on floating-point boundaries, random probabilities, timings, or internal implementation details; use clear deterministic inputs.\n" +
            "OUTPUT (concise, <=240 words):\n" +
            "IMPROVEMENTS=<main improvements in this new version>\n" +
            "GOAL_PROGRESS=<which USER_GOAL/GOAL_DIMENSIONS gaps this version closes>\n" +
            "MODULE_MAP=<modules/sections + public interfaces/extension points + changes>\n" +
            "SUMMARY=<what changed and why it improves USER_GOAL>\n" +
            "CHANGES=<files/features changed>\n" +
            "EVIDENCE=<files/tests updated and any risks; host gates run separately>\n" +
            "final line: IMPL_DONE"
    end

    func judge_prompt(round, task_text, p_ids, p_texts, p_stats, npass, main_exists, mainline_report, failed_note)
        let cand = ""
        let i = 0
        while i < npass
            let cid = p_ids[i]
            cand = cand + "\nCANDIDATE " + cid + ":\n" +
                "REPORT:\n" + clip(p_texts[i], 1000) + "\n" +
                "DIFF_STAT:\n" + clip(p_stats[i], 400) + "\n" +
                "GATES: tests/run.cmd PASS\n"
            i = i + 1
        end
        let base = "EMPTY (initial round; mainline has no deliverable yet)"
        if main_exists
            base = "CURRENT MAINLINE REPORT:\n" + clip(mainline_report, 1100)
        end
        let failed_block = ""
        if host_call("str_len", failed_note) > 0
            failed_block = "\nSKIPPED CANDIDATES (failed host gates or no changes): " + clip(failed_note, 400) + "\n"
        end
        return "ROLE: Selection judge for round " + round + ". Decide from the evidence below only; do not call tools.\n" +
            "TASK:\n" + clip(task_text, 900) + "\n" +
            "USER_GOAL:\n" + env_get("user_goal") + "\n" +
            "USER_REQUIREMENTS (HARD):\n" + host_call("requirements_digest_all") + "\n" +
            "TASK-SPECIFIC ACCEPTANCE TEST PLAN:\n" + clip(env_get("test_plan"), 900) + "\n" +
            "BASELINE:\n" + base + "\n" + failed_block + cand +
            "\nRULES:\n" +
            "- Compare each candidate against BASELINE on USER_GOAL and HARD requirements. A candidate is a net improvement if it clearly advances USER_GOAL or fixes a real weakness, preserves existing working features, and shows no regression; treat missing/failing gates or unverified claims as negative.\n" +
            "- Prefer candidates whose tests exercise the acceptance test plan's behavioral cases and real execution paths; treat static-only or weakened tests as a weakness.\n" +
            "- Choose at most ONE candidate per round: the strongest overall net improvement. Other good ideas can be applied in later rounds.\n" +
            "- If BASELINE is EMPTY and any candidate passed gates, DECISION=ADOPT with the strongest candidate.\n" +
            "- If one candidate is a clear net improvement over BASELINE, DECISION=ADOPT with that candidate as WINNER. Use DECISION=KEEP and WINNER=NONE only when NO candidate is a clear net improvement. Do not output KEEP while recommending a candidate to adopt.\n" +
            "- Prefer focused, low-risk improvements that clearly advance USER_GOAL; weigh regression risk when a candidate's diff is broad.\n" +
            "OUTPUT exactly these lines:\n" +
            "DECISION=ADOPT|KEEP\n" +
            "WINNER=<candidate id or NONE>\n" +
            "REASON=<concise evidence-based comparison>\n" +
            "ADVICE=<2-4 concise high-impact suggestions for the next iteration>"
    end

    func synthesis_prompt(round, task_text, plan, feedback, main_commit, p_ids, p_texts, p_stats, npass, failed_note)
        let cand = ""
        let i = 0
        while i < npass
            let cid = p_ids[i]
            let st = host_call("project_status")
            let cws = st["workspaces"][cid]
            let cdiff = host_call("project_diff", cid)
            cand = cand + "\nCANDIDATE " + cid + ":\n" +
                "- worktree (read-only source): " + cws + "\n" +
                "- report:\n" + clip(p_texts[i], 900) + "\n" +
                "- diffstat:\n" + clip(p_stats[i], 400) + "\n" +
                "- complete diff vs mainline (clipped only if very large):\n" + clip(cdiff, 12000) + "\n" +
                "- gates: tests/run.cmd PASS\n"
            i = i + 1
        end
        let failed_block = ""
        if host_call("str_len", failed_note) > 0
            failed_block = "\nSKIPPED CANDIDATES (failed host gates or no changes): " + clip(failed_note, 400) + "\n"
        end
        return "ROLE: Synthesis evaluator for round " + round + ". Your current worktree is the mainline staging tree (already reset to current mainline " + main_commit + "). You may edit ONLY files in your current worktree; candidate worktrees are read-only sources. Do not git commit.\n" +
            "TASK:\n" + clip(task_text, 900) + "\n" +
            "USER_GOAL:\n" + env_get("user_goal") + "\n" +
            "USER_REQUIREMENTS (HARD):\n" + host_call("requirements_digest_all") + "\n" +
            "GOAL_QUALITY_STRATEGY (task-specific; use as primary lens):\n" + clip(env_get("goal_strategy"), 1400) + "\n" +
            "TASK-SPECIFIC ACCEPTANCE TEST PLAN:\n" + clip(env_get("test_plan"), 1000) + "\n" +
            engineering_policy() + "\n" +
            "SHARED_PLAN (secondary):\n" + clip(plan, 800) + "\n" +
            "PREVIOUS DIGEST:\n" + clip(feedback, 900) + "\n" +
            failed_block + cand +
            "\nJOB:\n" +
            "1) Evaluate each candidate against current mainline on USER_GOAL, GOAL_DIMENSIONS/EXCELLENCE_BAR and HARD requirements: strengths, weaknesses, regressions, modularity/portability, and test quality (do tests exercise the acceptance test plan's real behavior paths or only static checks?). Do not run their tests; gate results are already known.\n" +
            "2) Produce ONE synthesized version in your current staging worktree that is clearly stronger than current mainline and both candidates: preserve every existing working mainline feature; adopt the best features/implementation from candidates using MERGE_GUIDE/ARCHITECTURE_GUIDE; fix their weaknesses/regressions; keep module interfaces clean; preserve and extend tests/run.cmd to cover the merged result and the ACCEPTANCE TEST PLAN using real behavioral assertions. Do not replace the deliverable with a test harness.\n" +
            "3) If no candidate adds real net value over mainline, leave staging unchanged and answer SYNTHESIS=MAINLINE.\n" +
            "EFFICIENCY: Work in very few tool calls. Complete candidate diffs vs mainline are provided above—use them to evaluate and merge; do NOT call read_file on the full deliverable/test files. Prefer copying the stronger candidate's deliverable into your staging worktree as the base via run_command (`copy /Y \"<candidate file>\" \"<staging file>\"`), then apply a few targeted edit_file patches to port the other candidate's unique strengths and preserve mainline features; do not rewrite the whole file from scratch. Merge tests similarly. Do not call todo_write more than once (prefer zero); it is bookkeeping, not progress. Run tests/run.cmd once, fix concrete failures once, then stop. No web tools or external dependencies.\n" +
            "VALIDATION (required): run `cmd /d /c tests\\run.cmd` from the staging worktree root (exit 0). Task-appropriate acceptance coverage lives in tests/run.cmd.\n" +
            "OUTPUT (concise <=220 words):\n" +
            "EVAL_A=<candidate A strengths/weaknesses vs mainline on goal dimensions>\n" +
            "EVAL_B=<candidate B strengths/weaknesses vs mainline on goal dimensions, or N/A>\n" +
            "MERGED=<what changed in staging, which strengths were combined, module map/interface impact>\n" +
            "ADVICE=<2-4 concise high-impact suggestions for next round>\n" +
            "final line exactly: SYNTHESIS=READY (staging changed and verified) or SYNTHESIS=MAINLINE (no net improvement) or SYNTHESIS=FAILED (could not produce verified merge)"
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
    let nodes_enabled = enabled_nodes(initial_nodes)
    if array_len(nodes_enabled) == 0
        log("no enabled blueprint nodes; stopping")
        host_call("duel_fail", "no enabled blueprint nodes")
        let st_empty = host_call("project_status")
        st_empty["rounds"] = 0
        st_empty["merged"] = 0
        st_empty["error"] = "no_enabled_nodes"
        return st_empty
    end

    log("planning the task...")
    let plan_out = ask_slot(plan_prompt(input, nodes_enabled), "plan-" + sid)
    let user_goal = host_call("str_line_after_last", plan_out, "USER_GOAL:")
    if host_call("str_len", user_goal) == 0
        user_goal = input
    end
    let plan = host_call("str_after_last", plan_out, "PLAN:")
    if host_call("str_len", plan) == 0
        plan = plan_out
    end
    env_set("user_goal", user_goal)
    env_set("plan", plan)
    log("plan ready")

    log("extracting requirements...")
    let req_json = ask_slot(req_prompt(input), "requirements-" + sid)
    let req_res = host_call("requirements_import", req_json)
    log("requirements: " + req_res["count"] + " error=" + req_res["error"])
    if req_res["count"] == 0 && req_res["error"] != ""
        emit("requirements_error", {"error": req_res["error"]})
    end

    log("planning goal quality strategy...")
    let goal_strategy = ask_slot(strategy_prompt(input), "strategy-" + sid)
    if !host_call("str_contains", goal_strategy, "GOAL_DIMENSIONS=") || !host_call("str_contains", goal_strategy, "ARCHITECTURE_GUIDE=") || !host_call("str_contains", goal_strategy, "ITERATION_GUIDE=")
        goal_strategy = ask_slot("PROTOCOL COMPLETION ONLY. Do not call tools. Re-emit the complete task-specific quality strategy using exactly these labels on separate lines: GOAL_DIMENSIONS=..., EXCELLENCE_BAR=..., EVALUATION_GUIDE=..., MERGE_GUIDE=..., ITERATION_GUIDE=..., ARCHITECTURE_GUIDE=..., VERIFICATION_PLAN=... . Keep concrete and bounded (<=700 words).", "strategy2-" + sid)
    end
    env_set("goal_strategy", goal_strategy)
    log("goal strategy ready")

    log("planning task-specific acceptance test suite...")
    let test_plan = ask_slot(test_plan_prompt(input), "plan-tests-" + sid)
    if host_call("str_len", test_plan) == 0
        test_plan = "tests/run.cmd must verify the task's primary user flow/lifecycle, key actions, edge/failure cases and regressions through real behavior, not only static checks."
    end
    env_set("test_plan", test_plan)
    log("acceptance test plan ready")

    let round = 0
    let cursor = 0
    let feedback = ""
    let mainline_report = ""
    let running = 1
    while running == 1
        if cancelled() || host_call("duel_should_stop")
            running = 0
        else
            let nodes_now = enabled_nodes(host_call("blueprint_nodes"))
            let total = array_len(nodes_now)
            if total == 0
                log("no enabled blueprint nodes; stopping")
                host_call("duel_fail", "no enabled blueprint nodes")
                running = 0
            else
                let slots_n = array_len(slot_list())
                if slots_n < 1
                    slots_n = 1
                end
                // Leave one slot as coordination headroom and keep per-stream
                // decode speed high: 3 slots -> 2 parallel candidates, 1 slot -> 1.
                let parallel_n = slots_n - 1
                if parallel_n < 1
                    parallel_n = 1
                end
                if parallel_n > total
                    parallel_n = total
                end
                let st0 = host_call("project_status")
                let main_c = st0["mainline_commit"]
                let has_main = host_call("project_mainline_exists")
                let ids = array_new()
                let prompts = array_new()
                let picked = 0
                while picked < parallel_n
                    let idx = cursor
                    if idx >= total
                        idx = idx - total
                    end
                    let node = nodes_now[idx]
                    let id = node["id"]
                    host_call("workspace_reset", id)
                    let ws = st0["workspaces"][id]
                    ids = array_push(ids, id)
                    prompts = array_push(prompts, dev_job(node, round, input, plan, feedback, main_c, ws, has_main))
                    cursor = cursor + 1
                    if cursor >= total
                        cursor = 0
                    end
                    picked = picked + 1
                end
                host_call("duel_note_iteration")
                log("round " + round + " launching: " + ids)
                let token = task_start(ids, prompts)
                let p_ids = array_new()
                let p_texts = array_new()
                let p_stats = array_new()
                let failed_note = ""
                let remaining = parallel_n
                while remaining > 0
                    let item = task_next(token)
                    if item["done"] == 1
                        break
                    end
                    remaining = remaining - 1
                    let ag = item["agent"]
                    if item["ok"]
                        let text = item["text"]
                        let res = host_call("str_line_after_last", text, "RESULT=")
                        if res == "OK"
                            host_call("duel_store_report", ag, round, text)
                            let stat = host_call("project_diff_stat", ag)
                            p_ids = array_push(p_ids, ag)
                            p_texts = array_push(p_texts, text)
                            p_stats = array_push(p_stats, stat)
                            log(ag + ": candidate passed gates")
                        else
                            failed_note = failed_note + ag + ":" + res + "; "
                            log(ag + ": candidate skipped (" + res + ")")
                        end
                    else
                        failed_note = failed_note + ag + ":task_error; "
                        log(ag + ": task failed: " + clip(item["error"], 200))
                    end
                end
                task_release(token)

                let npass = array_len(p_ids)
                let adopted = 0
                let outcome_tag = "KEEP"
                let digest_out = ""
                if npass == 0
                    digest_out = "DECISION=KEEP\nREASON=No candidate passed the host tests/run.cmd gate this round.\nADVICE=Make the deliverable and tests/run.cmd pass next round, covering the acceptance test plan with real behavioral assertions."
                    host_call("duel_note_no_update")
                    log("round " + round + " done: no passing candidates")
                else
                    let m_exists = host_call("project_mainline_exists")
                    if !m_exists
                        let decision = "ADOPT"
                        let winner = p_ids[0]
                        let judge_out = ""
                        if npass > 1
                            log("round " + round + ": initial judging " + npass + " candidate(s)")
                            let jctx = "judge-" + sid + "-r" + round
                            judge_out = ask_slot(judge_prompt(round, input, p_ids, p_texts, p_stats, npass, m_exists, mainline_report, failed_note), jctx)
                            let dj = host_call("str_token_after_last", judge_out, "DECISION=")
                            let wj = host_call("str_token_after_last", judge_out, "WINNER=")
                            if dj == "ADOPT" && wj != "" && wj != "NONE"
                                winner = wj
                            end
                        else
                            judge_out = "DECISION=ADOPT\nWINNER=" + winner + "\nREASON=Only passing candidate in initial round.\nADVICE=Next rounds synthesize full-version improvements into mainline."
                        end
                        let valid = 0
                        let wi = 0
                        while wi < npass
                            if p_ids[wi] == winner
                                valid = 1
                            end
                            wi = wi + 1
                        end
                        if valid == 1
                            host_call("duel_note_attempt", winner)
                            let ad = host_call("project_adopt", winner, round, "round " + round + " initial adopt " + winner)
                            if ad["ok"]
                                adopted = 1
                                outcome_tag = "ADOPT"
                                let wr = ""
                                let wi2 = 0
                                while wi2 < npass
                                    if p_ids[wi2] == winner
                                        wr = p_texts[wi2]
                                    end
                                    wi2 = wi2 + 1
                                end
                                mainline_report = clip(wr, 1100)
                                sync_all_workspaces()
                                log("round " + round + " mainline adopted " + winner + " mainline=" + ad["after"])
                            else
                                log("round " + round + " adopt failed: " + clip(ad["error"], 200))
                                host_call("duel_note_no_update")
                            end
                        else
                            log("round " + round + " initial judge selected unknown winner")
                            host_call("duel_note_no_update")
                        end
                        digest_out = judge_out
                    else
                        if npass == 1
                            let solo = p_ids[0]
                            host_call("duel_note_attempt", solo)
                            let ad1 = host_call("project_adopt", solo, round, "round " + round + " single-candidate adopt " + solo)
                            if ad1["ok"]
                                adopted = 1
                                outcome_tag = "ADOPT"
                                mainline_report = clip(p_texts[0], 1100)
                                sync_all_workspaces()
                                log("round " + round + " single candidate adopted " + solo + " mainline=" + ad1["after"])
                                digest_out = "DECISION=ADOPT\nWINNER=" + solo + "\nREASON=Only gate-passing candidate; fast-forwarded into mainline.\nADVICE=Next round build on the new mainline with another substantive improvement."
                            else
                                log("round " + round + " single candidate adopt failed: " + clip(ad1["error"], 200))
                                host_call("duel_note_no_update")
                                digest_out = "DECISION=KEEP\nREASON=Adopt failed: " + clip(ad1["error"], 200) + "\nADVICE=Fix the failure before promoting."
                            end
                        else
                            let prep = host_call("project_synthesis_prepare")
                        if !prep["ok"]
                            log("round " + round + " synthesis prepare failed: " + clip(prep["error"], 200))
                            host_call("duel_note_no_update")
                            digest_out = "SYNTHESIS=FAILED prepare: " + clip(prep["error"], 400)
                        else
                            log("round " + round + ": synthesizing " + npass + " candidate(s)")
                            let sctx = "synthesize-" + sid + "-r" + round
                            let sout = ask_slot(synthesis_prompt(round, input, plan, feedback, prep["before"], p_ids, p_texts, p_stats, npass, failed_note), sctx)
                            let sverdict = host_call("str_token_after_last", sout, "SYNTHESIS=")
                            digest_out = sout
                            if sverdict == "READY"
                                host_call("duel_note_attempt", "synthesis")
                                let trs = host_call("project_run_tests", "@synthesis")
                                if trs["ok"]
                                    let sc = host_call("project_synthesis_commit", prep["before"], round, "round " + round + " synthesis")
                                    if sc["ok"]
                                        let fin = host_call("project_finalize", prep["before"], sc["commit"], round, "synthesis")
                                        if fin["ok"]
                                            adopted = 1
                                            outcome_tag = "SYNTHESIS_READY"
                                            mainline_report = clip(sout, 1100)
                                            sync_all_workspaces()
                                            log("round " + round + " mainline adopted synthesis mainline=" + fin["after"])
                                        else
                                            log("round " + round + " finalize failed: " + clip(fin["error"], 200) + " reason=" + fin["reason"])
                                            host_call("duel_note_no_update")
                                        end
                                    else
                                        log("round " + round + " synthesis commit failed: " + clip(sc["error"], 200) + " reason=" + sc["reason"])
                                        host_call("duel_note_no_update")
                                    end
                                else
                                    log("round " + round + " synthesis gate failed: tests=" + trs["ok"] + " " + clip(trs["output"], 400))
                                    host_call("duel_note_no_update")
                                end
                            else
                                if sverdict == "MAINLINE"
                                    log("round " + round + " synthesis: mainline kept")
                                else
                                    log("round " + round + " synthesis: " + sverdict)
                                end
                                host_call("duel_note_no_update")
                            end
                        end
                        end
                    end
                end
                let outcome = "ROUND " + round + " OUTCOME: " + outcome_tag
                if adopted == 1
                    outcome = outcome + " (mainline updated)"
                end
                let fb = outcome + "\n" + digest_out
                if host_call("str_len", failed_note) > 0
                    fb = fb + "\nGATE_FAILURES: " + failed_note
                end
                feedback = clip(fb, 1500)
                log("round " + round + " done: outcome=" + outcome_tag + " adopted=" + adopted)
                round = round + 1
            end
        end
    end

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

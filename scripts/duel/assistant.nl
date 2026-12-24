// Assistant: round-based tournament scheduler for general tasks.
//
// Each round:
//   1. pick up to (number of available slots) enabled developer nodes in
//      round-robin order; reset their worktrees to the current mainline;
//   2. run them in parallel, each producing one improved candidate version
//      and passing host gates (tests/run.cmd + web_smoke when applicable);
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

    func dev_job(node, round, task_text, plan, feedback, main_commit, ws)
        let id = node["id"]
        let role = node["role"]
        let focus = host_call("node_prompt", id)
        let smoke_tool = host_call("duel_tool_path", "web_smoke.cjs")
        let fb = ""
        if host_call("str_len", feedback) > 0
            fb = "\nPREVIOUS ROUND DIGEST (guidance only; verify against current files):\n" + clip(feedback, 1200) + "\n"
        end
        let focus_block = ""
        if host_call("str_len", focus) > 0
            focus_block = "\nNODE_FOCUS:\n" + focus + "\n"
        end
        return "ROLE: Developer agent " + id + " (" + role + " perspective).\n" +
            "AGENT=" + id + " ITERATION_ROUND=" + round + "\n" +
            "TASK:\n" + task_text + "\n" +
            "USER_GOAL:\n" + env_get("user_goal") + "\n" +
            "USER_REQUIREMENTS (HARD):\n" + host_call("requirements_digest", id) + "\n" +
            "SHARED_PLAN (secondary, adjustable):\n" + clip(plan, 1500) + "\n" +
            focus_block + fb +
            "BASELINE: current mainline commit " + main_commit + ". Your worktree " + ws + " has been reset to this baseline; build directly on it. Do not run git reset/checkout/restore/clean/stash and do not git commit (the host commits).\n" +
            "GOAL FOR THIS ITERATION: produce one complete, self-contained, improved version of the deliverable in your worktree that preserves all existing working features and hard requirements and advances USER_GOAL from your perspective. Make substantive user-visible improvements; never return only analysis or no-op edits.\n" +
            "VALIDATION (required):\n" +
            "- Maintain fast direct tests under tests/ with entry tests/run.cmd (deterministic, local, <30s; call implementation functions/interfaces; no screenshots/browser automation). Update/add cases for your changes; never delete or weaken failing tests to fake a pass. Honor any user-specified test plan first.\n" +
            "- Run `cmd /d /c tests\\run.cmd` from the worktree root; it must exist and exit 0.\n" +
            "- For HTML/browser deliverables run the provided smoke check: node \"" + smoke_tool + "\" \"<absolute deliverable path>\" and ensure ok:true with no exceptions/console errors/canvas_blank. If tests/features.json exists, keep its active probes valid.\n" +
            "- Keep temp artifacts only in %TEMP% or .turbo-agent/dev/" + id + "/; do not add node_modules/browser profiles/logs to the worktree.\n" +
            "EFFICIENCY: Work in a small number of tool calls. Inspect the current deliverable once, write the complete improved deliverable and compact tests (prefer write_file/whole-block edits over dozens of micro-edits), run tests and smoke once, fix concrete failures once, then stop. Do not spend turns on lengthy analysis, repeated reads, or unrelated exploration.\n" +
            "OUTPUT (concise, <=220 words):\n" +
            "SUMMARY=<what changed and why it improves USER_GOAL>\n" +
            "CHANGES=<files/features changed>\n" +
            "EVIDENCE=<tests + smoke result>\n" +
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
                "GATES: tests/run.cmd PASS; web_smoke PASS (when applicable)\n"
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
            "BASELINE:\n" + base + "\n" + failed_block + cand +
            "\nRULES:\n" +
            "- Compare each candidate against BASELINE on USER_GOAL and HARD requirements. Adopt a candidate only if it is a clear net improvement, preserves existing working features, and shows no regression; treat missing/failing gates or unverified claims as negative.\n" +
            "- Choose at most ONE candidate per round: the strongest overall net improvement. Other good ideas can be applied in later rounds.\n" +
            "- If BASELINE is EMPTY and any candidate passed gates, ADOPT the strongest candidate.\n" +
            "- Otherwise KEEP current mainline unless a candidate is clearly better.\n" +
            "OUTPUT exactly these lines:\n" +
            "DECISION=ADOPT|KEEP\n" +
            "WINNER=<candidate id or NONE>\n" +
            "REASON=<concise evidence-based comparison>\n" +
            "ADVICE=<2-4 concise high-impact suggestions for the next iteration>"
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
                if slots_n > total
                    slots_n = total
                end
                let st0 = host_call("project_status")
                let main_c = st0["mainline_commit"]
                let ids = array_new()
                let prompts = array_new()
                let picked = 0
                while picked < slots_n
                    let idx = cursor
                    if idx >= total
                        idx = idx - total
                    end
                    let node = nodes_now[idx]
                    let id = node["id"]
                    host_call("workspace_reset", id)
                    let ws = st0["workspaces"][id]
                    ids = array_push(ids, id)
                    prompts = array_push(prompts, dev_job(node, round, input, plan, feedback, main_c, ws))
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
                let remaining = slots_n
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
                let decision = "KEEP"
                let winner = ""
                let judge_out = ""
                if npass > 0
                    let m_exists = host_call("project_mainline_exists")
                    if npass == 1 && !m_exists
                        winner = p_ids[0]
                        decision = "ADOPT"
                        judge_out = "DECISION=ADOPT\nWINNER=" + winner + "\nREASON=Only passing candidate in the initial round; establishes the mainline.\nADVICE=Build on this baseline next round with focused user-visible improvements."
                    else
                        log("round " + round + ": judging " + npass + " candidate(s)")
                        let jctx = "judge-" + sid + "-r" + round
                        judge_out = ask_slot(judge_prompt(round, input, p_ids, p_texts, p_stats, npass, m_exists, mainline_report, failed_note), jctx)
                        decision = host_call("str_token_after_last", judge_out, "DECISION=")
                        winner = host_call("str_token_after_last", judge_out, "WINNER=")
                    end
                else
                    judge_out = "DECISION=KEEP\nREASON=No candidate passed the host gates this round.\nADVICE=Make the deliverable plus tests/run.cmd and smoke pass next round."
                end
                let adopted = 0
                if decision == "ADOPT" && winner != "" && winner != "NONE"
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
                        let ad = host_call("project_adopt", winner, round, "round " + round + " adopt " + winner)
                        if ad["ok"]
                            let sm = host_call("project_run_smoke", winner)
                            if sm["ok"]
                                adopted = 1
                                let wr = ""
                                let wi2 = 0
                                while wi2 < npass
                                    if p_ids[wi2] == winner
                                        wr = p_texts[wi2]
                                    end
                                    wi2 = wi2 + 1
                                end
                                mainline_report = clip(wr, 1100)
                                log("round " + round + " mainline adopted " + winner + " mainline=" + ad["after"])
                            else
                                let rb = host_call("project_rollback", ad["after"], ad["before"])
                                log("round " + round + " post-adopt smoke failed; rolled back ok=" + rb["ok"])
                                host_call("duel_note_no_update")
                            end
                        else
                            log("round " + round + " adopt failed: " + clip(ad["error"], 200))
                            host_call("duel_note_no_update")
                        end
                    else
                        log("round " + round + " judge selected an unknown winner; keeping mainline")
                        host_call("duel_note_no_update")
                    end
                else
                    host_call("duel_note_no_update")
                end
                let outcome = "ROUND " + round + " OUTCOME: " + decision
                if adopted == 1
                    outcome = outcome + " (mainline updated)"
                end
                let fb = outcome + "\n" + judge_out
                if host_call("str_len", failed_note) > 0
                    fb = fb + "\nGATE_FAILURES: " + failed_note
                end
                feedback = clip(fb, 1200)
                log("round " + round + " done: decision=" + decision + " winner=" + winner + " adopted=" + adopted)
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

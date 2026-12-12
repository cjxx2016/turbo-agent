// Assistant agent: the orchestration policy lives here.
//
// It bootstraps the project (empty directory, git repo without commits, or an
// existing repo), generates one NL script per competing developer role, then
// runs a continuous pairwise pipeline:
//   - implementations finish concurrently and are paired in completion order;
//   - the first two finishers review each other, the odd one waits and pairs
//     with the next completion;
//   - after every pair review the better candidate is promoted to mainline.
// There is no fixed round cap. The loop stops only when several consecutive
// batches produce no change (or the user cancels); idle_limit and the role
// table below are editable without touching C++.

start(input)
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
            if !env_has_attr("peer_" + id)
                env_set("peer_" + id, "")
            end
            ensure_workspace(id)
        end
        return nodes
    end

    func dev_task(task_text, node_id, peer_text, round_value)
        return "IMPL:\n" + task_text +
            "\nNODE_PROMPT:\n" + host_call("node_prompt", node_id) +
            "\nREQUIREMENTS:\n" + host_call("requirements_digest", node_id) +
            "\nPEER_FEEDBACK:\n" + peer_text +
            "\nround=" + round_value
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

    func choose_pair(judge_text, first, second)
        let pair_pick = host_call("str_find_any", judge_text, [first, second])
        if pair_pick == ""
            return first
        end
        return pair_pick
    end

    func node_specs(nodes)
        let out = ""
        forin(node, nodes)
            out = out + node["id"] + " [" + node["role"] + "]" + "\n" +
                host_call("node_prompt", node["id"]) + "\n\n"
        end
        return out
    end

    // Check the winner against the structured requirements before promoting.
    // Requirements are scoped per agent by the RequirementStore; an empty
    // digest means this task had no extracted requirements.
    func compliance_check(agent, review_round, plan_text, task_text)
        let req = host_call("requirements_digest", agent)
        if req == ""
            return {"ok": 1, "reason": "", "text": ""}
        end
        let c_diff = host_call("project_diff", agent)
        let c_stat = host_call("project_diff_stat", agent)
        let c_prompt = "COMPLIANCE CHECK for " + agent + ". Check the candidate against every requirement. For each requirement report R# PASS/FAIL/UNKNOWN and evidence. For SOURCE requirements, actually use web_fetch/web_search to verify the specified URL or material and include the URL; if it cannot be verified, mark UNKNOWN, not PASS. For FACTUAL requirements, require concrete evidence. If any HARD requirement fails, answer REJECT; otherwise PASS." + "\n" +
            "REQUIREMENTS:" + "\n" + req + "\n" +
            "NODE_PROMPT:" + "\n" + host_call("node_prompt", agent) + "\n" +
            "TASK:" + "\n" + task_text + "\n" +
            "PLAN:" + "\n" + plan_text + "\n" +
            "FILES:" + "\n" + c_stat + "\n" +
            "DIFF:" + "\n" + clip(c_diff, 32000)
        let c_verdict = ask_slot(c_prompt, "compliance")
        let c_reject = host_call("str_find_any", c_verdict, ["REJECT", "reject", "HARD FAIL", "hard fail"])
        if c_reject != ""
            return {"ok": 0, "reason": "requirements_failed", "text": c_verdict}
        end
        return {"ok": 1, "reason": "", "text": c_verdict}
    end

    func sync_all(agent_ids)
        let sync_i = 0
        let sync_n = array_len(agent_ids)
        while sync_i < sync_n
            // Best effort: a merge conflict must not discard a candidate's
            // uncommitted work. Leave the worktree intact for the next round.
            host_call("workspace_sync", agent_ids[sync_i])
            sync_i = sync_i + 1
        end
        return 0
    end

    // Sync only the pair. The third task may still be running in its
    // worktree; touching it while its Agent is writing would race.
    func sync_pair(first, second)
        // Best effort: never reset on conflict. A failed merge leaves the
        // candidate worktree unchanged so its diff/review can still use it.
        host_call("workspace_sync", first)
        host_call("workspace_sync", second)
        return 0
    end

    // One pair review + mainline evaluation/commit. Returns the promote result
    // with "best" and both review texts attached.
    func pair_review(first, second, review_round, plan_text, task_text)
        // Diff first, without merging mainline into the candidate: the
        // candidate may have uncommitted work, and a merge at this point could
        // fail and (with reset) discard it. project_diff already compares the
        // worktree against the current mainline.
        let pair_d1 = host_call("project_diff", first)
        let pair_d2 = host_call("project_diff", second)
        let pair_s1 = host_call("project_diff_stat", first)
        let pair_s2 = host_call("project_diff_stat", second)
        let req_first = host_call("requirements_digest", first)
        let req_second = host_call("requirements_digest", second)
        let np_first = host_call("node_prompt", first)
        let np_second = host_call("node_prompt", second)
        if (pair_d1 == "") && (pair_d2 == "")
            return {"ok": 0, "reason": "no_changes", "best": "", "error": ""}
        end
        // A clean side loses without needing a review, but the non-empty
        // candidate still has to satisfy its requirements.
        if pair_d1 == ""
            let comp2 = compliance_check(second, review_round, plan_text, task_text)
            if !comp2["ok"]
                env_set("peer_" + first, comp2["text"])
                env_set("peer_" + second, comp2["text"])
                log("compliance failed: " + second)
                return {"ok": 0, "reason": "requirements_failed", "best": second,
                    "error": comp2["text"]}
            end
            let pair_p2 = host_call("project_promote", second, review_round)
            if pair_p2["ok"]
                sync_pair(first, second)
            end
            if !pair_p2["ok"] && pair_p2["reason"] == "merge_conflict"
                let conflict_note2 = "\nMERGE_CONFLICT:\n" + pair_p2["error"]
                env_set("peer_" + first, env_get("peer_" + first) + conflict_note2)
                env_set("peer_" + second, env_get("peer_" + second) + conflict_note2)
            end
            pair_p2["best"] = second
            log("pair " + first + " vs " + second + " -> " + second +
                " clean-side ok=" + pair_p2["ok"] +
                " reason=" + pair_p2["reason"] +
                " auto_merged=" + pair_p2["auto_merged"] +
                " mainline=" + pair_p2["after"])
            return pair_p2
        end
        if pair_d2 == ""
            let comp1 = compliance_check(first, review_round, plan_text, task_text)
            if !comp1["ok"]
                env_set("peer_" + first, comp1["text"])
                env_set("peer_" + second, comp1["text"])
                log("compliance failed: " + first)
                return {"ok": 0, "reason": "requirements_failed", "best": first,
                    "error": comp1["text"]}
            end
            let pair_p1 = host_call("project_promote", first, review_round)
            if pair_p1["ok"]
                sync_pair(first, second)
            end
            if !pair_p1["ok"] && pair_p1["reason"] == "merge_conflict"
                let conflict_note1 = "\nMERGE_CONFLICT:\n" + pair_p1["error"]
                env_set("peer_" + first, env_get("peer_" + first) + conflict_note1)
                env_set("peer_" + second, env_get("peer_" + second) + conflict_note1)
            end
            pair_p1["best"] = first
            log("pair " + first + " vs " + second + " -> " + first +
                " clean-side ok=" + pair_p1["ok"] +
                " reason=" + pair_p1["reason"] +
                " auto_merged=" + pair_p1["auto_merged"] +
                " mainline=" + pair_p1["after"])
            return pair_p1
        end

        log("mutual review: " + first + " <-> " + second)
        let pair_q1 = "REVIEW:\nYOURS (" + first + "):\n" + clip(pair_d1, 24000) + "\nPEER (" + second + "):\n" + clip(pair_d2, 40000) + "\nPEER_FILES:\n" + pair_s2 + "\nPLAN:\n" + plan_text + "\nTASK:\n" + task_text + "\nREQUIREMENTS_YOURS:\n" + req_first + "\nREQUIREMENTS_PEER:\n" + req_second + "\nNODE_PROMPT_YOURS:\n" + np_first + "\nNODE_PROMPT_PEER:\n" + np_second + "\nCheck both candidates against every explicit requirement. For SOURCE/FACTUAL requirements, verify citations and evidence (use web tools when available). Report BETTER/DEFICIENT/WRONG/REMOVE/MISSING/VERDICT; for missing requirements include the R# id."
        let pair_q2 = "REVIEW:\nYOURS (" + second + "):\n" + clip(pair_d2, 24000) + "\nPEER (" + first + "):\n" + clip(pair_d1, 40000) + "\nPEER_FILES:\n" + pair_s1 + "\nPLAN:\n" + plan_text + "\nTASK:\n" + task_text + "\nREQUIREMENTS_YOURS:\n" + req_second + "\nREQUIREMENTS_PEER:\n" + req_first + "\nNODE_PROMPT_YOURS:\n" + np_second + "\nNODE_PROMPT_PEER:\n" + np_first + "\nCheck both candidates against every explicit requirement. For SOURCE/FACTUAL requirements, verify citations and evidence (use web tools when available). Report BETTER/DEFICIENT/WRONG/REMOVE/MISSING/VERDICT; for missing requirements include the R# id."
        let pair_rvs = parallel_agents([first, second], [pair_q1, pair_q2])
        let pair_rv1 = ""
        let pair_rv2 = ""
        let pair_ri = 0
        while pair_ri < 2
            if pair_rvs[pair_ri]["agent"] == first
                pair_rv1 = pair_rvs[pair_ri]["text"]
            end
            if pair_rvs[pair_ri]["agent"] == second
                pair_rv2 = pair_rvs[pair_ri]["text"]
            end
            pair_ri = pair_ri + 1
        end
        // Feedback each agent receives: the other agent's review of it.
        env_set("peer_" + first, pair_rv2)
        env_set("peer_" + second, pair_rv1)

        log("judge pair: " + first + " vs " + second)
        let pair_judge_prompt = "JUDGE this pair. Prefer the candidate that is complete, correct, minimal-risk, and mergeable; respect every explicit task requirement. Use FILES to check scope. Answer with exactly one id: " + first + " or " + second + ".\nTASK:\n" + task_text + "\nPLAN:\n" + plan_text + "\nREQUIREMENTS_A:\n" + req_first + "\nA=" + first + "\nFILES:\n" + pair_s1 + "\nDIFF:\n" + clip(pair_d1, 32000) + "\nREVIEW:\n" + clip(pair_rv2, 8000) + "\nREQUIREMENTS_B:\n" + req_second + "\nNODE_PROMPT_A:\n" + np_first + "\nNODE_PROMPT_B:\n" + np_second + "\nB=" + second + "\nFILES:\n" + pair_s2 + "\nDIFF:\n" + clip(pair_d2, 32000) + "\nREVIEW:\n" + clip(pair_rv1, 8000)
        let pair_judge = ask_slot(pair_judge_prompt, "judge")
        let pair_best = choose_pair(pair_judge, first, second)
        let pair_comp = compliance_check(pair_best, review_round, plan_text, task_text)
        if !pair_comp["ok"]
            env_set("peer_" + first, pair_rv2 + "\nCOMPLIANCE:\n" + pair_comp["text"])
            env_set("peer_" + second, pair_rv1 + "\nCOMPLIANCE:\n" + pair_comp["text"])
            log("compliance failed: " + pair_best)
            return {"ok": 0, "reason": "requirements_failed", "best": pair_best,
                "error": pair_comp["text"], "review_first": pair_rv1,
                "review_second": pair_rv2}
        end
        let pair_promo = host_call("project_promote", pair_best, review_round)
        // A merge conflict is candidate-specific, not a reason to stop the
        // whole duel. Try the other reviewed candidate once.
        if !pair_promo["ok"] && pair_promo["reason"] == "merge_conflict"
            let alternate = first
            if pair_best == first
                alternate = second
            end
            log("promote conflict; trying alternate: " + alternate)
            let alt_comp = compliance_check(alternate, review_round, plan_text, task_text)
            if alt_comp["ok"]
                let alt_promo = host_call("project_promote", alternate, review_round)
                if alt_promo["ok"]
                    pair_best = alternate
                    pair_promo = alt_promo
                    pair_promo["fallback"] = 1
                else
                    log("alternate promote failed: " + alternate +
                        " reason=" + alt_promo["reason"])
                end
            else
                log("alternate compliance failed: " + alternate)
            end
        end
        if pair_promo["ok"]
            sync_pair(first, second)
        end
        if !pair_promo["ok"] && pair_promo["reason"] == "merge_conflict"
            let conflict_note = "\nMERGE_CONFLICT:\n" + pair_promo["error"]
            env_set("peer_" + first, env_get("peer_" + first) + conflict_note)
            env_set("peer_" + second, env_get("peer_" + second) + conflict_note)
        end
        pair_promo["best"] = pair_best
        pair_promo["review_first"] = pair_rv1
        pair_promo["review_second"] = pair_rv2
        log("pair " + first + " vs " + second + " -> " + pair_best +
            " ok=" + pair_promo["ok"] +
            " reason=" + pair_promo["reason"] +
            " auto_merged=" + pair_promo["auto_merged"] +
            " mainline=" + pair_promo["after"] +
            " error=" + clip(pair_promo["error"], 400))
        return pair_promo
    end

    if input == "__tick__"
        let st = host_call("project_status")
        st["agents"] = agent_list()
        st["slots"] = slot_list()
        emit("tick", st)
        return st
    end

    if !env_has_attr("peer_dev1")
        env_set("peer_dev1", "")
    end
    if !env_has_attr("peer_dev2")
        env_set("peer_dev2", "")
    end
    if !env_has_attr("peer_dev3")
        env_set("peer_dev3", "")
    end

    host_call("project_bootstrap")
    ensure_workspace("assistant")
    let initial_nodes = ensure_nodes()
    log("planning the task...")
    let plan = ask_slot("PLAN this task for the enabled nodes. Define acceptance criteria, contrast implementation strategies, and list merge risks. Keep it concise." + "\n" + "NODES:" + "\n" + node_specs(initial_nodes) + "\n" + "TASK:" + "\n" + input, "plan")
    log("plan ready")
    env_set("plan", plan)
    env_set("task", input)

    log("extracting requirements...")
    let req_prompt = "EXTRACT REQUIREMENTS from the user task and the enabled node prompts. Return ONLY a JSON array. Each object must have: kind (HARD|SOURCE|FACTUAL|FORMAT|FORBIDDEN|ACCEPTANCE), text, hard (boolean), scope (global or agents), agents (array of node ids that need it), source. Split compound requirements. Preserve explicit URLs, sources, truthfulness/evidence rules, forbidden actions, output format, and acceptance checks. Use global when every node needs it." + "\n" + "NODES:" + "\n" + node_specs(initial_nodes) + "\n" + "PLAN:" + "\n" + plan + "\n" + "TASK:" + "\n" + input
    let req_json = ask_slot(req_prompt, "requirements")
    let req_res = host_call("requirements_import", req_json)
    let req_count = req_res["count"]
    let req_error = req_res["error"]
    log("requirements: " + req_count + " error=" + req_error)
    if req_count == 0 && req_error != ""
        emit("requirements_error", {"error": req_error})
    end

    // No fixed round cap. `idle_limit` comes from the service config:
    // 0 (default) = run until cancelled; positive = stop after that many
    // consecutive batches without a mainline update.
    let idle_limit = host_call("idle_limit")
    let pending = ""
    let idle = 0
    let promoted = 0
    let round = 0
    let fatal = ""
    while 1
        if cancelled()
            break
        end
        // Re-read the blueprint every batch: node add/delete/edit and script
        // edits from the web console take effect here, at the next step.
        if pending != "" && !host_call("blueprint_has", pending)
            pending = ""
        end
        let nodes = ensure_nodes()
        let node_ids = array_new()
        let batch_ids = array_new()
        let batch_prompts = array_new()
        forin(node, nodes)
            let nid = node["id"]
            node_ids = array_push(node_ids, nid)
            // The odd finisher from the previous batch waits; do not run it
            // again until it has been paired with the next completion.
            if nid != pending
                batch_ids = array_push(batch_ids, nid)
                let peer = env_get("peer_" + nid)
                batch_prompts = array_push(batch_prompts,
                                           dev_task(input, nid, peer, round))
            end
        end
        let batch_n = array_len(batch_ids)
        if batch_n == 0
            log("no enabled blueprint nodes; stopping")
            break
        end

        // Bring each candidate to the current mainline before it edits. This
        // is best effort: if the worktree has conflicting local changes the
        // merge is aborted and the agent keeps its own state.
        let pre_i = 0
        while pre_i < batch_n
            let pre = host_call("workspace_sync", batch_ids[pre_i])
            if !pre["ok"]
                log("pre-task sync unresolved: " + batch_ids[pre_i])
            else
                if pre["auto_merged"]
                    log("pre-task sync auto-merged: " + batch_ids[pre_i])
                end
                let pre_note = "\nMAINLINE_SYNC_CONFLICT:\n" + pre["error"]
                env_set("peer_" + batch_ids[pre_i],
                        env_get("peer_" + batch_ids[pre_i]) + pre_note)
            end
            pre_i = pre_i + 1
        end

        // Start all tasks, but consume completions one by one. As soon as the
        // second one arrives, the first two review each other while the odd
        // task keeps running.
        log("batch " + round + " start: " + batch_ids + " pending=" + pending)
        let token = task_start(batch_ids, batch_prompts)
        let remaining = batch_n
        let batch_promoted = 0
        let batch_changed = 0
        while remaining > 0
            let item = task_next(token)
            if item["done"] == 1
                break
            end
            remaining = remaining - 1
            let agent = item["agent"]
            if item["ok"]
                // The candidate is complete; bring it to the current mainline
                // before diff/review. Other tasks are still running and are
                // deliberately not touched here. Never reset on failure: the
                // candidate's uncommitted work must survive for review.
                let done_sync = host_call("workspace_sync", agent)
                if !done_sync["ok"]
                    let sync_note = "\nMAINLINE_SYNC_CONFLICT:\n" + done_sync["error"]
                    env_set("peer_" + agent,
                            env_get("peer_" + agent) + sync_note)
                end
                let diff = host_call("project_diff", agent)
                if diff != ""
                    batch_changed = batch_changed + 1
                    log("batch " + round + " completion: " + agent)
                    if pending == ""
                        pending = agent
                        log("waiting for a partner: " + pending)
                    else
                        log("pair review: " + pending + " vs " + agent)
                        let pr = pair_review(pending, agent, round, plan, input)
                        if pr["ok"]
                            batch_promoted = batch_promoted + 1
                            promoted = promoted + 1
                        else
                            let pr_reason = pr["reason"]
                            log("pair promote failed: " + pending + " vs " +
                                agent + " reason=" + pr_reason +
                                " error=" + clip(pr["error"], 400))
                            // A real infrastructure/git failure is not "no
                            // changes". Requirements failures are retryable:
                            // keep the loop alive and feed compliance back.
                            if pr_reason == "requirements_failed"
                                log("compliance blocked: " + pending + " vs " +
                                    agent)
                                emit("compliance_error", {"round": round,
                                    "agent_a": pending, "agent_b": agent,
                                    "best": pr["best"], "reason": pr_reason,
                                    "error": pr["error"]})
                            else
                                if pr_reason == "merge_conflict"
                                    log("merge conflict blocked: " + pending +
                                        " vs " + agent)
                                    emit("promote_conflict", {"round": round,
                                        "agent_a": pending, "agent_b": agent,
                                        "best": pr["best"], "reason": pr_reason,
                                        "error": pr["error"]})
                                else
                                    if pr_reason != "no_changes"
                                        emit("promote_error", {"round": round,
                                            "agent_a": pending, "agent_b": agent,
                                            "best": pr["best"], "reason": pr_reason,
                                            "error": pr["error"]})
                                        fatal = pr_reason
                                    end
                                end
                            end
                        end
                        pending = ""
                        if fatal != ""
                            break
                        end
                    end
                end
            else
                emit("agent_error", {"agent": agent, "error": item["error"]})
            end
        end
        task_release(token)

        // If nobody else produced a change, the waiting candidate is
        // evaluated alone instead of being stuck forever without a partner.
        if batch_changed == 0 && pending != ""
            let solo_comp = compliance_check(pending, round, plan, input)
            if !solo_comp["ok"]
                env_set("peer_" + pending, solo_comp["text"])
                log("compliance failed: " + pending)
            else
                let solo = host_call("project_promote", pending, round)
                if solo["ok"]
                    batch_promoted = batch_promoted + 1
                    promoted = promoted + 1
                    sync_all(node_ids)
                else
                    let solo_reason = solo["reason"]
                    log("solo " + pending + " failed reason=" + solo_reason +
                        " error=" + clip(solo["error"], 400))
                    if solo_reason == "merge_conflict"
                        let solo_conflict = "\nMERGE_CONFLICT:\n" + solo["error"]
                        env_set("peer_" + pending,
                                env_get("peer_" + pending) + solo_conflict)
                        emit("promote_conflict", {"round": round,
                            "agent_a": pending, "agent_b": "",
                            "best": pending, "reason": solo_reason,
                            "error": solo["error"]})
                    else
                        if solo_reason != "no_changes"
                            emit("promote_error", {"round": round,
                                "agent_a": pending, "agent_b": "",
                                "best": pending, "reason": solo_reason,
                                "error": solo["error"]})
                            fatal = solo_reason
                        end
                    end
                end
                log("solo " + pending + " ok=" + solo["ok"] +
                    " reason=" + solo["reason"] +
                    " auto_merged=" + solo["auto_merged"])
            end
            pending = ""
        end

        // Do not count a hard promote failure as an idle batch: idle_limit is
        // for "candidates produced no changes", not for a broken git state.
        if fatal != ""
            log("stopping after promote failure: " + fatal)
            break
        end

        if batch_promoted > 0
            idle = 0
        else
            idle = idle + 1
        end
        log("batch " + round + " promoted=" + promoted + " idle=" + idle +
            " pending=" + pending)
        if idle_limit > 0 && idle >= idle_limit
            break
        end
        round = round + 1
    end

    let st = host_call("project_status")
    st["rounds"] = round
    st["merged"] = promoted
    st["error"] = fatal
    st["agents"] = agent_list()
    return st
end

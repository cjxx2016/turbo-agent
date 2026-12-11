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

    func developer_source(id, role)
        let dev_tpl = host_call("script_source", "developer.nl")
        let dev_src1 = host_call("str_replace", dev_tpl, "{{AGENT}}", id)
        return host_call("str_replace", dev_src1, "{{ROLE}}", role)
    end

    func ensure_devs(input)
        let dev_ids = ["dev1", "dev2", "dev3"]
        let dev_roles = ["architect", "minimalist", "verifier"]
        let dev_slots = ["s0", "s1", "s2"]
        let dev_i = 0
        while dev_i < 3
            let dev_id = dev_ids[dev_i]
            let dev_role = dev_roles[dev_i]
            if host_call("str_contains", input, "test") && dev_role == "minimalist"
                dev_role = "verifier"
            end
            let dev_src = developer_source(dev_id, dev_role)
            let dev_ok = 0
            if agent_has(dev_id)
                dev_ok = agent_reload(dev_id, dev_src)
            else
                dev_ok = agent_create(dev_id, dev_src, dev_slots[dev_i])
            end
            if !dev_ok
                emit("agent_error", {"agent": dev_id, "error": "cannot load developer script"})
            end
            ensure_workspace(dev_id)
            dev_i = dev_i + 1
        end
        return dev_ids
    end

    func dev_task(task_text, peer_text, round_value)
        return task_text + "\nPEER_FEEDBACK:\n" + peer_text + "\nround=" + round_value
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

    func sync_all(agent_ids)
        let sync_i = 0
        while sync_i < 3
            let sync_res = host_call("workspace_sync", agent_ids[sync_i])
            if !sync_res["ok"]
                host_call("workspace_reset", agent_ids[sync_i])
            end
            sync_i = sync_i + 1
        end
        return 0
    end

    // One pair review + mainline evaluation/commit. Returns the promote result
    // with "best" and both review texts attached.
    func pair_review(first, second, review_round, plan_text, task_text, all_ids)
        let pair_d1 = host_call("project_diff", first)
        let pair_d2 = host_call("project_diff", second)
        let pair_s1 = host_call("project_diff_stat", first)
        let pair_s2 = host_call("project_diff_stat", second)
        if (pair_d1 == "") && (pair_d2 == "")
            return {"ok": 0, "reason": "no_changes", "best": ""}
        end
        // A clean side loses without needing a review.
        if pair_d1 == ""
            let pair_p2 = host_call("project_promote", second, review_round)
            if pair_p2["ok"]
                sync_all(all_ids)
            end
            pair_p2["best"] = second
            return pair_p2
        end
        if pair_d2 == ""
            let pair_p1 = host_call("project_promote", first, review_round)
            if pair_p1["ok"]
                sync_all(all_ids)
            end
            pair_p1["best"] = first
            return pair_p1
        end

        log("mutual review: " + first + " <-> " + second)
        let pair_q1 = "REVIEW:\nYOURS (" + first + "):\n" + clip(pair_d1, 24000) + "\nPEER (" + second + "):\n" + clip(pair_d2, 40000) + "\nPEER_FILES:\n" + pair_s2 + "\nPLAN:\n" + plan_text + "\nTASK:\n" + task_text + "\nCompare both candidates and report BETTER/DEFICIENT/WRONG/REMOVE/MISSING/VERDICT."
        let pair_q2 = "REVIEW:\nYOURS (" + second + "):\n" + clip(pair_d2, 24000) + "\nPEER (" + first + "):\n" + clip(pair_d1, 40000) + "\nPEER_FILES:\n" + pair_s1 + "\nPLAN:\n" + plan_text + "\nTASK:\n" + task_text + "\nCompare both candidates and report BETTER/DEFICIENT/WRONG/REMOVE/MISSING/VERDICT."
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
        let pair_judge = ask_slot("JUDGE this pair. Prefer the candidate that is complete, correct, minimal-risk, and mergeable; respect the task constraints. Use FILES to check scope. Answer with exactly one id: " + first + " or " + second + ".\nPLAN:\n" + plan_text + "\nA=" + first + "\nFILES:\n" + pair_s1 + "\nDIFF:\n" + clip(pair_d1, 32000) + "\nREVIEW:\n" + clip(pair_rv2, 8000) + "\nB=" + second + "\nFILES:\n" + pair_s2 + "\nDIFF:\n" + clip(pair_d2, 32000) + "\nREVIEW:\n" + clip(pair_rv1, 8000), "judge")
        let pair_best = choose_pair(pair_judge, first, second)
        let pair_promo = host_call("project_promote", pair_best, review_round)
        if pair_promo["ok"]
            sync_all(all_ids)
        end
        pair_promo["best"] = pair_best
        pair_promo["review_first"] = pair_rv1
        pair_promo["review_second"] = pair_rv2
        log("pair " + first + " vs " + second + " -> " + pair_best +
            " ok=" + pair_promo["ok"] + " mainline=" + pair_promo["after"])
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
    let ids = ensure_devs(input)
    log("planning the task...")
    let plan = ask_slot("PLAN this task for three competing developers with different mechanisms. Define acceptance criteria, contrast implementation strategies, and list merge risks. Keep it concise.\nTASK:\n" + input, "plan")
    log("plan ready")
    env_set("plan", plan)
    env_set("task", input)

    // No fixed round cap. `idle_limit` stops only after consecutive batches
    // where no pair produced a mainline update; 0 means run until cancelled.
    let idle_limit = 2
    let pending = ""
    let idle = 0
    let promoted = 0
    let round = 0
    while 1
        if cancelled()
            break
        end
        let p1 = env_get("peer_dev1")
        let p2 = env_get("peer_dev2")
        let p3 = env_get("peer_dev3")

        // The odd finisher from the previous batch waits; do not run it again
        // until it has been paired with the next completion.
        let batch_ids = ["dev1", "dev2", "dev3"]
        let batch_prompts = [dev_task(input, p1, round), dev_task(input, p2, round), dev_task(input, p3, round)]
        let batch_n = 3
        if pending == "dev1"
            batch_ids = ["dev2", "dev3"]
            batch_prompts = [dev_task(input, p2, round), dev_task(input, p3, round)]
            batch_n = 2
        end
        if pending == "dev2"
            batch_ids = ["dev1", "dev3"]
            batch_prompts = [dev_task(input, p1, round), dev_task(input, p3, round)]
            batch_n = 2
        end
        if pending == "dev3"
            batch_ids = ["dev1", "dev2"]
            batch_prompts = [dev_task(input, p1, round), dev_task(input, p2, round)]
            batch_n = 2
        end

        // Completion order, not input order: the first two finishers pair.
        log("batch " + round + " start: " + batch_ids + " pending=" + pending)
        let done = parallel_agents(batch_ids, batch_prompts)
        let order_text = done[0]["agent"]
        if batch_n > 1
            order_text = order_text + " -> " + done[1]["agent"]
        end
        if batch_n > 2
            order_text = order_text + " -> " + done[2]["agent"]
        end
        log("batch " + round + " completed: " + order_text)
        let i = 0
        let batch_promoted = 0
        let batch_changed = 0
        while i < batch_n
            let agent = done[i]["agent"]
            if done[i]["ok"]
                let diff = host_call("project_diff", agent)
                if diff != ""
                    batch_changed = batch_changed + 1
                    if pending == ""
                        pending = agent
                    else
                        log("pair review: " + pending + " vs " + agent)
                        let pr = pair_review(pending, agent, round, plan, input, ids)
                        if pr["ok"]
                            batch_promoted = batch_promoted + 1
                            promoted = promoted + 1
                        end
                        pending = ""
                    end
                end
            else
                emit("agent_error", {"agent": agent, "error": done[i]["error"]})
            end
            i = i + 1
        end

        // If nobody else produced a change, the waiting candidate is
        // evaluated alone instead of being stuck forever without a partner.
        if batch_changed == 0 && pending != ""
            let solo = host_call("project_promote", pending, round)
            if solo["ok"]
                batch_promoted = batch_promoted + 1
                promoted = promoted + 1
                sync_all(ids)
            end
            log("solo " + pending + " ok=" + solo["ok"] + " reason=" + solo["reason"])
            pending = ""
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
    st["agents"] = agent_list()
    return st
end

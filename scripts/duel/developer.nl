// Developer worker template. The assistant launches one single-round job per
// selected developer each round. Each job:
//   1. runs one implementation/improvement task in a fresh context and on the
//      agent's worktree (already reset to the current mainline by assistant);
//   2. checks the host test gate (tests/run.cmd, the task-specific executable
//      suite assigned by the assistant) and gives one focused repair stage if
//      it fails;
//   3. commits the candidate and returns a compact result/report to assistant.

start(job)
    let agent = "{{AGENT}}"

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

    let round = host_call("str_token_after_last", job, "ITERATION_ROUND=")
    if round == ""
        round = "0"
    end
    let wctx = host_call("duel_unique", "work-" + agent)
    context_create(wctx)
    context_switch(wctx)
    log(agent + ": iteration " + round + " start")
    let lease = slot_acquire(1)
    let out = slot_run(lease, job)
    let tr = host_call("project_run_tests", agent)
    if !tr["ok"]
        log(agent + ": iteration " + round + " test gate failed; repair stage")
        let rctx = host_call("duel_unique", "repair-" + agent)
        context_create(rctx)
        context_switch(rctx)
        let repair = "STAGE: REPAIR (single focused fix stage; host will re-run tests/run.cmd after you finish).\n" +
            "Agent " + agent + " round " + round + " previous implementation report:\n" + clip(out, 1000) + "\n" +
            "Host test gate failure (tests/run.cmd):\n" + clip(tr["output"], 1800) + "\n" +
            "The worktree contains the previous implementation. Fix the concrete failures without deleting or weakening core test coverage. " +
            "First determine whether the failure is in the deliverable/implementation or in a wrong test assertion; if a newly written test assertion contradicts correct deliverable behavior, correct or simplify that assertion. " +
            "Read only the files you need, apply the fix, and finish with concise SUMMARY/CHANGES/EVIDENCE and final line IMPL_DONE. " +
            "Do not re-run the gate or enter a verify/fix loop; host verification runs next."
        out = slot_run(lease, repair)
        context_switch("default")
        tr = host_call("project_run_tests", agent)
    end
    slot_release(lease)
    if !tr["ok"]
        log(agent + ": iteration " + round + " tests still failing; candidate skipped")
        return "RESULT=FAILED\nAGENT=" + agent + "\nROUND=" + round + "\nDETAIL=" + clip(tr["output"], 1000)
    end
    let dc = host_call("dev_commit", agent, round)
    if !dc["ok"]
        log(agent + ": iteration " + round + " commit failed: " + clip(dc["error"], 200))
        return "RESULT=FAILED\nAGENT=" + agent + "\nROUND=" + round + "\nDETAIL=" + clip(dc["error"], 600)
    end
    if dc["changed"] == 0
        log(agent + ": iteration " + round + " produced no changes")
        return "RESULT=NO_CHANGES\nAGENT=" + agent + "\nROUND=" + round
    end
    log(agent + ": iteration " + round + " committed " + dc["commit"])
    return "RESULT=OK\nAGENT=" + agent + "\nROUND=" + round + "\nCOMMIT=" + dc["commit"] + "\nCHANGED=" + dc["changed"] + "\nREPORT=" + clip(out, 1600)
end

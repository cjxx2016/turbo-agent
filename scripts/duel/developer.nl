// Developer worker template. The assistant launches one single-round job per
// selected developer each round. Each job:
//   1. runs one implementation/improvement task in a fresh context and on the
//      agent's worktree (already reset to the current mainline by assistant);
//   2. checks host gates (tests/run.cmd + web_smoke when applicable) and gives
//      one focused repair turn if a gate fails;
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
    let sm = host_call("project_run_smoke", agent)
    if !tr["ok"] || !sm["ok"]
        log(agent + ": iteration " + round + " gate failed (tests=" + tr["ok"] + " smoke=" + sm["ok"] + "); focused repair")
        let smoke_tool = host_call("duel_tool_path", "web_smoke.cjs")
        let repair = "ITERATION GATE REPAIR for " + agent + " (round " + round + ").\n" +
            "Observed gate results:\nTEST GATE:\n" + clip(tr["output"], 1200) + "\nSMOKE GATE:\n" + clip(sm["output"], 1200) + "\n" +
            "Fix only these concrete failures in your worktree without deleting or weakening tests. " +
            "Run `cmd /d /c tests\\run.cmd` from the worktree root (exit 0) and, for HTML deliverables, `node \"" + smoke_tool + "\" \"<absolute deliverable path>\"` (ok:true, no exceptions/console errors/canvas_blank). " +
            "Keep edits minimal; if a test/harness assertion is wrong, fix it once instead of looping; never resend an identical failing tool call. Finish with a concise SUMMARY/CHANGES/EVIDENCE and final line IMPL_DONE."
        out = slot_run(lease, repair)
        tr = host_call("project_run_tests", agent)
        sm = host_call("project_run_smoke", agent)
    end
    slot_release(lease)
    if !tr["ok"] || !sm["ok"]
        log(agent + ": iteration " + round + " gates still failing; candidate skipped")
        return "RESULT=FAILED\nAGENT=" + agent + "\nROUND=" + round + "\nDETAIL=" + clip(tr["output"] + "\n" + sm["output"], 1000)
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

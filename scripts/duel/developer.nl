// Developer agent template. assistant.nl generates one script per competing
// developer by replacing {{AGENT}} and {{ROLE}}.
//
// Each agent owns two NLSay contexts per round:
//   work   - implementation conversation
//   review - cross-review conversation (kept separate so it stays critical)
// The two roles share one deliverable; ROLE is only an implementation lens.
// Every model request acquires a slot, holds it while thinking, and releases
// it after that single reply.

start(task)
    func ask(prompt)
        let ask_lease = slot_acquire(1)
        let ask_tries = 0
        while !slot_valid(ask_lease) && ask_tries < 4
            slot_release(ask_lease)
            ask_lease = slot_acquire(1)
            ask_tries = ask_tries + 1
        end
        let ask_reply = slot_run(ask_lease, prompt)
        slot_release(ask_lease)
        return ask_reply
    end

    func strategy(role)
        if role == "architect"
            return "Map the current structure first. Prefer a coherent design with clear boundaries, explain tradeoffs, and keep the change scoped."
        end
        if role == "minimalist"
            return "Make the smallest correct improvement to the existing mainline deliverable. Touch the fewest files, preserve existing behavior, and do not replace it with a smaller from-scratch implementation."
        end
        if role == "detailer"
            return "Focus on visual richness and polish: lighting, palette, composition, particles, and recognizable silhouettes. Improve the existing scene without changing its rendering architecture."
        end
        if role == "optimizer"
            return "Focus on performance and robustness: reduce draw calls, instance repeated geometry, keep the frame rate target, eliminate console errors, and preserve visual quality."
        end
        if role == "verifier"
            return "Use the strict verifier perspective while implementing the SAME deliverable: reproduce acceptance checks, fix failures in the deliverable, and add tests only as supporting artifacts. Never replace the deliverable with a test harness or a different implementation."
        end
        return "Start from acceptance criteria and edge cases. Improve the existing deliverable, verify failure modes, and add tests only as supporting artifacts."
    end

    func review_prompt(lens, review_data)
        return "AGENT={{AGENT}} ROLE: Pair verifier (review only; do not edit files or commit).\n" +
            "LENS: " + lens + "\n" +
            "OBJECTIVE: Compare YOUR candidate with the PEER candidate in REVIEW_DATA. Judge first whether each meets USER_GOAL and USER_REQUIREMENTS (first-level, immutable); then check AGENT_PLAN_BAR/AGENT_PLAN (secondary, adjustable; they may be revised but never override the user goal or constraints). Identify concrete strengths, defects, missing items, regressions, and differences.\n" +
            "PROCEDURE: Read USER_GOAL and USER_REQUIREMENTS in REVIEW_DATA first; they are first-level and immutable. Then read the complete YOURS and PEER DIFF blocks and the PEER_FILES list; these supplied material blocks are the diff-level comparison basis. A diff-level review from them is sufficient; the independent pre-verify runs full acceptance. Use full-file reads, commands/tests, browser, screenshots, or vision only when a concrete claim cannot be judged from the supplied material; keep checks targeted, reuse this review context, and avoid repeating identical checks. The installed browser is `msedge` (the EDGE environment variable holds the full path; quote it if used); a browser startup failure is not a product defect. For SOURCE requirements, verify the specified material. Keep the report concise and finish in one pass.\n" +
            "OUTPUT: BETTER=<what is better>, DEFICIENT=<what is missing>, WRONG=<what is incorrect>, REMOVE=<what should go>, MISSING=<what is not covered>, ADD=<what should be added>, MODIFY=<what should change>, PLAN_CHANGE=<secondary plan change, optional>, VERDICT=<KEEP|IMPROVE>; for missing requirements include the R# id.\n" +
            "REVIEW_DATA:\n" + review_data
    end

    func impl_prompt(role, prep, mainline, round_note, feedback, dev_data)
        return "AGENT={{AGENT}} round=" + round + "\n" +
            "ROLE: Feature developer for your candidate. PERSPECTIVE={{ROLE}} is only an implementation lens, not a different job or deliverable.\n" +
            "STRATEGY: " + strategy(role) + "\n" +
            "MAINLINE: " + mainline + "\n" +
            "PREP:\n" + prep + "\n" +
            "ROUND_NOTE: " + round_note + feedback + "\n" +
            "PROCEDURE:\n" +
            "- Inspect the repository and the current mainline deliverable before editing. Every enabled node targets the same user-visible deliverable and acceptance criteria; choose your own implementation approach and file layout when the task permits, but do not replace the deliverable with a test harness, a partial fallback, or a different product. Make targeted improvements to the existing deliverable. If the file is large because it inlines a library, locate and edit only the scene/app code; honor every explicit constraint in TASK (for example a single HTML file).\n" +
            "- Use whatever inspection, tests, browser checks, or tools you judge useful; prefer targeted checks and reuse your work context; avoid repeating identical reads. The installed browser is `msedge` (the EDGE environment variable holds the full path; quote it if used). The independent pre-verify also runs acceptance.\n" +
            "- For large outputs use write_file and append_file in chunks (~4 KB); never emit a truncated tool call. Stop when the deliverable is complete and adequately checked.\n" +
            "FINISH: Before returning, commit ONLY the core deliverable file or files you changed on your candidate branch (for example `git add snake.html`, then `git commit` with a concise message naming {{AGENT}} and round). Do not stage or commit test scripts, screenshots, logs, temporary files, or other unrelated content. Put auxiliary or test files under .turbo-agent/dev/{{AGENT}}/ (the per-agent scratch directory, ignored by git), never in the repository root; remove any unrelated root files you created before committing. The assistant still runs pair review and synthesis and promotes the winner to mainline; your commit is your candidate iteration.\n" +
            "DATA:\n" + dev_data
    end

    func round_of(task)
        let r = host_call("str_token_after_last", task, "round=")
        if r == ""
            return "0"
        end
        return r
    end

    let sid = host_call("submission_id")
    let round = round_of(task)
    let work_ctx = "work-" + sid + "-" + round
    let review_ctx = "review-" + sid + "-" + round
    context_create(work_ctx)
    context_create(review_ctx)

    if host_call("str_find", task, "REVIEW:") == 0
        log("{{AGENT}}: cross-review")
        let lens = "general correctness"
        if "{{ROLE}}" == "architect"
            lens = "design coherence, boundaries, integration risk"
        end
        if "{{ROLE}}" == "verifier"
            lens = "missing tests, edge cases, regressions"
        end
        if "{{ROLE}}" == "minimalist"
            lens = "scope creep, unnecessary changes, merge risk"
        end
        if "{{ROLE}}" == "detailer"
            lens = "visual quality, composition, responsiveness, accessibility"
        end
        if "{{ROLE}}" == "optimizer"
            lens = "performance, robustness, regressions"
        end
        context_switch(review_ctx)
        let verdict = ask(review_prompt(lens, task))
        context_switch(work_ctx)
        return verdict
    end

    context_switch(work_ctx)
    env_set("task", task)
    env_set("round", round)
    let round_note = ""
    if round != "0"
        round_note = "IMPROVEMENT ROUND: mainline already contains a candidate. Read it, identify concrete weaknesses versus the task, and make real improvements. Do not return without changes unless the result is genuinely complete."
    end
    if !env_has_attr("focus")
        env_set("focus", "")
    end
    let focus = env_get("focus")
    let feedback = ""
    if focus != ""
        feedback = "\nPREVIOUS_FEEDBACK:\n" + focus
    end
    log("{{AGENT}}: preparing (" + "{{ROLE}}" + ")")
    let prep = "no pre-analysis"
    if "{{ROLE}}" == "architect"
        prep = ask("ROLE: Architect prep. RULES: no file edits. OUTPUT: a short design note covering current structure, proposed boundaries, integration points, and risks. PREP {{AGENT}}")
    end
    if "{{ROLE}}" == "verifier"
        prep = ask("ROLE: Acceptance-audit prep. RULES: no file edits. OUTPUT: the acceptance checks, concrete failures to fix in the SAME deliverable, and the commands to run; do not propose a separate test harness as the deliverable. PREP {{AGENT}}")
    end
    if "{{ROLE}}" == "minimalist"
        prep = ask("ROLE: Minimal-impact prep. RULES: no file edits. OUTPUT: the fewest files or functions to touch and what must not change. PREP {{AGENT}}")
    end
    let status = host_call("project_status")
    let impl = impl_prompt("{{ROLE}}", prep, status["mainline_commit"], round_note, feedback, task)
    log("{{AGENT}}: implementing round " + round)
    let out = ask(impl)
    let dc = host_call("dev_commit", "{{AGENT}}", round)
    let commit_note = ""
    if dc["ok"]
        commit_note = "\nDEV_COMMIT=" + dc["commit"]
    else
        commit_note = "\nDEV_COMMIT_FAILED=" + dc["error"]
    end
    env_set("last_impl", out)
    return "AGENT={{AGENT}} round=" + round + "\nIMPLEMENTATION:\n" + out + commit_note
end

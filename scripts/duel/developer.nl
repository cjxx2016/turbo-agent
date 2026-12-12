// Developer agent template. assistant.nl generates one script per competing
// developer by replacing {{AGENT}} and {{ROLE}}.
//
// Each agent owns two NLSay contexts:
//   work   - implementation and self-review conversation
//   review - cross-review conversation (kept separate so it stays critical)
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
            return "Make the smallest correct change. Touch the fewest files, preserve existing behavior, and avoid new abstractions unless required."
        end
        return "Start from acceptance criteria and edge cases. Add or adjust tests together with the implementation and verify failure modes."
    end

    func round_of(task)
        let rpos = host_call("str_find", task, "round=")
        if rpos < 0
            return "0"
        end
        let rlen = host_call("str_len", task)
        return host_call("str_substr", task, rpos + 6, rlen - rpos - 6)
    end

    context_create("work")
    context_create("review")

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
        context_switch("review")
        let verdict = ask("AGENT={{AGENT}} REVIEW ONLY. Do not edit files. Lens: " + lens + ". Compare your own candidate with the peer candidate and the acceptance criteria. Report BETTER=<what is better>, DEFICIENT=<what is missing>, WRONG=<what is incorrect>, REMOVE=<what should go>, MISSING=<not covered>, VERDICT=<KEEP|IMPROVE>.\n" + task)
        context_switch("work")
        return verdict
    end

    context_switch("work")
    env_set("task", task)
    let round = round_of(task)
    env_set("round", round)
    let round_note = ""
    if round != "0"
        round_note = "IMPROVEMENT ROUND: mainline already contains a candidate. Read it, identify concrete weaknesses versus the task, and make real improvements. Do not return without changes unless the result is genuinely complete."
    end
    if !env_has_attr("focus")
        env_set("focus", "")
    end
    let focus = env_get("focus")
    log("{{AGENT}}: preparing (" + "{{ROLE}}" + ")")
    let prep = "no pre-analysis"
    if "{{ROLE}}" == "architect"
        prep = ask("PREP {{AGENT}} DESIGN ONLY, no file edits. Produce a short design note: current structure, proposed boundaries, integration points, and risks.")
    end
    if "{{ROLE}}" == "verifier"
        prep = ask("PREP {{AGENT}} TEST PLAN ONLY, no file edits. List acceptance criteria, edge cases, and the tests or commands to run.")
    end
    if "{{ROLE}}" == "minimalist"
        prep = ask("PREP {{AGENT}} IMPACT PLAN ONLY, no file edits. List the fewest files or functions to touch and what must not change.")
    end
    let status = host_call("project_status")
    let impl = "AGENT={{AGENT}} round=" + round + "\nROLE={{ROLE}}\nSTRATEGY: " + strategy("{{ROLE}}") + "\nPREP:\n" + prep + "\nMAINLINE: " + status["mainline_commit"] + "\nROUND_NOTE: " + round_note + "\nTASK:\n" + task + "\nPREVIOUS_FEEDBACK:\n" + focus + "\nInspect the repository before editing. Implement the task completely in this workspace. Honor every explicit constraint in TASK (for example: a single HTML file). For large outputs, create the file with write_file and extend it with append_file in chunks; never emit a truncated tool call. Do not commit; the assistant promotes the winner."
    log("{{AGENT}}: implementing round " + round)
    let out = ask(impl)
    log("{{AGENT}}: self-review")
    let self = ask("AGENT={{AGENT}} REVIEW ONLY. Self-check the implementation against the task. Report VERDICT=<KEEP|IMPROVE>, MISSING=<items>, RISK=<items>, SUMMARY=<one line>.\nTASK:\n" + task + "\nIMPLEMENTATION:\n" + out)
    env_set("last_impl", out)
    env_set("last_review", self)
    env_set("focus", self)
    return "AGENT={{AGENT}} round=" + round + "\nIMPLEMENTATION:\n" + out + "\nSELF_REVIEW:\n" + self
end

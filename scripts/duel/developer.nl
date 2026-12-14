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
            return "Make the smallest correct improvement to the existing mainline deliverable. Touch the fewest files, preserve existing behavior, and do not replace it with a smaller from-scratch implementation."
        end
        if role == "detailer"
            return "Focus on visual richness and polish: lighting, palette, composition, particles, and recognizable silhouettes. Improve the existing scene without changing its rendering architecture."
        end
        if role == "optimizer"
            return "Focus on performance and robustness: reduce draw calls, instance repeated geometry, keep the frame rate target, eliminate console errors, and preserve visual quality."
        end
        if role == "verifier"
            return "Act as the strict verifier while implementing the SAME deliverable: reproduce the acceptance checks, fix failures in the deliverable, and add tests only as supporting artifacts. Never replace the deliverable with a test harness or a different implementation."
        end
        return "Start from acceptance criteria and edge cases. Improve the existing deliverable, verify failure modes, and add tests only as supporting artifacts."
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
    context_create("self")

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
        context_switch("review")
        let verdict = ask("AGENT={{AGENT}} You are now the verifier for this pair, not the feature developer. REVIEW ONLY, do not edit files. Lens: " + lens + ". Compare your own candidate with the peer candidate and the acceptance criteria. Report BETTER=<what is better>, DEFICIENT=<what is missing>, WRONG=<what is incorrect>, REMOVE=<what should go>, MISSING=<not covered>, VERDICT=<KEEP|IMPROVE>.\n" + task)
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
        prep = ask("PREP {{AGENT}} ACCEPTANCE AUDIT ONLY, no file edits. List the acceptance checks, concrete failures to fix in the SAME deliverable, and the commands to run. Do not propose a separate test harness as the deliverable.")
    end
    if "{{ROLE}}" == "minimalist"
        prep = ask("PREP {{AGENT}} IMPACT PLAN ONLY, no file edits. List the fewest files or functions to touch and what must not change.")
    end
    let status = host_call("project_status")
    let impl = "AGENT={{AGENT}} round=" + round + "\nYou are the feature developer for this round; the perspective below is only an implementation lens, not a different job or deliverable.\nPERSPECTIVE={{ROLE}}\nSTRATEGY: " + strategy("{{ROLE}}") + "\nPREP:\n" + prep + "\nMAINLINE: " + status["mainline_commit"] + "\nROUND_NOTE: " + round_note + "\nTASK:\n" + task + "\nPREVIOUS_FEEDBACK:\n" + focus + "\nInspect the repository and the current mainline deliverable before editing. All enabled nodes target the same user-visible deliverable and acceptance criteria; choose your own implementation approach and file layout when the task permits, but do not replace the deliverable with a test harness, a partial fallback, or a different product. Make targeted improvements to the existing deliverable. If the file is large because it inlines a library, do not rewrite or re-read the library; locate and edit only the scene/app code. Honor every explicit constraint in TASK (for example: a single HTML file). For large outputs, use write_file and append_file in chunks; never emit a truncated tool call. Then verify the result with whatever commands, tests, browser checks, or tools you judge appropriate for this task, and fix what fails before finishing. Do not claim success without evidence. Do not commit; the assistant promotes the winner."
    log("{{AGENT}}: implementing round " + round)
    let out = ask(impl)
    log("{{AGENT}}: self-review")
    context_switch("self")
    let self = ask("AGENT={{AGENT}} VERIFIER CONTEXT. Self-check the implementation against the task. Report VERDICT=<KEEP|IMPROVE>, MISSING=<items>, RISK=<items>, SUMMARY=<one line>.\nTASK:\n" + task + "\nIMPLEMENTATION:\n" + out)
    context_switch("work")
    env_set("last_impl", out)
    env_set("last_review", self)
    env_set("focus", self)
    return "AGENT={{AGENT}} round=" + round + "\nIMPLEMENTATION:\n" + out + "\nSELF_REVIEW:\n" + self
end

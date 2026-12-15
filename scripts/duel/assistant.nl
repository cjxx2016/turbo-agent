// Assistant agent: the orchestration policy lives here.
//
// It bootstraps the project (empty directory, git repo without commits, or an
// existing repo), generates one NL script per competing developer perspective,
// then runs a continuous pairwise pipeline:
//   - implementations finish concurrently and are paired in completion order;
//   - the first two finishers review each other, the odd one waits and pairs
//     with the next completion;
//   - the assistant synthesizes both candidates with the current mainline in a
//     clean synthesis worktree (merge strengths, remove weaknesses), then the
//     exact synthesis tree is checked by a verify agent before mainline moves
//     and confirmed again after the CAS.
// Developer identity is context-scoped: work = feature developer,
// review = verifier. The node role is only a perspective.
// There is no fixed round cap. The loop stops only when several consecutive
// batches produce no change (or the user cancels); idle_limit and the role
// table below are editable without touching C++.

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
            if !env_has_attr("peer_" + id)
                env_set("peer_" + id, "")
            end
            ensure_workspace(id)
        end
        return nodes
    end

    func dev_task(task_text, node_id, peer_text, round_value)
        return "IMPL:\n" + task_text +
            "\nUSER_GOAL (IMMUTABLE):\n" + env_get("user_goal") +
            "\nAGENT_PLAN_BAR (SECONDARY, ADJUSTABLE):\n" + env_get("agent_plan_bar") +
            "\nAGENT_PLAN (SECONDARY, ADJUSTABLE):\n" + env_get("plan") + "\nNODE_PROMPT:\n" + host_call("node_prompt", node_id) +
            "\nUSER_REQUIREMENTS (IMMUTABLE, HARD):\n" + host_call("requirements_digest", node_id) +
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

    func verdict_is_keep(verdict)
        // The final exact token is the agent confirmation. Evidence is
        // requested by the prompt but not a separate gate: a verifier that
        // says KEEP after inspecting the tree has confirmed it.
        let decision = host_call("str_token_after_last", verdict, "VERDICT=")
        if decision == "KEEP"
            return 1
        end
        return 0
    end

    func verify_prompt(prefix, before, after, plan_text, task_text)
        let req = host_call("requirements_digest_all")
        let vstatus = host_call("project_status")
        let vrepo = vstatus["repo"]
        return prefix +
            ". The previous mainline is " + before +
            "; the proposed/new mainline is " + after +
            ". Inspect the actual tree and the candidates needed to judge the user goal; run the checks/tests you judge necessary; choose an acceptance run appropriate to the task. The environment exposes the installed browser as `msedge` (the EDGE environment variable holds the full path; quote it if you use it) plus Node for vm/DOM-stub checks; use whichever is appropriate. Keep each command bounded (set timeout_sec) and do not start background servers or pipelines that keep stdin open. For each concrete check write a line EVIDENCE=<command or inspection> => <observed result>. Reject it if any USER_GOAL/USER_REQUIREMENTS is violated. AGENT_PLAN/AGENT_PLAN_BAR are secondary and may be adjusted. Otherwise reject unless it is clearly better than the previous mainline in at least one concrete, verifiable dimension (new feature, fixed defect, stronger validation, passing new tests, measurable performance/accessibility); equality or cosmetic-only changes are not enough. If it is not clearly the best current implementation, or it does not actually work, reject it. Compare the synthesis deliverable against EACH pair candidate as well as the previous mainline; candidate worktrees are under the repository .turbo-agent/duel/worktrees/dev1, dev2 and dev3, so inspect them. A candidate strength is relevant when a concrete user-visible behavior or quality in it directly serves USER_GOAL or a USER_REQUIREMENT (for example richer or more polished visuals for a goal such as 精美/有创意, more complete or fun gameplay for 好玩, fewer defects or stronger robustness). Do not dismiss a relevant strength merely because USER_REQUIREMENTS did not spell it out separately: USER_GOAL is also a first-level standard. If any candidate has a relevant strength that the synthesis lacks, the synthesis is weaker in that dimension: state the missing strength as EVIDENCE and return VERDICT=ROLLBACK. Judge by USER_GOAL/USER_REQUIREMENTS, not by diff size; do not reject merely because the diff is small, and do not accept merely because the diff is large. Include the candidate comparison in EVIDENCE. A browser/tool that fails to start is an environment problem, not a candidate defect: switch to an equivalent check (Node/vm, DOM stub, static execution, or a direct `msedge` invocation) and report the failure as evidence. Do not ROLLBACK solely because the browser or a particular test harness is unavailable. Do not require tests or checks that USER_REQUIREMENTS do not ask for. Inspect the new mainline via the commit/tree named above (for example `git show ta/main:snake.html` or `git show <after>:snake.html`); the repository root working-tree HEAD may remain on an older branch and is not the mainline. For a headless browser check use a bare command such as `msedge --headless=new --disable-gpu --no-sandbox --virtual-time-budget=2500 --dump-dom file:///...`; avoid `start`, shell `&`, and unquoted `%EDGE%`. If you find no concrete violation and the candidate is clearly better, KEEP. End with exactly VERDICT=KEEP or VERDICT=ROLLBACK." +
            "\nUSER_GOAL (IMMUTABLE):\n" + env_get("user_goal") +
            "\nAGENT_PLAN_BAR (SECONDARY, ADJUSTABLE):\n" + env_get("agent_plan_bar") +
            "\nTASK:\n" + task_text +
            "\nAGENT_PLAN (SECONDARY, ADJUSTABLE):\n" + plan_text +
            "\nUSER_REQUIREMENTS (IMMUTABLE, HARD):\n" + req +
            "\nREPOSITORY: " + vrepo +
            "\nCANDIDATE_WORKTREES: " + vrepo + "/.turbo-agent/duel/worktrees/dev1, dev2, dev3"
    end

    func decide_verdict(verdict, phase, review_round)
        // A report can describe the evidence but omit the machine-readable
        // final token, or stop at "incomplete" after a tool failure. Ask once
        // for the actual decision, carrying the report rather than rerunning
        // every check. A malformed report must not silently become ROLLBACK.
        let decision = host_call("str_token_after_last", verdict, "VERDICT=")
        if decision == "KEEP" || decision == "ROLLBACK"
            return verdict
        end
        let sid = env_get("sid")
        let fix = "FINAL VERIFY DECISION (" + phase + "). Your prior report is below. Give the decision now from the evidence already gathered; do not demand an unavailable tool, and do not ignore a concrete USER_GOAL/USER_REQUIREMENTS violation. A browser startup failure is not a product defect. Reply with one short sentence and end with exactly VERDICT=KEEP or VERDICT=ROLLBACK.\nPRIOR REPORT:\n" + clip(verdict, 14000)
        return ask_slot(fix, "verify-decision-" + sid + "-" + phase + "-" + review_round)
    end

    func verify_mainline(before, after, candidate, plan_text, task_text, review_round)
        let sid = env_get("sid")
        let status = host_call("project_status")
        let repo = status["repo"]
        let prefix = "POST-MERGE VERIFY. Candidate " + candidate +
            " was promoted from " + before + " to " + after +
            " on mainline in " + repo
        let vprompt = verify_prompt(prefix, before, after, plan_text, task_text)
        let verdict = ask_slot(vprompt, "verify-post-" + sid + "-" + review_round)
        verdict = decide_verdict(verdict, "post", review_round)
        if verdict_is_keep(verdict) == 1
            return {"rollback": 0, "text": verdict}
        end
        return {"rollback": 1, "text": verdict}
    end

    func verify_proposal(proposal, candidate, plan_text, task_text, review_round)
        let sid = env_get("sid")
        let before = proposal["before"]
        let merge_commit = proposal["merge_commit"]
        let integration = proposal["integration"]
        let prefix = "PRE-MERGE VERIFY. Candidate " + candidate +
            " is not on mainline yet. Its exact merge result is checked out in the integration worktree " + integration +
            " and would be committed as " + merge_commit +
            " from mainline " + before
        let vprompt = verify_prompt(prefix, before, merge_commit, plan_text, task_text)
        let verdict = ask_slot(vprompt, "verify-pre-" + sid + "-" + review_round)
        verdict = decide_verdict(verdict, "pre", review_round)
        if verdict_is_keep(verdict) == 1
            return {"keep": 1, "text": verdict}
        end
        return {"keep": 0, "text": verdict}
    end

    func recoverable_promote_reason(reason)
        if reason == "merge_conflict"
            return 1
        end
        if reason == "gate_failed"
            return 1
        end
        if reason == "requirements_failed"
            return 1
        end
        return 0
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
        let sid = env_get("sid")
        let req = host_call("requirements_digest", agent)
        if agent == "@synthesis"
            req = host_call("requirements_digest_all")
        end
        if req == ""
            return {"ok": 1, "reason": "", "text": ""}
        end
        let c_diff = host_call("project_diff", agent)
        let c_stat = host_call("project_diff_stat", agent)
        let c_prompt = "COMPLIANCE CHECK for " + agent + ". Check the candidate against every requirement. For each requirement report R# PASS/FAIL/UNKNOWN and evidence. For SOURCE requirements, actually use web_fetch/web_search to verify the specified URL or material and include the URL; if it cannot be verified, mark UNKNOWN, not PASS. For FACTUAL requirements, require concrete evidence. If any HARD requirement fails, answer REJECT; otherwise PASS. Do not run commands or tests; the independent pre-verify handles runtime checks. End with exactly one final line: VERDICT=PASS or VERDICT=REJECT." + "\n" +
            "USER_REQUIREMENTS (IMMUTABLE, HARD):" + "\n" + req + "\n" +
            "NODE_PROMPT:" + "\n" + host_call("node_prompt", agent) + "\n" +
            "TASK:" + "\n" + task_text + "\n" +
            "PLAN:" + "\n" + plan_text + "\n" +
            "FILES:" + "\n" + c_stat + "\n" +
            "DIFF:" + "\n" + clip(c_diff, 32000)
        let c_context = "compliance-" + sid + "-" + review_round
        let c_verdict = ask_slot(c_prompt, c_context)
        let c_decision = host_call("str_token_after_last", c_verdict, "VERDICT=")
        if c_decision != "PASS" && c_decision != "REJECT"
            // A detailed report may use "HARD FAIL" in prose (including
            // "no HARD FAIL"); require the explicit final token once.
            let retry_prompt = "COMPLIANCE CHECK FINAL VERDICT for " + agent + ". If any HARD requirement below failed, answer VERDICT=REJECT; otherwise answer VERDICT=PASS. Use the provided material only; do not run commands. End with exactly one final line: VERDICT=PASS or VERDICT=REJECT." + "\n" +
                "USER_REQUIREMENTS (IMMUTABLE, HARD):" + "\n" + req + "\n" +
                "FILES:" + "\n" + c_stat + "\n" +
                "DIFF:" + "\n" + clip(c_diff, 16000)
            c_verdict = ask_slot(retry_prompt, "compliance-retry-" + sid + "-" + review_round)
            c_decision = host_call("str_token_after_last", c_verdict, "VERDICT=")
        end
        if c_decision != "PASS"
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

    func synthesis_block(label, id)
        if id == ""
            return ""
        end
        let st = host_call("project_status")
        let wss = st["workspaces"]
        let d = host_call("project_diff", id)
        let s = host_call("project_diff_stat", id)
        return "\n" + label + "=" + id +
            "\n" + label + "_WORKTREE=" + wss[id] +
            "\n" + label + "_FILES:\n" + s +
            "\n" + label + "_DIFF:\n" + clip(d, 30000)
    end

    func synthesis_prompt(first, second, review_a, review_b, plan_text, task_text, review_round)
        let st = host_call("project_status")
        let req = host_call("requirements_digest_all")
        let mainline = st["mainline_commit"]
        let repo = st["repo"]
        let a_block = synthesis_block("A", first)
        let b_block = synthesis_block("B", second)
        let review_text = ""
        if review_a != ""
            review_text = review_text + "\nA_REVIEW_OF_B:\n" + clip(review_a, 12000)
        end
        if review_b != ""
            review_text = review_text + "\nB_REVIEW_OF_A:\n" + clip(review_b, 12000)
        end
        let scope = "two candidates (A and B)"
        if first == "" || second == ""
            scope = "one candidate"
        end
        return "SYNTHESIZE. You are the assistant agent and you own the mainline update. Compare the " +
            scope + " and the CURRENT MAINLINE at " + repo +
            " (mainline commit " + mainline + "). Your current workspace is a clean synthesis worktree based on mainline; edit the deliverable there with your tools. Build ONE synthesized implementation that is better than every input: keep the strengths of each candidate, merge compatible improvements, fix weaknesses found in either candidate and in the mainline, and remove bad content. Do not simply copy one candidate. Your goal is to maximize extraction of the strengths of both candidate implementations and the current mainline: inspect both candidate deliverables (their full diffs against mainline and differing sections) and the mainline, identify their concrete user-visible strengths (features, mechanics, visual design, robustness, fixes), and build the best merged deliverable by incorporating every compatible improvement while preserving existing features. The amount of change should follow the comparison; do not target a small or large diff for its own sake, but incorporate every compatible improvement found. The merged result should be at least as good as every input against USER_GOAL/USER_REQUIREMENTS. Do not replace the deliverable with a test harness or a different product; remove temporary test artifacts before finishing so the synthesis tree contains only intended deliverable changes; never include __pycache__, .pyc, screenshots, logs, or test-only artifacts in the committed tree. USER_GOAL/USER_REQUIREMENTS are first-level and immutable; AGENT_PLAN/AGENT_PLAN_BAR are secondary and adjustable and must never override them. If you revise the secondary plan, add one line PLAN_UPDATE=<compact updated plan>; never modify the user goal or requirements. This must be a strict improvement over the previous mainline against the USER_GOAL/USER_REQUIREMENTS: add a verified capability, fix a real defect, or measurably improve quality; merely rewriting/cosmetic changes are not enough. If the mainline is already the best, make no changes and answer SYNTHESIS=MAINLINE. Otherwise make the changes; run any checks you judge useful (optional), and answer SYNTHESIS=READY. The separate pre-verify agent will run the independent checks. Use the candidate worktree paths and any tools/checks you need; the installed browser is available as `msedge` (the EDGE environment variable holds the full path; quote it if you use it). Write large deliverables in chunks of at most about 4 KB using write_file for the first chunk and append_file for the rest; never emit one huge tool call that can be cut off by max_tokens. The final deliverable must be written in the current synthesis workspace using a path relative to it (the task names the file, for example snake.html); do not leave it only in a candidate worktree. Before answering SYNTHESIS=READY, confirm that the synthesis workspace actually contains the deliverable and only intended artifacts. Reuse your prior synthesis context and the supplied blocks, avoid re-reading unchanged content, and prefer targeted checks. The independent pre-verify also runs acceptance. Keep commands bounded (set timeout_sec); do not start background servers or pipelines that keep stdin open." +
            a_block + b_block + review_text +
            "\nUSER_GOAL (IMMUTABLE):\n" + env_get("user_goal") +
            "\nAGENT_PLAN_BAR (SECONDARY, ADJUSTABLE):\n" + env_get("agent_plan_bar") +
            "\nTASK:\n" + task_text +
            "\nAGENT_PLAN (SECONDARY, ADJUSTABLE):\n" + plan_text +
            "\nUSER_REQUIREMENTS (IMMUTABLE, HARD):\n" + req +
            "\nround=" + review_round +
            "\nDo not run git commit; the host commits the synthesis tree. Your FINAL line must be exactly SYNTHESIS=READY or SYNTHESIS=MAINLINE. READY means the synthesis tree has been changed."
    end

    func synthesize_update(first, second, review_round, plan_text, task_text, review_a, review_b)
        let sid = env_get("sid")
        let prep = host_call("project_synthesis_prepare")
        if !prep["ok"]
            return {"ok": 0, "promoted": 0, "reason": "synthesis_prepare_failed",
                "error": prep["error"], "note": prep["error"]}
        end
        let prompt = synthesis_prompt(first, second, review_a, review_b, plan_text, task_text, review_round)
        let text = ask_slot(prompt, "synthesize-" + sid + "-" + review_round)
        let marker = host_call("str_token_after_last", text, "SYNTHESIS=")
        if marker != "READY"
            // The model may have edited/committed the tree but forgotten the
            // required final token. Ask once for the protocol line; never
            // promote without it.
            let fix = "You are still the synthesis agent. Your synthesis worktree is " + prep["path"] + ". Do not run git commit; the host commits it. If you still need to write the deliverable, use write_file for the first chunk and append_file for chunks of at most about 4 KB; never emit one huge tool call that can be cut off. Reply with a short summary and end with exactly SYNTHESIS=READY. If you made no change and mainline is already best, end with exactly SYNTHESIS=MAINLINE. The separate pre-verify agent will run the independent checks."
            text = ask_slot(fix, "synthesize-" + sid + "-" + review_round)
            marker = host_call("str_token_after_last", text, "SYNTHESIS=")
        end
        let plan_update = host_call("str_line_after_last", text, "PLAN_UPDATE=")
        if plan_update != ""
            env_set("plan", plan_update)
        end
        if marker != "READY"
            return {"ok": 1, "promoted": 0, "reason": "synthesis_mainline",
                "error": text, "note": text, "before": prep["before"], "after": ""}
        end
        let sc = host_call("project_synthesis_commit", prep["before"], review_round)
        if !sc["ok"]
            if sc["reason"] == "no_changes"
                return {"ok": 1, "promoted": 0, "reason": "synthesis_no_changes",
                    "error": text, "note": text, "before": prep["before"], "after": ""}
            end
            return {"ok": 0, "promoted": 0, "reason": sc["reason"],
                "error": sc["error"], "note": sc["error"], "before": prep["before"], "after": ""}
        end
        let comp = compliance_check("@synthesis", review_round, plan_text, task_text)
        if !comp["ok"]
            return {"ok": 0, "promoted": 0, "reason": "requirements_failed",
                "error": comp["text"], "note": comp["text"], "before": prep["before"], "after": ""}
        end
        let proposal = {"before": prep["before"], "merge_commit": sc["commit"], "integration": prep["path"]}
        let pre = verify_proposal(proposal, "synthesis", plan_text, task_text, review_round)
        if pre["keep"] == 0
            return {"ok": 1, "promoted": 0, "reason": "proposal_rejected",
                "error": pre["text"], "note": pre["text"], "before": prep["before"],
                "after": "", "commit": sc["commit"]}
        end
        let fin = host_call("project_finalize", prep["before"], sc["commit"], review_round, "synthesis")
        fin["best"] = "synthesis"
        if fin["after"] == ""
            fin["note"] = fin["error"]
            return fin
        end
        let post = verify_mainline(fin["before"], fin["after"], "synthesis", plan_text, task_text, review_round)
        if post["rollback"]
            let rb = host_call("project_rollback", fin["after"], fin["before"])
            if rb["ok"]
                return {"ok": 1, "promoted": 0, "best": "synthesis",
                    "reason": "rolled_back", "error": post["text"], "note": post["text"],
                    "before": fin["before"], "after": fin["after"], "tag": fin["tag"]}
            end
            return {"ok": 0, "promoted": 0, "best": "synthesis",
                "reason": "rollback_failed", "error": rb["error"], "note": rb["error"],
                "before": fin["before"], "after": fin["after"], "tag": fin["tag"]}
        end
        fin["ok"] = 1
        fin["promoted"] = 1
        fin["reason"] = "synthesized"
        fin["note"] = text
        return fin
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
        // Clean side: no peer to review, but the assistant still synthesizes
        // the changed candidate with the current mainline.
        if pair_d1 == ""
            log("synthesizing: " + second + " + mainline")
            let synth2 = synthesize_update("", second, review_round, plan_text, task_text, "", "")
            let note2 = "\nSYNTHESIS(" + synth2["reason"] + "):\n" +
                clip(synth2["note"], 6000)
            env_set("peer_" + first, env_get("peer_" + first) + note2)
            env_set("peer_" + second, env_get("peer_" + second) + note2)
            if synth2["promoted"] == 1
                sync_pair(first, second)
            end
            synth2["best"] = "synthesis"
            log("pair " + first + " vs " + second + " clean-side -> synthesis" +
                " ok=" + synth2["ok"] +
                " promoted=" + synth2["promoted"] +
                " reason=" + synth2["reason"] +
                " mainline=" + synth2["after"])
            return synth2
        end
        if pair_d2 == ""
            log("synthesizing: " + first + " + mainline")
            let synth1 = synthesize_update(first, "", review_round, plan_text, task_text, "", "")
            let note1 = "\nSYNTHESIS(" + synth1["reason"] + "):\n" +
                clip(synth1["note"], 6000)
            env_set("peer_" + first, env_get("peer_" + first) + note1)
            env_set("peer_" + second, env_get("peer_" + second) + note1)
            if synth1["promoted"] == 1
                sync_pair(first, second)
            end
            synth1["best"] = "synthesis"
            log("pair " + first + " vs " + second + " clean-side -> synthesis" +
                " ok=" + synth1["ok"] +
                " promoted=" + synth1["promoted"] +
                " reason=" + synth1["reason"] +
                " mainline=" + synth1["after"])
            return synth1
        end

        log("mutual review: " + first + " <-> " + second)
        let pair_q1 = "REVIEW:\nround=" + review_round + "\nYOURS (" + first + "):\n" + clip(pair_d1, 24000) + "\nPEER (" + second + "):\n" + clip(pair_d2, 40000) + "\nPEER_FILES:\n" + pair_s2 + "\nAGENT_PLAN (SECONDARY, ADJUSTABLE):\n" + plan_text + "\nTASK:\n" + task_text + "\nUSER_GOAL (IMMUTABLE):\n" + env_get("user_goal") +
            "\nAGENT_PLAN_BAR (SECONDARY, ADJUSTABLE):\n" + env_get("agent_plan_bar") + "\nUSER_REQUIREMENTS_YOURS (IMMUTABLE, HARD):\n" + req_first + "\nUSER_REQUIREMENTS_PEER (IMMUTABLE, HARD):\n" + req_second + "\nNODE_PROMPT_YOURS:\n" + np_first + "\nNODE_PROMPT_PEER:\n" + np_second + "\nFirst judge whether the implementation achieves the USER_GOAL and USER_REQUIREMENTS (first-level, immutable), then check AGENT_PLAN/AGENT_PLAN_BAR (secondary, adjustable; they cannot override the user goal/constraints). Use the provided diffs, file lists, requirements, plan, and task as a starting point. You may read full files, run commands/tests/browser, or use screenshots/vision if that improves an objective assessment; choose what you need, reuse your prior review context, and avoid repeating identical checks. The independent pre-verify also runs acceptance. For SOURCE requirements, verify the specified material. Focus on user-requirement violations, regressions, and concrete differences. Report BETTER/DEFICIENT/WRONG/REMOVE/MISSING/ADD/MODIFY/PLAN_CHANGE/VERDICT; for missing requirements include the R# id."
        let pair_q2 = "REVIEW:\nround=" + review_round + "\nYOURS (" + second + "):\n" + clip(pair_d2, 24000) + "\nPEER (" + first + "):\n" + clip(pair_d1, 40000) + "\nPEER_FILES:\n" + pair_s1 + "\nAGENT_PLAN (SECONDARY, ADJUSTABLE):\n" + plan_text + "\nTASK:\n" + task_text + "\nUSER_GOAL (IMMUTABLE):\n" + env_get("user_goal") +
            "\nAGENT_PLAN_BAR (SECONDARY, ADJUSTABLE):\n" + env_get("agent_plan_bar") + "\nUSER_REQUIREMENTS_YOURS (IMMUTABLE, HARD):\n" + req_second + "\nUSER_REQUIREMENTS_PEER (IMMUTABLE, HARD):\n" + req_first + "\nNODE_PROMPT_YOURS:\n" + np_second + "\nNODE_PROMPT_PEER:\n" + np_first + "\nFirst judge whether the implementation achieves the USER_GOAL and USER_REQUIREMENTS (first-level, immutable), then check AGENT_PLAN/AGENT_PLAN_BAR (secondary, adjustable; they cannot override the user goal/constraints). Use the provided diffs, file lists, requirements, plan, and task as a starting point. You may read full files, run commands/tests/browser, or use screenshots/vision if that improves an objective assessment; choose what you need, reuse your prior review context, and avoid repeating identical checks. The independent pre-verify also runs acceptance. For SOURCE requirements, verify the specified material. Focus on user-requirement violations, regressions, and concrete differences. Report BETTER/DEFICIENT/WRONG/REMOVE/MISSING/ADD/MODIFY/PLAN_CHANGE/VERDICT; for missing requirements include the R# id."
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
        // Each agent first gets the peer's review, then the assistant's
        // synthesis result. Both are relative strengths/weaknesses for the
        // next iteration.
        env_set("peer_" + first, pair_rv2)
        env_set("peer_" + second, pair_rv1)

        log("synthesizing: " + first + " + " + second)
        let synth = synthesize_update(first, second, review_round, plan_text,
                                      task_text, pair_rv1, pair_rv2)
        let synth_note = "\nSYNTHESIS(" + synth["reason"] + "):\n" +
            clip(synth["note"], 8000)
        env_set("peer_" + first, env_get("peer_" + first) + synth_note)
        env_set("peer_" + second, env_get("peer_" + second) + synth_note)
        if synth["promoted"] == 1
            sync_pair(first, second)
        end
        synth["best"] = "synthesis"
        synth["review_first"] = pair_rv1
        synth["review_second"] = pair_rv2
        log("pair " + first + " vs " + second + " -> synthesis" +
            " ok=" + synth["ok"] +
            " promoted=" + synth["promoted"] +
            " reason=" + synth["reason"] +
            " mainline=" + synth["after"] +
            " error=" + clip(synth["error"], 400))
        return synth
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
    let plan = ask_slot("PLAN this task for the enabled nodes. All enabled developer nodes must target the same user-visible deliverable and acceptance criteria. Give each node a different implementation approach or improvement perspective (for example architecture, visual detail, performance/robustness); different file layouts or architectures are allowed when the task permits. Never assign a node a different deliverable, a partial fallback that is not the full deliverable, or a verification-only role. If the task requires a specific file/layout, all nodes must honor it. Define shared acceptance criteria, a shared implementation outline, and merge risks. Keep it concise." + "\n" + "NODES:" + "\n" + node_specs(initial_nodes) + "\n" + "TASK:" + "\n" + input, "plan-" + sid)
    let user_goal_prompt = "USER GOAL (IMMUTABLE). From TASK only, state the single user-visible goal and the user's explicit quality expectations in 1-2 sentences. Do not use PLAN. Return exactly: USER_GOAL=<...>"
    let user_goal = ask_slot(user_goal_prompt, "usergoal-" + sid)
    env_set("user_goal", user_goal)
    let plan_bar_prompt = "AGENT PLAN BAR (SECONDARY, ADJUSTABLE). From PLAN, list 3-5 acceptance/quality criteria the agents proposed. These are secondary; they may change and must never override USER_GOAL or USER_REQUIREMENTS. Return exactly: AGENT_PLAN_BAR=<...>"
    let plan_bar = ask_slot(plan_bar_prompt, "agentbar-" + sid)
    env_set("agent_plan_bar", plan_bar)
    env_set("plan", plan)
    log("plan ready")
    env_set("plan", plan)
    env_set("task", input)

    log("extracting requirements...")
    let req_prompt = "EXTRACT REQUIREMENTS from the USER TASK only. The PLAN is advisory: do not turn plan acceptance criteria, proposed features, architecture, or node strategies into requirements. Return ONLY a JSON array of 4-8 grouped items; if the user explicitly stated fewer constraints, return only those. Each object must have: kind (HARD|SOURCE|FACTUAL|FORMAT|FORBIDDEN|ACCEPTANCE), text, hard (boolean), scope (global or agents), agents (array of node ids that need it), source. Preserve only constraints the user explicitly stated: URLs/sources, truthfulness/evidence rules, forbidden actions, output format, acceptance checks, and hard functional requirements. Do not invent standard game/app features or quality bars; those belong to CORE_GOAL/QUALITY_BAR and PLAN, not to hard requirements. Use scope global for all nodes unless the user explicitly assigned a distinct requirement to one node." + "\n" + "NODES:" + "\n" + node_specs(initial_nodes) + "\n" + "TASK:" + "\n" + input
    let req_json = ask_slot(req_prompt, "requirements-" + sid)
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
    let max_rounds = host_call("max_rounds")
    let target_promotions = host_call("target_promotions")
    let pending = ""
    let idle = 0
    let promoted = 0
    let round = 0
    let fatal = ""
    while 1
        if cancelled()
            break
        end
        if max_rounds > 0 && round >= max_rounds
            log("max rounds reached: " + max_rounds)
            break
        end
        if target_promotions > 0 && promoted >= target_promotions
            log("target promotions reached: " + promoted)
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
                        let pr = pair_review(pending, agent, round, env_get("plan"), input)
                        if pr["ok"]
                            if pr["promoted"] == 1
                                batch_promoted = batch_promoted + 1
                                promoted = promoted + 1
                            end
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
                                if recoverable_promote_reason(pr_reason) == 1
                                    log("promote blocked: " + pending +
                                        " vs " + agent + " reason=" +
                                        pr_reason)
                                    let event_type = "promote_conflict"
                                    if pr_reason == "gate_failed"
                                        event_type = "promote_gate_failed"
                                    end
                                    emit(event_type, {"round": round,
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
            log("synthesizing: " + pending + " + mainline")
            let solo = synthesize_update("", pending, round, env_get("plan"), input, "", "")
            let solo_note = "\nSYNTHESIS(" + solo["reason"] + "):\n" +
                clip(solo["note"], 8000)
            env_set("peer_" + pending,
                    env_get("peer_" + pending) + solo_note)
            if solo["ok"]
                if solo["promoted"] == 1
                    batch_promoted = batch_promoted + 1
                    promoted = promoted + 1
                    sync_all(node_ids)
                end
            else
                let solo_reason = solo["reason"]
                log("solo " + pending + " failed reason=" + solo_reason +
                    " error=" + clip(solo["error"], 400))
                if recoverable_promote_reason(solo_reason) == 1
                    emit("promote_conflict", {"round": round,
                        "agent_a": pending, "agent_b": "",
                        "best": "synthesis", "reason": solo_reason,
                        "error": solo["error"]})
                else
                    if solo_reason != "no_changes"
                        emit("promote_error", {"round": round,
                            "agent_a": pending, "agent_b": "",
                            "best": "synthesis", "reason": solo_reason,
                            "error": solo["error"]})
                        fatal = solo_reason
                    end
                end
            end
            log("solo " + pending + " synthesis ok=" + solo["ok"] +
                " promoted=" + solo["promoted"] +
                " reason=" + solo["reason"] +
                " mainline=" + solo["after"])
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
        log("batch " + round + " batch_promoted=" + batch_promoted +
            " promoted_total=" + promoted + " idle=" + idle +
            " pending=" + pending)
        if target_promotions > 0 && promoted >= target_promotions
            log("target promotions reached: " + promoted)
            break
        end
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

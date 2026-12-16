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
    // Clip limits follow the model-visible context budget when the host knows
    // it (remote /props n_ctx), with a safe cap for giant contexts. A 0 budget
    // keeps the legacy local defaults.
    let ctx_budget = host_call("context_budget")
    let clip_bytes = ctx_budget * 3
    if clip_bytes > 160000
        clip_bytes = 160000
    end
    let clip_pair_own = 24000
    let clip_pair_peer = 40000
    let clip_diff = 30000
    let clip_review = 12000
    let clip_verify = 14000
    if clip_bytes > 0
        clip_pair_own = clip_bytes
        clip_pair_peer = clip_bytes
        clip_diff = clip_bytes
        clip_review = clip_bytes
        clip_verify = clip_bytes
    end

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
        return "IMPL:\nUSER_GOAL (IMMUTABLE):\n" + env_get("user_goal") +
            "\nUSER_REQUIREMENTS (IMMUTABLE, HARD):\n" + host_call("requirements_digest", node_id) +
            "\nAGENT_PLAN_BAR (SECONDARY, ADJUSTABLE):\n" + env_get("agent_plan_bar") +
            "\nAGENT_PLAN (SECONDARY, ADJUSTABLE):\n" + env_get("plan") +
            "\nNODE_PROMPT:\n" + host_call("node_prompt", node_id) +
            "\nTASK:\n" + task_text +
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

    func hierarchy_block(task_text, plan_text, req_text)
        return "\nTASK:\n" + task_text +
            "\nUSER_GOAL (IMMUTABLE):\n" + env_get("user_goal") +
            "\nUSER_REQUIREMENTS (IMMUTABLE, HARD):\n" + req_text +
            "\nAGENT_PLAN_BAR (SECONDARY, ADJUSTABLE):\n" + env_get("agent_plan_bar") +
            "\nAGENT_PLAN (SECONDARY, ADJUSTABLE):\n" + plan_text
    end

    func pair_diff_block(label, id)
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
            "\n" + label + "_DIFF:\n" + clip(d, clip_diff)
    end

    func review_task(yours, peer, own_diff, peer_diff, peer_files, own_req, peer_req, own_node, peer_node, review_round, plan_text, task_text)
        return "REVIEW:\nround=" + review_round +
            "\nUSER_GOAL (IMMUTABLE):\n" + env_get("user_goal") +
            "\nUSER_REQUIREMENTS_YOURS (IMMUTABLE, HARD):\n" + own_req +
            "\nUSER_REQUIREMENTS_PEER (IMMUTABLE, HARD):\n" + peer_req +
            "\nAGENT_PLAN_BAR (SECONDARY, ADJUSTABLE):\n" + env_get("agent_plan_bar") +
            "\nAGENT_PLAN (SECONDARY, ADJUSTABLE):\n" + plan_text +
            "\nNODE_PROMPT_YOURS:\n" + own_node +
            "\nNODE_PROMPT_PEER:\n" + peer_node +
            "\nTASK:\n" + task_text +
            "\nPEER_FILES:\n" + peer_files +
            "\nPEER (" + peer + ") DIFF (complete against previous mainline):\n" + clip(peer_diff, clip_pair_peer) +
            "\nYOURS (" + yours + ") DIFF (complete against previous mainline):\n" + clip(own_diff, clip_pair_own) +
            "\nREVIEW_REMINDER: Both complete diff blocks are above; compare YOURS vs PEER now. The independent pre-verify runs full acceptance; use tools only for a concrete claim that the supplied material cannot settle. Finish with the required report."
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

    func verify_prompt(prefix, before, after, plan_text, task_text, pre_commit, pre_report)
        let req = host_call("requirements_digest_all")
        let vstatus = host_call("project_status")
        let vrepo = vstatus["repo"]
        let pair_names = env_get("pair_candidates")
        let a_id = env_get("pair_first")
        let b_id = env_get("pair_second")
        let is_post = host_call("str_contains", prefix, "POST-MERGE VERIFY")
        let pair_blocks = ""
        if a_id != ""
            pair_blocks = pair_blocks + pair_diff_block("PAIR_A", a_id)
        end
        if b_id != ""
            pair_blocks = pair_blocks + pair_diff_block("PAIR_B", b_id)
        end
        let post_block = ""
        let post_rule = ""
        if is_post == 1
            post_block = "\nPOST_VERIFY_CONTEXT: This is post-merge confirmation. Pre-verify already checked the exact proposed commit " + pre_commit + " and returned the report below. The new mainline commit is " + after + ". Confirm the new mainline commit/tree matches the proposed commit/tree (for example compare git rev-parse " + after + "^{tree} with git rev-parse " + pre_commit + "^{tree}); reuse the pre-verify pair, requirement, and runtime evidence, and redo checks only if the tree differs or a concrete new concern exists. If the trees match and no concrete new defect exists, return VERDICT=KEEP.\nPRE_VERIFY_REPORT:\n" + clip(pre_report, clip_verify) + "\n"
            post_rule = "POST-MERGE CONFIRMATION: Pre-verify already performed the full inspection of the proposed tree. Confirm the promoted commit/tree is identical and promotion added no mutation or regression; reuse the pre-verify report unless you find a tree mismatch or concrete new defect. Ignore stale pre-verify measurements that concern the tree only if you find a mismatch.\n"
        end
        return prefix +
            "\nROLE: Independent verifier for this promotion.\n" +
            "SCOPE: The synthesis deliverable, the pair candidates named in PAIR_CANDIDATES, and the previous mainline only. Pending/unpaired dev worktrees are out of scope: do not open, list, or report findings from them; such findings are invalid and cannot affect the verdict.\n" +
            "PREVIOUS_MAINLINE: " + before + "\nPROPOSED_OR_NEW_MAINLINE: " + after +
            "\nPAIR_CANDIDATES: " + pair_names + "\nREPOSITORY: " + vrepo + "\n" +
            hierarchy_block(task_text, plan_text, req) + "\n" +
            post_block +
            "DECISION RULES (in order):\n" +
            "1. If any pair candidate has a concrete user-visible strength that directly serves USER_GOAL or a USER_REQUIREMENT and the synthesis lacks it, return VERDICT=ROLLBACK. This overrides any improvement over the previous mainline; never call the synthesis a superset while such a strength is listed.\n" +
            "2. If the synthesis violates USER_GOAL/USER_REQUIREMENTS or does not work, return VERDICT=ROLLBACK.\n" +
            "3. Otherwise return VERDICT=KEEP only if the synthesis is clearly better than the previous mainline in a concrete, verifiable dimension; equality or cosmetic-only changes are not enough.\n" +
            "4. AGENT_PLAN_BAR/AGENT_PLAN are secondary/adjustable and must not override USER_GOAL/USER_REQUIREMENTS.\n" +
            post_rule +
            "PROCEDURE (follow this order):\n" +
            "1. Pair comparison is based on the supplied diffs: PAIR_A_DIFF and PAIR_B_DIFF below are the complete candidate changes against the previous mainline and count as the pair-candidate inspection. Do not open, export, or re-inspect pair worktrees or branches to satisfy Rule 1. Compare them with the synthesis tree and state PAIR_A_CHECK=<strengths/missing> and PAIR_B_CHECK=<strengths/missing> in your report.\n" +
            "2. Inspect the actual synthesis commit/tree named above (for example git show ta/main:snake.html or git show <after>:snake.html); the repository root HEAD may be older. Check requirements statically first. Use targeted commands, Node, or msedge checks only for a concrete uncertainty; do not build a large scratch harness unless needed; do not modify repository files; keep any temporary artifacts outside the repo and clean them up.\n" +
            "3. Compare concrete improvements against the previous mainline. For each check write EVIDENCE=<command or inspection> => <observed result>. The installed browser is available as msedge; keep commands bounded and do not start background servers. A browser/tool startup failure is an environment issue, not a candidate defect: use an equivalent check and report it; do not ROLLBACK solely for unavailable tooling. Do not require tests the user did not ask for. If a required behavior cannot be verified objectively, return VERDICT=ROLLBACK.\n" +
            "OUTPUT: concise report with PAIR_A_CHECK=..., PAIR_B_CHECK=..., EVIDENCE=..., final line exactly VERDICT=KEEP or VERDICT=ROLLBACK. Do not claim USER_GOAL/USER_REQUIREMENTS or pair diffs are unavailable: they are included above and below in this prompt.\n" +
            pair_blocks +
            "\nFINAL_REMINDER: Re-read USER_GOAL and USER_REQUIREMENTS above; include PAIR_A_CHECK and PAIR_B_CHECK; final line exactly VERDICT=KEEP or VERDICT=ROLLBACK."
    end
    func decide_verdict(verdict, phase, review_round)
        // Fail closed on generic/budget-exhausted reports and on findings that
        // mention an unpaired developer. A protocol retry carries the real
        // pair list and decides using the prior evidence without new tools.
        let sid = env_get("sid")
        let pair_names = env_get("pair_candidates")
        let incomplete = 0
        if host_call("str_contains", verdict, "预算耗尽")
            incomplete = 1
        end
        if host_call("str_contains", verdict, "请告诉我具体想改什么")
            incomplete = 1
        end
        if host_call("str_contains", verdict, "interaction-round budget")
            incomplete = 1
        end
        if host_call("str_contains", verdict, "You have reached the interaction-round budget")
            incomplete = 1
        end
        if incomplete == 1
            return "INCOMPLETE verification report (budget exhausted / generic wrap-up).\nEVIDENCE=no pair comparison or verdict was produced; failing closed.\nVERDICT=ROLLBACK"
        end
        let decision = host_call("str_token_after_last", verdict, "VERDICT=")
        let force_review = 0
        let nodes = host_call("blueprint_nodes")
        forin(n, nodes)
            let id = n["id"]
            let in_pair = host_call("str_contains", pair_names, id)
            if !in_pair
                if host_call("str_contains", verdict, id)
                    force_review = 1
                end
            end
        end
        let valid_decision = 0
        if decision == "KEEP"
            valid_decision = 1
        end
        if decision == "ROLLBACK"
            valid_decision = 1
        end
        if valid_decision == 1 && force_review == 0
            return verdict
        end
        let fix = "ROLE: Final verifier decision (" + phase + ").\n" +
            "PAIR_CANDIDATES: " + pair_names + "\n" +
            "RULES: Only findings about a listed pair candidate or a USER_GOAL/USER_REQUIREMENT violation can justify ROLLBACK. Findings about any dev not in PAIR_CANDIDATES are out of scope and must be ignored; if the prior report's only objection is an unpaired dev, answer VERDICT=KEEP. If any listed pair candidate has a relevant strength missing from the synthesis, answer VERDICT=ROLLBACK even if the synthesis improves on the previous mainline; never call it a superset with a missing pair feature. A browser startup failure is not a product defect. Do not call tools; decide from the prior report.\n" +
            "OUTPUT: one short sentence and final line exactly VERDICT=KEEP or VERDICT=ROLLBACK.\n" +
            "PRIOR REPORT:\n" + clip(verdict, clip_verify)
        return ask_slot(fix, "verify-decision-" + sid + "-" + phase + "-" + review_round)
    end
    func verify_mainline(before, after, candidate, plan_text, task_text, review_round, pre_commit, pre_report)
        let sid = env_get("sid")
        let status = host_call("project_status")
        let repo = status["repo"]
        let prefix = "POST-MERGE VERIFY. Candidate " + candidate +
            " was promoted from " + before + " to " + after +
            " on mainline in " + repo
        let vprompt = verify_prompt(prefix, before, after, plan_text, task_text, pre_commit, pre_report)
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
        let vprompt = verify_prompt(prefix, before, merge_commit, plan_text, task_text, "", "")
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
        let c_key = agent
        if agent == "@synthesis"
            c_key = "synthesis"
        end
        let c_ws = host_call("workspace_path", agent)
        let c_prompt = "ROLE: Hard-requirement compliance checker (COMPLIANCE CHECK) for " + agent + ".\n" +
            "OBJECTIVE: Decide whether the actual candidate deliverable satisfies USER_REQUIREMENTS. Runtime/browser acceptance is handled by the independent pre-verify, not here.\n" +
            "RULES:\n" +
            "- Inspect the actual candidate in CANDIDATE_WORKTREE, not a root or assistant worktree copy. Read it once if needed; do not run commands or tests and do not explore unrelated files.\n" +
            "- Report R# PASS/FAIL/UNKNOWN with evidence. For SOURCE requirements verify the specified material with web_fetch/web_search and include the URL; unverified is UNKNOWN, not PASS. For FACTUAL requirements require concrete evidence.\n" +
            "- Return VERDICT=REJECT only for a concrete HARD requirement violation or a missing/empty deliverable. Absent runtime/browser/console evidence is UNKNOWN and deferred, not a failure. AGENT_PLAN/AGENT_PLAN_BAR are secondary and cannot override USER_REQUIREMENTS.\n" +
            "OUTPUT: concise table then final line exactly VERDICT=PASS or VERDICT=REJECT.\n" +
            hierarchy_block(task_text, plan_text, req) +
            "\nCANDIDATE_WORKTREE:\n" + c_ws +
            "\nFILES:\n" + c_stat +
            "\nDIFF:\n" + clip(c_diff, clip_diff)
        let c_context = "compliance-" + c_key + "-" + sid + "-" + review_round
        let c_verdict = ask_slot(c_prompt, c_context)
        let c_decision = host_call("str_token_after_last", c_verdict, "VERDICT=")
        if c_decision != "PASS" && c_decision != "REJECT"
            let retry_prompt = "ROLE: Compliance final verdict for " + agent + ".\n" +
                "RULE: Return REJECT only for a concrete HARD requirement violation or a missing/empty deliverable; absent runtime evidence is not a failure. Use the supplied material only; do not call tools.\n" +
                "OUTPUT: exactly VERDICT=PASS or VERDICT=REJECT.\n" +
                "\nUSER_REQUIREMENTS (IMMUTABLE, HARD):\n" + req +
                "\nCANDIDATE_WORKTREE:\n" + c_ws +
                "\nFILES:\n" + c_stat +
                "\nDIFF:\n" + clip(c_diff, clip_diff)
            c_verdict = ask_slot(retry_prompt, "compliance-" + c_key + "-retry-" + sid + "-" + review_round)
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
            "\n" + label + "_DIFF:\n" + clip(d, clip_diff)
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
            review_text = review_text + "\nA_REVIEW_OF_B:\n" + clip(review_a, clip_review)
        end
        if review_b != ""
            review_text = review_text + "\nB_REVIEW_OF_A:\n" + clip(review_b, clip_review)
        end
        let scope = "two pair candidates (A and B)"
        if first == ""
            scope = "one pair candidate"
        end
        if second == ""
            scope = "one pair candidate"
        end
        return "SYNTHESIZE. ROLE: Assistant synthesis owner. You own the single mainline update for this round.\n" +
            "SCOPE: " + scope + " and the current mainline at " + repo + " (mainline commit " + mainline + "). Your workspace is a clean synthesis worktree based on mainline. Pending/unpaired developers are out of scope.\n" +
            "OBJECTIVE: Build ONE merged deliverable in the synthesis workspace that is better than every input: preserve mainline features, incorporate every compatible strength of A and B, and fix concrete weaknesses. Do not copy one candidate blindly; do not replace the deliverable with a test harness or a different product.\n" +
            "RULES:\n" +
            "- Write only intended deliverable changes in the synthesis workspace; remove test, log, screenshot and temporary artifacts; the host commits, so do not run git commit.\n" +
            "- USER_GOAL/USER_REQUIREMENTS are first-level and immutable; AGENT_PLAN_BAR/AGENT_PLAN are secondary/adjustable and must never override them. If you revise the secondary plan, add one line PLAN_UPDATE=<compact updated plan>.\n" +
            "- If the mainline is already the best result and no change is needed, make no change and answer SYNTHESIS=MAINLINE. Otherwise change the deliverable and answer SYNTHESIS=READY.\n" +
            "- Use tools as needed; large outputs use write_file/append_file chunks (~4 KB); keep commands bounded; the installed browser is `msedge` and Node is available. The independent pre-verify runs acceptance.\n" +
            hierarchy_block(task_text, plan_text, req) +
            "\nINPUTS:\n" + review_text + a_block + b_block +
            "\nround=" + review_round +
            "\nOUTPUT: final line exactly SYNTHESIS=READY or SYNTHESIS=MAINLINE; READY means the synthesis tree contains a change."
    end
    func synthesize_update(first, second, review_round, plan_text, task_text, review_a, review_b)
        let sid = env_get("sid")
        let pair_names = first
        if second != ""
            if pair_names != ""
                pair_names = pair_names + ", " + second
            else
                pair_names = second
            end
        end
        env_set("pair_candidates", pair_names)
        env_set("pair_first", first)
        env_set("pair_second", second)
        let prep = host_call("project_synthesis_prepare")
        if !prep["ok"]
            return {"ok": 0, "promoted": 0, "reason": "synthesis_prepare_failed",
                "error": prep["error"], "note": prep["error"]}
        end
        let prompt = synthesis_prompt(first, second, review_a, review_b, plan_text, task_text, review_round)
        let text = ask_slot(prompt, "synthesize-" + sid + "-" + review_round)
        let marker = host_call("str_token_after_last", text, "SYNTHESIS=")
        if marker != "READY" && marker != "MAINLINE"
            // Only a missing/unknown token warrants a protocol follow-up; a
            // valid MAINLINE answer must not be turned into extra work.
            // Ask once for the protocol line; never promote without READY.
            let fix = "SYNTHESIZE protocol follow-up. ROLE: Synthesis protocol follow-up. Worktree: " + prep["path"] + ". Do not run git commit; the host commits. If the deliverable is still missing, write it with write_file/append_file chunks (~4 KB); otherwise reply with a short summary. End with exactly SYNTHESIS=READY (tree changed) or SYNTHESIS=MAINLINE (mainline already best)."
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
        let post = verify_mainline(fin["before"], fin["after"], "synthesis", plan_text, task_text, review_round, sc["commit"], pre["text"])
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
        let pair_q1 = review_task(first, second, pair_d1, pair_d2, pair_s2, req_first, req_second, np_first, np_second, review_round, plan_text, task_text)
        let pair_q2 = review_task(second, first, pair_d2, pair_d1, pair_s1, req_second, req_first, np_second, np_first, review_round, plan_text, task_text)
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

    host_call("project_bootstrap")
    ensure_workspace("assistant")
    let initial_nodes = ensure_nodes()
    log("planning the task...")
    let plan_prompt = "ROLE: Planner for the enabled developer nodes.\n" +
        "OBJECTIVE: Produce a concise shared implementation approach and acceptance criteria for the single user-visible deliverable. Every enabled node targets the same deliverable and criteria; give each node a distinct implementation perspective (for example architecture, visual detail, performance/robustness). Never assign a different deliverable, a partial fallback, or a verification-only role. If TASK requires a file or layout, all nodes honor it.\n" +
        "INPUTS:\nNODES:\n" + node_specs(initial_nodes) + "\nTASK:\n" + input + "\n" +
        "OUTPUT: concise plan covering structure, shared acceptance criteria, per-node perspective, and merge risks. Do not write code."
    let plan = ask_slot(plan_prompt, "plan-" + sid)
    let user_goal_prompt = "ROLE: Goal extractor.\n" +
        "RULE: Derive USER_GOAL from TASK only; ignore PLAN. State the single user-visible goal and the user's explicit quality expectations in 1-2 sentences.\n" +
        "INPUT:\nTASK:\n" + input + "\n" +
        "OUTPUT: Exactly USER_GOAL=<...>"
    let user_goal = ask_slot(user_goal_prompt, "usergoal-" + sid)
    env_set("user_goal", user_goal)
    let plan_bar_prompt = "ROLE: Secondary plan extractor.\n" +
        "RULE: From PLAN only, list 3-5 acceptance/quality criteria proposed by the agents. These are AGENT_PLAN_BAR, secondary and adjustable; they must never override USER_GOAL or USER_REQUIREMENTS.\n" +
        "INPUT:\nPLAN:\n" + plan + "\n" +
        "OUTPUT: Exactly AGENT_PLAN_BAR=<...>"
    let plan_bar = ask_slot(plan_bar_prompt, "agentbar-" + sid)
    env_set("agent_plan_bar", plan_bar)
    env_set("plan", plan)
    log("plan ready")
    env_set("task", input)

    log("extracting requirements...")
    let req_prompt = "ROLE: Hard requirement extractor (EXTRACT REQUIREMENTS).\n" +
        "SCOPE: Extract requirements from the USER TASK only. PLAN/AGENT_PLAN_BAR are advisory; never turn plan acceptance criteria, proposed features, architecture, or node strategies into requirements. Preserve only constraints the user explicitly stated: URLs/sources, truthfulness/evidence rules, forbidden actions, output format, acceptance checks, and hard functional requirements. Do not invent standard app features or quality bars; quality expectations belong to USER_GOAL and agent-proposed criteria belong to AGENT_PLAN_BAR/AGENT_PLAN, not hard requirements. Use scope global for all nodes unless the user explicitly assigned a distinct requirement to one node.\n" +
        "INPUTS:\nNODES:\n" + node_specs(initial_nodes) + "\nTASK:\n" + input + "\n" +
        "OUTPUT: ONLY a JSON array of 4-8 grouped items; if the user stated fewer constraints, return only those. Each object: kind (HARD|SOURCE|FACTUAL|FORMAT|FORBIDDEN|ACCEPTANCE), text, hard (boolean), scope (global|agents), agents (array), source."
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

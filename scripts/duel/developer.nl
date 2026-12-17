// Developer agent template. assistant.nl starts one autonomous loop per
// competing developer (identity/context is independent per agent).
//
// Each iteration:
//   1. develop your own candidate in your own worktree (work context);
//   2. try to connect with mainline or pair with a waiting peer (host lock /
//      rendezvous);
//   3. blank-context evaluations:
//        - report 1: own implementation relative to target (mainline or peer)
//        - report 2: target implementation relative to own
//        - total verdict: FULL_WIN / FULL_LOSS / MIXED + one consolidated
//          SELF_ADVICE report for the next iteration
//   4. FULL_WIN vs mainline  -> adopt own implementation as mainline;
//      FULL_LOSS vs mainline -> overwrite own worktree with mainline;
//      MIXED vs mainline     -> blank-context procedural merge into mainline
//                               (restore/keep mainline if merge fails);
//      pair FULL_WIN/MIXED   -> try mainline (carrying the pair report);
//      pair FULL_LOSS        -> copy peer implementation + peer advice, next
//                               iteration directly.
// Every developer keeps its candidate across iterations; only a FULL_LOSS
// evaluation resets/overwrites it.

start(task)
    let sid = host_call("submission_id")
    env_set("sid", sid)
    let briefing = task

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

    func smoke_hint()
        let tool = host_call("duel_tool_path", "web_smoke.cjs")
        if tool == ""
            return ""
        end
        return " For browser/web deliverables (HTML/JS pages), you MUST run the provided bounded smoke check on the deliverable file: node \"" + tool + "\" \"<absolute path or file:// URL of the deliverable>\". It opens headless Edge, clicks the primary visible button (or presses Enter/Space), and returns JSON with exceptions/console messages/canvas_blank. Treat ok:false, any page exception, console error, or canvas_blank as a fatal failure to fix; include the JSON result in your evidence. For read-only evaluation of a deliverable, extract/copy it to a temp file under %TEMP% before running the smoke check. Use this provided tool instead of building your own browser/CDP/jsdom/playwright harness or installing npm packages."
    end

    func test_hint()
        return " FAST TEST SUITE PROTOCOL (required for every task; if the user task/requirements specify their own test plan, test command, or test location, honor those first and still provide tests/run.cmd as a thin adapter that runs the user's required test command/tests unless the user explicitly forbids extra files, adding internal modular cases under tests/ where compatible): maintain tracked modular test cases under worktree/repo directory tests/ with entry tests/run.cmd. Run from the worktree root with: cmd /d /c tests/run.cmd. tests/run.cmd must execute ALL active modular cases/groups (including any user-required test command via adapter), print concise per-case PASS/FAIL lines and a summary, exit 0 only if every case passes, and stay fast, deterministic, and local (no network or package installs; use runtimes already available). Tests must directly call the implementation's functions/interfaces/exported logic or programmatic API; do NOT use screenshots, simulated mouse clicks, or browser automation as the fast-test mechanism. Evolve the suite each iteration: create modular cases for new/changed behavior, adjust cases whose contracts changed, remove cases for removed/obsolete behavior, add focused regression cases for every fixed bug, and never delete or weaken failing tests to fake a pass. tests/ files are auxiliary tracked files and must not break TASK deliverable constraints (for example a required single self-contained deliverable file must stay single and self-contained). Tests must not leave artifacts in the repo/worktree (use %TEMP% and clean up). The full suite must pass before finishing and before merge."
    end

    func extract_between(text, start_marker, end_marker)
        let p = host_call("str_find", text, start_marker)
        if p < 0
            return ""
        end
        let b = p + host_call("str_len", start_marker)
        let rest = host_call("str_substr", text, b, 1000000)
        let e = host_call("str_find", rest, end_marker)
        if e < 0
            return rest
        end
        return host_call("str_substr", rest, 0, e)
    end

    func extract_advice(total_text, fallback)
        let a = extract_between(total_text, "SELF_ADVICE_BEGIN", "SELF_ADVICE_END")
        if host_call("str_len", a) > 0
            return a
        end
        if host_call("str_len", fallback) > 0
            return fallback
        end
        return total_text
    end

    func safe_verdict(verdict, r1, r2, total)
        if verdict != "FULL_WIN" && verdict != "FULL_LOSS"
            return verdict
        end
        let risk = 0
        let joined = r1 + "\n" + r2 + "\n" + total
        if host_call("str_contains", joined, "INCOMPLETE")
            risk = 1
        end
        if host_call("str_contains", joined, "验证缺失")
            risk = 1
        end
        if host_call("str_contains", joined, "未验证")
            risk = 1
        end
        if host_call("str_contains", joined, "无法验证")
            risk = 1
        end
        if host_call("str_contains", joined, "无法确认")
            risk = 1
        end
        if host_call("str_contains", joined, "无法判断")
            risk = 1
        end
        if host_call("str_contains", joined, "未实际")
            risk = 1
        end
        if host_call("str_contains", joined, "未运行")
            risk = 1
        end
        if host_call("str_contains", joined, "未完成验证")
            risk = 1
        end
        if host_call("str_contains", joined, "验证未完成")
            risk = 1
        end
        if host_call("str_contains", joined, "evidence unavailable")
            risk = 1
        end
        if host_call("str_contains", joined, "verification incomplete")
            risk = 1
        end
        if host_call("str_contains", joined, "not verified")
            risk = 1
        end
        if host_call("str_contains", joined, "cannot confirm")
            risk = 1
        end
        if host_call("str_contains", joined, "could not verify")
            risk = 1
        end
        if risk == 1
            log("{{AGENT}}: verdict " + verdict + " downgraded to MIXED (incomplete/uncertain verification evidence)")
            return "MIXED"
        end
        return verdict
    end

    func target_description(target_kind, peer_agent, main_commit, peer_ws)
        if target_kind == "mainline"
            return "current MAINLINE branch ta/main at commit " + main_commit +
                ". Inspect its full deliverable from your worktree using git commands (for example git ls-tree -r --name-only ta/main and git show ta/main:<path>), or a temporary checkout outside the repository."
        end
        return "PEER developer " + peer_agent + " candidate: worktree " + peer_ws +
            ", branch ta/duel/" + peer_agent + ". Inspect its full deliverable there (read-only)."
    end

    func eval_report(round, target_kind, peer_agent, main_commit, peer_ws, own_ws, carried_report, side, briefing)
        let uid = host_call("duel_unique", "eval-own")
        if side != "own"
            uid = host_call("duel_unique", "eval-target")
        end
        context_create(uid)
        context_switch(uid)
        let prior = ""
        if carried_report != ""
            prior = "\nEXISTING PRIOR REPORT (reference only; verify against current files; it may be outdated):\n" + clip(carried_report, 10000) + "\n"
        end
        let focal = "YOUR IMPLEMENTATION (agent {{AGENT}})"
        if side != "own"
            focal = "TARGET implementation"
        end
        let own_desc = "YOUR implementation: worktree " + own_ws + ", branch ta/duel/{{AGENT}}."
        let prompt = "ROLE: Independent blank-context evaluator for agent {{AGENT}}. You have NO prior context in this context. Evaluate strictly from actual files and observed evidence; do NOT edit any deliverable or mainline file (read-only inspection and running checks only). You must ALWAYS finish with a complete report (never return only INCOMPLETE).\n" +
            "\nGLOBAL CONTEXT:\n" + briefing + "\n" +
            "\nIMPLEMENTATIONS:\n" + own_desc + "\nTARGET: " + target_description(target_kind, peer_agent, main_commit, peer_ws) +
            "\nROUND=" + round + " TARGET_KIND=" + target_kind + prior + "\n" +
            "\nRULES:\n" +
            "- Be concise and bounded: inspect BOTH full deliverables (read files with read_file/git show; do not explore unrelated branches/history; do not install packages; do not create node_modules or browser profiles inside the repo). Do NOT create or modify any file/directory under the repo/worktree; put temporary checks ONLY in system temp (%TEMP%) and clean them up. Keep the final report <= 900 words.\n" +
            "- Judge against USER_GOAL and USER_REQUIREMENTS first, then AGENT_PLAN_BAR/AGENT_PLAN (secondary). Evaluate the deliverable as a VERSION against the full user goal and the user's explicit quality expectations, not only tiny diffs.\n" +
            "- Check fatal bugs in the primary entry/initialization path and core flow by reading the code AND by validating both fast test suites: inspect BOTH sides' tests/ directories and tests/run.cmd, then run each side's full suite from a temporary copy/export under %TEMP% (never modify the worktrees/repo). Record suite files/modules, case counts, exact command, PASS/FAIL, and coverage gaps. A missing, broken, or failing fast test suite is a serious defect; do not repair either side." + test_hint() + smoke_hint() + " Do not spend many turns building a test harness; if a tool/path fails, record it briefly and finish the report from code inspection.\n" +
            "- A fatal bug (crash, cannot run, broken core flow, failing/missing fast test suite, hard requirement violation) is decisive: an implementation with a fatal bug or broken primary flow cannot be better than a working one; report both sides' fatal bugs.\n" +
            "- Cover ALL required dimensions below explicitly from the perspective of USER_GOAL/USER_REQUIREMENTS/TASK/plan; prioritize concrete, actionable user-visible suggestions over cosmetic micro-tweaks.\n" +
            "- Focus this report on " + focal + " relative to the other implementation. Give concrete actionable suggestions for that focal side.\n" +
            "\nOUTPUT (plain text, concise, include ALL labels; write NONE where a category has nothing):\n" +
            "REPORT_COMPLETE=YES\n" +
            "FOCAL_SIDE=" + side + "\n" +
            "FATAL_BUGS_SELF=...\nFATAL_BUGS_TARGET=...\n" +
            "TEST_SUITE_SELF=<suite modules/files, case count, command and PASS|FAIL|MISSING result, coverage gaps>\n" +
            "TEST_SUITE_TARGET=<suite modules/files, case count, command and PASS|FAIL|MISSING result, coverage gaps>\n" +
            "STRENGTHS_FOCAL=<优点/已达成部分>\n" +
            "DISTANCE_TO_GOAL_FOCAL=<距离目标达成程度>\n" +
            "UNMET_FOCAL=<未达成部分>\n" +
            "ERRORS_FOCAL=<错误部分>\n" +
            "OFF_TRACK_FOCAL=<跑偏部分/严重偏离>\n" +
            "DEFICIENT_FOCAL=<不足部分>\n" +
            "IMPROVABLE_FOCAL=<可提升部分>\n" +
            "REMOVABLE_FOCAL=<可去除部分: 多余/无用/严重偏离>\n" +
            "ADD_FOCAL=<需要新增: 遗漏/创意不足/可参考外部/发散思维>\n" +
            "MODIFY_FOCAL=<需要修改: 错误与不足/是否严重偏离/可参考代码或重写>\n" +
            "DIVERGENT_FOCAL=<可发散部分>\n" +
            "REFERENCE_FOCAL=<可参考部分>\n" +
            "DECOMPOSE_FOCAL=<可拆解部分>\n" +
            "INTEGRATE_FOCAL=<可整合部分>\n" +
            "MAINLINE_VS_CANDIDATE_NOTES=<for mainline comparisons list any current-mainline user-visible improvement or change absent/downgraded in the other side; or none>\n" +
            "RUN_EVIDENCE=... <actual test-suite command/results and smoke/other observations, or 'static inspection only'>"
        return ask(prompt)
    end

    func eval_total(round, target_kind, peer_agent, main_commit, report_self, report_target, carried_report, advice, briefing)
        let uid = host_call("duel_unique", "eval-total")
        context_create(uid)
        context_switch(uid)
        let prior = ""
        if carried_report != ""
            prior = "\nEXISTING PRIOR REPORT FROM PAIR REVIEW (reference only):\n" + clip(carried_report, 8000) + "\n"
        end
        let prompt = "ROLE: Blank-context comprehensive evaluator for agent {{AGENT}}. You have NO prior context; use only the two reports below plus GLOBAL CONTEXT. Do NOT call tools; do NOT edit files.\n" +
            "\nGLOBAL CONTEXT:\n" + briefing + "\n" +
            "\nCOMPARISON: SELF=agent {{AGENT}} vs TARGET_KIND=" + target_kind + " PEER=" + peer_agent + " MAINLINE_COMMIT=" + main_commit + " ROUND=" + round + prior + "\n" +
            "\nREPORT_SELF_RELATIVE_TO_TARGET:\n" + clip(report_self, 30000) + "\n" +
            "\nREPORT_TARGET_RELATIVE_TO_SELF:\n" + clip(report_target, 30000) + "\n" +
            "\nDECISION RULES (verdict is relative to SELF vs TARGET):\n" +
            "- FULL_WIN: SELF is strictly better than TARGET in every user-visible aspect; TARGET has no concrete strength or change missing from SELF; both reports are complete with no verification gap/fatal uncertainty; no merge/adjustment is needed, so TARGET can be unconditionally replaced by SELF. If TARGET is the current MAINLINE and it has any user-visible improvement/change absent or downgraded in SELF, verdict MUST NOT be FULL_WIN (choose MIXED). Cannot be FULL_WIN if SELF has a verified fatal bug (including a runtime page exception, console error, failed smoke check, or blank primary rendering), SELF fails primary acceptance while TARGET works, SELF's fast test suite is missing/broken/failing while TARGET's passes or SELF has weaker regression coverage for verified behavior, or either report says INCOMPLETE/验证缺失/无法验证/未验证/evidence unavailable.\n" +
            "- FULL_LOSS: TARGET is strictly better than SELF in every user-visible aspect; SELF has no concrete strength missing from TARGET; both reports are complete with no verification gap/fatal uncertainty; no adjustment is needed, so SELF should be unconditionally replaced by TARGET. Cannot be FULL_LOSS if TARGET has a verified fatal bug (including runtime error or bad smoke check), TARGET fails primary acceptance while SELF works, TARGET's fast test suite is missing/broken/failing while SELF's passes, or either report says INCOMPLETE/验证缺失/无法验证/未验证/evidence unavailable.\n" +
            "- MIXED: both have concrete strengths/weaknesses or optimization space, reports disagree, verification incomplete/uncertain, test suites need combining/adjustment, or both have fatal bugs -> merging/adjusting is needed.\n" +
            "- Default to MIXED whenever dominance is not clearly established with complete evidence.\n" +
            test_hint() + "\n" +
            "\nOUTPUT (first line must be VERDICT=...):\n" +
            "VERDICT=FULL_WIN|FULL_LOSS|MIXED\n" +
            "SELF_ADVICE_BEGIN\n" +
            "<ONE consolidated report for SELF only, <= 900 words, integrated ONLY from both reports' self-relevant content; do not invent requirements outside USER_GOAL/USER_REQUIREMENTS/TASK/plan. Organize compactly by the report categories: 距离目标达成/未达成; 错误/跑偏; 不足/可提升; 可去除; 需要新增/修改; 可发散/可参考/可拆解/可整合; and consolidate them into prioritized concrete next-step suggestions for SELF, including what SELF should learn or copy from TARGET when relevant. Include concrete fast test-suite actions for the next iteration: which modular test cases to create, adjust, remove, or rerun as regression, and regression tests for fixed bugs. Do NOT include any FULL_WIN/FULL_LOSS/MIXED label or verdict token. This is the ONLY advice SELF carries into the next iteration.>\n" +
            "SELF_ADVICE_END"
        return ask(prompt)
    end

    func impl_prompt(round, main_commit, own_ws, advice, briefing)
        let note = ""
        if round > 0
            note = "\nPREVIOUS INTEGRATED_REPORT (the ONLY advice carried into this iteration; no win/loss labels):\n" + advice + "\n"
        end
        let round_goal = ""
        if round == 0
            round_goal = "This is your INITIAL version: build a complete, well-crafted implementation from scratch in your worktree, driven by your own perspective. Do not produce a minimal stub; deliver a full implementation meeting every USER_REQUIREMENT and TASK constraint and pursuing the user goal and plan.\n"
        else
            round_goal = "This is a FULL NEW VERSION ITERATION, not a small patch pass. Produce a clearly stronger version than your previous candidate and the current mainline against USER_GOAL/USER_REQUIREMENTS and plan: implement the substantive suggestions in the integrated report (across its unmet/error/off-track/improve/remove/add/modify/divergent/reference/decompose/integrate categories) and proactively improve the deliverable in the dimensions that serve the user goal and your perspective. Do not stop after only trivial tweaks; preserve existing features and fix listed defects/fatal bugs. If the report is short, derive meaningful next-step improvements from USER_GOAL/TASK/plan.\n"
        end
        return "ROLE: Feature developer {{AGENT}} (implementation perspective {{ROLE}}). You own your worktree and candidate deliverable.\n" +
            "\nGLOBAL CONTEXT:\n" + briefing + "\n" +
            "\nWORKTREE: " + own_ws + " (branch ta/duel/{{AGENT}}). CURRENT_MAINLINE_COMMIT=" + main_commit + " ROUND=" + round + "\n" +
            note + "\n" +
            "PROCEDURE:\n" +
            "- Inspect your worktree deliverable first. Do NOT spend turns on git history/branch exploration or unrelated files; your worktree already holds your own candidate under branch ta/duel/{{AGENT}}. Unless an evaluation judged your previous candidate FULL_LOSS (only then was your worktree reset/overwritten), continue improving your own implementation from your perspective. Only inspect the current mainline commit if needed for a concrete regression check (for example git show ta/main:<path>).\n" +
            "- " + round_goal +
            "- Every enabled developer targets the same user-visible deliverable and acceptance criteria; do not replace the deliverable with a test harness, a partial fallback, or a different product. Honor every explicit constraint in TASK (for example a single HTML file). The required tracked fast test suite lives under worktree/repo tests/ with entry tests/run.cmd as auxiliary files; the shipped deliverable itself must still satisfy TASK constraints (for example remain a single self-contained HTML file). Do not create other extra files/directories (browser profiles, node_modules, logs, temp scripts) in the worktree/repo root; keep any temporary artifacts ONLY in system temp (%TEMP%) or .turbo-agent/dev/{{AGENT}}/ (ignored) and clean them up; tests must not leave artifacts in the worktree.\n" +
            "- Before finishing: (1) create/update/remove modular fast test cases under tests/ as required for this iteration (cover new/changed functionality, adjust changed contracts, add regression cases for fixed bugs, remove obsolete cases); (2) run the full fast suite from the worktree root with cmd /d /c tests/run.cmd and ensure it exists and passes with exit code 0; (3) run one bounded actual acceptance/primary-flow check appropriate to the deliverable and fix failures." + test_hint() + smoke_hint() + " Do not build a large harness; if tooling fails, use a simpler bounded check. A fatal bug, crash, broken primary flow, runtime exception, missing/failing test suite, or requirement violation is not acceptable.\n" +
            "- The host commits your worktree when you finish; do not rely on git commit. The host also runs tests/run.cmd as an iteration gate; if it fails you will get one bounded repair turn, and a still-failing suite blocks this iteration from mainline/pair review. Stop when your implementation and fast test suite are complete and passing.\n" +
            "\nOUTPUT: concise summary of the substantial improvements and checks, including test-suite changes (created/adjusted/removed cases); include TEST_EVIDENCE=<full fast test suite command => observed result; smoke/acceptance checks => observed result>; final line IMPL_DONE."
    end

    func merge_into_mainline(round, own_ws, report_self, report_target, carried_report, briefing)
        let prep = host_call("project_synthesis_prepare")
        if !prep["ok"]
            log("{{AGENT}}: mainline merge prepare failed: " + clip(prep["error"], 200))
            return 0
        end
        let mctx = host_call("duel_unique", "mainline-merge")
        context_create(mctx)
        context_switch(mctx)
        let prior = ""
        if carried_report != ""
            prior = "\nPAIR_REVIEW_REPORT (reference only):\n" + clip(carried_report, 8000) + "\n"
        end
        let prompt = "ROLE: Mainline merge worker for agent {{AGENT}}. This is a procedural merge task, not new R&D. Merge your excellent implementation into the current mainline staging worktree and remove mainline weaknesses using the evaluation reports.\n" +
            "\nGLOBAL CONTEXT:\n" + briefing + "\n" +
            "\nPATHS:\n- MAINLINE STAGING WORKTREE (your current workspace; edit the deliverable here): " + prep["path"] +
            "\n- Mainline base commit: " + prep["before"] +
            "\n- YOUR implementation worktree (read-only source): " + own_ws + " (branch ta/duel/{{AGENT}}).\n" +
            "\nREPORTS:\nREPORT_SELF_RELATIVE_TO_MAINLINE:\n" + clip(report_self, 20000) +
            "\n\nREPORT_MAINLINE_RELATIVE_TO_SELF:\n" + clip(report_target, 20000) + prior + "\n" +
            "\nGOAL: Produce ONE mainline deliverable in the staging worktree that is a clearly stronger VERSION than both your current own implementation and the previous mainline against USER_GOAL/USER_REQUIREMENTS. Bring ALL compatible substantial strengths and new user-visible features from YOUR implementation into mainline (not just tiny bugfix patches), remove/fix mainline weaknesses, and preserve existing mainline features. Do not create a partial fallback or replace the deliverable with a test harness; the required fast test suite under tests/ is auxiliary and must be merged and maintained too.\n" +
            "\nRULES:\n" +
            "- Edit intended deliverable files AND the tests/ fast test suite in the staging worktree; remove temp/log/screenshot artifacts; do not create other extra files/directories (browser profiles, node_modules, logs, temp scripts) inside any repository/worktree; keep temporary artifacts ONLY in system temp (%TEMP%) or .turbo-agent/dev/{{AGENT}}/ and clean them up; tests must not leave artifacts in the staging worktree; do not run git commit (the host commits).\n" +
            "- Fast test suite merge and gate (required): combine BOTH sides' test suites under tests/ in the staging worktree - keep all valid mainline cases, bring in all valid cases from YOUR implementation, update cases whose interfaces/contracts changed, remove only truly obsolete cases, and add regression cases for merged fixes. Keep the suite modular by functionality; tests must call implementation functions/interfaces/exported logic directly (no screenshots, simulated clicks, or browser automation) and stay fast/deterministic/local. Run the FULL suite from the staging worktree root: cmd /d /c tests/run.cmd. It must exist and exit 0; if any case fails, fix the implementation/tests and re-run, and if you cannot make the full suite pass answer MERGE=FAILED." + test_hint() + "\n" +
            "- Keep the remaining checks bounded and finish promptly: inspect the merged code, run an appropriate syntax/parse check, and run one primary-flow smoke check appropriate to the deliverable." + smoke_hint() + " Do NOT build your own DOM/CDP/jsdom/playwright harnesses, do not install npm packages, and do not loop on UI test tooling. You MUST run the provided smoke check on the staged deliverable before answering MERGE=SUCCESS; if it reports ok:false or any exception/console error/canvas_blank, fix the defect and re-run, and if you cannot fix it answer MERGE=FAILED.\n" +
            "- A fatal bug (crash, initialization failure, broken core loop, runtime page exception, console error, blank primary rendering, missing/failing fast test suite, hard requirement violation) must be fixed before success. If you make no real improvement over the current mainline (the staging deliverable is identical to current mainline or only trivially different), answer MERGE=FAILED - never claim SUCCESS without an actual improved change. If the implementations are too different or you cannot achieve a correct version that is at least as good as your own implementation in every user-visible aspect and better overall, do NOT force a broken merge: answer MERGE=FAILED. Only answer MERGE=SUCCESS when the staged deliverable is actually changed, complete, preserves goal requirements, the merged fast test suite exists and fully passes, there are no fatal bugs, and the smoke check passes. The host independently runs tests/run.cmd on the staged tree and rejects the merge if it is missing or failing.\n" +
            "\nOUTPUT: MERGE_EVIDENCE=<fast test suite files/cases/command/result; smoke check JSON result; other checks/summary>; final line exactly MERGE=SUCCESS or MERGE=FAILED."
        let mout = ask(prompt)
        let marker = host_call("str_token_after_last", mout, "MERGE=")
        if marker != "SUCCESS" && marker != "FAILED"
            log("{{AGENT}}: mainline merge task missing MERGE marker; asking for protocol finish")
            mout = ask("Protocol follow-up only. Do not call tools. Based on the staging worktree state and checks already done, reply with a concise summary and a final line exactly MERGE=SUCCESS (only if the staged deliverable is complete, correct, the merged tests/run.cmd suite exists and fully passes, has no known fatal bug, and is at least as good as your own implementation) or MERGE=FAILED (otherwise).")
            marker = host_call("str_token_after_last", mout, "MERGE=")
        end
        if marker != "SUCCESS"
            log("{{AGENT}}: mainline merge task returned MERGE=" + marker + "; mainline unchanged")
            return 0
        end
        let mt = host_call("project_run_tests", "@synthesis")
        if !mt["ok"]
            log("{{AGENT}}: mainline merge rejected: fast test suite missing/failing on staged tree: " + clip(mt["output"], 600))
            return 0
        end
        log("{{AGENT}}: staged fast test suite passed")
        let sc = host_call("project_synthesis_commit", prep["before"], round, "dev {{AGENT}} merge round " + round)
        if !sc["ok"]
            log("{{AGENT}}: mainline merge commit failed: " + clip(sc["error"], 200))
            return 0
        end
        let fin = host_call("project_finalize", prep["before"], sc["commit"], round, "{{AGENT}}")
        if fin["ok"]
            log("{{AGENT}}: mainline merge succeeded mainline=" + fin["after"])
            return 1
        end
        log("{{AGENT}}: mainline merge finalize failed: " + clip(fin["error"], 200))
        return 0
    end

    func mainline_flow(round, carried_report, advice, briefing)
        host_call("duel_note_attempt", "{{AGENT}}")
        let m_exists = host_call("project_mainline_exists")
        if !m_exists
            log("{{AGENT}}: mainline absent; checking fast test suite before adopting own implementation as first mainline")
            let adopted0 = 0
            let t0 = host_call("project_run_tests", "{{AGENT}}")
            if !t0["ok"]
                log("{{AGENT}}: initial mainline adopt blocked: fast test suite missing/failing: " + clip(t0["output"], 400))
                host_call("duel_note_no_update")
            else
                let ad0 = host_call("project_adopt", "{{AGENT}}", round, "dev {{AGENT}} initial mainline round " + round)
                if ad0["ok"]
                    log("{{AGENT}}: initial mainline adopted with passing fast test suite mainline=" + ad0["after"])
                    adopted0 = 1
                else
                    log("{{AGENT}}: initial adopt failed: " + clip(ad0["error"], 200))
                    host_call("duel_note_no_update")
                end
            end
            host_call("mainline_unlock", "{{AGENT}}")
            if adopted0 == 0
                return advice
            end
            if host_call("str_len", advice) > 0
                return advice
            end
            return "Initial mainline was established from your implementation. Continue improving it in your next iteration."
        end
        let st = host_call("project_status")
        let own_ws = st["workspaces"]["{{AGENT}}"]
        let main_c = st["mainline_commit"]
        let e1 = eval_report(round, "mainline", "", main_c, "", own_ws, carried_report, "own", briefing)
        let e2 = eval_report(round, "mainline", "", main_c, "", own_ws, carried_report, "target", briefing)
        let et = eval_total(round, "mainline", "", main_c, e1, e2, carried_report, advice, briefing)
        let verdict = safe_verdict(host_call("str_token_after_last", et, "VERDICT="), e1, e2, et)
        let new_advice = extract_advice(et, advice)
        log("{{AGENT}}: mainline comparison verdict=" + verdict)
        if verdict == "FULL_WIN"
            let t1 = host_call("project_run_tests", "{{AGENT}}")
            if !t1["ok"]
                log("{{AGENT}}: FULL_WIN adopt blocked: fast test suite missing/failing: " + clip(t1["output"], 400))
                host_call("duel_note_no_update")
            else
                let ad = host_call("project_adopt", "{{AGENT}}", round, "dev {{AGENT}} full win round " + round)
                if ad["ok"]
                    log("{{AGENT}}: FULL_WIN mainline unconditionally replaced mainline=" + ad["after"])
                else
                    log("{{AGENT}}: FULL_WIN adopt failed: " + clip(ad["error"], 200))
                    host_call("duel_note_no_update")
                end
            end
        else
            if verdict == "FULL_LOSS"
                let rr = host_call("workspace_reset", "{{AGENT}}")
                log("{{AGENT}}: FULL_LOSS to mainline; own implementation overwritten by mainline ok=" + rr["ok"])
                host_call("duel_note_no_update")
            else
                log("{{AGENT}}: MIXED with mainline; starting procedural mainline merge")
                let merged = merge_into_mainline(round, own_ws, e1, e2, carried_report, briefing)
                if !merged
                    host_call("duel_note_merge_failure")
                end
            end
        end
        host_call("mainline_unlock", "{{AGENT}}")
        return new_advice
    end

    let work_ctx = "work-" + sid
    context_create(work_ctx)
    let round = 0
    let advice = ""
    let running = 1
    while running == 1
        if cancelled() || host_call("duel_should_stop")
            running = 0
        else
            host_call("duel_note_iteration")
            let st = host_call("project_status")
            let own_ws = st["workspaces"]["{{AGENT}}"]
            let main_c = st["mainline_commit"]
            log("{{AGENT}}: iteration " + round + " start")
            context_switch(work_ctx)
            let impl_out = ask(impl_prompt(round, main_c, own_ws, advice, briefing))
            let tr = host_call("project_run_tests", "{{AGENT}}")
            if !tr["ok"]
                log("{{AGENT}}: iteration " + round + " fast test suite missing/failing after implementation; requesting one bounded repair turn")
                let repair_prompt = "FAST TEST SUITE GATE: This iteration cannot finish until tests/run.cmd exists and passes completely. Observed result for your worktree:\n" + clip(tr["output"], 4000) + "\n" + test_hint() + "\nFix the implementation and/or the modular test suite (create, adjust, or remove cases as genuinely required; never delete or weaken a failing test to fake a pass). Run the full suite from the worktree root with cmd /d /c tests/run.cmd and confirm exit code 0. Reply with updated TEST_EVIDENCE and final line IMPL_DONE."
                impl_out = ask(repair_prompt)
                tr = host_call("project_run_tests", "{{AGENT}}")
            end
            let iter_tests_ok = 0
            if tr["ok"]
                iter_tests_ok = 1
                log("{{AGENT}}: iteration " + round + " fast test suite passed")
            else
                log("{{AGENT}}: iteration " + round + " fast test suite still missing/failing; skipping mainline/pair this iteration: " + clip(tr["output"], 500))
            end
            if iter_tests_ok == 0
                if cancelled() || host_call("duel_should_stop")
                    running = 0
                end
            else
                let dc = host_call("dev_commit", "{{AGENT}}", round)
                if dc["ok"]
                    log("{{AGENT}}: iteration " + round + " committed " + dc["commit"])
                else
                    log("{{AGENT}}: iteration " + round + " commit failed: " + clip(dc["error"], 200))
                end

            if cancelled() || host_call("duel_should_stop")
                running = 0
            else
                let coord = host_call("duel_acquire_or_pair", "{{AGENT}}")
                let action = coord["action"]
                if action == "stop"
                    running = 0
                else
                    if action == "mainline"
                        advice = mainline_flow(round, "", advice, briefing)
                    else
                        if action == "pair"
                            let peer = coord["peer"]
                            let pair_id = coord["pair_id"]
                            let pst = host_call("project_status")
                            let own_w = pst["workspaces"]["{{AGENT}}"]
                            let peer_w = pst["workspaces"][peer]
                            let pm_c = pst["mainline_commit"]
                            let pe1 = eval_report(round, "peer", peer, pm_c, peer_w, own_w, advice, "own", briefing)
                            let pe2 = eval_report(round, "peer", peer, pm_c, peer_w, own_w, advice, "target", briefing)
                            let pet = eval_total(round, "peer", peer, pm_c, pe1, pe2, advice, advice, briefing)
                            let pverdict = safe_verdict(host_call("str_token_after_last", pet, "VERDICT="), pe1, pe2, pet)
                            let padvice = extract_advice(pet, advice)
                            let ex = host_call("duel_pair_exchange", pair_id, "{{AGENT}}", pverdict, padvice)
                            let ppeer_verdict = ex["peer_verdict"]
                            let ppeer_advice = ex["peer_advice"]
                            let ppreferred = ex["preferred_agent"]
                            let lost = 0
                            if pverdict == "FULL_LOSS" && ppeer_verdict == "FULL_WIN"
                                let cp = host_call("workspace_copy", "{{AGENT}}", peer)
                                log("{{AGENT}}: FULL_LOSS to peer " + peer + "; overwritten by peer implementation ok=" + cp["ok"])
                                if host_call("str_len", ppeer_advice) > 0
                                    padvice = ppeer_advice
                                end
                                lost = 1
                            else
                                if pverdict == "FULL_WIN" && ppeer_verdict == "FULL_LOSS"
                                    log("{{AGENT}}: FULL_WIN over peer " + peer)
                                else
                                    log("{{AGENT}}: MIXED with peer " + peer)
                                end
                            end
                            advice = padvice
                            if lost == 0
                                if ppreferred == "" || ppreferred == "{{AGENT}}"
                                    let tl = host_call("mainline_try_lock", "{{AGENT}}")
                                    if tl["ok"]
                                        advice = mainline_flow(round, advice, advice, briefing)
                                    else
                                        log("{{AGENT}}: mainline still locked after pair; start next iteration")
                                    end
                                else
                                    log("{{AGENT}}: pair priority assigned to " + ppreferred + "; start next iteration")
                                end
                            end
                        end
                    end
                end
            end
            end
            round = round + 1
        end
    end
    log("{{AGENT}}: loop stopped")
    return "{{AGENT}} stopped"
end

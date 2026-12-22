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
    if !host_call("duel_wait_deps", "{{AGENT}}")
        log("{{AGENT}}: dependency wait stopped")
        return "{{AGENT}} stopped"
    end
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
        return " For browser/web deliverables (HTML/JS pages), you MUST run the provided bounded smoke check on the deliverable file: node \"" + tool + "\" \"<absolute path of the deliverable>\". It serves the project over loopback http and enables software WebGL so 3D/three.js pages render in headless Edge; it clicks the primary visible button (or presses Enter/Space), exercises drag/wheel/movement input, and returns JSON with ok, perf (loadMs, fps, worstGapMs, longTasks, jsHeapMB, renderBytes, softwareGl), glInfo, failures, features, failedRequests, exceptions/console, initial/after. Treat ok:false or any listed failure (page_exception, page_error_event, console_errors, resource_load_failed, feature_probe_failed, canvas_blank, performance_* on non-software GL) as a failure to fix; include the JSON result (keep perf/failure/feature fields) in your evidence. tests/features.json is auto-checked when present; add probes for every user-visible feature you add. softwareGl means headless fps numbers are software-rendered baseline evidence, not GPU thresholds; still record them and compare against the prior/mainline numbers and your fast complexity budget. Do not trade away smoothness or add hidden/redundant/noisy geometry without user-visible benefit. For read-only evaluation, copy the deliverable tree to %TEMP% before running. Use this provided tool instead of building your own browser/CDP/jsdom/playwright harness or installing npm packages."
    end

    func shot_hint()
        let tool = host_call("duel_tool_path", "web_shot.cjs")
        if tool == ""
            return ""
        end
        return " Visual/rendered observation helper: node \"" + tool + "\" \"<deliverable file or URL>\" \"<output .png path under %TEMP% or .turbo-agent/dev/{{AGENT}}/>\" then inspect the PNG. It serves local files over loopback http and enables software WebGL so three.js/3D scenes render headlessly, and prints JSON with path, bytes, glInfo, pageErrors and objective composition metrics (width, height, fgCoveragePct, topEdgeFgPct, smallIslands, largestComponentPct, colorBuckets). If a view_image tool is available (vision-capable model), look at the image itself and judge the actual rendered result (composition, framing of the complete primary subject with margin, clarity, correctness of depicted elements, floating debris/noise, visual regressions) against USER_GOAL / VERIFICATION_PLAN / EXCELLENCE_BAR. If no image-viewing tool is available (text-only model), do NOT claim you visually inspected it: record the PNG path, glInfo and metrics, explicitly mark semantic visual review as pending/unverified, and use the metrics as objective regression evidence (blank/near-empty render, top-edge cropping, small-islands clutter explosion, color/largest-component collapse). Whenever VERIFICATION_PLAN requires visual observation (and for any visual/aesthetic/rendered/UI/scene deliverable), you MUST capture renders before and after changes; put temporary images only in %TEMP% or the agent's ignored directory and clean up repo/worktree artifacts."
    end

    func test_hint()
        return " FAST TEST SUITE PROTOCOL (required for every task; if the user task/requirements specify their own test plan, test command, or test location, honor those first and still provide tests/run.cmd as a thin adapter that runs the user's required test command/tests unless the user explicitly forbids extra files, adding internal modular cases under tests/ where compatible): maintain tracked modular test cases under worktree/repo directory tests/ with entry tests/run.cmd. Run from the worktree root with: cmd /d /c tests/run.cmd. tests/run.cmd must execute ALL active modular cases/groups (including any user-required test command via adapter), print concise per-case PASS/FAIL lines and a summary, exit 0 only if every case passes, and stay fast, deterministic, and local (no network or package installs; use runtimes already available). Tests must directly call the implementation's functions/interfaces/exported logic or programmatic API; do NOT use screenshots, simulated mouse clicks, or browser automation as the fast-test mechanism. Evolve the suite each iteration: create modular cases for new/changed behavior, adjust cases whose contracts changed, remove cases for removed/obsolete behavior, add focused regression cases for every fixed bug, and never delete or weaken failing tests to fake a pass. tests/ files are auxiliary tracked files and must not break TASK deliverable constraints (for example a required single self-contained deliverable file must stay single and self-contained). Tests must not leave artifacts in the repo/worktree (use %TEMP% and clean up). Tests must be line-ending agnostic: when reading source/deliverable text, strip or normalize carriage returns before matching (for example, normalize CRLF to LF) so the suite passes both in the worktree and in a fresh checkout/archive on Windows. For interactive/visual/simulation deliverables, also add a fast deterministic performance/complexity budget case where applicable (e.g., generation/update time, active entity/mesh/element counts, per-frame work, caps against redundant/hidden geometry): pick thresholds appropriate to this task and fail when the budget regresses; avoid noisy low-value clutter and hidden/duplicate data that inflate cost. The full suite must pass before finishing and before merge. Browser/UI deliverables must ALSO maintain the carried-forward feature manifest tests/features.json: a JSON array (or {\"features\":[...]}) of {id, desc, probe} entries where probe is a JavaScript expression evaluated in the rendered page by web_smoke.cjs that is truthy while that user-visible feature exists and works (controls, modes, interaction, scene elements, overlays, state). Add probes for every user-visible capability you add; never delete, retire or weaken an active probe to make a gate pass (retired:true only for a feature intentionally removed by user requirements). The full manifest must pass (feature_probe_failed is a failure); merges must union both sides' manifests."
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
        // Trust the evaluator's explicit verdict token. Keyword-based
        // downgrading of FULL_WIN/FULL_LOSS to MIXED is disabled: the new
        // verdict rules intentionally decide winners when merging is not
        // cleanly warranted, and incidental uncertainty wording in reports
        // must not force a costly MIXED merge.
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
            round_goal = "This is your INITIAL version: build a complete, high-quality implementation from scratch in your worktree, driven by your own perspective. Do not produce a minimal stub; deliver a full implementation meeting every USER_REQUIREMENT and TASK constraint and pursuing USER_GOAL plus the task-specific GOAL_QUALITY_STRATEGY/EXCELLENCE_BAR in GLOBAL CONTEXT (the agent plan is only a secondary reference).\n"
        else
            round_goal = "This is a FULL NEW VERSION ITERATION, not a small patch pass. Produce a clearly stronger version than your previous candidate and the current mainline against USER_GOAL/USER_REQUIREMENTS (the agent plan is only secondary): use the task-specific ITERATION_GUIDE/GOAL_DIMENSIONS/EXCELLENCE_BAR in GLOBAL CONTEXT and the integrated report to produce a clearly noticeable leap toward the user goal—implement the substantive high-impact suggestions (across unmet/error/off-track/improve/remove/add/modify/divergent/reference/decompose/integrate) and proactively close the weakest goal dimensions from your perspective. Do not settle for minor patches, tests-only edits, or feature-count additions; preserve existing strengths and fix defects/fatal bugs. If the report is short, derive ambitious next-version improvements from USER_GOAL/USER_REQUIREMENTS/TASK and the strategy guide.\n"
        end
        return "ROLE: Feature developer {{AGENT}} (implementation perspective {{ROLE}}). You own your worktree and candidate deliverable.\n" +
            "\nGLOBAL CONTEXT:\n" + briefing + "\n" +
            "\nWORKTREE: " + own_ws + " (branch ta/duel/{{AGENT}}). CURRENT_MAINLINE_COMMIT=" + main_commit + " ROUND=" + round + "\n" +
            note + "\n" +
            "PROCEDURE:\n" +
            "- Your worktree always contains the current best baseline: after every pair review + mainline update both paired developers are synchronized to the latest mainline version; at round 0 it holds your initial implementation. Before editing, study the current deliverable and the integrated report from your own perspective, think through how you would advance this latest version toward USER_GOAL/GOAL_QUALITY_STRATEGY, then implement your own independent iteration on top of it. Do not revert to an older branch snapshot or discard synchronized improvements.\n" +
            "- Goal-driven iteration obligation: before editing, compare your current implementation against USER_GOAL, USER_REQUIREMENTS, and the task-specific GOAL_QUALITY_STRATEGY/ITERATION_GUIDE in GLOBAL CONTEXT (using the integrated report when present). For each derived goal dimension or user-stated quality/experience that is missing, weak, or below the excellence bar, think through concrete improvement options (what to add, modify, remove, redesign, recombine, or experiment with and why it moves closer to the target) and choose the highest-impact substantive improvements to implement this iteration while preserving functional correctness and hard requirements. Do not merely patch listed bugs, tests, or code-style items; aim for a visibly/experientially stronger version that a demanding user would rate clearly better, not average. USER_GOAL and USER_REQUIREMENTS dominate; AGENT_PLAN is only a secondary reference.\n" +
            "- Preserve and improve every existing strength along the task's goal dimensions as defined by GOAL_QUALITY_STRATEGY/ITERATION_GUIDE: never downgrade a previously achieved quality dimension when adding/refactoring. When adding or changing states/timers/controls or other user-facing behavior, ensure the state is observably communicated and inputs/operations work in every active state appropriate to this deliverable (no swallowed inputs or invisible state transitions).\n" +
            "- Runtime smoothness and composition clarity are part of the user goal when relevant: before adding detail, inspect actual runtime cost (load/fps/stalls, generation complexity, element/mesh/voxel counts) and rendered clarity; remove or avoid noisy low-value clutter, hidden/duplicate geometry, and redundant work that hurts performance or makes the result look messy/wrong. Preserve or improve measured performance and visual hierarchy every iteration; never claim a performance/quality win without measurements.\n" +
            "- Follow the task-specific ARCHITECTURE_GUIDE and the ENGINEERING & MODULARITY STANDARD in GLOBAL CONTEXT strictly: keep clear module/layer boundaries and stable documented public interfaces, isolate new capabilities behind clean interfaces, avoid entangled rewrites or hidden global coupling, keep tests modular against documented interfaces, and report MODULE_MAP (modules/sections + public interfaces/extension points + changes) so capabilities can be compared, modified, and ported cleanly.\n" +
            "- Work efficiently in this iteration: edit the deliverable and tests with targeted changes; avoid repeatedly reading the whole file or test suite, exploring git history, or rebuilding unrelated parts. Batch edits, run the full tests/run.cmd and provided smoke check near completion, fix concrete failures in one focused batch, then stop. Tool calls are not hard-capped; finish well within the task time budget.\n" +
            "- Do not run git reset, git checkout, git restore, git clean, or git stash on your worktree; keep your edits. Do not repeat identical tool commands whose output was unhelpful; switch approach.\n" +
            "- " + round_goal +
            "- Every enabled developer targets the same user-visible deliverable and acceptance criteria; do not replace the deliverable with a test harness, a partial fallback, or a different product. Honor every explicit constraint in TASK (for example a single HTML file). The required tracked fast test suite lives under worktree/repo tests/ with entry tests/run.cmd as auxiliary files; the shipped deliverable itself must still satisfy TASK constraints (for example remain a single self-contained HTML file). Do not create other extra files/directories (browser profiles, node_modules, logs, temp scripts) in the worktree/repo root; keep any temporary artifacts ONLY in system temp (%TEMP%) or .turbo-agent/dev/{{AGENT}}/ (ignored) and clean them up; tests must not leave artifacts in the worktree.\n" +
            "- Before finishing: (1) create/update/remove modular fast test cases under tests/ as required for this iteration (cover new/changed functionality, adjust changed contracts, add regression cases for fixed bugs, remove obsolete cases); (2) run the full fast suite from the worktree root with cmd /d /c tests/run.cmd and ensure it exists and passes with exit code 0; (3) for browser/HTML deliverables run the provided web_smoke check and ensure ok:true with no exception/console/canvas_blank and with recorded perf metrics; (4) run one bounded actual acceptance/primary-flow check appropriate to the deliverable and fix failures; (5) measure runtime cost/complexity and visual clarity: keep the composition clean (remove noisy low-value clutter, hidden/duplicate geometry, or excessive elements) and preserve or improve load/fps/stall/heap metrics vs the baseline, covering the budget with a fast performance/complexity test; (6) if VERIFICATION_PLAN requires visual observation (or the deliverable is visual/aesthetic/rendered/UI/scene), capture the actual rendered image with web_shot before and after changes; if view_image is available inspect it against USER_GOAL/EXCELLENCE_BAR and the prior render and fix visible defects/wrong elements/clutter/regressions; if the model has no vision, record the PNG path plus glInfo and objective metrics (fgCoveragePct, topEdgeFgPct, smallIslands, largestComponentPct, colorBuckets, bytes) and report semantic visual review as pending/unverified rather than claiming you looked. Your final output is the iteration completion report used by the shared evaluator: it MUST include TEST_EVIDENCE, SMOKE_EVIDENCE, PERF_EVIDENCE and VISUAL_EVIDENCE; do not omit them." + test_hint() + smoke_hint() + shot_hint() + " Do not build a large harness; if tooling fails, use a simpler bounded check. A fatal bug, crash, broken primary flow, runtime exception, missing/failing test suite or smoke check, performance regression, visible wrong/messy rendering, or requirement violation is not acceptable.\n" +
            "- The host commits your worktree when you finish; do not rely on git commit. The host also runs tests/run.cmd as an iteration gate; if it fails you will get one bounded repair turn, and a still-failing suite blocks this iteration from mainline/pair review. Stop when your implementation and fast test suite are complete and passing.\n" +
            "- A no-op iteration is invalid: you must actually edit the deliverable (and tests when needed) to deliver substantive, goal-driven improvements; do not finish with only an analysis note, findings, or explanations. If no files changed, the host will request one bounded implementation turn and skip the iteration if still unchanged.\n" +
            "\nOUTPUT: concise summary of the substantial improvements and checks, including test-suite changes (created/adjusted/removed cases); include GOAL_PROGRESS=<which USER_GOAL gaps you judged and how this iteration closes them>; MODULE_MAP=<modules/sections + public interfaces/extension points + changes>; TEST_EVIDENCE=<full fast test suite command => observed result>; SMOKE_EVIDENCE=<web_smoke JSON result or PASS/FAIL, or N/A if non-web>; PERF_EVIDENCE=<measured load/fps/stall/long-task/heap or generation/complexity budgets before vs after, and the fast budget test result>; VISUAL_EVIDENCE=<actual screenshot path + what you observed with view_image and how it compares to USER_GOAL/EXCELLENCE_BAR and the prior render, or N/A if VERIFICATION_PLAN does not require visual observation>; final line IMPL_DONE. This final message is your iteration completion report and shared evaluators will rely on the test/smoke/perf evidence you include."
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
            "\nGOAL: Produce ONE mainline deliverable in the staging worktree that is a clearly stronger VERSION than both your current own implementation and the previous mainline against USER_GOAL/USER_REQUIREMENTS, combining all active features/tests from mainline and your candidate (feature manifest union). Bring ALL compatible substantial strengths and new user-visible features from YOUR implementation into mainline (not just tiny bugfix patches), remove/fix mainline weaknesses, and preserve existing mainline features. Do not create a partial fallback or replace the deliverable with a test harness; the required fast test suite under tests/ is auxiliary and must be merged and maintained too.\n" +
            "\nRULES:\n" +
            "- Edit intended deliverable files AND the tests/ fast test suite in the staging worktree; remove temp/log/screenshot artifacts; do not create other extra files/directories (browser profiles, node_modules, logs, temp scripts) inside any repository/worktree; keep temporary artifacts ONLY in system temp (%TEMP%) or .turbo-agent/dev/{{AGENT}}/ and clean them up; tests must not leave artifacts in the staging worktree; do not run git commit (the host commits).\n" +
            "- Fast test suite merge and gate (required): combine BOTH sides' test suites and tests/features.json manifests under tests/ in the staging worktree - keep all valid mainline cases, bring in all valid cases from YOUR implementation, union every active feature probe from mainline and your candidate (never drop or weaken an active probe), update cases whose interfaces/contracts changed, remove only truly obsolete cases, and add regression cases for merged fixes. Keep the suite modular by functionality; tests must call implementation functions/interfaces/exported logic directly (no screenshots, simulated clicks, or browser automation) and stay fast/deterministic/local. Run the FULL suite from the staging worktree root: cmd /d /c tests/run.cmd. It must exist and exit 0; if any case fails, fix the implementation/tests and re-run, and if you cannot make the full suite pass answer MERGE=FAILED." + test_hint() + "\n" +
            "- Keep the remaining checks bounded and finish promptly: inspect the merged code, run an appropriate syntax/parse check, and run one primary-flow smoke check appropriate to the deliverable." + smoke_hint() + " Do NOT build your own DOM/CDP/jsdom/playwright harnesses, do not install npm packages, and do not loop on UI test tooling. You MUST run the provided smoke check on the staged deliverable before answering MERGE=SUCCESS; if it reports ok:false or any exception/console error/canvas_blank, fix the defect and re-run, and if you cannot fix it answer MERGE=FAILED.\n" +
            "- Runtime performance and visual/experiential clarity preservation (when relevant): compare the smoke perf metrics (loadMs, fps, worstGapMs, longTasks, jsHeapMB, renderBytes) and complexity/element counts on the base vs the merged staging deliverable; remove or avoid hidden/duplicate/redundant geometry and noisy low-value clutter. Do not answer MERGE=SUCCESS if the merged result measurably degrades smoothness/load or becomes visibly messier than both inputs for the same user-visible features; optimize/simplify or answer MERGE=FAILED. Include the measured perf numbers in MERGE_EVIDENCE. When VERIFICATION_PLAN requires visual observation (or the deliverable is visual/aesthetic/rendered/UI/scene), capture renders of the base and merged staging deliverable with the provided web_shot helper (which enables software WebGL for 3D pages); with vision inspect them with view_image, and without vision record the PNG paths + glInfo + objective metrics (fgCoveragePct, topEdgeFgPct, smallIslands, largestComponentPct, colorBuckets, bytes) and mark semantic review pending/unverified. The merged result must not regress the measured render metrics/composition or feature probes versus both inputs; if it adds messy/wrong/cluttered elements, loses features, or regresses, fix them or answer MERGE=FAILED; include screenshot paths and concrete observations/metrics in VISUAL_EVIDENCE.\n" + shot_hint() +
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
        let ms = host_call("project_run_smoke", "@synthesis")
        if !ms["ok"]
            log("{{AGENT}}: mainline merge rejected: post-merge smoke/feature gate failed on staged tree: " + clip(ms["output"], 600))
            return 0
        end
        let fc_main = host_call("project_features_check", "@synthesis", "mainline")
        let fc_self = host_call("project_features_check", "@synthesis", "{{AGENT}}")
        if !fc_main["ok"] || !fc_self["ok"]
            log("{{AGENT}}: mainline merge rejected: carried-forward features missing: " + clip(fc_main["missing"], 250) + " " + clip(fc_self["missing"], 250))
            return 0
        end
        log("{{AGENT}}: staged fast test suite and smoke/feature gates passed")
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

    func initial_mainline_flow(round, advice, briefing)
        host_call("duel_note_attempt", "{{AGENT}}")
        log("{{AGENT}}: mainline absent; checking fast test suite before adopting own implementation as first mainline")
        let adopted0 = 0
        let t0 = host_call("project_run_tests", "{{AGENT}}")
        let s0 = host_call("project_run_smoke", "{{AGENT}}")
        if !t0["ok"] || !s0["ok"]
            log("{{AGENT}}: initial mainline adopt blocked: tests=" + t0["ok"] + " smoke=" + s0["ok"] + " " + clip(t0["output"] + "\n" + s0["output"], 500))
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
        if adopted0 == 1
            if host_call("str_len", advice) > 0
                return advice
            end
            return "Initial mainline was established from your implementation. Wait for another developer, pair-review, and then continue iterating."
        end
        return advice
    end

    func mainline_flow(round, carried_report, advice, briefing)
        host_call("duel_note_attempt", "{{AGENT}}")
        let m_exists = host_call("project_mainline_exists")
        if !m_exists
            log("{{AGENT}}: mainline unexpectedly absent during mainline flow; unlocking")
            host_call("duel_note_no_update")
            host_call("mainline_unlock", "{{AGENT}}")
            return advice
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
            let s1 = host_call("project_run_smoke", "{{AGENT}}")
            let f1 = host_call("project_features_check", "{{AGENT}}", "mainline")
            if !t1["ok"] || !s1["ok"] || !f1["ok"]
                log("{{AGENT}}: FULL_WIN adopt blocked: tests=" + t1["ok"] + " smoke=" + s1["ok"] + " features=" + f1["ok"] + " " + clip(t1["output"] + "\n" + s1["output"] + "\n" + f1["missing"], 600))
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

    func report_fields_ok(text)
        if !host_call("str_contains", text, "PAIR_VERDICT=")
            return 0
        end
        if !host_call("str_contains", text, "SELF_STRENGTHS=")
            return 0
        end
        if !host_call("str_contains", text, "PEER_STRENGTHS=")
            return 0
        end
        if !host_call("str_contains", text, "SELF_DISTANCE_TO_GOAL=")
            return 0
        end
        if !host_call("str_contains", text, "PEER_DISTANCE_TO_GOAL=")
            return 0
        end
        if !host_call("str_contains", text, "SELF_INTEGRATE=")
            return 0
        end
        if !host_call("str_contains", text, "PEER_INTEGRATE=")
            return 0
        end
        if !host_call("str_contains", text, "SELF_ADVICE_BEGIN")
            return 0
        end
        if !host_call("str_contains", text, "SELF_ADVICE_END")
            return 0
        end
        if !host_call("str_contains", text, "PEER_ADVICE_BEGIN")
            return 0
        end
        if !host_call("str_contains", text, "PEER_ADVICE_END")
            return 0
        end
        if !host_call("str_contains", text, "SELF_MODULARITY=")
            return 0
        end
        if !host_call("str_contains", text, "PEER_MODULARITY=")
            return 0
        end
        if !host_call("str_contains", text, "PAIR_MERGE_DIFFICULTY=")
            return 0
        end
        if !host_call("str_contains", text, "PAIR_MERGE_REASON=")
            return 0
        end
        if !host_call("str_contains", text, "SELF_PERF_EVIDENCE=")
            return 0
        end
        if !host_call("str_contains", text, "PEER_PERF_EVIDENCE=")
            return 0
        end
        if !host_call("str_contains", text, "SELF_VISUAL_EVIDENCE=")
            return 0
        end
        if !host_call("str_contains", text, "PEER_VISUAL_EVIDENCE=")
            return 0
        end
        return 1
    end

    func shared_pair_eval(round, peer, own_ws, peer_ws, main_c, own_report, peer_report, briefing)
        let uid = host_call("duel_unique", "shared-eval")
        context_create(uid)
        context_switch(uid)
        let prompt = "ROLE: Shared blank-context evaluator selected from paired developers for SELF=agent {{AGENT}} vs PEER=agent " + peer + ". You have NO prior context. Evaluate strictly from actual files and the completion reports. Do NOT edit any deliverable.\n" +
            "\nGLOBAL CONTEXT:\n" + briefing + "\n" +
            "\nPAIR:\n- SELF candidate: agent {{AGENT}}, worktree " + own_ws + ", branch ta/duel/{{AGENT}}.\n- PEER candidate: agent " + peer + ", worktree " + peer_ws + ", branch ta/duel/" + peer + ".\n- CURRENT_MAINLINE_COMMIT=" + main_c + " ROUND=" + round + "\n" +
            "\nITERATION COMPLETION REPORTS (each includes developer-run test and smoke evidence):\n--- SELF COMPLETION REPORT ({{AGENT}}) ---\n" + clip(own_report, 12000) + "\n--- PEER COMPLETION REPORT (" + peer + ") ---\n" + clip(peer_report, 12000) + "\n" +
            "\nCORE PRINCIPLE:\n" +
            "- USER_REQUIREMENTS and functional completeness/correctness of the delivered artifact are the hard floor. First determine whether each side is functionally complete and correct for the requirements: crashes, broken primary flow, missing required deliverables, or failed/missing test or smoke evidence are decisive defects.\n" +
            "- USER_GOAL is the top target and the primary judging criterion; each current implementation is the bottom. The purpose of this report is to measure the gap between the current implementation and USER_GOAL, and to identify concrete ways to reduce that gap. Every field below must be derived from this comparison, not from generic code preferences.\n" +
            "- Do NOT use AGENT_PLAN, AGENT_PLAN_BAR, architecture/API shape, file organization, test count, comments, or process style as the judging standard. Plan conformance or technical preferences matter only when they affect functional correctness or the user-visible goals in USER_GOAL/USER_REQUIREMENTS.\n" +
            "- Derive the target dimensions from USER_GOAL itself (the explicit and implicit user-visible qualities/experiences/outcomes the user asks for). Do not assume dimensions absent from USER_GOAL/USER_REQUIREMENTS/TASK.\n" +
            "- Apply the assistant's task-specific GOAL_QUALITY_STRATEGY (GOAL_DIMENSIONS, EXCELLENCE_BAR, EVALUATION_GUIDE) in GLOBAL CONTEXT as the primary lens: judge how far each implementation is from truly meeting/exceeding this task's user goal; functional completeness alone is not excellence, and a plain/average result should not be described as fully meeting a demanding goal. Be concrete about average-vs-strong gaps and do not invent criteria absent from this task's goal.\n" +
            "- Assess modular structure and portability against the task-specific ARCHITECTURE_GUIDE and ENGINEERING & MODULARITY STANDARD: inspect each implementation's module/layer boundaries, public interfaces/contracts, coupling/duplication, testability, and whether its advantages are discrete capability upgrades with clear interfaces or entangled rewrites. Report SELF_MODULARITY, PEER_MODULARITY, PAIR_MERGE_DIFFICULTY (EASY/MEDIUM/HARD), and PAIR_MERGE_REASON with concrete evidence.\n" +
            "- Judge runtime performance and visual/experiential clarity as part of USER_GOAL when relevant: compare the measured PERF_EVIDENCE and smoke perf metrics in both completion reports (load, fps, worst frame gap, long tasks, heap, generation/complexity budgets) and inspect the deliverable for excessive/hidden/redundant elements, noisy clutter, or a messy composition. A significant performance regression, unverified smoothness claim, or clutter/lag increase is a serious defect for that side; do not declare it FULL_WIN or include it as a MIXED advantage unless the report plan explicitly removes the regression/clutter and preserves measured smoothness.\n" +
            "- For each target dimension and for BOTH sides, explicitly analyze: (a) what USER_GOAL asks for; (b) what the current implementation actually delivers, with concrete behavior/file evidence; (c) the remaining gap. Where the implementation is missing or below the goal, do NOT stop at naming the gap: think through concrete improvement paths (what to add, modify, remove, recombine, redesign, or try differently, and why it would move closer to USER_GOAL). Put this thinking in the relevant fields below, not only in a summary.\n" +
            "- Fill ALL 15 category fields substantively for each side with goal-grounded analysis, using these generic meanings:\n" +
            "  STRENGTHS: how the implementation already advances/meets USER_GOAL (evidence).\n" +
            "  DISTANCE_TO_GOAL: explicit per-goal-dimension comparison (balanced/partially met/not met) and remaining distance.\n" +
            "  UNMET: user-goal or user-requirement aspects not yet delivered.\n" +
            "  ERRORS: functional correctness/behavior errors that undermine USER_GOAL or requirements.\n" +
            "  OFF_TRACK: elements/directions that conflict with or distract from USER_GOAL/requirements (not plan deviations).\n" +
            "  DEFICIENT: quality/experience aspects below the level USER_GOAL asks for.\n" +
            "  IMPROVABLE: concrete ways existing parts can be improved to better achieve USER_GOAL.\n" +
            "  REMOVABLE: elements that weaken/dilute goal achievement or violate constraints (write NONE only after checking relative to USER_GOAL).\n" +
            "  ADD: missing capabilities/experiences/ideas needed to reach USER_GOAL, each with a concrete proposal and why it serves the goal.\n" +
            "  MODIFY: existing parts that should be changed to meet USER_GOAL better, with what/how to change.\n" +
            "  DIVERGENT: alternative/creative directions or ideas that could significantly advance USER_GOAL beyond the current approach.\n" +
            "  REFERENCE: relevant patterns/approaches/peer strengths worth learning or adapting to reduce the goal gap.\n" +
            "  DECOMPOSE: break USER_GOAL desired qualities/experiences/outcomes into concrete sub-capabilities or experiences to build/verify.\n" +
            "  INTEGRATE: how this implementation's strengths and peer/target strengths/ideas can be combined into a stronger step toward USER_GOAL.\n" +
            "  TEST_SMOKE_EVIDENCE: evidence from the completion report; missing or failed evidence is a defect.\n" +
            "- Do NOT fill fields with AGENT_PLAN conformance, code-style, test-count, or process trivia unless it directly affects functional correctness or USER_GOAL. Write NONE only when no meaningful goal-related item exists for that field after analysis.\n" +
            "\nRULES:\n" +
            "- Be concise and bounded: inspect BOTH deliverables read-only using read_file/git show; read only relevant parts; do not read entire test files unless necessary; do not explore unrelated branches/history; do not edit files or create artifacts.\n" +
            "- Do NOT run tests/run.cmd and do NOT run web_smoke or any test execution. Iteration completion already ran tests and smoke and recorded results in the completion reports above. Rely on that evidence. If a completion report omits or fails test/smoke evidence, record that as a defect for that side (do not run tests yourself).\n" +
            "- VISUAL OBSERVATION (required when VERIFICATION_PLAN requires visual observation, or the deliverable is visual/aesthetic/rendered/UI/scene): you MUST render and actually look at BOTH candidates yourself. Run the provided web_shot helper on each candidate worktree deliverable into %TEMP% (never write inside repo/worktrees). If a view_image tool is available, actually view each PNG and judge the rendered output against USER_GOAL/EXCELLENCE_BAR and against the other candidate: depicted elements must be correct/recognizable, the default frame must show the complete primary subject with margin (no accidental cropping/over-zooming), composition clean and intentional (no noisy clutter, floating debris/confetti dominance, hidden mess, or obviously wrong blocks), and no visible regression; code/tests/report claims never substitute for looking. If no image-viewing tool exists for you (text-only model), state clearly that semantic visual review is unverified/pending visual-gate review, NEVER claim you saw the render, and record the PNG paths + glInfo + objective metrics (fgCoveragePct, topEdgeFgPct, smallIslands, largestComponentPct, colorBuckets, bytes) for BOTH candidates in SELF_VISUAL_EVIDENCE and PEER_VISUAL_EVIDENCE. Use these objective render metrics plus smoke/feature/perf/test evidence as the comparable basis: treat a blank/near-empty render (drastically lower render bytes or fgCoverage collapse), severe top-edge cropping, smallIslands/clutter explosion, or missing active feature probes as visual/functional regressions for that side; do NOT use missing vision as an automatic veto—when one side clearly improves functional/feature/perf/render-metric evidence without any such regression, award FULL_WIN/MIXED on that evidence even if semantic aesthetic review is pending. If VERIFICATION_PLAN does not require visual observation, write N/A with rationale." + shot_hint() + "\n" +
            "- Produce BOTH sides' evaluation reports with full category coverage and goal-grounded reasoning. Each side must explicitly fill ALL 15 categories plus fatal bugs and test/smoke evidence (<=1100 words per side).\n" +
            "- A fatal bug (crash, initialization failure, broken core flow, missing/failing iteration test or smoke evidence, hard requirement violation) is decisive for that side.\n" +
            "- Verdict rule: FULL_WIN/FULL_LOSS pick the clearly stronger single version to use as the next mainline; MIXED authorizes porting/combining complementary strengths only when the module interfaces are clear and porting is clean. Specifically: use MIXED ONLY if both sides pass the functional floor and each has clear, module-separable capability strengths with clean interfaces that can be ported with EASY/MEDIUM difficulty; if PAIR_MERGE_DIFFICULTY=HARD, or most differences are entangled rewrites/style/feature-count rather than clear capability upgrades with clean interfaces, you MUST NOT choose MIXED—choose FULL_WIN (SELF is the clearly better version to adopt overall on USER_GOAL/EXCELLENCE_BAR and architecture/modularity, with no verified fatal bug/evidence gap) or FULL_LOSS (PEER is clearly better) even if the loser has minor or non-cleanly-portable ideas. Do not force a winner if functional completeness/verification is genuinely uncertain; default conservatively only when evidence is lacking.\n" +
            "\nOUTPUT (plain text, include ALL labels for BOTH sides):\n" +
            "REPORT_COMPLETE=YES\n" +
            "PAIR_VERDICT=FULL_WIN|FULL_LOSS|MIXED\n" +
            "PAIR_MERGE_DIFFICULTY=EASY|MEDIUM|HARD\n" +
            "PAIR_MERGE_REASON=<concrete module/interface/porting complexity evidence>\n" +
            "SELF_MODULARITY=<module/layer boundaries, public interfaces, coupling, testability and portability of SELF>\n" +
            "PEER_MODULARITY=<module/layer boundaries, public interfaces, coupling, testability and portability of PEER>\n" +
            "SELF_PERF_EVIDENCE=<measured load/fps/worstGap/longTasks/heap or complexity budgets from SELF PERF_EVIDENCE/SMOKE_EVIDENCE, plus any regression/clutter findings>\n" +
            "PEER_PERF_EVIDENCE=<measured load/fps/worstGap/longTasks/heap or complexity budgets from PEER PERF_EVIDENCE/SMOKE_EVIDENCE, plus any regression/clutter findings>\n" +
            "SELF_VISUAL_EVIDENCE=<actual rendered screenshot path(s) you viewed for SELF + concrete visual observations vs USER_GOAL/EXCELLENCE_BAR and PEER, including any wrong/cluttered/regressed elements; or N/A if not visual>\n" +
            "PEER_VISUAL_EVIDENCE=<actual rendered screenshot path(s) you viewed for PEER + concrete visual observations vs USER_GOAL/EXCELLENCE_BAR and SELF, including any wrong/cluttered/regressed elements; or N/A if not visual>\n" +
            "SELF_FATAL_BUGS=...\nSELF_STRENGTHS=...\nSELF_DISTANCE_TO_GOAL=...\nSELF_UNMET=...\nSELF_ERRORS=...\nSELF_OFF_TRACK=...\nSELF_DEFICIENT=...\nSELF_IMPROVABLE=...\nSELF_REMOVABLE=...\nSELF_ADD=...\nSELF_MODIFY=...\nSELF_DIVERGENT=...\nSELF_REFERENCE=...\nSELF_DECOMPOSE=...\nSELF_INTEGRATE=...\nSELF_TEST_SMOKE_EVIDENCE=... (from SELF completion report; missing or failed is a defect)\n" +
            "PEER_FATAL_BUGS=...\nPEER_STRENGTHS=...\nPEER_DISTANCE_TO_GOAL=...\nPEER_UNMET=...\nPEER_ERRORS=...\nPEER_OFF_TRACK=...\nPEER_DEFICIENT=...\nPEER_IMPROVABLE=...\nPEER_REMOVABLE=...\nPEER_ADD=...\nPEER_MODIFY=...\nPEER_DIVERGENT=...\nPEER_REFERENCE=...\nPEER_DECOMPOSE=...\nPEER_INTEGRATE=...\nPEER_TEST_SMOKE_EVIDENCE=... (from PEER completion report; missing or failed is a defect)\n" +
            "SELF_ADVICE_BEGIN\n<ONE consolidated goal-gap-closing report/advice for SELF only, <= 900 words, derived ONLY from USER_GOAL/USER_REQUIREMENTS and the SELF-relevant findings above; prioritize a concrete 3-5 item high-impact next-version roadmap that moves the implementation toward the task-specific EXCELLENCE_BAR and GOAL_DIMENSIONS, with what/why/how and fast-test actions (not minor cleanup); do NOT include verdict labels or plan-conformance items unrelated to USER_GOAL.>\nSELF_ADVICE_END\n" +
            "PEER_ADVICE_BEGIN\n<ONE consolidated goal-gap-closing report/advice for PEER only, <= 900 words, same depth and goal-first requirements as SELF_ADVICE; do NOT include verdict labels.>\nPEER_ADVICE_END"
        let out = ask(prompt)
        if !report_fields_ok(out)
            log("{{AGENT}}: shared pair eval output missing required protocol fields; requesting protocol completion")
            out = ask("PROTOCOL COMPLETION ONLY. Do not call tools. Your previous response omitted required report labels or advice blocks. Re-emit the COMPLETE shared pair evaluation report for the same SELF and PEER using the exact output schema from the original prompt: REPORT_COMPLETE=YES, PAIR_VERDICT=FULL_WIN|FULL_LOSS|MIXED, PAIR_MERGE_DIFFICULTY=EASY|MEDIUM|HARD, PAIR_MERGE_REASON=..., SELF_MODULARITY=..., PEER_MODULARITY=..., SELF_PERF_EVIDENCE=..., PEER_PERF_EVIDENCE=..., SELF_VISUAL_EVIDENCE=..., PEER_VISUAL_EVIDENCE=..., all 15 SELF_* category labels plus SELF_TEST_SMOKE_EVIDENCE, all 15 PEER_* category labels plus PEER_TEST_SMOKE_EVIDENCE, then SELF_ADVICE_BEGIN ... SELF_ADVICE_END and PEER_ADVICE_BEGIN ... PEER_ADVICE_END. Every field must be grounded in USER_GOAL versus the current implementation as instructed, with gap analysis and concrete improvement ways; do not summarize or omit fields.")
        end
        let sver = host_call("str_token_after_last", out, "PAIR_VERDICT=")
        let sdiff = host_call("str_token_after_last", out, "PAIR_MERGE_DIFFICULTY=")
        if sver == "MIXED" && sdiff == "HARD"
            log("{{AGENT}}: shared pair eval returned MIXED with HARD merge difficulty; requesting winner verdict")
            let out2 = ask("PROTOCOL CORRECTION ONLY. Do not call tools. You rated PAIR_MERGE_DIFFICULTY=HARD, so PAIR_VERDICT=MIXED is not allowed under the rules (MIXED requires cleanly mergeable module-separable capability strengths with EASY/MEDIUM difficulty). Re-emit the COMPLETE report with PAIR_VERDICT=FULL_WIN or FULL_LOSS for the clearly better single version overall toward USER_GOAL/EXCELLENCE_BAR and architecture/modularity, keeping all labels, fields (including SELF_PERF_EVIDENCE/PEER_PERF_EVIDENCE/SELF_VISUAL_EVIDENCE/PEER_VISUAL_EVIDENCE), SELF_ADVICE_BEGIN...END and PEER_ADVICE_BEGIN...END complete and consistent.")
            if report_fields_ok(out2)
                out = out2
            end
        end
        return out
    end

    func mainline_assess(round, preferred, main_c, preferred_ws, shared_report, briefing)
        let uid = host_call("duel_unique", "eval-mainline")
        context_create(uid)
        context_switch(uid)
        let prompt = "ROLE: Shared blank-context evaluator continuing with the existing pair report to assess CURRENT MAINLINE against candidate agent " + preferred + ". You have NO prior context beyond the inputs below. Do NOT edit files.\n" +
            "\nGLOBAL CONTEXT:\n" + briefing + "\n" +
            "\nCANDIDATE: agent " + preferred + ", worktree " + preferred_ws + ", branch ta/duel/" + preferred + ".\nCURRENT MAINLINE: " + target_description("mainline", "", main_c, "") + "\nROUND=" + round + "\n" +
            "\nEXISTING SHARED PAIR REPORT:\n" + clip(shared_report, 18000) + "\n" +
            "\nCORE PRINCIPLE:\n" +
            "- USER_REQUIREMENTS and functional completeness/correctness are the hard floor; USER_GOAL is the top target and primary criterion. Compare CANDIDATE and MAINLINE as two current implementations against USER_GOAL, and identify concrete ways to reduce the larger gap.\n" +
            "- Do NOT use AGENT_PLAN/AGENT_PLAN_BAR, architecture/API shape, test count, code style, or process preferences as the standard; use only USER_GOAL and USER_REQUIREMENTS (and factual correctness).\n" +
            "- Derive target dimensions from USER_GOAL itself; for each dimension compare CANDIDATE vs MAINLINE and state what still needs to be added/modified/removed/redesigned to move closer to USER_GOAL.\n" +
            "\nRULES:\n" +
            "- Be concise and bounded: static read-only inspection of the mainline deliverable and candidate only; do not edit files and do not explore unrelated branches.\n" +
            "- Do NOT run tests/run.cmd and do NOT run web_smoke or any test execution. Iteration completion already verified the candidate; merge/post-merge will verify tests and smoke. Do not run tests yourself.\n" +
            "- VISUAL OBSERVATION (required when VERIFICATION_PLAN requires visual observation, or the deliverable is visual/aesthetic/rendered/UI/scene): render the candidate worktree deliverable AND the current mainline deliverable (export ta/main to a temp dir outside the repo) using the provided web_shot helper into %TEMP%. If a view_image tool is available, actually view BOTH PNGs and compare them against USER_GOAL/EXCELLENCE_BAR, reporting concrete visual differences (correctness, framing of complete primary subject, clarity, composition, clutter/floating debris/noise, regressions, which looks better) in VISUAL_COMPARISON; code/tests/report claims never substitute. If no image-viewing tool exists for you (text-only model), state that semantic visual review is unverified/pending visual-gate review, NEVER claim you saw the render, record candidate and mainline PNG paths + glInfo + objective metrics (fgCoveragePct, topEdgeFgPct, smallIslands, largestComponentPct, colorBuckets, bytes), and treat blank/near-empty render, severe top-edge cropping, smallIslands/clutter explosion, or missing active feature probes as regressions; do NOT veto purely for lacking vision—when the candidate clearly improves functional/feature/perf/render-metric evidence without such a regression, adopt or MIXED as the evidence warrants. If not required, write N/A with rationale." + shot_hint() + "\n" +
            "- Check whether mainline has any user-visible feature/quality required or implied by USER_GOAL that is absent or weaker in CANDIDATE, and vice versa. Do not evaluate plan conformance or engineering trivia.\n" +
            "- Apply the task-specific GOAL_QUALITY_STRATEGY (GOAL_DIMENSIONS, EXCELLENCE_BAR, EVALUATION_GUIDE, MERGE_GUIDE) from GLOBAL CONTEXT: compare CANDIDATE vs MAINLINE against these derived dimensions using evidence from actual deliverable behavior/content, not feature lists or code structure; a merely functional/passing-tests version is not automatically excellent; detect depth/quality gaps and any regression on an already-achieved goal dimension.\n" +
            "- Assess modular architecture and portability against ARCHITECTURE_GUIDE and ENGINEERING & MODULARITY STANDARD: compare module/layer boundaries, public interface clarity/stability, coupling/duplication, testability, and whether candidate advantages are discrete capability upgrades with clean interfaces or entangled rewrites. Output MERGE_DIFFICULTY=EASY|MEDIUM|HARD with concrete evidence.\n" +
            "- Check runtime performance and visual/experiential clarity as part of USER_GOAL when relevant: compare the candidate's measured PERF_EVIDENCE/smoke metrics and code-level cost (element/mesh/voxel counts, hidden or duplicate geometry, per-frame work, noisy clutter) against MAINLINE's deliverable. If the candidate adds heavy or messy elements without measured user-visible benefit, has worse smoothness/load metrics than reported baselines, or lacks perf evidence, do NOT FULL_WIN; prefer FULL_LOSS or a MIXED plan that explicitly removes/optimizes the bloat and measures smoothness after the merge.\n" +
            "- Decide MERGE_BASE explicitly using the derived goal dimensions and guidance: choose the base that is the better foundation for meeting USER_GOAL while allowing all stronger goal-dimension strengths of the other side to be preserved; default conservatively when unsure so no achieved strength is lost. MERGE_PLAN must use MERGE_BASE as base and list exact goal-dimension strengths/behaviors/tests from the non-base side to preserve/port and verify.\n" +
            "- MAINLINE_VERDICT is strictly from CANDIDATE vs MAINLINE perspective. FULL_WIN = CANDIDATE is the clearly better version to adopt as mainline overall on USER_GOAL/EXCELLENCE_BAR and architecture/modularity, with no verified fatal bug/evidence gap; FULL_LOSS = MAINLINE remains the clearly better version overall; MIXED authorizes a procedural merge to combine complementary clear capability strengths and is allowed ONLY when MERGE_DIFFICULTY is EASY or MEDIUM and the non-base strengths are clean, module-separable capability upgrades with clear interfaces worth porting. If MERGE_DIFFICULTY=HARD or differences are mostly entangled rewrites/style/feature-count rather than clear capability upgrades with clear interfaces, you MUST NOT choose MIXED—choose FULL_WIN (adopt candidate) or FULL_LOSS (keep mainline) for the clearly better implementation. MERGE_BASE is the base for a MIXED merge; base on the stronger architecture/goal foundation so non-base ports stay small and interface-safe.\n" +
            "\nOUTPUT:\n" +
            "MAINLINE_VERDICT=FULL_WIN|FULL_LOSS|MIXED\n" +
            "MERGE_BASE=MAINLINE|CANDIDATE\n" +
            "MERGE_DIFFICULTY=EASY|MEDIUM|HARD\n" +
            "MERGEABILITY_NOTES=<module/interface/porting complexity evidence and what makes non-base strengths clean or entangled>\n" +
            "GOAL_GAP_COMPARISON=<per USER_GOAL dimension: candidate status vs mainline status and remaining gap>\n" +
            "PERF_COMPARISON=<measured candidate runtime/complexity metrics vs mainline cost/clarity assessment; state any regression or clutter risk and how the verdict handles it>\n" +
            "VISUAL_COMPARISON=<actual screenshot paths you viewed for candidate and mainline + concrete visual comparison vs USER_GOAL/EXCELLENCE_BAR (element correctness, clarity, composition, clutter, regressions); or N/A if VERIFICATION_PLAN does not require visual observation>\n" +
            "MERGE_PLAN=<if MIXED: concrete plan using MERGE_BASE as base; list only clear module-separable capability upgrades/behaviors + tests from the non-base side to port, with exact interfaces/hooks to preserve; otherwise NONE>\n" +
            "MAINLINE_NOTES=<short goal-grounded reasons, regression risks, any recommendation>"
        let ma = ask(prompt)
        if !host_call("str_contains", ma, "MAINLINE_VERDICT=")
            log("{{AGENT}}: mainline assessment missing verdict token; requesting protocol finish")
            ma = ask("PROTOCOL COMPLETION ONLY. Do not call tools. Re-state the comparison result in the required format: MAINLINE_VERDICT=FULL_WIN|FULL_LOSS|MIXED (from CANDIDATE vs MAINLINE perspective), MERGE_BASE=MAINLINE|CANDIDATE, MERGE_DIFFICULTY=EASY|MEDIUM|HARD, MERGEABILITY_NOTES=..., GOAL_GAP_COMPARISON=..., PERF_COMPARISON=..., VISUAL_COMPARISON=..., MERGE_PLAN=..., MAINLINE_NOTES=...; keep the verdict and base consistent with the candidate-vs-mainline goal comparison.")
        end
        let mv_tok = host_call("str_token_after_last", ma, "MAINLINE_VERDICT=")
        let md_tok = host_call("str_token_after_last", ma, "MERGE_DIFFICULTY=")
        if mv_tok == "MIXED" && md_tok == "HARD"
            log("{{AGENT}}: mainline assessment returned MIXED with HARD merge difficulty; requesting winner verdict")
            let ma2 = ask("PROTOCOL CORRECTION ONLY. Do not call tools. You rated MERGE_DIFFICULTY=HARD, so MAINLINE_VERDICT=MIXED is not allowed under the rules. Re-emit the COMPLETE assessment with MAINLINE_VERDICT=FULL_WIN (adopt candidate) or FULL_LOSS (keep mainline) for the clearly better implementation overall toward USER_GOAL/EXCELLENCE_BAR and architecture/modularity, and keep MERGE_BASE, MERGE_DIFFICULTY, MERGEABILITY_NOTES, GOAL_GAP_COMPARISON, PERF_COMPARISON, VISUAL_COMPARISON, MERGE_PLAN and MAINLINE_NOTES complete and consistent.")
            if host_call("str_contains", ma2, "MAINLINE_VERDICT=")
                ma = ma2
            end
        end
        return ma
    end

    func merge_candidate_into_mainline(round, candidate_agent, candidate_ws, peer_agent, peer_ws, shared_report, merge_plan, merge_base, briefing)
        let prep = host_call("project_synthesis_prepare")
        if !prep["ok"]
            log("{{AGENT}}: mainline merge prepare failed: " + clip(prep["error"], 200))
            return 0
        end
        let peer_source = ""
        if peer_agent != ""
            if peer_ws != ""
                peer_source = "\n- OTHER PAIR CANDIDATE WORKTREE (read-only source when the pair verdict was MIXED or the report lists its strengths): " + peer_ws + " (agent " + peer_agent + ", branch ta/duel/" + peer_agent + "). Port its unique user-visible capabilities, tests and feature probes too; do not lose them.\n"
            end
        end
        let mctx = host_call("duel_unique", "mainline-merge")
        context_create(mctx)
        context_switch(mctx)
        let prompt = "ROLE: Mainline merge worker for agent {{AGENT}} (shared evaluator). This is a procedural merge task, not new R&D. Merge the preferred candidate into the current mainline staging worktree and remove mainline weaknesses using the existing shared report and merge plan.\n" +
            "\nGLOBAL CONTEXT:\n" + briefing + "\n" +
            "\nPATHS:\n- MAINLINE STAGING WORKTREE (your current workspace; edit the deliverable here): " + prep["path"] +
            "\n- Mainline base commit: " + prep["before"] +
            "\n- PREFERRED CANDIDATE WORKTREE (read-only source): " + candidate_ws + " (agent " + candidate_agent + ", branch ta/duel/" + candidate_agent + ").\n" +
            peer_source +
            "\nEXISTING SHARED PAIR REPORT:\n" + clip(shared_report, 18000) +
            "\n\nMAINLINE MERGE PLAN:\n" + clip(merge_plan, 10000) +
            "\n\nMERGE_BASE (authoritative from mainline evaluator): " + merge_base +
            "\n\nGOAL: Produce ONE mainline deliverable in the staging worktree that is a clearly stronger VERSION than both the preferred candidate (and the other pair candidate when the pair verdict was MIXED) and the previous mainline against USER_GOAL/USER_REQUIREMENTS. Bring ALL compatible substantial strengths and new user-visible features from the candidate worktree(s) into mainline, remove/fix mainline weaknesses, and preserve existing mainline features. Merge the tests/features.json manifests by union: every active feature probe from mainline and both candidates must remain active and pass. Do not create a partial fallback or replace the deliverable with a test harness; the required fast test suite under tests/ is auxiliary and must be merged and maintained too.\n" +
            "\nRULES:\n" +
            "- Start acting immediately and stay action-oriented: do not spend turns on long analysis, repository-wide exploration, or reading entire files/test suites. Use targeted search/grep and read only the specific line ranges needed for MERGE_PLAN items. Finish the merge well within the task time budget.\n" +
            "- Do NOT run git checkout, git reset, git restore, git clean, or git stash in the staging worktree: they discard the copied candidate or merged edits. Do not repeat an identical tool command; if a result is useless or unchanged, switch approach.\n" +
            "- BASE SELECTION IS MANDATORY AND AUTHORITATIVE: follow MERGE_BASE and MERGE_PLAN. If MERGE_BASE=MAINLINE (or the plan says preserve mainline as base), keep the staging mainline deliverable as the base and do NOT overwrite the deliverable with the candidate file; port ONLY the missing candidate features/tests named in MERGE_PLAN via targeted edits. If MERGE_BASE=CANDIDATE, your first tool call MUST be ONE run_command copying the candidate deliverable + tests into staging, then port ALL mainline strengths listed in the report/plan via targeted edits. Never rebuild from scratch. Do NOT call list_dir/read_file before the base copy when base=CANDIDATE.\n" +
            "- Fast merge recipe: (1) apply base per MERGE_BASE (if MAINLINE, staging already contains the mainline deliverable—keep it; if CANDIDATE, copy candidate deliverable+tests first with ONE run_command); (2) run tests/run.cmd + provided smoke once on baseline if useful; (3) apply MERGE_PLAN additions with targeted edit_file patches; port every task-specific goal-dimension strength/behavior from the non-base side completely per MERGE_GUIDE, and verify each ported user-observable behavior/acceptance flow actually works (not just code presence); avoid reading whole files/test suites up front and finish promptly; (4) run tests + smoke, fix concrete failures in one focused batch, then answer. Do not finish without actual deliverable edits when the plan adds real value; if you truly cannot improve, answer MERGE=FAILED.\n" +
            "- Preservation invariant (apply MERGE_GUIDE from GLOBAL CONTEXT): the merged deliverable must retain and combine all stronger strengths along the task's derived goal dimensions from both sides; never downgrade or simplify a dimension previously achieved better by one side. If the base is weaker on any derived quality dimension, port that implementation completely and verify the corresponding user-observable behavior actually works.\n" +
            "- Runtime performance and visual/experiential clarity preservation (when relevant): compare the smoke perf metrics (loadMs, fps, worstGapMs, longTasks, jsHeapMB, renderBytes) and complexity/element counts on the base vs the merged staging deliverable; remove or avoid hidden/duplicate/redundant geometry and noisy low-value clutter. Do not answer MERGE=SUCCESS if the merged result measurably degrades smoothness/load or becomes visibly messier than both inputs for the same user-visible features; optimize/simplify or answer MERGE=FAILED. Include the measured perf numbers in MERGE_EVIDENCE. When VERIFICATION_PLAN requires visual observation (or the deliverable is visual/aesthetic/rendered/UI/scene), capture renders of the base and merged staging deliverable with the provided web_shot helper (which enables software WebGL for 3D pages); with vision inspect them with view_image, and without vision record the PNG paths + glInfo + objective metrics (fgCoveragePct, topEdgeFgPct, smallIslands, largestComponentPct, colorBuckets, bytes) and mark semantic review pending/unverified. The merged result must not regress the measured render metrics/composition or feature probes versus both inputs; if it adds messy/wrong/cluttered elements, loses features, or regresses, fix them or answer MERGE=FAILED; include screenshot paths and concrete observations/metrics in VISUAL_EVIDENCE.\n" + shot_hint() +
            "- Follow ARCHITECTURE_GUIDE and the ENGINEERING & MODULARITY STANDARD from GLOBAL CONTEXT: port only clear module-separable capability upgrades through the documented interfaces; preserve/update the module map and interface contracts instead of rewriting unrelated modules or adding hidden coupling. If MERGE_PLAN/MERGE_BASE turns out infeasible due entangled interfaces, report MERGE=FAILED instead of forcing a risky rewrite.\n" +
            "- Work efficiently: batch related test updates, run tests/smoke once per batch, and fix concrete failures directly instead of tweaking assertions one at a time. Tool calls are not hard-capped; stay focused on the merge goal and finish well within the task time budget.\n" +
            "- Edit intended deliverable files AND the tests/ fast test suite in the staging worktree; remove temp/log/screenshot artifacts; do not create other extra files/directories inside any repository/worktree; keep temporary artifacts ONLY in system temp (%TEMP%) or .turbo-agent/dev/{{AGENT}}/ and clean them up; tests must not leave artifacts in the staging worktree; do not run git commit (the host commits).\n" +
            "- Fast test suite merge and gate (required): combine the preferred candidate's test suite (and the other pair candidate's when merging a MIXED pair) with mainline's test suite under tests/ in the staging worktree - keep valid mainline cases, bring in valid candidate cases, union all active tests/features.json probes (never drop an active probe), update cases whose interfaces changed, remove only truly obsolete cases, and add regression cases for merged fixes. Run the FULL suite from staging root: cmd /d /c tests/run.cmd; it must exist and exit 0; if any case fails, fix and re-run, or answer MERGE=FAILED if you cannot make it pass." + test_hint() + "\n" +
            "- Merge smoke gate (required after merge): run the provided bounded smoke check on the merged deliverable in staging and include its JSON result in MERGE_EVIDENCE; treat ok:false or any exception/console error/canvas_blank as fatal; fix and re-run, or answer MERGE=FAILED if you cannot fix it." + smoke_hint() + "\n" +
            "- Keep the remaining checks bounded and finish promptly: inspect merged code and run an appropriate syntax/parse check. Do NOT build your own DOM/CDP/jsdom/playwright harnesses, do not install npm packages. The host independently runs tests/run.cmd and web_smoke on the staged tree and rejects the merge if either fails.\n" +
            "- A fatal bug (crash, initialization failure, broken core loop, runtime page exception, console error, blank primary rendering, missing/failing fast test suite or smoke check, hard requirement violation) must be fixed before success. If you make no real improvement over current mainline, answer MERGE=FAILED. If you cannot achieve a correct merged version at least as good as the preferred candidate in every user-visible aspect and better overall, answer MERGE=FAILED. Only answer MERGE=SUCCESS when the staged deliverable is actually changed, complete, preserves goal requirements, the merged fast test suite exists and passes, smoke passes, and there are no fatal bugs.\n" +
            "\nOUTPUT: MERGE_EVIDENCE=<fast test suite files/cases/result; smoke JSON result; other checks>; final line exactly MERGE=SUCCESS or MERGE=FAILED."
        let mout = ask(prompt)
        let marker = host_call("str_token_after_last", mout, "MERGE=")
        if marker != "SUCCESS" && marker != "FAILED"
            log("{{AGENT}}: mainline merge task missing MERGE marker; asking for protocol finish")
            mout = ask("Protocol follow-up only. Do not call tools. Based on the staging worktree state and checks already done, reply with a concise summary and a final line exactly MERGE=SUCCESS (only if staged deliverable is complete, correct, merged tests/run.cmd exists and passes, smoke passed, no known fatal bug, and it is at least as good as the preferred candidate) or MERGE=FAILED (otherwise).")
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
        let ms = host_call("project_run_smoke", "@synthesis")
        if !ms["ok"]
            log("{{AGENT}}: mainline merge rejected: post-merge smoke/feature gate failed on staged tree: " + clip(ms["output"], 600))
            return 0
        end
        let fc_main = host_call("project_features_check", "@synthesis", "mainline")
        let fc_pref = host_call("project_features_check", "@synthesis", candidate_agent)
        let fc_peer = {"ok": 1, "missing": ""}
        if peer_agent != ""
            fc_peer = host_call("project_features_check", "@synthesis", peer_agent)
        end
        if !fc_main["ok"] || !fc_pref["ok"] || !fc_peer["ok"]
            log("{{AGENT}}: mainline merge rejected: carried-forward features missing: " + clip(fc_main["missing"], 250) + " " + clip(fc_pref["missing"], 250) + " " + clip(fc_peer["missing"], 250))
            return 0
        end
        log("{{AGENT}}: staged fast test suite and smoke/feature gates passed")
        let sc = host_call("project_synthesis_commit", prep["before"], round, "dev " + candidate_agent + " merge round " + round)
        if !sc["ok"]
            log("{{AGENT}}: mainline merge commit failed: " + clip(sc["error"], 200))
            return 0
        end
        let fin = host_call("project_finalize", prep["before"], sc["commit"], round, candidate_agent)
        if fin["ok"]
            log("{{AGENT}}: mainline merge succeeded for " + candidate_agent + " mainline=" + fin["after"])
            return 1
        end
        log("{{AGENT}}: mainline merge finalize failed: " + clip(fin["error"], 200))
        return 0
    end

    func try_mainline_after_pair(round, preferred, peer, shared_report, briefing)
        let tl = host_call("mainline_try_lock", "{{AGENT}}")
        if !tl["ok"]
            log("{{AGENT}}: mainline still locked after pair; both developers continue next iteration")
            return 0
        end
        let st = host_call("project_status")
        let pref_ws = st["workspaces"][preferred]
        let peer_ws = st["workspaces"][peer]
        let main_c = st["mainline_commit"]
        host_call("duel_note_attempt", preferred)
        let ma = mainline_assess(round, preferred, main_c, pref_ws, shared_report, briefing)
        let mv = safe_verdict(host_call("str_token_after_last", ma, "MAINLINE_VERDICT="), shared_report, ma, ma)
        let mb = host_call("str_token_after_last", ma, "MERGE_BASE=")
        if mb == ""
            mb = "MAINLINE"
        end
        let md = host_call("str_token_after_last", ma, "MERGE_DIFFICULTY=")
        let mplan = "MERGE_DIFFICULTY=" + md + "\n" + host_call("str_after_last", ma, "MERGE_PLAN=")
        log("{{AGENT}}: mainline assessment preferred=" + preferred + " verdict=" + mv + " difficulty=" + md)
        let did_sync = 0
        if mv == "FULL_WIN"
            let pt = host_call("project_run_tests", preferred)
            let ps = host_call("project_run_smoke", preferred)
            let pf = host_call("project_features_check", preferred, "mainline")
            if !pt["ok"] || !ps["ok"] || !pf["ok"]
                log("{{AGENT}}: mainline adopt blocked: tests=" + pt["ok"] + " smoke=" + ps["ok"] + " features=" + pf["ok"] + " " + clip(pt["output"] + "\n" + ps["output"] + "\n" + pf["missing"], 600))
                host_call("duel_note_no_update")
            else
                let ad = host_call("project_adopt", preferred, round, "dev " + preferred + " full win round " + round)
                if !ad["ok"]
                    log("{{AGENT}}: mainline adopt failed: " + clip(ad["error"], 200))
                    host_call("duel_note_no_update")
                else
                    let sm = host_call("project_run_smoke", preferred)
                    if sm["ok"]
                        log("{{AGENT}}: mainline adopted preferred=" + preferred + " mainline=" + ad["after"] + " post-merge smoke passed")
                        did_sync = 1
                    else
                        log("{{AGENT}}: post-adopt smoke failed; rolling back: " + clip(sm["output"], 400))
                        let rb = host_call("project_rollback", ad["after"], ad["before"])
                        log("{{AGENT}}: rollback ok=" + rb["ok"])
                        host_call("duel_note_no_update")
                    end
                end
            end
        else
            if mv == "FULL_LOSS"
                log("{{AGENT}}: mainline better; preferred " + preferred + " will be synchronized with mainline")
                did_sync = 1
                host_call("duel_note_no_update")
            else
                log("{{AGENT}}: MIXED with mainline; starting procedural mainline merge for " + preferred)
                let merged = merge_candidate_into_mainline(round, preferred, pref_ws, peer, peer_ws, shared_report, mplan, mb, briefing)
                if !merged
                    host_call("duel_note_merge_failure")
                else
                    did_sync = 1
                end
            end
        end
        if did_sync == 1
            let rs = host_call("workspace_reset", "{{AGENT}}")
            let rp = host_call("workspace_reset", peer)
            log("{{AGENT}}: pair baselines synchronized to mainline dev={{AGENT}} ok=" + rs["ok"] + " peer=" + peer + " ok=" + rp["ok"])
        end
        host_call("mainline_unlock", "{{AGENT}}")
        return 1
    end

    let round = 0
    let advice = ""
    let running = 1
    let pair_after_initial = 0
    while running == 1
        if cancelled() || host_call("duel_should_stop")
            running = 0
        else
            let ready_for_coord = 0
            if pair_after_initial == 1
                pair_after_initial = 0
                ready_for_coord = 1
                log("{{AGENT}}: waiting for another developer to pair-review round " + round)
            else
                host_call("duel_note_iteration")
                let st = host_call("project_status")
                let own_ws = st["workspaces"]["{{AGENT}}"]
                let main_c = st["mainline_commit"]
                log("{{AGENT}}: iteration " + round + " start")
                let work_ctx = "work-" + sid + "-r" + round
                context_create(work_ctx)
                context_switch(work_ctx)
                let inbox_msgs = host_call("duel_node_inbox", "{{AGENT}}")
                let inbox_note = ""
                forin(msg, inbox_msgs)
                    inbox_note = inbox_note + "\n\nOPERATOR_ADJUSTMENT (from console operator; apply in this iteration): " + msg
                    log("{{AGENT}}: received operator adjustment: " + clip(msg, 160))
                end
                let impl_out = ask(impl_prompt(round, main_c, own_ws, advice, briefing) + inbox_note)
                let tr = host_call("project_run_tests", "{{AGENT}}")
                let sm = host_call("project_run_smoke", "{{AGENT}}")
                if !tr["ok"] || !sm["ok"]
                    log("{{AGENT}}: iteration " + round + " completion gate failed (tests=" + tr["ok"] + " smoke=" + sm["ok"] + "); requesting one bounded repair turn")
                    let repair_prompt = "ITERATION COMPLETION GATE: before this iteration can finish, tests/run.cmd must exist and pass AND (for web/HTML deliverables) the provided web_smoke check must pass. Observed results:\nTEST GATE:\n" + clip(tr["output"], 3000) + "\nSMOKE GATE:\n" + clip(sm["output"], 3000) + "\n" + test_hint() + smoke_hint() + "\nKeep this repair focused: fix only the observed gate failures (tests and/or smoke) with targeted edits; do not expand scope, reread whole files, or rebuild unrelated parts. Re-run tests/run.cmd and smoke once after fixing, then reply with updated TEST_EVIDENCE, SMOKE_EVIDENCE and final line IMPL_DONE. Do not delete or weaken failing tests to fake a pass."
                    impl_out = ask(repair_prompt)
                    tr = host_call("project_run_tests", "{{AGENT}}")
                    sm = host_call("project_run_smoke", "{{AGENT}}")
                end
                let iter_tests_ok = 0
                if tr["ok"] && sm["ok"]
                    iter_tests_ok = 1
                    log("{{AGENT}}: iteration " + round + " fast test suite passed")
                    log("{{AGENT}}: iteration " + round + " smoke gate passed")
                else
                    log("{{AGENT}}: iteration " + round + " completion gates still failing; skipping mainline/pair this iteration: " + clip(tr["output"] + "\n" + sm["output"], 500))
                end
                if iter_tests_ok == 1
                    let dc = host_call("dev_commit", "{{AGENT}}", round)
                    if dc["ok"] && dc["changed"] == 0
                        log("{{AGENT}}: iteration " + round + " produced no file changes; requesting one bounded implementation turn")
                        impl_out = ask("NO FILE CHANGES DETECTED: an iteration must make real, substantive improvements to the deliverable and its tests. Edit the deliverable files now to implement the highest-impact goal-driven improvements (and update tests accordingly); do not reply with only analysis. Run tests/run.cmd and the smoke check once, then reply with the completion report and IMPL_DONE.")
                        tr = host_call("project_run_tests", "{{AGENT}}")
                        sm = host_call("project_run_smoke", "{{AGENT}}")
                        if tr["ok"] && sm["ok"]
                            dc = host_call("dev_commit", "{{AGENT}}", round)
                        end
                    end
                    if dc["ok"] && dc["changed"] != 0
                        log("{{AGENT}}: iteration " + round + " committed " + dc["commit"])
                        let report_text = impl_out + "\n\nHOST_ITERATION_GATE_EVIDENCE:\nFAST_TESTS:\n" + clip(tr["output"], 1500) + "\nSMOKE:\n" + clip(sm["output"], 2000)
                        host_call("duel_store_report", "{{AGENT}}", round, report_text)
                        ready_for_coord = 1
                    else
                        if dc["ok"]
                            log("{{AGENT}}: iteration " + round + " produced no committable file changes after follow-up; skipping mainline/pair this iteration")
                        else
                            log("{{AGENT}}: iteration " + round + " commit failed: " + clip(dc["error"], 200))
                        end
                        if cancelled() || host_call("duel_should_stop")
                            running = 0
                        end
                    end
                else
                    if cancelled() || host_call("duel_should_stop")
                        running = 0
                    end
                end
                host_call("duel_node_iteration_done", "{{AGENT}}", round)
            end
            if ready_for_coord == 1 && running == 1
                if cancelled() || host_call("duel_should_stop")
                    running = 0
                else
                    let coord = host_call("duel_acquire_or_pair", "{{AGENT}}")
                    let action = coord["action"]
                    if action == "stop"
                        running = 0
                    else
                        if action == "initial_mainline"
                            advice = initial_mainline_flow(round, advice, briefing)
                            if host_call("project_mainline_exists")
                                pair_after_initial = 1
                            else
                                round = round + 1
                            end
                        else
                            if action == "pair"
                                let peer = coord["peer"]
                                let pair_id = coord["pair_id"]
                                let evaluator = coord["evaluator"]
                                if evaluator != "{{AGENT}}"
                                    log("{{AGENT}}: paired with " + peer + "; shared evaluator is " + evaluator + "; waiting for report")
                                    let payload = host_call("duel_pair_wait", pair_id, "{{AGENT}}")
                                    if payload["ok"]
                                        advice = payload["advice"]
                                        log("{{AGENT}}: received shared pair report and next-iteration advice")
                                    else
                                        log("{{AGENT}}: pair wait failed: " + clip(payload["error"], 200))
                                    end
                                    round = round + 1
                                else
                                    let pst = host_call("project_status")
                                    let own_w = pst["workspaces"]["{{AGENT}}"]
                                    let peer_w = pst["workspaces"][peer]
                                    let pm_c = pst["mainline_commit"]
                                    let own_rep_j = host_call("duel_get_report", "{{AGENT}}")
                                    let peer_rep_j = host_call("duel_get_report", peer)
                                    let own_rep = own_rep_j["text"]
                                    let peer_rep = peer_rep_j["text"]
                                    log("{{AGENT}}: shared evaluator for pair with " + peer + "; evaluating both candidates statically (no tests/smoke)")
                                    let srep = shared_pair_eval(round, peer, own_w, peer_w, pm_c, own_rep, peer_rep, briefing)
                                    let sverdict = safe_verdict(host_call("str_token_after_last", srep, "PAIR_VERDICT="), srep, "", srep)
                                    let self_advice = extract_between(srep, "SELF_ADVICE_BEGIN", "SELF_ADVICE_END")
                                    if host_call("str_len", self_advice) == 0
                                        self_advice = clip(srep, 4000)
                                    end
                                    let peer_advice = extract_between(srep, "PEER_ADVICE_BEGIN", "PEER_ADVICE_END")
                                    if host_call("str_len", peer_advice) == 0
                                        peer_advice = self_advice
                                    end
                                    log("{{AGENT}}: shared pair verdict=" + sverdict)
                                    let preferred = "{{AGENT}}"
                                    let self_advice_out = self_advice
                                    let peer_advice_out = peer_advice
                                    if sverdict == "FULL_WIN"
                                        let fc_win = host_call("project_features_check", "{{AGENT}}", peer)
                                        if !fc_win["ok"]
                                            log("{{AGENT}}: pair FULL_WIN over " + peer + " would drop carried-forward features (" + clip(fc_win["missing"], 300) + "); downgrading to MIXED so they are merged")
                                            sverdict = "MIXED"
                                            preferred = host_call("duel_pair_preferred", "{{AGENT}}", peer)
                                            if host_call("str_len", preferred) == 0
                                                preferred = "{{AGENT}}"
                                            end
                                            log("{{AGENT}}: MIXED with peer " + peer + "; preferred=" + preferred)
                                        else
                                            let cp = host_call("workspace_copy", peer, "{{AGENT}}")
                                            log("{{AGENT}}: pair FULL_WIN over " + peer + "; peer workspace overwritten ok=" + cp["ok"])
                                            preferred = "{{AGENT}}"
                                            peer_advice_out = self_advice
                                        end
                                    else
                                        if sverdict == "FULL_LOSS"
                                            let fc_loss = host_call("project_features_check", peer, "{{AGENT}}")
                                            if !fc_loss["ok"]
                                                log("{{AGENT}}: pair FULL_LOSS to " + peer + " would drop carried-forward features (" + clip(fc_loss["missing"], 300) + "); downgrading to MIXED so they are merged")
                                                sverdict = "MIXED"
                                                preferred = host_call("duel_pair_preferred", "{{AGENT}}", peer)
                                                if host_call("str_len", preferred) == 0
                                                    preferred = "{{AGENT}}"
                                                end
                                                log("{{AGENT}}: MIXED with peer " + peer + "; preferred=" + preferred)
                                            else
                                                let cp = host_call("workspace_copy", "{{AGENT}}", peer)
                                                log("{{AGENT}}: pair FULL_LOSS to " + peer + "; own workspace overwritten ok=" + cp["ok"])
                                                preferred = peer
                                                self_advice_out = peer_advice
                                            end
                                        else
                                            preferred = host_call("duel_pair_preferred", "{{AGENT}}", peer)
                                            if host_call("str_len", preferred) == 0
                                                preferred = "{{AGENT}}"
                                            end
                                            log("{{AGENT}}: MIXED with peer " + peer + "; preferred=" + preferred)
                                        end
                                    end
                                    advice = self_advice_out
                                    let main_attempt = try_mainline_after_pair(round, preferred, peer, srep, briefing)
                                    let pub = host_call("duel_pair_publish", pair_id, "{{AGENT}}", peer_advice_out, srep)
                                    log("{{AGENT}}: published shared pair report to " + peer + " ok=" + pub["ok"])
                                    round = round + 1
                                end
                            else
                                advice = mainline_flow(round, "", advice, briefing)
                                round = round + 1
                            end
                        end
                    end
                end
            else
                if running == 1
                    round = round + 1
                end
            end
        end
    end
    host_call("duel_node_exited", "{{AGENT}}")
    log("{{AGENT}}: loop stopped")
    return "{{AGENT}} stopped"
end

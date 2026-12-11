// Assistant agent: on user input it dynamically builds three developer agents
// (one generated NL script each), assigns them to the three slots, runs two
// mutual-review/iteration rounds, and updates the mainline through the fixed
// duel_commit host interface. "__tick__" is the periodic/triggered check.

start(input)
    if input == "__tick__"
        return host_call("duel_tick")
    end

    if agent_has("dev1") == 0
        let src1 = host_call("duel_developer_source", "dev1")
        let src2 = host_call("duel_developer_source", "dev2")
        let src3 = host_call("duel_developer_source", "dev3")
        agent_create("dev1", src1, "s0")
        agent_create("dev2", src2, "s1")
        agent_create("dev3", src3, "s2")
    end

    let plan_slot = slot_acquire(10)
    let plan = slot_run(plan_slot, "PLAN:" + input)
    slot_release(plan_slot)
    let round = 0
    while round < 2
        let a = call_agent("dev1", plan + "|round=" + round)
        let b = call_agent("dev2", plan + "|round=" + round)
        let c = call_agent("dev3", plan + "|round=" + round)
        let da = host_call("duel_diff", "dev1")
        let db = host_call("duel_diff", "dev2")
        let dc = host_call("duel_diff", "dev3")
        let ra = call_agent("dev1", "REVIEW-B:" + db)
        let rb = call_agent("dev2", "REVIEW-C:" + dc)
        let rc = call_agent("dev3", "REVIEW-A:" + da)
        let judge_text = "JUDGE candidates A/B/C; answer A, B, or C\nA=" + a + "\nB=" + b + "\nC=" + c + "\nREVIEWS=" + ra + "|" + rb + "|" + rc
        let judge = slot_run("s0", judge_text)
        let best = host_call("duel_parse_choice", judge, a, b, c)
        host_call("duel_commit", best, round)
        round = round + 1
    end
    return host_call("duel_status")
end

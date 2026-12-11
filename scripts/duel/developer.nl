// Developer agent template. The assistant replaces {{AGENT}} when it
// dynamically creates each developer script.
start(task)
    context_create("work")
    context_switch("work")
    env_set("agent", "{{AGENT}}")
    env_set("task", task)
    let agent_id = env_get("agent")
    let s = slot_acquire(1)
    let out = slot_run(s, "AGENT=" + agent_id + " " + task)
    let review = slot_run(s, "AGENT=" + agent_id + " SELF-REVIEW:" + out)
    slot_release(s)
    context_switch("default")
    return out + "|" + review
end

// Default Say agent flow for turbo-agent.
//
// The native slot is the existing turbo-agent task executor (flow kernel +
// Agent loop + tools + TUI/plain observer). The script owns the agent/flow
// layer: copy it, add conditions/loops, or call other slots with slot_run().
//
// Host bindings available to this script:
//   agent_task(prompt)             -> run the preferred slot
//   slot_run(prompt)               -> run any free slot
//   slot_run(slot_id, prompt)      -> run a named slot
//   slot_list()                    -> array of slot ids
//   emit(type, payload)            -> publish a UI/audit event
//   log(text)                      -> publish a log event
//   cancelled()                    -> cancellation flag
// plus the built-in NLSay env_* context operations.

start(prompt)
    let result = agent_task(prompt)
    return result
end

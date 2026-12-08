#pragma once

// harness2 engine: recursive agent harnessing (propose-probe-compose with
// blind selection, experience reflection, and a cross-task library)

#include <map>
#include <string>

struct AgentConfig;
class Agent;

namespace h2 {

// rel path -> file content; an omitted path is inherited unchanged
using Tree = std::map<std::string, std::string>;

struct H2Options {
    int k = 1;                       // task-level recursion budget
    std::string mode = "parallel";    // "parallel" | "sequential"
    std::string domain = "default";   // experience-library group
    std::string task_id;              // defaults to a timestamp
};

// full harnessing loop for one task; returns the adopted rollout's answer
std::string run(Agent & agent, const std::string & task, const H2Options & opt);

// read the harness tree materialized at dir (editable surface only); empty when absent
Tree read_tree(const std::string & dir);

// read the project harness (.turbo-agent/harness at cwd), append its always-on
// components to sys_prompt, and redirect cfg.skills_dir when the tree carries
// skills; returns true when a harness tree exists
bool apply_project_harness(AgentConfig & cfg, std::string & sys_prompt);
bool apply_project_harness(AgentConfig & cfg, std::string & sys_prompt,
                           const std::string & workspace);

} // namespace h2

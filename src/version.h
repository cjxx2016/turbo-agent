#pragma once

#include <string>

// Release identity compiled into the executable. A VERSION file next to
// turbo-agent.exe overrides it at runtime so update tests can be repeated
// without rebuilding; delete that file to use the compiled value.
#ifndef TURBO_AGENT_VERSION
#define TURBO_AGENT_VERSION "6.0.3"
#endif

#define TURBO_AGENT_REPO "cjxx2016/turbo-agent"

namespace app {

// Compiled version unless a valid VERSION file sits next to the running exe.
std::string current_version();

} // namespace app

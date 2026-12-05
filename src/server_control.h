#pragma once

// Restart the packaged llama-server into a named operating mode.
// Modes and all tunable server parameters live in server/config/*.env.

#include <string>

namespace server_control {

// mode: fast | daily | redblue
bool switch_mode(const std::string & mode, int vision_override,
                 const std::string & host, int port, std::string & err);

const char * mode_label(const std::string & mode);
bool valid_mode(const std::string & mode);

} // namespace server_control

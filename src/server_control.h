#pragma once

// Restart the packaged llama-server into a named operating mode.
// Modes and all tunable server parameters live in server/config/*.env.

#include <string>

namespace server_control {

// mode: fast | daily | redblue | duel
bool switch_mode(const std::string & mode, int vision_override,
                 const std::string & host, int port, std::string & err);

// Stop the packaged llama-server on host:port (via server/stop-server.bat)
// and wait until the health endpoint is gone.
bool stop_server(const std::string & host, int port, std::string & err);

// Human-readable label for a mode ("fast" -> "fast").
const char * mode_label(const std::string & mode);
// True when mode is one of fast/daily/redblue.
bool valid_mode(const std::string & mode);

} // namespace server_control

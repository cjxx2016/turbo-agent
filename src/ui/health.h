#pragma once

// Lightweight background health probe for llama-server. Uses WinHTTP with
// short timeouts so the UI never blocks on a hung server.

#include <string>

namespace ui {

enum class ServerHealth {
    Unknown = 0,
    Down = 1,
    Loading = 2,
    Ready = 3,
};

ServerHealth probe_server(const std::string & host, int port, int timeout_ms = 900);

// True when any llama-server slot reports is_processing. Used to suppress the
// "no first token" hint while a long prompt is still being prefilled.
bool probe_slot_busy(const std::string & host, int port, int timeout_ms = 900);

} // namespace ui

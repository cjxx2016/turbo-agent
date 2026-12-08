#pragma once

#include <string>

namespace app {

// Spawn update.ps1 next to the running executable. The script waits for this
// process to exit before replacing files, so the caller must exit successfully
// when this returns true.
bool spawn_self_update(std::string & err);

} // namespace app

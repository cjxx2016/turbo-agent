#pragma once

// Screen/window capture for vision models. The PNG is written to a temporary
// file only long enough to base64-encode it, then deleted immediately.

#include "image.h"

#include <string>

namespace screenshot {

bool capture(const std::string & target, image::Attachment & out, std::string & err);
std::string list_windows();

} // namespace screenshot

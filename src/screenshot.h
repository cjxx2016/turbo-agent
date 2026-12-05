#pragma once

// Screen/window capture for vision models. The PNG is written to a temporary
// file only long enough to base64-encode it, then deleted immediately.

#include "image.h"

#include <string>

namespace screenshot {

// Capture the full screen or a window title (empty = full screen) as PNG;
// the temporary file is deleted immediately after encoding.
bool capture(const std::string & target, image::Attachment & out, std::string & err);
// Visible top-level windows as "title | title" lines for screenshot targeting.
std::string list_windows();

} // namespace screenshot

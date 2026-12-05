#pragma once

// Local image attachment for vision-capable llama-server models.
// The current text-only model rejects attachments at attach time; the plumbing
// is ready for an mmproj/vision model without changing the agent loop.

#include <string>

namespace image {

struct Attachment {
    std::string path;
    std::string mime;   // image/png, image/jpeg, image/webp, image/gif
    std::string base64; // raw base64 payload, no data: prefix
    size_t bytes = 0;

    std::string data_url() const {
        return "data:" + mime + ";base64," + base64;
    }
};

bool load(const std::string & path, Attachment & out, std::string & err);
bool load_url(const std::string & url, Attachment & out, std::string & err);

} // namespace image

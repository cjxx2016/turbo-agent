#include "image.h"
#include "http.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace image {
namespace {

std::string lower_copy(std::string s) {
    for (char & c : s) {
        c = (char) std::tolower((unsigned char) c);
    }
    return s;
}

std::string base64_encode(const std::string & in) {
    static const char * table =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    while (i + 3 <= in.size()) {
        const unsigned v = ((unsigned char) in[i] << 16) |
                           ((unsigned char) in[i + 1] << 8) |
                           (unsigned char) in[i + 2];
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += table[(v >> 6) & 63];
        out += table[v & 63];
        i += 3;
    }
    const size_t left = in.size() - i;
    if (left == 1) {
        const unsigned v = (unsigned char) in[i] << 16;
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += "==";
    } else if (left == 2) {
        const unsigned v = ((unsigned char) in[i] << 16) |
                           ((unsigned char) in[i + 1] << 8);
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += table[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

std::string mime_from_extension(const std::string & ext_in) {
    const std::string ext = lower_copy(ext_in);
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".webp") return "image/webp";
    if (ext == ".gif") return "image/gif";
    return {};
}

std::string mime_from_magic(const std::string & data) {
    if (data.size() >= 8 &&
        (unsigned char) data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') {
        return "image/png";
    }
    if (data.size() >= 3 && (unsigned char) data[0] == 0xff &&
        (unsigned char) data[1] == 0xd8 && (unsigned char) data[2] == 0xff) {
        return "image/jpeg";
    }
    if (data.size() >= 6 && data.compare(0, 6, "GIF87a") == 0) return "image/gif";
    if (data.size() >= 6 && data.compare(0, 6, "GIF89a") == 0) return "image/gif";
    if (data.size() >= 12 && data.compare(0, 4, "RIFF") == 0 &&
        data.compare(8, 4, "WEBP") == 0) {
        return "image/webp";
    }
    return {};
}

bool finish(const std::string & data, const std::string & mime,
            const std::string & label, Attachment & out, std::string & err) {
    if (data.empty()) {
        err = "empty image: " + label;
        return false;
    }
    if (data.size() > 8 * 1024 * 1024) {
        err = "image too large (max 8 MB): " + label;
        return false;
    }
    if (mime.empty()) {
        err = "unsupported image type (png/jpg/jpeg/webp/gif): " + label;
        return false;
    }
    out.path = label;
    out.mime = mime;
    out.bytes = data.size();
    out.base64 = base64_encode(data);
    return true;
}

} // namespace

bool load(const std::string & path, Attachment & out, std::string & err) {
    err.clear();
    if (path.empty()) {
        err = "empty image path";
        return false;
    }
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in) {
        err = "cannot open image: " + path;
        return false;
    }
    std::string data((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    std::string mime = mime_from_extension(std::filesystem::u8path(path).extension().u8string());
    if (mime.empty()) {
        mime = mime_from_magic(data);
    }
    return finish(data, mime, path, out, err);
}

bool load_url(const std::string & url, Attachment & out, std::string & err) {
    err.clear();
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
        err = "view_image URL must be http(s)://";
        return false;
    }
    HttpResponse res = http_get_url(url, 8 * 1024 * 1024 + 1);
    if (!res.error.empty()) {
        err = "image download failed: " + res.error;
        return false;
    }
    if (res.status < 200 || res.status >= 300) {
        err = "image download HTTP " + std::to_string(res.status);
        return false;
    }
    std::string mime;
    size_t q = url.find_first_of("?#");
    std::string clean = url.substr(0, q == std::string::npos ? url.size() : q);
    size_t slash = clean.find_last_of('/');
    if (slash != std::string::npos) {
        size_t dot = clean.find_last_of('.');
        if (dot != std::string::npos && dot > slash) {
            mime = mime_from_extension(clean.substr(dot));
        }
    }
    if (mime.empty()) {
        mime = mime_from_magic(res.body);
    }
    return finish(res.body, mime, url, out, err);
}

} // namespace image

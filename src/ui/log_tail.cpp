#include "log_tail.h"

#include "text.h"

#include <filesystem>
#include <fstream>
#include <vector>

namespace ui {

std::string tail_file(const std::string & path, int max_lines) {
    if (max_lines <= 0) {
        max_lines = 40;
    }
    if (max_lines > 500) {
        max_lines = 500;
    }
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in) {
        return "（日志文件不存在：" + path + "）";
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size <= 0) {
        return "（日志文件为空：" + path + "）";
    }
    const std::streamoff window = 128 * 1024;
    const std::streamoff start = size > window ? size - window : 0;
    in.seekg(start, std::ios::beg);
    std::string data((size_t) (size - start), '\0');
    in.read(&data[0], (std::streamsize) data.size());
    data.resize((size_t) in.gcount());

    if (start > 0) {
        const size_t nl = data.find('\n');
        if (nl == std::string::npos) {
            return "（日志尾部没有完整行）";
        }
        data.erase(0, nl + 1);
    }

    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= data.size()) {
        size_t nl = data.find('\n', pos);
        if (nl == std::string::npos) {
            nl = data.size();
        }
        std::string line = data.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty()) {
            lines.push_back(sanitize_utf8(strip_ansi(line)));
        }
        if (nl == data.size()) {
            break;
        }
        pos = nl + 1;
    }
    if (lines.empty()) {
        return "（日志文件为空：" + path + "）";
    }
    if ((int) lines.size() > max_lines) {
        lines.erase(lines.begin(), lines.end() - max_lines);
    }
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i) {
            out += '\n';
        }
        out += lines[i];
    }
    return out;
}

} // namespace ui

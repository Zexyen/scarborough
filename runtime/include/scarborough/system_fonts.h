#pragma once

// Finds installed fonts by file name (Linux). Distros keep the same files in different
// folders (Arch fonts/liberation, Debian fonts/truetype/liberation, Fedora
// fonts/liberation-serif-fonts, ...), so the font folders are searched instead of fixed paths.

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <system_error>
#include <vector>

namespace scarborough {

// Every .ttf/.otf under the given folders, sorted so the pick is the same on every run.
inline std::vector<std::filesystem::path> list_font_files(const std::vector<std::filesystem::path>& dirs) {
    namespace fs = std::filesystem;
    std::vector<fs::path> out;
    for (const fs::path& dir : dirs) {
        std::error_code ec;
        const auto opts = fs::directory_options::follow_directory_symlink |
                          fs::directory_options::skip_permission_denied;
        for (fs::recursive_directory_iterator it(dir, opts, ec), end; !ec && it != end; it.increment(ec)) {
            if (it.depth() >= 6) it.disable_recursion_pending(); // a symlink loop must not hang startup
            const fs::path ext = it->path().extension();
            if (ext == ".ttf" || ext == ".otf") out.push_back(it->path());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

// Full paths of the installed fonts among `names` (file names, best first), in that order.
inline std::vector<std::string> find_system_fonts(std::initializer_list<const char*> names) {
    namespace fs = std::filesystem;
    static const std::vector<fs::path> files = [] {
        std::vector<fs::path> dirs = {"/usr/share/fonts", "/usr/local/share/fonts"};
        if (const char* home = std::getenv("HOME"); home && *home) {
            dirs.push_back(fs::path(home) / ".local/share/fonts");
            dirs.push_back(fs::path(home) / ".fonts");
        }
        return list_font_files(dirs);
    }();

    std::vector<std::string> found;
    for (const char* name : names) {
        for (const fs::path& f : files) {
            if (f.filename() == name) {
                found.push_back(f.string());
                break;
            }
        }
    }
    return found;
}

} // namespace scarborough

#pragma once

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace scarborough {

inline std::filesystem::path platform_config_dir() {
    std::filesystem::path dir;
#ifdef _WIN32
    if (const char* appdata = std::getenv("APPDATA"); appdata && appdata[0]) {
        dir = std::filesystem::path(appdata) / "scarborough";
    } else if (const char* up = std::getenv("USERPROFILE"); up && up[0]) {
        dir = std::filesystem::path(up) / "AppData" / "Roaming" / "scarborough";
    } else {
        dir = std::filesystem::temp_directory_path() / "scarborough";
    }
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && xdg[0]) {
        dir = std::filesystem::path(xdg) / "scarborough";
    } else if (const char* home = std::getenv("HOME"); home && home[0]) {
        dir = std::filesystem::path(home) / ".config" / "scarborough";
    } else {
        dir = "/tmp/scarborough_config";
    }
#endif
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

inline std::filesystem::path platform_data_dir() {
    std::filesystem::path dir;
#ifdef _WIN32
    if (const char* local = std::getenv("LOCALAPPDATA"); local && local[0]) {
        dir = std::filesystem::path(local) / "scarborough";
    } else if (const char* up = std::getenv("USERPROFILE"); up && up[0]) {
        dir = std::filesystem::path(up) / "AppData" / "Local" / "scarborough";
    } else {
        dir = std::filesystem::temp_directory_path() / "scarborough_data";
    }
#else
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0]) {
        dir = std::filesystem::path(xdg) / "scarborough";
    } else if (const char* home = std::getenv("HOME"); home && home[0]) {
        dir = std::filesystem::path(home) / ".local" / "share" / "scarborough";
    } else {
        dir = "/tmp/scarborough_data";
    }
#endif
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

inline std::filesystem::path platform_cache_dir() {
    std::filesystem::path dir;
#ifdef _WIN32
    dir = platform_data_dir() / "cache";
#else
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && xdg[0]) {
        dir = std::filesystem::path(xdg) / "scarborough";
    } else if (const char* home = std::getenv("HOME"); home && home[0]) {
        dir = std::filesystem::path(home) / ".cache" / "scarborough";
    } else {
        dir = "/tmp/scarborough_cache";
    }
#endif
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

#ifdef _WIN32
inline std::string platform_win_reg_string(HKEY root, const char* subkey, const char* value_name) {
    HKEY hk = nullptr;
    if (RegOpenKeyExA(root, subkey, 0, KEY_READ, &hk) != ERROR_SUCCESS) return {};
    char buf[1024]{};
    DWORD sz = sizeof(buf) - 1;
    DWORD type = 0;
    std::string out;
    if (RegQueryValueExA(hk, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        out.assign(buf);
    }
    RegCloseKey(hk);
    return out;
}
#endif

inline std::string platform_default_game_dir() {
    namespace fs = std::filesystem;
    std::error_code ec;

    // 1. Check saved game_dir from launcher.ini if present
    {
        std::ifstream f(platform_config_dir() / "launcher.ini");
        std::string line;
        while (std::getline(f, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (line.rfind("game_dir=", 0) == 0) {
                std::string saved = line.substr(9);
                if (!saved.empty() && fs::exists(fs::path(saved) / "Bayonetta.exe", ec)) {
                    return saved;
                }
            }
        }
    }

    std::vector<fs::path> steam_roots;
#ifdef _WIN32
    for (const auto& reg_p : {
            platform_win_reg_string(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath"),
            platform_win_reg_string(HKEY_LOCAL_MACHINE, "SOFTWARE\\WOW6432Node\\Valve\\Steam", "InstallPath"),
            platform_win_reg_string(HKEY_LOCAL_MACHINE, "SOFTWARE\\Valve\\Steam", "InstallPath") }) {
        if (!reg_p.empty()) steam_roots.emplace_back(reg_p);
    }
    steam_roots.emplace_back("C:\\Program Files (x86)\\Steam");
    steam_roots.emplace_back("C:\\Program Files\\Steam");
#else
    if (const char* home = std::getenv("HOME"); home && home[0]) {
        fs::path h(home);
        steam_roots.push_back(h / ".local/share/Steam");
        steam_roots.push_back(h / ".steam/steam");
        steam_roots.push_back(h / ".var/app/com.valvesoftware.Steam/.local/share/Steam");
    }
#endif

    std::vector<fs::path> candidates;
    for (const auto& sr : steam_roots) {
        candidates.push_back(sr / "steamapps" / "common" / "Bayonetta");
        std::ifstream vdf(sr / "steamapps" / "libraryfolders.vdf");
        std::string line;
        while (std::getline(vdf, line)) {
            auto p = line.find("\"path\"");
            if (p == std::string::npos) continue;
            auto q1 = line.find('"', p + 6);
            auto q2 = (q1 != std::string::npos) ? line.find('"', q1 + 1) : std::string::npos;
            if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1) {
                std::string lib = line.substr(q1 + 1, q2 - q1 - 1);
                // Unescape double backslashes in Steam VDF on Windows
                std::string clean;
                for (size_t i = 0; i < lib.size(); ++i) {
                    if (lib[i] == '\\' && i + 1 < lib.size() && lib[i + 1] == '\\') {
                        clean.push_back('\\');
                        ++i;
                    } else {
                        clean.push_back(lib[i]);
                    }
                }
                candidates.push_back(fs::path(clean) / "steamapps" / "common" / "Bayonetta");
            }
        }
    }

    for (const auto& c : candidates) {
        if (fs::exists(c / "Bayonetta.exe", ec)) return c.string();
    }
    return candidates.empty() ? std::string(".") : candidates[0].string();
}

// Convert a host path to the Windows-style path expected by the 32-bit guest
inline std::string platform_to_guest_win_path(const std::string& host_path) {
#ifdef _WIN32
    std::string p = host_path;
    for (char& c : p) if (c == '/') c = '\\';
    return p;
#else
    std::string p = "Z:" + host_path;
    for (char& c : p) if (c == '/') c = '\\';
    return p;
#endif
}

// Case-insensitive glob matching supporting '*' and '?' (replaces POSIX fnmatch)
inline bool platform_wildcard_match(const char* pattern, const char* text) {
    const char* p = pattern;
    const char* t = text;
    const char* star_p = nullptr;
    const char* star_t = nullptr;
    while (*t) {
        if (*p == '*') {
            star_p = p++;
            star_t = t;
        } else if (*p == '?' ||
                   std::tolower(static_cast<unsigned char>(*p)) ==
                   std::tolower(static_cast<unsigned char>(*t))) {
            ++p;
            ++t;
        } else if (star_p) {
            p = star_p + 1;
            t = ++star_t;
        } else {
            return false;
        }
    }
    while (*p == '*') ++p;
    return *p == '\0';
}

} // namespace scarborough

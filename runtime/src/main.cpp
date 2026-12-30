#include "scarborough/runtime.h"
#include "scarborough/memory.h"
#include "scarborough/dispatch.h"
#include "scarborough/mods.h"
#include "scarborough/platform.h"

#include <SDL3/SDL.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef SCARBOROUGH_GAME_DLL
namespace scarborough { bool load_game_dll(); } // game_host_win.cpp
#endif

#ifndef SCARBOROUGH_VERSION
#define SCARBOROUGH_VERSION "dev"
#endif

// The game's output goes to scarborough.log in the Scarborough folder (beside build/ and scarborough-build.log), as in
// the sibling recomps: the launcher starts the game with no terminal, and the log is what a bug report needs. Output the
// caller already captures (a pipe or a file: `> log.txt`, CI, test harnesses) stays where it goes: with stderr captured
// nothing changes, and stdout captured on its own stays where it is.
static void log_to_file() {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path dir;
#ifdef _WIN32
    auto captured = [](DWORD std_handle) {
        const DWORD type = GetFileType(GetStdHandle(std_handle));
        return type == FILE_TYPE_PIPE || type == FILE_TYPE_DISK;
    };
    if (captured(STD_ERROR_HANDLE)) return;
    const bool keep_out = captured(STD_OUTPUT_HANDLE);
    wchar_t exe[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(sizeof(exe) / sizeof(exe[0])));
    if (n > 0 && n < sizeof(exe) / sizeof(exe[0])) dir = fs::path(std::wstring(exe, n)).parent_path();
#else
    auto captured = [](int fd) {
        struct stat st{};
        return fstat(fd, &st) == 0 && (S_ISFIFO(st.st_mode) || S_ISREG(st.st_mode));
    };
    if (captured(2)) return;
    const bool keep_out = captured(1);
    dir = fs::read_symlink("/proc/self/exe", ec).parent_path();
#endif
    // build/scarborough, or build/Release/scarborough.exe from a Visual Studio build
    if (dir.filename() != "build" && dir.parent_path().filename() == "build") dir = dir.parent_path();
    if (dir.filename() == "build") dir = dir.parent_path();

    // a folder the player cannot write to (Program Files, a read-only mount): the settings folder instead
    const fs::path fallback = scarborough::platform_config_dir() / "scarborough.log";
    fs::path path = dir.empty() ? fallback : dir / "scarborough.log";
#ifdef _WIN32
    auto create = [](const fs::path& p) { std::FILE* f = _wfopen(p.c_str(), L"w"); if (f) std::fclose(f); return f != nullptr; };
    if (!create(path)) {
        fs::create_directories(fallback.parent_path(), ec);
        if (!create(path = fallback)) return;
    }
    std::fprintf(stderr, "[scarborough] Output goes to %ls\n", path.c_str());
    std::fflush(nullptr);
    if (!_wfreopen(path.c_str(), L"a", stderr)) return;
    // SetStdHandle: for what writes to the handles and not the C streams
    SetStdHandle(STD_ERROR_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stderr))));
    if (!keep_out && _wfreopen(path.c_str(), L"a", stdout)) {
        // one file object for both, with one offset: a raw write to either handle would otherwise land at its own stale
        // offset and write over the other stream's lines ("a" is only the CRT seeking to the end before its own writes)
        _dup2(_fileno(stderr), _fileno(stdout));
        SetStdHandle(STD_OUTPUT_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdout))));
    }
#else
    auto create = [](const fs::path& p) { return open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); };
    int fd = create(path);
    if (fd < 0) {
        fs::create_directories(fallback.parent_path(), ec);
        if ((fd = create(path = fallback)) < 0) return;
    }
    std::fprintf(stderr, "[scarborough] Output goes to %s\n", path.c_str());
    std::fflush(nullptr);
    if (!keep_out) dup2(fd, 1);
    dup2(fd, 2);
    close(fd);
#endif
    // the last lines before a crash must reach the file
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    if (!keep_out) std::setvbuf(stdout, nullptr, _IONBF, 0);
}

// Started without the launcher, a player never sees that there's an update (#150). So the launcher is asked first, and it
// opens in place of the game when there is one. False means play: no launcher here, no update, or the check failed.
static bool opened_launcher_for_update() {
    namespace fs = std::filesystem;
#ifdef _WIN32
    wchar_t exe[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(sizeof(exe) / sizeof(exe[0])));
    if (n == 0 || n >= sizeof(exe) / sizeof(exe[0])) return false;
    // a release has it one folder up from build/scarborough.exe
    const fs::path launcher = fs::path(std::wstring(exe, n)).parent_path().parent_path() / "scarborough-launcher.exe";
    auto start = [&](const wchar_t* args, PROCESS_INFORMATION& pi) {
        std::wstring cmd = L"\"" + launcher.wstring() + L"\"" + args;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        if (!CreateProcessW(launcher.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return false;
        CloseHandle(pi.hThread);
        return true;
    };
    PROCESS_INFORMATION pi{};
    if (!start(L" --check-update", pi)) return false;
    DWORD code = 0;
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    if (code != 10 || !start(L"", pi)) return false;
    CloseHandle(pi.hProcess);
    return true;
#else
    std::error_code ec;
    const std::string launcher = (fs::read_symlink("/proc/self/exe", ec).parent_path() / "scarborough-launcher").string();
    const pid_t pid = fork();
    if (pid == 0) {
        execl(launcher.c_str(), launcher.c_str(), "--check-update", nullptr);
        _exit(127);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 10) return false;
    execl(launcher.c_str(), launcher.c_str(), nullptr);
    return false;
#endif
}

int main(int argc, char** argv) {
    using namespace scarborough;
    // Only a start with no options, like a shortcut. The launcher always passes --game-dir, so it never comes back here.
    if (argc == 1 && opened_launcher_for_update()) return 0;
    log_to_file();

    auto& cfg = get_config_mut();
    bool crash_test = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--game-dir") == 0 && i + 1 < argc) {
            cfg.game_dir = argv[++i];
        } else if (std::strcmp(argv[i], "--trace-api") == 0) {
            cfg.trace_api = true;
        } else if (std::strcmp(argv[i], "--headless") == 0) {
            cfg.headless = true;
        } else if (std::strcmp(argv[i], "--crash-test") == 0) {
            crash_test = true;
        } else if (std::strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            cfg.width = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            cfg.height = std::atoi(argv[++i]);
        }
    }
    cfg.exe_path = (std::filesystem::path(cfg.game_dir) / "Bayonetta.exe").string();

    std::fprintf(stderr, "========================================================\n");
#ifdef _WIN32
    std::fprintf(stderr, "  SCARBOROUGH " SCARBOROUGH_VERSION " — Bayonetta 1 PC Native Windows Recompile\n");
#else
    std::fprintf(stderr, "  SCARBOROUGH " SCARBOROUGH_VERSION " — Bayonetta 1 PC Native Linux Recompile\n");
#endif
    std::fprintf(stderr, "  Game Dir: %s\n", cfg.game_dir.c_str());
    std::fprintf(stderr, "========================================================\n");

    install_crash_handler();

    if (!cfg.headless) {
        // Wayland with desktop scaling: size windows and report display modes in real pixels like a D3D9 game
        // expects, so the mode list is not cut at the scaled desktop size (#66).
        SDL_SetHint(SDL_HINT_VIDEO_WAYLAND_SCALE_TO_DISPLAY, "1");
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
            std::fprintf(stderr, "[scarborough] SDL_Init warning: %s (continuing)\n", SDL_GetError());
        }
    }

#ifdef SCARBOROUGH_GAME_DLL
    if (!load_game_dll()) return 1;
#endif

    if (crash_test) {
        // for CI: fault inside the stand-in lifted code (game_stub.cpp) to check what the crash report says
        register_all_guest_functions();
        CpuCtx test_ctx{};
        set_current_ctx(&test_ctx);
        dispatch_call(&test_ctx, 0x00401000u);
        return 1;
    }

    auto& mem = get_memory();
    if (!mem.init()) {
        std::fprintf(stderr, "[scarborough] Failed to initialize 4GiB guest memory arena\n");
        return 1;
    }
    if (!mem.load_pe(cfg.exe_path)) {
        std::fprintf(stderr, "[scarborough] Failed to load %s\n", cfg.exe_path.c_str());
        return 1;
    }

    register_all_guest_functions();
    register_iat_shims();
    mods_init(mem.base);

    // Set up main thread CPU context & guest stack/TEB
    auto region = mem.alloc_thread_region(8u * 1024u * 1024u);
    CpuCtx ctx{};
    ctx.mem       = mem.base;
    ctx.esp       = region.stack_base;
    ctx.ebp       = region.stack_base;
    ctx.fs_base   = region.teb_va;
    ctx.thread_id = region.tid;
    ctx.eip       = mem.entry_point;
    set_current_ctx(&ctx);

    std::fprintf(stderr, "[scarborough] Entering guest CRT entry point 0x%08x (ESP=0x%08x, TEB=0x%08x)...\n",
                 mem.entry_point, ctx.esp, ctx.fs_base);

    push32(&ctx, GUEST_SENTINEL_RET);
    dispatch_call(&ctx, mem.entry_point);

    std::fprintf(stderr, "[scarborough] Guest entry returned cleanly (EAX=0x%08x)\n", ctx.eax);

    if (!cfg.headless) {
        SDL_Quit();
    }
    mem.shutdown();
    return static_cast<int>(ctx.eax);
}

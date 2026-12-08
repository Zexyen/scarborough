#include "scarborough/runtime.h"
#include "scarborough/memory.h"
#include "scarborough/dispatch.h"
#include "scarborough/mods.h"

#include <SDL3/SDL.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

#ifdef SCARBOROUGH_GAME_DLL
namespace scarborough { bool load_game_dll(); } // game_host_win.cpp
#endif

int main(int argc, char** argv) {
    using namespace scarborough;

    auto& cfg = get_config_mut();
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--game-dir") == 0 && i + 1 < argc) {
            cfg.game_dir = argv[++i];
        } else if (std::strcmp(argv[i], "--trace-api") == 0) {
            cfg.trace_api = true;
        } else if (std::strcmp(argv[i], "--headless") == 0) {
            cfg.headless = true;
        } else if (std::strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            cfg.width = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            cfg.height = std::atoi(argv[++i]);
        }
    }
    cfg.exe_path = (std::filesystem::path(cfg.game_dir) / "Bayonetta.exe").string();

    std::fprintf(stderr, "========================================================\n");
#ifdef _WIN32
    std::fprintf(stderr, "  SCARBOROUGH — Bayonetta 1 PC Native Windows Recompile\n");
#else
    std::fprintf(stderr, "  SCARBOROUGH — Bayonetta 1 PC Native Linux Recompile\n");
#endif
    std::fprintf(stderr, "  Game Dir: %s\n", cfg.game_dir.c_str());
    std::fprintf(stderr, "========================================================\n");

    install_crash_handler();

    if (!cfg.headless) {
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
            std::fprintf(stderr, "[scarborough] SDL_Init warning: %s (continuing)\n", SDL_GetError());
        }
    }

#ifdef SCARBOROUGH_GAME_DLL
    if (!load_game_dll()) return 1;
#endif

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

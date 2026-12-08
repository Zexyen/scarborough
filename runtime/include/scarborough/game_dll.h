#pragma once

// Windows release: the lifted game is build/game.dll beside build/scarborough.exe. A DLL cannot import from the program
// that loads it, so the runtime hands game.dll the three functions the lifted code calls, and takes from it the two the
// runtime calls, once at start-up (runtime/src/game_host_win.cpp and runtime/src/game_dll.cpp). Linux links game.so
// against the program instead and needs none of this.

#include <cstddef>
#include <cstdint>
#include "scarborough/dispatch.h"
#include "scarborough/iat.h"

namespace scarborough {

// the runtime's functions, for game.dll
struct GameHost {
    void (*dispatch_call)(CpuCtx* __restrict ctx, uint32_t target_va);
    void (*dispatch_tail)(CpuCtx* __restrict ctx, uint32_t target_va);
    void (*register_guest_function)(uint32_t va, GuestFunc fn);
};

// game.dll's functions, for the runtime
struct GameExports {
    void (*register_all_guest_functions)();
    const IatSlotInfo* (*get_iat_slots)(size_t* out_count);
};

} // namespace scarborough

// what game.dll exports: copies `host` and fills `out`
#define SCARBOROUGH_GAME_BIND "scarborough_game_bind"
using ScarboroughGameBind = void (*)(const scarborough::GameHost* host, scarborough::GameExports* out);

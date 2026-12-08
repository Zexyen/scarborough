// Linked into build/game.dll with the lifted code (scarborough-recomp compile, on Windows; it carries this file in its
// own binary, since a release folder has no runtime/src). The lifted code calls the runtime through these three, which
// forward to the pointers scarborough.exe hands over (scarborough/game_dll.h).
#include "scarborough/game_dll.h"

namespace scarborough {

static GameHost g_host;

void dispatch_call(CpuCtx* __restrict ctx, uint32_t target_va) { g_host.dispatch_call(ctx, target_va); }
void dispatch_tail(CpuCtx* __restrict ctx, uint32_t target_va) { g_host.dispatch_tail(ctx, target_va); }
void register_guest_function(uint32_t va, GuestFunc fn) { g_host.register_guest_function(va, fn); }

} // namespace scarborough

extern "C" __declspec(dllexport) void scarborough_game_bind(const scarborough::GameHost* host, scarborough::GameExports* out) {
    scarborough::g_host = *host;
    out->register_all_guest_functions = &scarborough::register_all_guest_functions;
    out->get_iat_slots = &scarborough::get_iat_slots;
}

// game.dll is linked without the C runtime (-nostdlib), so this is its entry point. The lifted code has no constructors
// and no thread-local data, so there is nothing to set up.
extern "C" int __stdcall DllMainCRTStartup(void* module, unsigned long reason, void* reserved) {
    (void)module; (void)reason; (void)reserved;
    return 1;
}

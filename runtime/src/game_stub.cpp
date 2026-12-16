// Stand-in for the lifted game code (generated/func_table.cpp and iat_table.cpp). The release workflow compiles it into
// a game.so the same way a player's PC compiles the real one, to link the prebuilt runtime against it. Not shipped.
#include "scarborough/cpu.h"
#include "scarborough/dispatch.h"
#include "scarborough/iat.h"

namespace scarborough {

// A lifted call chain that faults, for `scarborough --crash-test`: CI checks that the crash report names both functions.
static void sub_00401010(CpuCtx* ctx) { wr32(ctx->mem, 0, 1); } // ctx->mem is null in that test
static void sub_00401000(CpuCtx* ctx) { dispatch_call(ctx, 0x00401010u); ctx->eax = 1; }

void register_all_guest_functions() {
    register_guest_function(0x00401000u, &sub_00401000);
    register_guest_function(0x00401010u, &sub_00401010);
}

// The lock-prefixed statements exactly as the lifter writes them (lifter.rs: Xchg, Add, Inc/Dec), so that every compiler
// CI builds this file with compiles them. MSVC did not (issue 13), and CI has no lifted game code to find that out with.
[[maybe_unused]] static void lifted_lock_forms(uint8_t* mem) {
    { uint8_t _v = (uint8_t)(1); uint8_t _old = __atomic_exchange_n((uint8_t*)(mem + 1), _v, __ATOMIC_SEQ_CST); (void)_old; }
    { uint32_t _v = (uint32_t)(1); uint32_t _old = __atomic_exchange_n((uint32_t*)(mem + 1), _v, __ATOMIC_SEQ_CST); (void)_old; }
    { uint16_t _s = (uint16_t)(1); uint16_t _old = __atomic_fetch_add((uint16_t*)(mem + 1), _s, __ATOMIC_SEQ_CST); (void)_old; }
    { uint32_t _old = __atomic_fetch_add((uint32_t*)(mem + 1), (uint32_t)(-1), __ATOMIC_SEQ_CST); (void)_old; }
}

const IatSlotInfo* get_iat_slots(size_t* out_count) {
    if (out_count) *out_count = 0;
    return nullptr;
}

} // namespace scarborough

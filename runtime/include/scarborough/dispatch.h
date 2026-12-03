#pragma once

#include <cstdint>
#include "scarborough/cpu.h"

namespace scarborough {

using GuestFunc = void (*)(CpuCtx* __restrict ctx);
using HostFunc  = void (*)(CpuCtx* __restrict ctx);

// Synthetic guest address ranges for native host shims & COM vtables
constexpr uint32_t HOST_BRIDGE_BASE  = 0xF0000000u;
constexpr uint32_t HOST_IAT_BASE     = 0xF0000000u; // IAT imports
constexpr uint32_t HOST_COM_BASE     = 0xF1000000u; // COM interface methods
constexpr uint32_t HOST_DYNAMIC_BASE = 0xF2000000u; // GetProcAddress / dynamic thunks
constexpr uint32_t GUEST_SENTINEL_RET = 0xFFFF0000u;

// Register all lifted guest functions (defined in generated/func_table.cpp)
void register_all_guest_functions();

// Register a single guest function VA -> C++ function pointer
void register_guest_function(uint32_t va, GuestFunc fn);

// Override/hook a guest function VA (returns previous handler if any)
GuestFunc register_guest_hook(uint32_t va, GuestFunc hook_fn);

// Lookup guest function
GuestFunc lookup_guest_function(uint32_t va);

// Allocate a synthetic host address (>= 0xF0000000) bound to a native handler
uint32_t register_host_thunk(const char* name, HostFunc fn);
uint32_t register_host_thunk_at(uint32_t synthetic_va, const char* name, HostFunc fn);
const char* lookup_host_thunk_name(uint32_t synthetic_va);

// Unified dispatch:
// - dispatch_call: caller already pushed return address onto guest stack
// - dispatch_tail: tail-jump (return address from outer caller is already on stack)
void dispatch_call(CpuCtx* __restrict ctx, uint32_t target_va);
void dispatch_tail(CpuCtx* __restrict ctx, uint32_t target_va);

// Host -> Guest callback invocation helpers (preserve caller-saved/stack cleanly)
uint32_t guest_call_stdcall(CpuCtx* ctx, uint32_t func_va, const uint32_t* args, uint32_t num_args);
uint32_t guest_call_cdecl(CpuCtx* ctx, uint32_t func_va, const uint32_t* args, uint32_t num_args);
uint32_t guest_call_thiscall(CpuCtx* ctx, uint32_t func_va, uint32_t this_ptr, const uint32_t* args, uint32_t num_args);

// Argument readers for Win32 stdcall / cdecl host shims
// On entry to a host shim, [esp+0] is the guest return address, [esp+4] is arg0, [esp+8] is arg1, ...
static inline uint32_t arg32(const CpuCtx* ctx, uint32_t idx) {
    return rd32(ctx->mem, ctx->esp + 4u + idx * 4u);
}
static inline int32_t argi32(const CpuCtx* ctx, uint32_t idx) {
    return static_cast<int32_t>(arg32(ctx, idx));
}
static inline uint64_t arg64(const CpuCtx* ctx, uint32_t idx) {
    return rd64(ctx->mem, ctx->esp + 4u + idx * 4u);
}
static inline float argf32(const CpuCtx* ctx, uint32_t idx) {
    return rdf32(ctx->mem, ctx->esp + 4u + idx * 4u);
}
static inline double argf64(const CpuCtx* ctx, uint32_t idx) {
    return rdf64(ctx->mem, ctx->esp + 4u + idx * 4u);
}
static inline char* arg_cstr(CpuCtx* ctx, uint32_t idx) {
    uint32_t p = arg32(ctx, idx);
    return p ? reinterpret_cast<char*>(ctx->mem + p) : nullptr;
}
static inline uint16_t* arg_wstr(CpuCtx* ctx, uint32_t idx) {
    uint32_t p = arg32(ctx, idx);
    return p ? reinterpret_cast<uint16_t*>(ctx->mem + p) : nullptr;
}
static inline void* arg_ptr(CpuCtx* ctx, uint32_t idx) {
    uint32_t p = arg32(ctx, idx);
    return p ? static_cast<void*>(ctx->mem + p) : nullptr;
}

// Return helpers for host shims (pop return address + stdcall stack cleanup)
static inline void ret_stdcall(CpuCtx* ctx, uint32_t arg_bytes, uint32_t retval) {
    ctx->eax = retval;
    ctx->esp += 4u + arg_bytes;
}
static inline void ret_stdcall64(CpuCtx* ctx, uint32_t arg_bytes, uint64_t retval) {
    ctx->eax = static_cast<uint32_t>(retval & 0xFFFFFFFFu);
    ctx->edx = static_cast<uint32_t>(retval >> 32);
    ctx->esp += 4u + arg_bytes;
}
static inline void ret_cdecl(CpuCtx* ctx, uint32_t retval) {
    ctx->eax = retval;
    ctx->esp += 4u;
}
static inline void ret_cdecl64(CpuCtx* ctx, uint64_t retval) {
    ctx->eax = static_cast<uint32_t>(retval & 0xFFFFFFFFu);
    ctx->edx = static_cast<uint32_t>(retval >> 32);
    ctx->esp += 4u;
}
static inline void ret_cdecl_fpu(CpuCtx* ctx, double retval) {
    fpu_push(ctx, retval);
    ctx->esp += 4u;
}

// Diagnostic warning on unimplemented / unknown calls
void report_unimplemented_host(CpuCtx* ctx, const char* name);

} // namespace scarborough

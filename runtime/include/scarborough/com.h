#pragma once

#include <cstdint>
#include <vector>
#include <string>
#include "scarborough/dispatch.h"
#include "scarborough/memory.h"

namespace scarborough {

struct ComMethodDef {
    const char* name;
    HostFunc    fn;
};

// Allocate a guest vtable with `methods.size()` slots, registering each as a host thunk
uint32_t com_create_vtable(const char* iface_name, const std::vector<ComMethodDef>& methods);

// Create a guest COM object { vtable_va, handle_id } bound to a native C++ object
uint32_t com_create_object(uint32_t vtable_va, void* native_ptr);

// Retrieve / update / free the native pointer attached to a guest COM object
void* com_get_native_raw(const CpuCtx* ctx, uint32_t guest_obj_va);
void  com_destroy_object(uint32_t guest_obj_va);

template <typename T>
static inline T* com_get(const CpuCtx* ctx, uint32_t guest_obj_va) {
    return static_cast<T*>(com_get_native_raw(ctx, guest_obj_va));
}

} // namespace scarborough

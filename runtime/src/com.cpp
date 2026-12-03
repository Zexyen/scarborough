#include "scarborough/com.h"

#include <atomic>
#include <cstdio>
#include <cstring>

namespace scarborough {

namespace {
constexpr uint32_t MAX_COM_OBJECTS = 1u << 20; // 1M slots (8 MB BSS, demand-paged)
std::atomic<void*> g_com_table[MAX_COM_OBJECTS];
std::atomic<uint32_t> g_next_com_id{1};
} // namespace

uint32_t com_create_vtable(const char* iface_name, const std::vector<ComMethodDef>& methods) {
    auto& mem = get_memory();
    uint32_t vt_va = mem.alloc_static(static_cast<uint32_t>(methods.size() * 4), 16);
    for (size_t i = 0; i < methods.size(); ++i) {
        std::string full = std::string(iface_name) + "::" + (methods[i].name ? methods[i].name : "Method");
        char* perm = new char[full.size() + 1];
        std::memcpy(perm, full.c_str(), full.size() + 1);
        uint32_t thunk_va = register_host_thunk(perm, methods[i].fn);
        wr32(mem.base, vt_va + static_cast<uint32_t>(i * 4), thunk_va);
    }
    return vt_va;
}

uint32_t com_create_object(uint32_t vtable_va, void* native_ptr) {
    auto& mem = get_memory();
    uint32_t obj_va = mem.heap_alloc(16, 16, true);
    uint32_t id = g_next_com_id.fetch_add(1, std::memory_order_relaxed);
    if (id < MAX_COM_OBJECTS) {
        g_com_table[id].store(native_ptr, std::memory_order_release);
    }
    wr32(mem.base, obj_va + 0, vtable_va);
    wr32(mem.base, obj_va + 4, id);
    return obj_va;
}

void* com_get_native_raw(const CpuCtx* ctx, uint32_t guest_obj_va) {
    if (!guest_obj_va) return nullptr;
    uint32_t id = rd32(ctx->mem, guest_obj_va + 4);
    if (id == 0 || id >= MAX_COM_OBJECTS) return nullptr;
    return g_com_table[id].load(std::memory_order_acquire);
}

void com_destroy_object(uint32_t guest_obj_va) {
    if (!guest_obj_va) return;
    auto& mem = get_memory();
    uint32_t id = rd32(mem.base, guest_obj_va + 4);
    if (id > 0 && id < MAX_COM_OBJECTS) {
        g_com_table[id].store(nullptr, std::memory_order_release);
    }
    mem.heap_free(guest_obj_va);
}

} // namespace scarborough

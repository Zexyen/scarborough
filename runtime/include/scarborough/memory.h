#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

namespace scarborough {

struct IatSlotInfo {
    uint32_t    iat_va;
    const char* dll;
    const char* name;     // nullptr if ordinal import
    uint16_t    ordinal;
};

struct GuestMemory {
    uint8_t* base = nullptr;
    uint32_t image_base = 0x00400000u;
    uint32_t image_size = 0;
    uint32_t entry_point = 0;

    bool init();
    void shutdown();

    // Load PE32 image into [image_base, image_base + image_size)
    bool load_pe(const std::string& exe_path);

    // Commit a region inside the 4GiB reservation
    bool commit(uint32_t addr, uint32_t size);

    // 32-bit guest heap allocator (thread-safe, inside 0x10000000..0x6F000000)
    uint32_t heap_alloc(uint32_t size, uint32_t align = 16, bool zero = false);
    uint32_t heap_realloc(uint32_t ptr, uint32_t new_size);
    void     heap_free(uint32_t ptr);
    uint32_t heap_size(uint32_t ptr);

    // Allocate a guest thread stack + TEB (inside 0x70000000..0x7FFF0000)
    struct ThreadRegion {
        uint32_t stack_base;  // high address (initial esp)
        uint32_t stack_limit; // low address
        uint32_t teb_va;      // fs_base
        uint32_t tid;
    };
    ThreadRegion alloc_thread_region(uint32_t stack_size = 4 * 1024 * 1024);

    // Allocate permanent guest read-only / vtable / stub data (0x0E000000..0x0FFFFFFF)
    uint32_t alloc_static(uint32_t size, uint32_t align = 16);
    uint32_t alloc_cstr(const std::string& s);
};

GuestMemory& get_memory();

// Generated table of all IAT slots from Bayonetta.exe
const IatSlotInfo* get_iat_slots(size_t* out_count);

} // namespace scarborough

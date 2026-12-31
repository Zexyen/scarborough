#include "scarborough/memory.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace scarborough {

namespace {

constexpr uint32_t STATIC_ARENA_START = 0x06000000u;
constexpr uint32_t STATIC_ARENA_END   = 0x07F00000u;

constexpr uint32_t HEAP_ARENA_START   = 0x08000000u;
constexpr uint32_t HEAP_ARENA_END     = 0x70000000u; // 1.625 GiB (fits Bayonetta's 0x5CC80000 master arena + plenty of headroom!)
constexpr uint32_t HEAP_COMMIT_STEP   = 16u * 1024u * 1024u;

constexpr uint32_t THREAD_ARENA_START = 0x70000000u;
constexpr uint32_t THREAD_ARENA_END   = 0x7F000000u;
constexpr uint32_t TEB_ARENA_START    = 0x7FF00000u;
constexpr uint32_t PEB_VA             = 0x7FFE0000u;

constexpr uint32_t HEAP_MAGIC_USED = 0x53434152u; // 'SCAR'
constexpr uint32_t HEAP_MAGIC_FREE = 0x46524545u; // 'FREE'

struct alignas(16) HeapBlockHeader {
    uint32_t size;       // usable payload size (multiple of 16)
    uint32_t magic;
    uint32_t next_free;  // guest VA of next free block in bucket
    uint32_t bucket;
};
static_assert(sizeof(HeapBlockHeader) == 16, "HeapBlockHeader must be 16 bytes");

constexpr int NUM_BUCKETS = 28; // 16 bytes up to 2GB

int size_to_bucket(uint32_t sz) {
    int b = 0;
    uint32_t cap = 16;
    while (cap < sz && b < NUM_BUCKETS - 1) {
        cap <<= 1;
        ++b;
    }
    return b;
}

uint32_t bucket_to_size(int b) {
    return 16u << b;
}

std::mutex g_mem_mutex;
uint32_t g_static_cursor = STATIC_ARENA_START;
uint32_t g_static_committed = STATIC_ARENA_START;

uint32_t g_heap_cursor = HEAP_ARENA_START;
uint32_t g_heap_committed = HEAP_ARENA_START;
uint32_t g_free_lists[NUM_BUCKETS] = {};
std::map<uint32_t, uint32_t> g_free_large; // freed blocks with no bucket: start VA (its header) -> bytes, neighbours merged

uint32_t g_thread_stack_cursor = THREAD_ARENA_START;
uint32_t g_next_tid = 1;
uint32_t g_next_teb = TEB_ARENA_START + 0x2000u;
std::vector<GuestMemory::ThreadRegion> g_free_thread_regions;

GuestMemory g_memory;

} // namespace

GuestMemory& get_memory() {
    return g_memory;
}

bool GuestMemory::init() {
    if (base) return true;
    // Reserve full 4 GiB 32-bit virtual address space (zero physical RAM until committed)
#ifdef _WIN32
    void* p = VirtualAlloc(nullptr, static_cast<SIZE_T>(1ULL << 32), MEM_RESERVE, PAGE_NOACCESS);
    if (!p) {
        std::fprintf(stderr, "[scarborough] VirtualAlloc 4GiB guest arena failed (err=%lu)\n",
                     static_cast<unsigned long>(GetLastError()));
        return false;
    }
#else
    void* p = mmap(nullptr, 1ULL << 32, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        std::perror("mmap 4GiB guest arena failed");
        return false;
    }
#endif
    base = static_cast<uint8_t*>(p);

    // Commit minimal PEB page at 0x7FFE0000
    if (!commit(PEB_VA, 0x2000)) return false;
    std::memset(base + PEB_VA, 0, 0x2000);

    // Commit initial static arena chunk (2 MB)
    if (!commit(STATIC_ARENA_START, 2u * 1024u * 1024u)) return false;
    g_static_committed = STATIC_ARENA_START + 2u * 1024u * 1024u;

    // Commit initial heap chunk (32 MB)
    if (!commit(HEAP_ARENA_START, 32u * 1024u * 1024u)) return false;
    g_heap_committed = HEAP_ARENA_START + 32u * 1024u * 1024u;

    return true;
}

void GuestMemory::shutdown() {
    if (base) {
#ifdef _WIN32
        VirtualFree(base, 0, MEM_RELEASE);
#else
        munmap(base, 1ULL << 32);
#endif
        base = nullptr;
    }
}

bool GuestMemory::commit(uint32_t addr, uint32_t size) {
    uint32_t aligned_addr = addr & ~0xFFFu;
    uint32_t end_addr = (addr + size + 0xFFFu) & ~0xFFFu;
    if (end_addr <= aligned_addr) return true;
#ifdef _WIN32
    if (!VirtualAlloc(base + aligned_addr, static_cast<SIZE_T>(end_addr - aligned_addr), MEM_COMMIT, PAGE_READWRITE)) {
        std::fprintf(stderr, "[scarborough] VirtualAlloc commit failed at 0x%08x (err=%lu)\n",
                     aligned_addr, static_cast<unsigned long>(GetLastError()));
        return false;
    }
#else
    if (mprotect(base + aligned_addr, end_addr - aligned_addr, PROT_READ | PROT_WRITE) != 0) {
        std::perror("mprotect commit failed");
        return false;
    }
#endif
    return true;
}

bool GuestMemory::load_pe(const std::string& exe_path) {
    std::ifstream f(exe_path, std::ios::binary | std::ios::ate);
    if (!f) {
        std::fprintf(stderr, "[scarborough] Failed to open PE: %s\n", exe_path.c_str());
        return false;
    }
    size_t fsize = static_cast<size_t>(f.tellg());
    f.seekg(0);
    std::vector<uint8_t> raw(fsize);
    if (!f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(fsize))) {
        std::fprintf(stderr, "[scarborough] Failed to read PE: %s\n", exe_path.c_str());
        return false;
    }

    if (raw.size() < 0x200 || raw[0] != 'M' || raw[1] != 'Z') {
        std::fprintf(stderr, "[scarborough] Invalid MZ header\n");
        return false;
    }
    uint32_t pe_off = 0;
    std::memcpy(&pe_off, raw.data() + 0x3C, 4);
    uint16_t num_sec = 0, opt_size = 0;
    std::memcpy(&num_sec, raw.data() + pe_off + 6, 2);
    std::memcpy(&opt_size, raw.data() + pe_off + 20, 2);

    uint32_t opt_off = pe_off + 24;
    uint32_t ep_rva = 0, img_base = 0, sz_img = 0, sz_hdrs = 0;
    std::memcpy(&ep_rva, raw.data() + opt_off + 16, 4);
    std::memcpy(&img_base, raw.data() + opt_off + 28, 4);
    std::memcpy(&sz_img, raw.data() + opt_off + 56, 4);
    std::memcpy(&sz_hdrs, raw.data() + opt_off + 60, 4);

    image_base = img_base;
    image_size = sz_img;
    entry_point = img_base + ep_rva;

    if (!commit(image_base, image_size)) {
        return false;
    }
    std::memset(base + image_base, 0, image_size);

    // Copy PE headers
    std::memcpy(base + image_base, raw.data(), std::min<size_t>(sz_hdrs, raw.size()));

    // Copy sections
    uint32_t sec_off = opt_off + opt_size;
    for (uint16_t i = 0; i < num_sec; ++i) {
        const uint8_t* s = raw.data() + sec_off + i * 40;
        uint32_t vaddr = 0, rsize = 0, rptr = 0;
        std::memcpy(&vaddr, s + 12, 4);
        std::memcpy(&rsize, s + 16, 4);
        std::memcpy(&rptr, s + 20, 4);
        if (rsize > 0 && rptr < raw.size()) {
            size_t copy_len = std::min<size_t>(rsize, raw.size() - rptr);
            std::memcpy(base + image_base + vaddr, raw.data() + rptr, copy_len);
        }
    }

    std::fprintf(stderr, "[scarborough] Loaded %s at 0x%08x (size=0x%08x, entry=0x%08x)\n",
                 exe_path.c_str(), image_base, image_size, entry_point);
    return true;
}

uint32_t GuestMemory::heap_alloc(uint32_t size, uint32_t align, bool zero) {
    std::lock_guard<std::mutex> lock(g_mem_mutex);
    if (size == 0) size = 16;
    if (align < 16) align = 16;

    // For standard <=16-byte alignment and < 1 MB, use power-of-two segregated free lists
    if (align <= 16 && size < (1u << 20)) {
        int b = size_to_bucket(size);
        uint32_t alloc_sz = bucket_to_size(b);
        if (g_free_lists[b] != 0) {
            uint32_t hdr_va = g_free_lists[b];
            auto* hdr = reinterpret_cast<HeapBlockHeader*>(base + hdr_va);
            g_free_lists[b] = hdr->next_free;
            hdr->magic = HEAP_MAGIC_USED;
            hdr->next_free = 0;
            uint32_t ptr_va = hdr_va + sizeof(HeapBlockHeader);
            if (zero) std::memset(base + ptr_va, 0, alloc_sz);
            return ptr_va;
        }
        uint32_t total = sizeof(HeapBlockHeader) + alloc_sz;
        uint32_t hdr_va = (g_heap_cursor + 15u) & ~15u;
        uint32_t end_va = hdr_va + total;
        if (end_va > HEAP_ARENA_END) {
            std::fprintf(stderr, "[scarborough] Guest heap OOM requesting %u bytes!\n", size);
            return 0;
        }
        while (end_va > g_heap_committed) {
            uint32_t next_commit = std::min(g_heap_committed + HEAP_COMMIT_STEP, HEAP_ARENA_END);
            if (!commit(g_heap_committed, next_commit - g_heap_committed)) return 0;
            g_heap_committed = next_commit;
        }
        g_heap_cursor = end_va;
        auto* hdr = reinterpret_cast<HeapBlockHeader*>(base + hdr_va);
        hdr->size = alloc_sz;
        hdr->magic = HEAP_MAGIC_USED;
        hdr->next_free = 0;
        hdr->bucket = static_cast<uint32_t>(b);
        uint32_t ptr_va = hdr_va + sizeof(HeapBlockHeader);
        if (zero) std::memset(base + ptr_va, 0, alloc_sz);
        return ptr_va;
    }

    // Over-aligned or >= 1 MB allocation
    uint64_t raw_va64 = (static_cast<uint64_t>(g_heap_cursor) + sizeof(HeapBlockHeader) + align - 1ull) & ~static_cast<uint64_t>(align - 1u);
    uint64_t alloc_sz64 = (static_cast<uint64_t>(size) + 15ull) & ~15ull;
    uint64_t end_va64 = raw_va64 + alloc_sz64;
    if (align <= 16) {
        const uint64_t total = sizeof(HeapBlockHeader) + alloc_sz64;
        for (auto it = g_free_large.begin(); it != g_free_large.end(); ++it) {
            if (it->second < total) continue;
            const uint32_t hdr_va = it->first, rest = it->second - static_cast<uint32_t>(total);
            g_free_large.erase(it);
            if (rest) g_free_large.emplace(hdr_va + static_cast<uint32_t>(total), rest);
            // zeroed even when not asked: Windows gets blocks this large fresh from the system
            std::memset(base + hdr_va, 0, static_cast<size_t>(total));
            *reinterpret_cast<HeapBlockHeader*>(base + hdr_va) = { static_cast<uint32_t>(alloc_sz64), HEAP_MAGIC_USED, 0, 0xFFFFFFFFu };
            return hdr_va + static_cast<uint32_t>(sizeof(HeapBlockHeader));
        }
    }
    if (end_va64 > HEAP_ARENA_END) {
        std::fprintf(stderr, "[scarborough] Guest heap OOM requesting %u bytes (cursor=0x%08x)!\n", size, g_heap_cursor);
        return 0;
    }
    uint32_t raw_va = static_cast<uint32_t>(raw_va64);
    uint32_t hdr_va = raw_va - sizeof(HeapBlockHeader);
    uint32_t alloc_sz = static_cast<uint32_t>(alloc_sz64);
    uint32_t end_va = static_cast<uint32_t>(end_va64);
    while (end_va > g_heap_committed) {
        uint32_t next_commit = std::min(g_heap_committed + HEAP_COMMIT_STEP, HEAP_ARENA_END);
        if (!commit(g_heap_committed, next_commit - g_heap_committed)) return 0;
        g_heap_committed = next_commit;
    }
    g_heap_cursor = end_va;
    auto* hdr = reinterpret_cast<HeapBlockHeader*>(base + hdr_va);
    hdr->size = alloc_sz;
    hdr->magic = HEAP_MAGIC_USED;
    hdr->next_free = 0;
    hdr->bucket = 0xFFFFFFFFu;
    if (zero) std::memset(base + raw_va, 0, alloc_sz);
    return raw_va;
}

void GuestMemory::heap_free(uint32_t ptr) {
    if (ptr == 0) return;
    if (ptr < HEAP_ARENA_START + sizeof(HeapBlockHeader) || ptr >= HEAP_ARENA_END) return;
    std::lock_guard<std::mutex> lock(g_mem_mutex);
    uint32_t hdr_va = ptr - sizeof(HeapBlockHeader);
    auto* hdr = reinterpret_cast<HeapBlockHeader*>(base + hdr_va);
    if (hdr->magic != HEAP_MAGIC_USED) return;
    hdr->magic = HEAP_MAGIC_FREE;
    if (hdr->bucket < NUM_BUCKETS) {
        hdr->next_free = g_free_lists[hdr->bucket];
        g_free_lists[hdr->bucket] = hdr_va;
        return;
    }
    auto it = g_free_large.emplace(hdr_va, static_cast<uint32_t>(sizeof(HeapBlockHeader)) + hdr->size).first;
    if (auto next = std::next(it); next != g_free_large.end() && it->first + it->second == next->first) {
        it->second += next->second;
        g_free_large.erase(next);
    }
    if (it != g_free_large.begin()) {
        if (auto prev = std::prev(it); prev->first + prev->second == it->first) {
            prev->second += it->second;
            g_free_large.erase(it);
        }
    }
}

uint32_t GuestMemory::heap_size(uint32_t ptr) {
    if (ptr < HEAP_ARENA_START + sizeof(HeapBlockHeader) || ptr >= HEAP_ARENA_END) return 0;
    auto* hdr = reinterpret_cast<HeapBlockHeader*>(base + ptr - sizeof(HeapBlockHeader));
    if (hdr->magic != HEAP_MAGIC_USED) return 0;
    return hdr->size;
}

uint32_t GuestMemory::heap_realloc(uint32_t ptr, uint32_t new_size) {
    if (ptr == 0) return heap_alloc(new_size, 16, false);
    if (new_size == 0) {
        heap_free(ptr);
        return 0;
    }
    uint32_t old_sz = heap_size(ptr);
    if (old_sz >= new_size) return ptr;
    uint32_t np = heap_alloc(new_size, 16, false);
    if (!np) return 0;
    if (old_sz > 0) {
        std::memcpy(base + np, base + ptr, old_sz);
    }
    heap_free(ptr);
    return np;
}

uint32_t GuestMemory::alloc_static(uint32_t size, uint32_t align) {
    std::lock_guard<std::mutex> lock(g_mem_mutex);
    if (align < 4) align = 4;
    uint32_t va = (g_static_cursor + align - 1u) & ~(align - 1u);
    uint32_t end = va + size;
    if (end > STATIC_ARENA_END) return 0;
    while (end > g_static_committed) {
        uint32_t next = std::min(g_static_committed + 2u * 1024u * 1024u, STATIC_ARENA_END);
        if (!commit(g_static_committed, next - g_static_committed)) return 0;
        g_static_committed = next;
    }
    g_static_cursor = end;
    std::memset(base + va, 0, size);
    return va;
}

uint32_t GuestMemory::alloc_cstr(const std::string& s) {
    uint32_t va = alloc_static(static_cast<uint32_t>(s.size() + 1), 4);
    if (va) {
        std::memcpy(base + va, s.c_str(), s.size() + 1);
    }
    return va;
}

GuestMemory::ThreadRegion GuestMemory::alloc_thread_region(uint32_t stack_size) {
    std::lock_guard<std::mutex> lock(g_mem_mutex);
    stack_size = (stack_size + 0xFFFFu) & ~0xFFFFu;
    uint32_t limit, stack_top, teb_va;
    auto it = std::find_if(g_free_thread_regions.begin(), g_free_thread_regions.end(),
                           [&](const ThreadRegion& r) { return r.stack_base + 0x40u - r.stack_limit == stack_size; });
    if (it != g_free_thread_regions.end()) {
        limit = it->stack_limit;
        stack_top = limit + stack_size;
        teb_va = it->teb_va;
        g_free_thread_regions.erase(it);
    } else {
        // Leave a 64KB guard page below each stack
        limit = g_thread_stack_cursor + 0x10000u;
        stack_top = limit + stack_size;
        if (stack_top > THREAD_ARENA_END) {
            std::fprintf(stderr, "[scarborough] Out of guest thread stack space!\n");
            std::abort();
        }
        g_thread_stack_cursor = stack_top;
        commit(limit, stack_size);
        teb_va = g_next_teb;
        g_next_teb += 0x2000u;
        commit(teb_va, 0x2000u);
    }

    // the id is always new, as the game waits for old threads by id and must not end up waiting for this one
    uint32_t tid = g_next_tid++;
    std::memset(base + teb_va, 0, 0x2000u);

    // Populate Win32 NT_TIB / TEB fields
    auto w32 = [&](uint32_t off, uint32_t v) {
        std::memcpy(base + teb_va + off, &v, 4);
    };
    w32(0x00, 0xFFFFFFFFu); // ExceptionList (SEH end)
    w32(0x04, stack_top);   // StackBase
    w32(0x08, limit);       // StackLimit
    w32(0x18, teb_va);      // Self pointer (NtCurrentTeb)
    w32(0x20, 0x1000u);     // ClientId.UniqueProcess
    w32(0x24, tid);         // ClientId.UniqueThread
    w32(0x30, PEB_VA);      // ProcessEnvironmentBlock
    w32(0xE10, 0);          // TLS slots array (64 DWORDs at TEB+0xE10)

    return ThreadRegion{ stack_top - 0x40u, limit, teb_va, tid };
}

void GuestMemory::free_thread_region(const ThreadRegion& region) {
    // new threads get a zeroed stack on Windows, so don't leave the old one's data on it
    std::memset(base + region.stack_limit, 0, region.stack_base + 0x40u - region.stack_limit);
    std::lock_guard<std::mutex> lock(g_mem_mutex);
    g_free_thread_regions.push_back(region);
}

} // namespace scarborough

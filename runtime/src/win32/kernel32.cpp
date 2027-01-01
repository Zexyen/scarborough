#include "scarborough/runtime.h"
#include "scarborough/dispatch.h"
#include "scarborough/memory.h"
#include "scarborough/mods.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <errno.h>
#include <filesystem>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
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
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace scarborough {

namespace {

enum class HandleKind {
    File,
    Event,
    Semaphore,
    Thread,
    ThreadRef, // OpenThread: names a thread by tid, so it can outlive or predate the thread's own handle
    Find,
    Heap,
    Module,
    Dummy,
};

struct WinHandle {
    HandleKind kind = HandleKind::Dummy;
#ifdef _WIN32
    HANDLE os_file = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
    std::string path;

    // Event / Semaphore state
    std::mutex mtx;
    std::condition_variable cv;
    bool manual_reset = false;
    bool signaled = false;
    int32_t sem_count = 0;
    int32_t sem_max = 1;

    // Thread state
    std::thread* th = nullptr;
    uint32_t tid = 0;
    uint32_t exit_code = 259; // STILL_ACTIVE
    bool suspended = false;
    // A thread handle is shared by the handle table and the thread itself: the game closes it while the thread still
    // runs, and the thread writes its exit code here when it ends (#71).
    std::atomic<int> refs{ 1 };

    // FindFirstFile state
    std::vector<std::filesystem::directory_entry> find_entries;
    size_t find_idx = 0;
    std::string find_pattern;
};

std::mutex g_handle_mtx;
std::unordered_map<uint32_t, WinHandle*> g_handles;
uint32_t g_next_handle = 0x00001000u;

uint32_t alloc_handle(WinHandle* h) {
    std::lock_guard<std::mutex> lk(g_handle_mtx);
    uint32_t id = g_next_handle;
    g_next_handle += 4u;
    g_handles[id] = h;
    return id;
}

// Guest threads that have not returned yet. Kept apart from the thread's WinHandle,
// which the game may close while the thread still runs.
std::mutex g_live_mtx;
std::condition_variable g_live_cv;
std::unordered_set<uint32_t> g_live_tids;

void mark_thread_dead(uint32_t tid) {
    { std::lock_guard<std::mutex> lk(g_live_mtx); g_live_tids.erase(tid); }
    g_live_cv.notify_all();
}

void release_handle(WinHandle* h) {
    if (h->refs.fetch_sub(1) == 1) delete h;
}

WinHandle* get_handle(uint32_t id) {
    std::lock_guard<std::mutex> lk(g_handle_mtx);
    auto it = g_handles.find(id);
    return it != g_handles.end() ? it->second : nullptr;
}

// Critical sections mapped by guest CS address -> native recursive_mutex
std::mutex g_cs_map_mtx;
std::unordered_map<uint32_t, std::recursive_mutex*> g_cs_map;

std::recursive_mutex* get_or_create_cs(uint32_t cs_va) {
    std::lock_guard<std::mutex> lk(g_cs_map_mtx);
    auto it = g_cs_map.find(cs_va);
    if (it != g_cs_map.end()) return it->second;
    auto* m = new std::recursive_mutex();
    g_cs_map[cs_va] = m;
    return m;
}

// Loaded DLL module table (synthetic HMODULE values)
std::mutex g_mod_mtx;
std::unordered_map<uint32_t, std::string> g_modules;
uint32_t g_next_mod = 0x60000000u;

uint32_t get_or_load_module(const char* name) {
    if (!name || !name[0]) return 0x00400000u;
    std::string lower(name);
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    // Strip path if any
    size_t slash = lower.find_last_of("\\/");
    if (slash != std::string::npos) lower = lower.substr(slash + 1);
    if (lower.find('.') == std::string::npos) lower += ".dll";

    std::lock_guard<std::mutex> lk(g_mod_mtx);
    for (const auto& kv : g_modules) {
        if (kv.second == lower) return kv.first;
    }
    uint32_t h = g_next_mod;
    g_next_mod += 0x00010000u;
    g_modules[h] = lower;
    return h;
}

std::string module_name_from_handle(uint32_t hmod) {
    std::lock_guard<std::mutex> lk(g_mod_mtx);
    auto it = g_modules.find(hmod);
    return it != g_modules.end() ? it->second : std::string();
}

static auto g_start_time = std::chrono::steady_clock::now();

uint64_t now_qpc() {
    auto dur = std::chrono::steady_clock::now() - g_start_time;
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(dur).count());
}

uint32_t wait_one_handle(WinHandle* h, uint32_t timeout_ms) {
    if (!h) return 0xFFFFFFFFu;
    if (h->kind == HandleKind::Event) {
        std::unique_lock<std::mutex> lk(h->mtx);
        auto pred = [&]() { return h->signaled; };
        bool ok = false;
        if (timeout_ms == 0xFFFFFFFFu) {
            h->cv.wait(lk, pred);
            ok = true;
        } else {
            ok = h->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), pred);
        }
        if (ok) {
            if (!h->manual_reset) h->signaled = false;
            return 0; // WAIT_OBJECT_0
        }
        return 0x102u; // WAIT_TIMEOUT
    }
    if (h->kind == HandleKind::Semaphore) {
        std::unique_lock<std::mutex> lk(h->mtx);
        auto pred = [&]() { return h->sem_count > 0; };
        bool ok = false;
        if (timeout_ms == 0xFFFFFFFFu) {
            h->cv.wait(lk, pred);
            ok = true;
        } else {
            ok = h->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), pred);
        }
        if (ok) {
            --h->sem_count;
            return 0;
        }
        return 0x102u;
    }
    if (h->kind == HandleKind::ThreadRef) {
        std::unique_lock<std::mutex> lk(g_live_mtx);
        auto dead = [&]() { return g_live_tids.count(h->tid) == 0; };
        if (timeout_ms == 0xFFFFFFFFu) {
            g_live_cv.wait(lk, dead);
            return 0;
        }
        return g_live_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), dead) ? 0 : 0x102u;
    }
    if (h->kind == HandleKind::Thread) {
        if (h->th && h->th->joinable()) {
            if (timeout_ms == 0xFFFFFFFFu) {
                h->th->join();
                return 0;
            }
            // Poll briefly up to timeout
            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            while (h->exit_code == 259 && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (h->exit_code != 259) {
                if (h->th->joinable()) h->th->join();
                return 0;
            }
            return 0x102u;
        }
        return 0;
    }
    return 0;
}

// Helper to fill WIN32_FIND_DATAA (320 bytes)
void fill_find_data(uint8_t* mem, uint32_t va, const std::filesystem::directory_entry& ent) {
    std::memset(mem + va, 0, 320);
    std::error_code ec;
    uint32_t attrs = ent.is_directory(ec) ? 0x10u : 0x80u;
    wr32(mem, va + 0, attrs);
    uint64_t fsz = ent.is_regular_file(ec) ? ent.file_size(ec) : 0;
    wr32(mem, va + 28, static_cast<uint32_t>(fsz >> 32));
    wr32(mem, va + 32, static_cast<uint32_t>(fsz & 0xFFFFFFFFu));
    std::string fname = ent.path().filename().string();
    std::strncpy(reinterpret_cast<char*>(mem + va + 44), fname.c_str(), 259);
}

// ---------------- KERNEL32 Implementations ----------------

void k32_GetLastError(CpuCtx* ctx) { ret_stdcall(ctx, 0, ctx->last_error); }
void k32_SetLastError(CpuCtx* ctx) { ctx->last_error = arg32(ctx, 0); ret_stdcall(ctx, 4, 0); }

void k32_EncodePointer(CpuCtx* ctx) { ret_stdcall(ctx, 4, arg32(ctx, 0) ^ 0xA5A55A5Au); }
void k32_DecodePointer(CpuCtx* ctx) { ret_stdcall(ctx, 4, arg32(ctx, 0) ^ 0xA5A55A5Au); }

void k32_GetCurrentProcessId(CpuCtx* ctx) {
#ifdef _WIN32
    ret_stdcall(ctx, 0, static_cast<uint32_t>(GetCurrentProcessId()));
#else
    ret_stdcall(ctx, 0, static_cast<uint32_t>(getpid()));
#endif
}
void k32_GetCurrentThreadId(CpuCtx* ctx)  { ret_stdcall(ctx, 0, ctx->thread_id); }
void k32_GetCurrentProcess(CpuCtx* ctx)   { ret_stdcall(ctx, 0, 0xFFFFFFFFu); }
void k32_GetCurrentThread(CpuCtx* ctx)    { ret_stdcall(ctx, 0, 0xFFFFFFFEu); }

void k32_IsDebuggerPresent(CpuCtx* ctx) { ret_stdcall(ctx, 0, 0); }
void k32_IsProcessorFeaturePresent(CpuCtx* ctx) {
    uint32_t feat = arg32(ctx, 0);
    // Support MMX(3), SSE(6), SSE2(10), SSE3(13), RDTSC(8), CMPXCHG8B(1), FastFail(23)
    uint32_t ok = (feat == 1 || feat == 3 || feat == 6 || feat == 8 || feat == 10 || feat == 13) ? 1u : 0u;
    ret_stdcall(ctx, 4, ok);
}

void k32_QueryPerformanceFrequency(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    if (p) wr64(ctx->mem, p, 1000000000ull); // 1 GHz (nanosecond ticks)
    ret_stdcall(ctx, 4, 1);
}
void k32_QueryPerformanceCounter(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    if (p) wr64(ctx->mem, p, now_qpc());
    ret_stdcall(ctx, 4, 1);
}
void k32_GetTickCount(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, static_cast<uint32_t>(now_qpc() / 1000000ull));
}

void k32_GetSystemTimeAsFileTime(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    auto now = std::chrono::system_clock::now().time_since_epoch();
    uint64_t ticks100ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count() / 100) + 116444736000000000ull;
    if (p) wr64(ctx->mem, p, ticks100ns);
    ret_stdcall(ctx, 4, 0);
}
void k32_GetLocalTime(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    if (p) {
        std::time_t t = std::time(nullptr);
        std::tm lt{};
#ifdef _WIN32
        localtime_s(&lt, &t);
#else
        localtime_r(&t, &lt);
#endif
        wr16(ctx->mem, p + 0,  static_cast<uint16_t>(lt.tm_year + 1900));
        wr16(ctx->mem, p + 2,  static_cast<uint16_t>(lt.tm_mon + 1));
        wr16(ctx->mem, p + 4,  static_cast<uint16_t>(lt.tm_wday));
        wr16(ctx->mem, p + 6,  static_cast<uint16_t>(lt.tm_mday));
        wr16(ctx->mem, p + 8,  static_cast<uint16_t>(lt.tm_hour));
        wr16(ctx->mem, p + 10, static_cast<uint16_t>(lt.tm_min));
        wr16(ctx->mem, p + 12, static_cast<uint16_t>(lt.tm_sec));
        wr16(ctx->mem, p + 14, 0);
    }
    ret_stdcall(ctx, 4, 0);
}

void k32_Sleep(CpuCtx* ctx) {
    uint32_t ms = arg32(ctx, 0);
    if (ms == 0) std::this_thread::yield();
    else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    ret_stdcall(ctx, 4, 0);
}
void k32_SleepEx(CpuCtx* ctx) {
    uint32_t ms = arg32(ctx, 0);
    if (ms == 0) std::this_thread::yield();
    else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    ret_stdcall(ctx, 8, 0);
}

void k32_GetSystemInfo(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    if (p) {
        std::memset(ctx->mem + p, 0, 36);
        wr16(ctx->mem, p + 0, 0);         // PROCESSOR_ARCHITECTURE_INTEL
        wr32(ctx->mem, p + 4, 4096);      // dwPageSize
        wr32(ctx->mem, p + 8, 0x00010000);// lpMinimumApplicationAddress
        wr32(ctx->mem, p + 12, 0x7FFEFFFF);// lpMaximumApplicationAddress
        unsigned ncpu = std::min(std::max(1u, std::thread::hardware_concurrency()), 8u);
        wr32(ctx->mem, p + 16, (1u << ncpu) - 1u);
        wr32(ctx->mem, p + 20, ncpu);     // dwNumberOfProcessors
        wr32(ctx->mem, p + 24, 586);      // PROCESSOR_INTEL_PENTIUM
        wr32(ctx->mem, p + 28, 65536);    // dwAllocationGranularity
        wr16(ctx->mem, p + 32, 6);
        wr16(ctx->mem, p + 34, 0);
    }
    ret_stdcall(ctx, 4, 0);
}

void k32_GlobalMemoryStatusEx(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    if (p) {
        // MEMORYSTATUSEX (64 bytes)
        wr32(ctx->mem, p + 0, 64);
        wr32(ctx->mem, p + 4, 25); // dwMemoryLoad
        wr64(ctx->mem, p + 8,  4ULL * 1024 * 1024 * 1024); // ullTotalPhys
        wr64(ctx->mem, p + 16, 3ULL * 1024 * 1024 * 1024); // ullAvailPhys
        wr64(ctx->mem, p + 24, 4ULL * 1024 * 1024 * 1024);
        wr64(ctx->mem, p + 32, 3ULL * 1024 * 1024 * 1024);
        wr64(ctx->mem, p + 40, 2ULL * 1024 * 1024 * 1024); // ullTotalVirtual
        wr64(ctx->mem, p + 48, 1500ULL * 1024 * 1024);     // ullAvailVirtual
        wr64(ctx->mem, p + 56, 0);
    }
    ret_stdcall(ctx, 4, 1);
}

void k32_GetStartupInfoW(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    if (p) {
        std::memset(ctx->mem + p, 0, 68);
        wr32(ctx->mem, p + 0, 68);
    }
    ret_stdcall(ctx, 4, 0);
}

void k32_GetStdHandle(CpuCtx* ctx) {
    uint32_t n = arg32(ctx, 0);
    ret_stdcall(ctx, 4, n); // pass through STD_INPUT/OUTPUT/ERROR_HANDLE
}
void k32_GetFileType(CpuCtx* ctx) {
    ret_stdcall(ctx, 4, 1); // FILE_TYPE_DISK
}

// ---------------- Interlocked ----------------
void k32_InterlockedIncrement(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    int32_t r = std::atomic_ref<int32_t>(*reinterpret_cast<int32_t*>(ctx->mem + p)).fetch_add(1, std::memory_order_seq_cst) + 1;
    ret_stdcall(ctx, 4, static_cast<uint32_t>(r));
}
void k32_InterlockedDecrement(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    int32_t r = std::atomic_ref<int32_t>(*reinterpret_cast<int32_t*>(ctx->mem + p)).fetch_sub(1, std::memory_order_seq_cst) - 1;
    ret_stdcall(ctx, 4, static_cast<uint32_t>(r));
}
void k32_InterlockedExchange(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    uint32_t val = arg32(ctx, 1);
    uint32_t old = std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(ctx->mem + p)).exchange(val, std::memory_order_seq_cst);
    ret_stdcall(ctx, 8, old);
}
void k32_InterlockedExchangeAdd(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    uint32_t val = arg32(ctx, 1);
    uint32_t old = std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(ctx->mem + p)).fetch_add(val, std::memory_order_seq_cst);
    ret_stdcall(ctx, 8, old);
}
void k32_InterlockedCompareExchange(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    uint32_t exch = arg32(ctx, 1);
    uint32_t comp = arg32(ctx, 2);
    uint32_t expected = comp;
    std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(ctx->mem + p)).compare_exchange_strong(expected, exch, std::memory_order_seq_cst);
    ret_stdcall(ctx, 12, expected);
}

// ---------------- Critical Sections ----------------
void k32_InitializeCriticalSection(CpuCtx* ctx) {
    get_or_create_cs(arg32(ctx, 0));
    ret_stdcall(ctx, 4, 0);
}
void k32_SetCriticalSectionSpinCount(CpuCtx* ctx) {
    get_or_create_cs(arg32(ctx, 0));
    ret_stdcall(ctx, 8, 0);
}
void k32_EnterCriticalSection(CpuCtx* ctx) {
    get_or_create_cs(arg32(ctx, 0))->lock();
    ret_stdcall(ctx, 4, 0);
}
void k32_LeaveCriticalSection(CpuCtx* ctx) {
    get_or_create_cs(arg32(ctx, 0))->unlock();
    ret_stdcall(ctx, 4, 0);
}
void k32_DeleteCriticalSection(CpuCtx* ctx) {
    uint32_t va = arg32(ctx, 0);
    std::lock_guard<std::mutex> lk(g_cs_map_mtx);
    auto it = g_cs_map.find(va);
    if (it != g_cs_map.end()) {
        delete it->second;
        g_cs_map.erase(it);
    }
    ret_stdcall(ctx, 4, 0);
}

// ---------------- Events / Semaphores / Waits ----------------
void k32_CreateEventA(CpuCtx* ctx) {
    bool manual = arg32(ctx, 1) != 0;
    bool init   = arg32(ctx, 2) != 0;
    auto* h = new WinHandle();
    h->kind = HandleKind::Event;
    h->manual_reset = manual;
    h->signaled = init;
    ret_stdcall(ctx, 16, alloc_handle(h));
}
void k32_SetEvent(CpuCtx* ctx) {
    if (auto* h = get_handle(arg32(ctx, 0))) {
        std::lock_guard<std::mutex> lk(h->mtx);
        h->signaled = true;
        if (h->manual_reset) h->cv.notify_all();
        else h->cv.notify_one();
    }
    ret_stdcall(ctx, 4, 1);
}
void k32_ResetEvent(CpuCtx* ctx) {
    if (auto* h = get_handle(arg32(ctx, 0))) {
        std::lock_guard<std::mutex> lk(h->mtx);
        h->signaled = false;
    }
    ret_stdcall(ctx, 4, 1);
}
void k32_CreateSemaphoreA(CpuCtx* ctx) {
    auto* h = new WinHandle();
    h->kind = HandleKind::Semaphore;
    h->sem_count = argi32(ctx, 1);
    h->sem_max   = argi32(ctx, 2);
    ret_stdcall(ctx, 16, alloc_handle(h));
}
void k32_ReleaseSemaphore(CpuCtx* ctx) {
    uint32_t hid = arg32(ctx, 0);
    int32_t rel = argi32(ctx, 1);
    uint32_t prev_ptr = arg32(ctx, 2);
    if (auto* h = get_handle(hid)) {
        std::lock_guard<std::mutex> lk(h->mtx);
        if (prev_ptr) wr32(ctx->mem, prev_ptr, static_cast<uint32_t>(h->sem_count));
        h->sem_count = std::min(h->sem_max, h->sem_count + rel);
        h->cv.notify_all();
        ret_stdcall(ctx, 12, 1);
        return;
    }
    ret_stdcall(ctx, 12, 0);
}
void k32_WaitForSingleObject(CpuCtx* ctx) {
    uint32_t hid = arg32(ctx, 0);
    uint32_t ms  = arg32(ctx, 1);
    ret_stdcall(ctx, 8, wait_one_handle(get_handle(hid), ms));
}
void k32_WaitForMultipleObjects(CpuCtx* ctx) {
    uint32_t count = arg32(ctx, 0);
    uint32_t arr_va = arg32(ctx, 1);
    bool wait_all = arg32(ctx, 2) != 0;
    uint32_t ms = arg32(ctx, 3);
    if (count == 0) { ret_stdcall(ctx, 16, 0xFFFFFFFFu); return; }
    if (wait_all) {
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t r = wait_one_handle(get_handle(rd32(ctx->mem, arr_va + i * 4)), ms);
            if (r != 0) { ret_stdcall(ctx, 16, r); return; }
        }
        ret_stdcall(ctx, 16, 0);
        return;
    }
    auto deadline = (ms == 0xFFFFFFFFu)
        ? std::chrono::steady_clock::time_point::max()
        : (std::chrono::steady_clock::now() + std::chrono::milliseconds(ms));
    for (;;) {
        for (uint32_t i = 0; i < count; ++i) {
            if (wait_one_handle(get_handle(rd32(ctx->mem, arr_va + i * 4)), 0) == 0) {
                ret_stdcall(ctx, 16, i);
                return;
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ret_stdcall(ctx, 16, 0x102u);
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// ---------------- Heap / GlobalAlloc ----------------
void k32_HeapCreate(CpuCtx* ctx)  { ret_stdcall(ctx, 12, 0x00000100u); }
void k32_HeapDestroy(CpuCtx* ctx) { ret_stdcall(ctx, 4, 1); }
void k32_HeapSetInformation(CpuCtx* ctx) { ret_stdcall(ctx, 16, 1); }
void k32_HeapAlloc(CpuCtx* ctx) {
    uint32_t flags = arg32(ctx, 1);
    uint32_t sz    = arg32(ctx, 2);
    uint32_t p = get_memory().heap_alloc(sz, 16, (flags & 0x08u) != 0);
    ret_stdcall(ctx, 12, p);
}
void k32_HeapFree(CpuCtx* ctx) {
    get_memory().heap_free(arg32(ctx, 2));
    ret_stdcall(ctx, 12, 1);
}
void k32_GlobalAlloc(CpuCtx* ctx) {
    uint32_t flags = arg32(ctx, 0);
    uint32_t sz    = arg32(ctx, 1);
    uint32_t p = get_memory().heap_alloc(sz, 16, (flags & 0x40u) != 0);
    ret_stdcall(ctx, 8, p);
}
void k32_GlobalFree(CpuCtx* ctx) {
    get_memory().heap_free(arg32(ctx, 0));
    ret_stdcall(ctx, 4, 0);
}
void k32_GlobalSize(CpuCtx* ctx) {
    ret_stdcall(ctx, 4, get_memory().heap_size(arg32(ctx, 0)));
}

// ---------------- File I/O ----------------
void k32_CreateFileA(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    uint32_t access = arg32(ctx, 1);
    uint32_t disp   = arg32(ctx, 4);
    if (!name) { ctx->last_error = 2; ret_stdcall(ctx, 28, 0xFFFFFFFFu); return; }

    std::string path = translate_guest_path(name);
    if (mods_hide_game_file(path)) {
        std::fprintf(stderr, "[scarborough fs] CreateFileA SKIP (Skip Intro Movies): '%s'\n", path.c_str());
        ctx->last_error = 2;
        ret_stdcall(ctx, 28, 0xFFFFFFFFu);
        return;
    }
    bool want_write = (access & 0x40000000u) != 0 || (access & 0x10000000u) != 0;
    bool want_read  = (access & 0x80000000u) != 0 || (access & 0x10000000u) != 0;
    if (disp == 1 || disp == 2 || disp == 4) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    }

#ifdef _WIN32
    DWORD dw_access = 0;
    if (want_read)  dw_access |= GENERIC_READ;
    if (want_write) dw_access |= GENERIC_WRITE;
    if (!dw_access) dw_access = GENERIC_READ;
    DWORD dw_disp = (disp >= 1 && disp <= 5) ? disp : OPEN_EXISTING;
    HANDLE fh = ::CreateFileA(path.c_str(), dw_access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, dw_disp, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "[scarborough fs] CreateFileA MISS: '%s' -> '%s'\n", name, path.c_str());
        ctx->last_error = static_cast<uint32_t>(GetLastError());
        ret_stdcall(ctx, 28, 0xFFFFFFFFu);
        return;
    }
    std::fprintf(stderr, "[scarborough fs] CreateFileA OK: '%s'\n", path.c_str());
    auto* h = new WinHandle();
    h->kind = HandleKind::File;
    h->os_file = fh;
    h->path = path;
    ctx->last_error = 0;
    ret_stdcall(ctx, 28, alloc_handle(h));
#else
    int flags = O_RDONLY;
    if (want_write && want_read) flags = O_RDWR;
    else if (want_write) flags = O_WRONLY;
    else flags = O_RDONLY;

    if (disp == 1) flags |= O_CREAT | O_EXCL;       // CREATE_NEW
    else if (disp == 2) flags |= O_CREAT | O_TRUNC; // CREATE_ALWAYS
    else if (disp == 4) flags |= O_CREAT;           // OPEN_ALWAYS
    else if (disp == 5) flags |= O_TRUNC;           // TRUNCATE_EXISTING

    int fd = ::open(path.c_str(), flags, 0644);
    if (fd < 0) {
        std::fprintf(stderr, "[scarborough fs] CreateFileA MISS: '%s' -> '%s'\n", name, path.c_str());
        ctx->last_error = (errno == ENOENT) ? 2u : 5u;
        ret_stdcall(ctx, 28, 0xFFFFFFFFu);
        return;
    }
    std::fprintf(stderr, "[scarborough fs] CreateFileA OK: '%s'\n", path.c_str());
    auto* h = new WinHandle();
    h->kind = HandleKind::File;
    h->fd = fd;
    h->path = path;
    ctx->last_error = 0;
    ret_stdcall(ctx, 28, alloc_handle(h));
#endif
}

void k32_ReadFile(CpuCtx* ctx) {
    uint32_t hid = arg32(ctx, 0);
    void* buf = arg_ptr(ctx, 1);
    uint32_t nbytes = arg32(ctx, 2);
    uint32_t nread_ptr = arg32(ctx, 3);
    uint32_t ov_ptr = arg32(ctx, 4);

    auto* h = get_handle(hid);
    if (!h || h->kind != HandleKind::File || !buf) {
        ctx->last_error = 6;
        ret_stdcall(ctx, 20, 0);
        return;
    }

    int64_t got = -1;
    if (ov_ptr) {
        uint64_t off = rd32(ctx->mem, ov_ptr + 8) | (static_cast<uint64_t>(rd32(ctx->mem, ov_ptr + 12)) << 32);
#ifdef _WIN32
        std::lock_guard<std::mutex> flk(h->mtx);
        LARGE_INTEGER li{}; li.QuadPart = static_cast<LONGLONG>(off);
        DWORD nr = 0;
        if (::SetFilePointerEx(h->os_file, li, nullptr, FILE_BEGIN) &&
            ::ReadFile(h->os_file, buf, nbytes, &nr, nullptr)) {
            got = static_cast<int64_t>(nr);
        }
#else
        got = static_cast<int64_t>(::pread(h->fd, buf, nbytes, static_cast<off_t>(off)));
#endif
        if (got < 0) {
            ctx->last_error = 5;
            ret_stdcall(ctx, 20, 0);
            return;
        }
        wr32(ctx->mem, ov_ptr + 0, 0); // Internal = STATUS_SUCCESS
        wr32(ctx->mem, ov_ptr + 4, static_cast<uint32_t>(got)); // InternalHigh
        uint32_t hev = rd32(ctx->mem, ov_ptr + 16);
        if (auto* ev = get_handle(hev)) {
            std::lock_guard<std::mutex> lk(ev->mtx);
            ev->signaled = true;
            ev->cv.notify_all();
        }
        if (nread_ptr) wr32(ctx->mem, nread_ptr, static_cast<uint32_t>(got));
        ctx->last_error = 997u; // ERROR_IO_PENDING
        ret_stdcall(ctx, 20, 0);
        return;
    } else {
#ifdef _WIN32
        std::lock_guard<std::mutex> flk(h->mtx);
        DWORD nr = 0;
        if (::ReadFile(h->os_file, buf, nbytes, &nr, nullptr)) got = static_cast<int64_t>(nr);
#else
        got = static_cast<int64_t>(::read(h->fd, buf, nbytes));
#endif
    }

    if (got < 0) {
        ctx->last_error = 5;
        ret_stdcall(ctx, 20, 0);
        return;
    }
    if (nread_ptr) wr32(ctx->mem, nread_ptr, static_cast<uint32_t>(got));
    ctx->last_error = 0;
    ret_stdcall(ctx, 20, 1);
}

void k32_WriteFile(CpuCtx* ctx) {
    uint32_t hid = arg32(ctx, 0);
    const void* buf = arg_ptr(ctx, 1);
    uint32_t nbytes = arg32(ctx, 2);
    uint32_t nwritten_ptr = arg32(ctx, 3);
    uint32_t ov_ptr = arg32(ctx, 4);

    if (hid == 0xFFFFFFF5u || hid == 0xFFFFFFF4u) { // stdout/stderr
        size_t w = std::fwrite(buf, 1, nbytes, (hid == 0xFFFFFFF5u) ? stdout : stderr);
        if (nwritten_ptr) wr32(ctx->mem, nwritten_ptr, static_cast<uint32_t>(w));
        ret_stdcall(ctx, 20, 1);
        return;
    }

    auto* h = get_handle(hid);
    if (!h || h->kind != HandleKind::File || !buf) {
        ctx->last_error = 6;
        ret_stdcall(ctx, 20, 0);
        return;
    }
    int64_t w = -1;
    if (ov_ptr) {
        uint64_t off = rd32(ctx->mem, ov_ptr + 8) | (static_cast<uint64_t>(rd32(ctx->mem, ov_ptr + 12)) << 32);
#ifdef _WIN32
        std::lock_guard<std::mutex> flk(h->mtx);
        LARGE_INTEGER li{}; li.QuadPart = static_cast<LONGLONG>(off);
        DWORD nw = 0;
        if (::SetFilePointerEx(h->os_file, li, nullptr, FILE_BEGIN) &&
            ::WriteFile(h->os_file, buf, nbytes, &nw, nullptr)) {
            w = static_cast<int64_t>(nw);
        }
#else
        w = static_cast<int64_t>(::pwrite(h->fd, buf, nbytes, static_cast<off_t>(off)));
#endif
        if (w < 0) { ctx->last_error = 5; ret_stdcall(ctx, 20, 0); return; }
        wr32(ctx->mem, ov_ptr + 0, 0);
        wr32(ctx->mem, ov_ptr + 4, static_cast<uint32_t>(w));
        uint32_t hev = rd32(ctx->mem, ov_ptr + 16);
        if (auto* ev = get_handle(hev)) {
            std::lock_guard<std::mutex> lk(ev->mtx);
            ev->signaled = true;
            ev->cv.notify_all();
        }
        if (nwritten_ptr) wr32(ctx->mem, nwritten_ptr, static_cast<uint32_t>(w));
        ctx->last_error = 997u; // ERROR_IO_PENDING
        ret_stdcall(ctx, 20, 0);
        return;
    } else {
#ifdef _WIN32
        std::lock_guard<std::mutex> flk(h->mtx);
        DWORD nw = 0;
        if (::WriteFile(h->os_file, buf, nbytes, &nw, nullptr)) w = static_cast<int64_t>(nw);
#else
        w = static_cast<int64_t>(::write(h->fd, buf, nbytes));
#endif
    }
    if (w < 0) { ctx->last_error = 5; ret_stdcall(ctx, 20, 0); return; }
    if (nwritten_ptr) wr32(ctx->mem, nwritten_ptr, static_cast<uint32_t>(w));
    ctx->last_error = 0;
    ret_stdcall(ctx, 20, 1);
}

void k32_GetOverlappedResult(CpuCtx* ctx) {
    uint32_t ov_ptr = arg32(ctx, 1);
    uint32_t xfer_ptr = arg32(ctx, 2);
    if (ov_ptr && xfer_ptr) {
        wr32(ctx->mem, xfer_ptr, rd32(ctx->mem, ov_ptr + 4));
    }
    ctx->last_error = 0;
    ret_stdcall(ctx, 16, 1);
}

void k32_SetFilePointer(CpuCtx* ctx) {
    auto* h = get_handle(arg32(ctx, 0));
    int32_t lo = argi32(ctx, 1);
    uint32_t hi_ptr = arg32(ctx, 2);
    uint32_t method = arg32(ctx, 3);
    if (!h || h->kind != HandleKind::File) { ret_stdcall(ctx, 16, 0xFFFFFFFFu); return; }
    int64_t hi = hi_ptr ? static_cast<int32_t>(rd32(ctx->mem, hi_ptr)) : 0;
    int64_t off = (hi << 32) | static_cast<uint32_t>(lo);
#ifdef _WIN32
    std::lock_guard<std::mutex> flk(h->mtx);
    DWORD move_m = (method == 1) ? FILE_CURRENT : (method == 2 ? FILE_END : FILE_BEGIN);
    LARGE_INTEGER li{}, new_pos{};
    li.QuadPart = off;
    if (!::SetFilePointerEx(h->os_file, li, &new_pos, move_m)) { ret_stdcall(ctx, 16, 0xFFFFFFFFu); return; }
    uint64_t res = static_cast<uint64_t>(new_pos.QuadPart);
#else
    int whence = (method == 1) ? SEEK_CUR : (method == 2 ? SEEK_END : SEEK_SET);
    off_t r = ::lseek(h->fd, static_cast<off_t>(off), whence);
    if (r < 0) { ret_stdcall(ctx, 16, 0xFFFFFFFFu); return; }
    uint64_t res = static_cast<uint64_t>(r);
#endif
    if (hi_ptr) wr32(ctx->mem, hi_ptr, static_cast<uint32_t>(res >> 32));
    ret_stdcall(ctx, 16, static_cast<uint32_t>(res & 0xFFFFFFFFu));
}

void k32_GetFileSize(CpuCtx* ctx) {
    auto* h = get_handle(arg32(ctx, 0));
    uint32_t hi_ptr = arg32(ctx, 1);
    if (!h || h->kind != HandleKind::File) { ret_stdcall(ctx, 8, 0xFFFFFFFFu); return; }
#ifdef _WIN32
    LARGE_INTEGER li{};
    if (!::GetFileSizeEx(h->os_file, &li)) { ret_stdcall(ctx, 8, 0xFFFFFFFFu); return; }
    uint64_t sz = static_cast<uint64_t>(li.QuadPart);
#else
    struct stat st{};
    if (::fstat(h->fd, &st) != 0) { ret_stdcall(ctx, 8, 0xFFFFFFFFu); return; }
    uint64_t sz = static_cast<uint64_t>(st.st_size);
#endif
    if (hi_ptr) wr32(ctx->mem, hi_ptr, static_cast<uint32_t>(sz >> 32));
    ret_stdcall(ctx, 8, static_cast<uint32_t>(sz & 0xFFFFFFFFu));
}

void k32_SetEndOfFile(CpuCtx* ctx) {
    auto* h = get_handle(arg32(ctx, 0));
    if (!h || h->kind != HandleKind::File) { ret_stdcall(ctx, 4, 0); return; }
#ifdef _WIN32
    std::lock_guard<std::mutex> flk(h->mtx);
    ret_stdcall(ctx, 4, ::SetEndOfFile(h->os_file) ? 1u : 0u);
#else
    off_t pos = ::lseek(h->fd, 0, SEEK_CUR);
    ret_stdcall(ctx, 4, (pos >= 0 && ::ftruncate(h->fd, pos) == 0) ? 1u : 0u);
#endif
}

void k32_FlushFileBuffers(CpuCtx* ctx) {
    if (auto* h = get_handle(arg32(ctx, 0))) {
#ifdef _WIN32
        if (h->kind == HandleKind::File && h->os_file != INVALID_HANDLE_VALUE) ::FlushFileBuffers(h->os_file);
#else
        if (h->kind == HandleKind::File && h->fd >= 0) ::fsync(h->fd);
#endif
    }
    ret_stdcall(ctx, 4, 1);
}

void k32_CloseHandle(CpuCtx* ctx) {
    uint32_t hid = arg32(ctx, 0);
    WinHandle* h = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_handle_mtx);
        auto it = g_handles.find(hid);
        if (it != g_handles.end()) {
            h = it->second;
            g_handles.erase(it);
        }
    }
    if (h) {
#ifdef _WIN32
        if (h->kind == HandleKind::File && h->os_file != INVALID_HANDLE_VALUE) ::CloseHandle(h->os_file);
#else
        if (h->kind == HandleKind::File && h->fd >= 0) ::close(h->fd);
#endif
        if (h->kind == HandleKind::Thread && h->th) {
            if (h->th->joinable()) h->th->detach();
            delete h->th;
            h->th = nullptr;
        }
        release_handle(h);
        ret_stdcall(ctx, 4, 1);
        return;
    }
    ret_stdcall(ctx, 4, 0);
}

void k32_GetFileAttributesA(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    if (!name) { ret_stdcall(ctx, 4, 0xFFFFFFFFu); return; }
    std::string p = translate_guest_path(name);
    std::error_code ec;
    auto st = std::filesystem::status(p, ec);
    if (ec || !std::filesystem::exists(st) || mods_hide_game_file(p)) {
        ctx->last_error = 2;
        ret_stdcall(ctx, 4, 0xFFFFFFFFu);
        return;
    }
    ret_stdcall(ctx, 4, std::filesystem::is_directory(st) ? 0x10u : 0x80u);
}

void k32_DeleteFileA(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    if (!name) { ret_stdcall(ctx, 4, 0); return; }
    std::error_code ec;
    bool ok = std::filesystem::remove(translate_guest_path(name), ec);
    ret_stdcall(ctx, 4, (!ec && ok) ? 1u : 0u);
}
void k32_MoveFileA(CpuCtx* ctx) {
    const char* a = arg_cstr(ctx, 0);
    const char* b = arg_cstr(ctx, 1);
    if (!a || !b) { ret_stdcall(ctx, 8, 0); return; }
    std::error_code ec;
    std::filesystem::rename(translate_guest_path(a), translate_guest_path(b), ec);
    ret_stdcall(ctx, 8, ec ? 0u : 1u);
}
void k32_CreateDirectoryA(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    if (!name) { ret_stdcall(ctx, 8, 0); return; }
    std::error_code ec;
    std::filesystem::create_directories(translate_guest_path(name), ec);
    ret_stdcall(ctx, 8, ec ? 0u : 1u);
}

void k32_FindFirstFileA(CpuCtx* ctx) {
    const char* pat = arg_cstr(ctx, 0);
    uint32_t data_va = arg32(ctx, 1);
    if (!pat || !data_va) { ret_stdcall(ctx, 8, 0xFFFFFFFFu); return; }
    std::string p = translate_guest_path(pat);
    std::filesystem::path fp(p);
    std::filesystem::path dir = fp.parent_path();
    std::string glob = fp.filename().string();
    if (dir.empty()) dir = get_config().game_dir;

    auto* h = new WinHandle();
    h->kind = HandleKind::Find;
    std::error_code ec;
    if (std::filesystem::is_directory(dir, ec)) {
        for (const auto& ent : std::filesystem::directory_iterator(dir, ec)) {
            if (platform_wildcard_match(glob.c_str(), ent.path().filename().string().c_str()) &&
                !mods_hide_game_file(ent.path().string())) {
                h->find_entries.push_back(ent);
            }
        }
    }
    if (h->find_entries.empty()) {
        std::fprintf(stderr, "[scarborough fs] FindFirstFileA MISS: '%s' -> dir='%s' glob='%s'\n", pat, dir.string().c_str(), glob.c_str());
        delete h;
        ctx->last_error = 2;
        ret_stdcall(ctx, 8, 0xFFFFFFFFu);
        return;
    }
    std::fprintf(stderr, "[scarborough fs] FindFirstFileA OK: '%s' (%zu matches)\n", pat, h->find_entries.size());
    fill_find_data(ctx->mem, data_va, h->find_entries[0]);
    h->find_idx = 1;
    ret_stdcall(ctx, 8, alloc_handle(h));
}
void k32_FindNextFileA(CpuCtx* ctx) {
    auto* h = get_handle(arg32(ctx, 0));
    uint32_t data_va = arg32(ctx, 1);
    if (!h || h->kind != HandleKind::Find || h->find_idx >= h->find_entries.size()) {
        ctx->last_error = 18; // ERROR_NO_MORE_FILES
        ret_stdcall(ctx, 8, 0);
        return;
    }
    fill_find_data(ctx->mem, data_va, h->find_entries[h->find_idx++]);
    ret_stdcall(ctx, 8, 1);
}
void k32_FindClose(CpuCtx* ctx) {
    k32_CloseHandle(ctx);
}

// ---------------- Paths / Modules / Dynamic Loading ----------------
void k32_GetModuleFileNameA(CpuCtx* ctx) {
    uint32_t buf_va = arg32(ctx, 1);
    uint32_t nsize = arg32(ctx, 2);
    std::string p = platform_to_guest_win_path(get_config().exe_path);
    uint32_t len = static_cast<uint32_t>(std::min<size_t>(p.size(), nsize > 0 ? nsize - 1 : 0));
    if (buf_va && nsize > 0) {
        std::memcpy(ctx->mem + buf_va, p.c_str(), len);
        ctx->mem[buf_va + len] = 0;
    }
    ret_stdcall(ctx, 12, len);
}
void k32_GetCurrentDirectoryA(CpuCtx* ctx) {
    uint32_t nsize = arg32(ctx, 0);
    uint32_t buf_va = arg32(ctx, 1);
    std::string p = platform_to_guest_win_path(get_config().game_dir);
    uint32_t len = static_cast<uint32_t>(std::min<size_t>(p.size(), nsize > 0 ? nsize - 1 : 0));
    if (buf_va && nsize > 0) {
        std::memcpy(ctx->mem + buf_va, p.c_str(), len);
        ctx->mem[buf_va + len] = 0;
    }
    ret_stdcall(ctx, 8, len);
}
void k32_SetCurrentDirectoryA(CpuCtx* ctx) {
    ret_stdcall(ctx, 4, 1);
}
void k32_GetSystemDirectoryA(CpuCtx* ctx) {
    uint32_t buf_va = arg32(ctx, 0);
    uint32_t nsize = arg32(ctx, 1);
    const char* s = "C:\\Windows\\System32";
    uint32_t len = static_cast<uint32_t>(std::min<size_t>(std::strlen(s), nsize > 0 ? nsize - 1 : 0));
    if (buf_va && nsize > 0) {
        std::memcpy(ctx->mem + buf_va, s, len);
        ctx->mem[buf_va + len] = 0;
    }
    ret_stdcall(ctx, 8, len);
}
void k32_ExpandEnvironmentStringsA(CpuCtx* ctx) {
    const char* src = arg_cstr(ctx, 0);
    uint32_t dst_va = arg32(ctx, 1);
    uint32_t nsize  = arg32(ctx, 2);
    std::string s = src ? src : "";
    uint32_t len = static_cast<uint32_t>(std::min<size_t>(s.size(), nsize > 0 ? nsize - 1 : 0));
    if (dst_va && nsize > 0) {
        std::memcpy(ctx->mem + dst_va, s.c_str(), len);
        ctx->mem[dst_va + len] = 0;
    }
    ret_stdcall(ctx, 12, static_cast<uint32_t>(s.size() + 1));
}
void k32_GetModuleHandleA(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    ret_stdcall(ctx, 4, get_or_load_module(name));
}
void k32_LoadLibraryA(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    ret_stdcall(ctx, 4, get_or_load_module(name));
}
void k32_LoadLibraryExA(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    ret_stdcall(ctx, 12, get_or_load_module(name));
}
void k32_FreeLibrary(CpuCtx* ctx) {
    ret_stdcall(ctx, 4, 1);
}
void k32_GetProcAddress(CpuCtx* ctx) {
    uint32_t hmod = arg32(ctx, 0);
    uint32_t proc_arg = arg32(ctx, 1);
    std::string dll = module_name_from_handle(hmod);
    HostFunc fn = nullptr;
    std::string sym_label;
    if (proc_arg < 0x10000u) {
        fn = lookup_dll_ordinal(dll.c_str(), static_cast<uint16_t>(proc_arg));
        sym_label = dll + "!Ord(" + std::to_string(proc_arg) + ")";
    } else {
        const char* name = reinterpret_cast<const char*>(ctx->mem + proc_arg);
        fn = lookup_dll_export(dll.c_str(), name);
        sym_label = dll + "!" + name;
    }
    if (!fn) {
        std::fprintf(stderr, "[scarborough] GetProcAddress miss: %s\n", sym_label.c_str());
        ret_stdcall(ctx, 8, 0);
        return;
    }
    char* label_copy = new char[sym_label.size() + 1];
    std::memcpy(label_copy, sym_label.c_str(), sym_label.size() + 1);
    uint32_t va = register_host_thunk(label_copy, fn);
    ret_stdcall(ctx, 8, va);
}

// ---------------- Threads / Misc ----------------
// The game joins its threads with OpenThread(tid) + WaitForSingleObject + CloseHandle, and frees
// what the thread uses right after, so the handle has to be one that can really be waited on.
void k32_OpenThread(CpuCtx* ctx) {
    auto* h = new WinHandle();
    h->kind = HandleKind::ThreadRef;
    h->tid = arg32(ctx, 2);
    ret_stdcall(ctx, 12, alloc_handle(h));
}
void k32_SuspendThread(CpuCtx* ctx) { ret_stdcall(ctx, 4, 0); }
void k32_ResumeThread(CpuCtx* ctx) {
    if (auto* h = get_handle(arg32(ctx, 0))) {
        std::lock_guard<std::mutex> lk(h->mtx);
        h->suspended = false;
        h->cv.notify_all();
    }
    ret_stdcall(ctx, 4, 1);
}
// shortcut: the thread is not stopped, only reported as ended so a wait that follows returns.
// Upgrade if the game ever relies on a terminated thread really stopping.
void k32_TerminateThread(CpuCtx* ctx) {
    if (auto* h = get_handle(arg32(ctx, 0))) mark_thread_dead(h->tid);
    ret_stdcall(ctx, 8, 1);
}
void k32_GetExitCodeThread(CpuCtx* ctx) {
    auto* h = get_handle(arg32(ctx, 0));
    uint32_t p = arg32(ctx, 1);
    if (p) wr32(ctx->mem, p, h ? h->exit_code : 0);
    ret_stdcall(ctx, 8, 1);
}
void k32_SetThreadPriority(CpuCtx* ctx) { ret_stdcall(ctx, 8, 1); }
void k32_GetThreadPriority(CpuCtx* ctx) { ret_stdcall(ctx, 4, 0); }
void k32_SetThreadPriorityBoost(CpuCtx* ctx) { ret_stdcall(ctx, 8, 1); }
void k32_SetThreadAffinityMask(CpuCtx* ctx) { ret_stdcall(ctx, 8, 1); }
void k32_GetProcessAffinityMask(CpuCtx* ctx) {
    uint32_t pm = arg32(ctx, 1);
    uint32_t sm = arg32(ctx, 2);
    if (pm) wr32(ctx->mem, pm, 0xFFu);
    if (sm) wr32(ctx->mem, sm, 0xFFu);
    ret_stdcall(ctx, 12, 1);
}

void k32_lstrlenA(CpuCtx* ctx) {
    const char* s = arg_cstr(ctx, 0);
    ret_stdcall(ctx, 4, s ? static_cast<uint32_t>(std::strlen(s)) : 0u);
}
void k32_FormatMessageA(CpuCtx* ctx) { ret_stdcall(ctx, 28, 0); }
void k32_VerifyVersionInfoA(CpuCtx* ctx) { ret_stdcall(ctx, 12, 1); }
void k32_VerSetConditionMask(CpuCtx* ctx) { ret_stdcall64(ctx, 16, arg64(ctx, 0)); }
void k32_PeekNamedPipe(CpuCtx* ctx) { ret_stdcall(ctx, 24, 0); }
void k32_SetUnhandledExceptionFilter(CpuCtx* ctx) { ret_stdcall(ctx, 4, 0); }
void k32_UnhandledExceptionFilter(CpuCtx* ctx) { ret_stdcall(ctx, 4, 1); }
void k32_RaiseException(CpuCtx* ctx) {
    uint32_t code = arg32(ctx, 0);
    std::fprintf(stderr, "[scarborough] RaiseException(0x%08x)\n", code);
    ret_stdcall(ctx, 16, 0);
}
void k32_TerminateProcess(CpuCtx* ctx) {
    uint32_t code = arg32(ctx, 1);
    std::fprintf(stderr, "[scarborough] TerminateProcess(%u)\n", code);
    std::exit(static_cast<int>(code));
}
void k32_CreateProcessA(CpuCtx* ctx) { ret_stdcall(ctx, 40, 0); }
void k32_GetExitCodeProcess(CpuCtx* ctx) {
    if (uint32_t p = arg32(ctx, 1)) wr32(ctx->mem, p, 0);
    ret_stdcall(ctx, 8, 1);
}

} // namespace

// Exported helper for _beginthread / _beginthreadex in crt_msvcr100.cpp
uint32_t spawn_guest_thread(uint32_t entry_va, uint32_t param, uint32_t stack_size, bool stdcall, bool suspended, uint32_t* out_tid) {
    auto region = get_memory().alloc_thread_region(stack_size ? std::max(stack_size, 1024u * 1024u) : 4u * 1024u * 1024u);
    auto* h = new WinHandle();
    h->kind = HandleKind::Thread;
    h->tid = region.tid;
    h->suspended = suspended;
    h->refs = 2; // the handle table's and the thread's
    if (out_tid) *out_tid = region.tid;

    uint32_t handle_id = alloc_handle(h);
    { std::lock_guard<std::mutex> lk(g_live_mtx); g_live_tids.insert(region.tid); }
    h->th = new std::thread([h, region, entry_va, param, stdcall]() {
        if (h->suspended) {
            std::unique_lock<std::mutex> lk(h->mtx);
            h->cv.wait(lk, [&]() { return !h->suspended; });
        }
        CpuCtx tctx{};
        tctx.mem = get_memory().base;
        tctx.esp = region.stack_base;
        tctx.ebp = region.stack_base;
        tctx.fs_base = region.teb_va;
        tctx.thread_id = region.tid;
        set_current_ctx(&tctx);

        try {
            uint32_t ret = stdcall
                ? guest_call_stdcall(&tctx, entry_va, &param, 1)
                : guest_call_cdecl(&tctx, entry_va, &param, 1);
            h->exit_code = ret;
        } catch (const GuestThreadExit& e) {
            h->exit_code = e.exit_code;
        }
        // every scene change starts a few threads, so without this the stack space runs out after enough restarts (#71)
        get_memory().free_thread_region(region);
        mark_thread_dead(region.tid);
        release_handle(h);
    });
    return handle_id;
}

void register_kernel32_shims() {
#define K32(name) register_dll_export("kernel32.dll", #name, &k32_##name)
    K32(DecodePointer);
    K32(EncodePointer);
    K32(ExpandEnvironmentStringsA);
    K32(GetStdHandle);
    K32(GetFileType);
    K32(WaitForMultipleObjects);
    K32(PeekNamedPipe);
    K32(InterlockedCompareExchange);
    K32(GetCurrentProcessId);
    K32(FormatMessageA);
    K32(GetSystemDirectoryA);
    K32(VerSetConditionMask);
    K32(VerifyVersionInfoA);
    K32(SetLastError);
    K32(WaitForSingleObject);
    K32(SuspendThread);
    K32(HeapSetInformation);
    K32(GetStartupInfoW);
    K32(SetUnhandledExceptionFilter);
    K32(IsProcessorFeaturePresent);
    K32(OpenThread);
    K32(ResumeThread);
    K32(GetCurrentThreadId);
    K32(Sleep);
    K32(WriteFile);
    K32(GetSystemTimeAsFileTime);
    K32(DeleteCriticalSection);
    K32(InitializeCriticalSection);
    K32(SetCriticalSectionSpinCount);
    K32(GetModuleFileNameA);
    K32(GetModuleHandleA);
    K32(LoadLibraryA);
    K32(GetProcAddress);
    K32(SleepEx);
    K32(InterlockedDecrement);
    K32(InterlockedIncrement);
    K32(IsDebuggerPresent);
    K32(SetCurrentDirectoryA);
    K32(GetCurrentDirectoryA);
    K32(lstrlenA);
    K32(CreateProcessA);
    K32(GetExitCodeProcess);
    K32(CloseHandle);
    K32(LeaveCriticalSection);
    K32(EnterCriticalSection);
    K32(GlobalMemoryStatusEx);
    K32(HeapDestroy);
    K32(HeapAlloc);
    K32(HeapFree);
    K32(QueryPerformanceCounter);
    K32(QueryPerformanceFrequency);
    K32(TerminateProcess);
    K32(UnhandledExceptionFilter);
    K32(TerminateThread);
    K32(SetThreadPriorityBoost);
    K32(SetThreadPriority);
    K32(FreeLibrary);
    K32(GetExitCodeThread);
    K32(GetSystemInfo);
    K32(SetEndOfFile);
    K32(MoveFileA);
    K32(SetFilePointer);
    K32(FlushFileBuffers);
    K32(GetFileAttributesA);
    K32(CreateEventA);
    K32(SetEvent);
    K32(ResetEvent);
    K32(InterlockedExchange);
    K32(InterlockedExchangeAdd);
    K32(LoadLibraryExA);
    K32(CreateFileA);
    K32(SetThreadAffinityMask);
    K32(GetCurrentThread);
    K32(GetThreadPriority);
    K32(GetCurrentProcess);
    K32(GetProcessAffinityMask);
    K32(RaiseException);
    K32(GetTickCount);
    K32(DeleteFileA);
    K32(CreateDirectoryA);
    K32(GetOverlappedResult);
    K32(GetLastError);
    K32(GetFileSize);
    K32(GlobalAlloc);
    K32(GlobalSize);
    K32(ReadFile);
    K32(GlobalFree);
    K32(FindFirstFileA);
    K32(FindNextFileA);
    K32(FindClose);
    K32(ReleaseSemaphore);
    K32(CreateSemaphoreA);
    K32(GetLocalTime);
    K32(HeapCreate);
#undef K32
}

} // namespace scarborough

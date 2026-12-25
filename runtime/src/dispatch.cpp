#include "scarborough/dispatch.h"
#include "scarborough/memory.h"
#include "scarborough/runtime.h"

#include <algorithm>
#include <cctype>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

#ifndef _WIN32
#include <dlfcn.h>
#include <execinfo.h>
#endif

namespace scarborough {

namespace {

// 2-level O(1) page table for guest .text functions (0x00400000 .. 0x01000000 = 12 MB)
constexpr uint32_t GUEST_CODE_MIN = 0x00400000u;
constexpr uint32_t GUEST_CODE_MAX = 0x01000000u;
constexpr uint32_t PAGE_BITS      = 12;
constexpr uint32_t PAGE_SIZE      = 1u << PAGE_BITS;
constexpr uint32_t NUM_PAGES      = (GUEST_CODE_MAX - GUEST_CODE_MIN) >> PAGE_BITS;

GuestFunc* g_guest_pages[NUM_PAGES] = {};
// host address range of the lifted functions (not of the runtime's hooks), for the crash report
uintptr_t g_lifted_lo = UINTPTR_MAX;
uintptr_t g_lifted_hi = 0;

void set_guest_function(uint32_t va, GuestFunc fn) {
    if (va < GUEST_CODE_MIN || va >= GUEST_CODE_MAX) return;
    uint32_t off  = va - GUEST_CODE_MIN;
    uint32_t page = off >> PAGE_BITS;
    uint32_t idx  = off & (PAGE_SIZE - 1);
    if (!g_guest_pages[page]) {
        g_guest_pages[page] = new GuestFunc[PAGE_SIZE]{};
    }
    g_guest_pages[page][idx] = fn;
}

struct HostThunk {
    HostFunc    fn   = nullptr;
    const char* name = nullptr;
};

constexpr uint32_t MAX_HOST_THUNKS = 65536;
HostThunk g_host_thunks[MAX_HOST_THUNKS] = {};
uint32_t  g_next_host_idx = 1;
std::mutex g_dispatch_mutex;

// Dynamic DLL export registry
std::unordered_map<std::string, HostFunc> g_dll_exports;
std::unordered_map<std::string, HostFunc> g_dll_ordinals;
std::unordered_map<std::string, uint32_t> g_dll_data;

std::string to_lower_str(const char* s) {
    std::string r(s ? s : "");
    for (char& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return r;
}

thread_local CpuCtx* tls_current_ctx = nullptr;
RuntimeConfig g_config;

std::mutex g_warn_mutex;
std::unordered_map<std::string, int> g_warn_counts;

// Guest registers and stack top of the crashing thread (null on host-only threads: audio, Steam, the GPU driver).
void print_guest_ctx(CpuCtx* ctx) {
    if (!ctx) return;
    std::fprintf(stderr, "TID=%u LastEIP=0x%08x\n", ctx->thread_id, ctx->eip);
    std::fprintf(stderr, "EAX=%08x ECX=%08x EDX=%08x EBX=%08x\n", ctx->eax, ctx->ecx, ctx->edx, ctx->ebx);
    std::fprintf(stderr, "ESP=%08x EBP=%08x ESI=%08x EDI=%08x FS=%08x\n", ctx->esp, ctx->ebp, ctx->esi, ctx->edi, ctx->fs_base);
    if (ctx->esp >= 0x70000000u && ctx->esp < 0x7FF00000u) {
        std::fprintf(stderr, "Guest stack top (12 DWORDs):\n");
        for (int i = 0; i < 12; ++i) {
            uint32_t v = rd32(ctx->mem, ctx->esp + i * 4u);
            std::fprintf(stderr, "  [esp+0x%02x] = 0x%08x%s\n", i * 4, v,
                         (v >= 0x401000u && v < 0xd9c000u) ? "  <-- .text" : "");
        }
    }
}

constexpr int MAX_CRASH_FRAMES = 48;

// The host call stack as module+offset, and for frames in lifted code the guest function they belong to. LastEIP only
// moves at import and indirect calls, so without this a crash in lifted code cannot be placed.
void print_host_frames(void* const* pcs, int n) {
    uintptr_t fn_at[MAX_CRASH_FRAMES] = {};
    uint32_t  va_at[MAX_CRASH_FRAMES] = {};
    uintptr_t at[MAX_CRASH_FRAMES];
    // every frame but the first holds a return address, which can be the first byte of the next function
    for (int k = 0; k < n; ++k) at[k] = reinterpret_cast<uintptr_t>(pcs[k]) - (k ? 1 : 0);
    for (uint32_t page = 0; page < NUM_PAGES; ++page) {
        GuestFunc* tbl = g_guest_pages[page];
        if (!tbl) continue;
        for (uint32_t i = 0; i < PAGE_SIZE; ++i) {
            uintptr_t fn = reinterpret_cast<uintptr_t>(tbl[i]);
            if (fn < g_lifted_lo || fn > g_lifted_hi) continue; // a hook in the runtime
            for (int k = 0; k < n; ++k) {
                if (fn <= at[k] && fn > fn_at[k]) {
                    fn_at[k] = fn;
                    va_at[k] = GUEST_CODE_MIN + (page << PAGE_BITS) + i;
                }
            }
        }
    }
    std::fprintf(stderr, "Host call stack:\n");
    for (int k = 0; k < n; ++k) {
        char path[512] = "?";
        uintptr_t mod_base = 0;
#ifdef _WIN32
        HMODULE mod = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCSTR>(pcs[k]), &mod) && mod) {
            mod_base = reinterpret_cast<uintptr_t>(mod);
            if (!GetModuleFileNameA(mod, path, sizeof(path))) std::strcpy(path, "?");
        }
#else
        Dl_info info{};
        if (dladdr(pcs[k], &info) && info.dli_fname) {
            mod_base = reinterpret_cast<uintptr_t>(info.dli_fbase);
            std::snprintf(path, sizeof(path), "%s", info.dli_fname);
        }
#endif
        const char* name = path;
        for (const char* c = path; *c; ++c) if (*c == '/' || *c == '\\') name = c + 1;
        std::fprintf(stderr, "  #%-2d %s+0x%zx", k, name, static_cast<size_t>(reinterpret_cast<uintptr_t>(pcs[k]) - mod_base));
        // the last lifted function has no end address, so allow the largest one's size past it
        if (fn_at[k] && at[k] < g_lifted_hi + 0x100000u) {
            std::fprintf(stderr, "  sub_%08x+0x%zx", va_at[k], static_cast<size_t>(at[k] - fn_at[k]));
        }
        std::fprintf(stderr, "\n");
    }
}

#ifdef _WIN32
LONG WINAPI crash_exception_handler(EXCEPTION_POINTERS* ep) {
    auto& mem = get_memory();
    uintptr_t base = reinterpret_cast<uintptr_t>(mem.base);
    EXCEPTION_RECORD* rec = ep ? ep->ExceptionRecord : nullptr;
    DWORD code = rec ? rec->ExceptionCode : 0;
    uintptr_t fault = (rec && rec->NumberParameters >= 2)
                          ? static_cast<uintptr_t>(rec->ExceptionInformation[1])
                          : reinterpret_cast<uintptr_t>(rec ? rec->ExceptionAddress : nullptr);
    int64_t guest_va = static_cast<int64_t>(fault) - static_cast<int64_t>(base);

    std::fprintf(stderr, "\n================ SCARBOROUGH CRASH DIAGNOSTIC ================\n");
    std::fprintf(stderr, "Win32 Exception 0x%08lx at host=%p",
                 static_cast<unsigned long>(code), reinterpret_cast<void*>(fault));
    if (fault >= base && fault < base + (1ULL << 32)) {
        std::fprintf(stderr, " -> GUEST VA = 0x%08x\n", static_cast<uint32_t>(guest_va));
    } else {
        std::fprintf(stderr, " (outside guest 4GiB arena, base=%p)\n", mem.base);
    }
    if (rec && rec->NumberParameters >= 2) {
        ULONG_PTR kind = rec->ExceptionInformation[0];
        std::fprintf(stderr, "Access: %s, code at %p\n", kind == 0 ? "read" : kind == 1 ? "write" : "execute",
                     rec->ExceptionAddress);
    }
    print_guest_ctx(tls_current_ctx);
#if defined(_M_X64) || defined(__x86_64__)
    if (ep && ep->ContextRecord) {
        CONTEXT c = *ep->ContextRecord;
        void* pcs[MAX_CRASH_FRAMES];
        int n = 0;
        while (n < MAX_CRASH_FRAMES && c.Rip) {
            pcs[n++] = reinterpret_cast<void*>(c.Rip);
            DWORD64 image = 0;
            if (PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(c.Rip, &image, nullptr)) {
                void* handler_data = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, rf, &c, &handler_data, &establisher, nullptr);
            } else {
                // no unwind data: a leaf function, or a call through a bad pointer, so the return address is at RSP
                if (IsBadReadPtr(reinterpret_cast<void*>(c.Rsp), 8)) break;
                c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
                c.Rsp += 8;
            }
        }
        print_host_frames(pcs, n);
    }
#endif
    std::fprintf(stderr, "==============================================================\n");
    std::fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}
#else
void crash_signal_handler(int sig, siginfo_t* info, void* /*ucontext*/) {
    auto& mem = get_memory();
    uintptr_t fault = reinterpret_cast<uintptr_t>(info->si_addr);
    uintptr_t base  = reinterpret_cast<uintptr_t>(mem.base);
    int64_t   guest_va = static_cast<int64_t>(fault) - static_cast<int64_t>(base);

    std::fprintf(stderr, "\n================ SCARBOROUGH CRASH DIAGNOSTIC ================\n");
    std::fprintf(stderr, "Signal %d (%s) at host=%p", sig, strsignal(sig), info->si_addr);
    if (fault >= base && fault < base + (1ULL << 32)) {
        std::fprintf(stderr, " -> GUEST VA = 0x%08x\n", static_cast<uint32_t>(guest_va));
    } else {
        std::fprintf(stderr, " (outside guest 4GiB arena, base=%p)\n", mem.base);
    }

    print_guest_ctx(tls_current_ctx);
    void* pcs[MAX_CRASH_FRAMES];
    print_host_frames(pcs, backtrace(pcs, MAX_CRASH_FRAMES));
    std::fprintf(stderr, "==============================================================\n");
    std::fflush(stderr);
    std::_Exit(128 + sig);
}
#endif

} // namespace

const RuntimeConfig& get_config() { return g_config; }
RuntimeConfig& get_config_mut() { return g_config; }

CpuCtx* get_current_ctx() { return tls_current_ctx; }
void set_current_ctx(CpuCtx* ctx) { tls_current_ctx = ctx; }

void install_crash_handler() {
#ifdef _WIN32
    SetUnhandledExceptionFilter(&crash_exception_handler);
#else
    struct sigaction sa{};
    sa.sa_sigaction = crash_signal_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS,  &sa, nullptr);
    sigaction(SIGFPE,  &sa, nullptr);
    sigaction(SIGILL,  &sa, nullptr);
#endif
}

void register_guest_function(uint32_t va, GuestFunc fn) {
    set_guest_function(va, fn);
    g_lifted_lo = std::min(g_lifted_lo, reinterpret_cast<uintptr_t>(fn));
    g_lifted_hi = std::max(g_lifted_hi, reinterpret_cast<uintptr_t>(fn));
}

GuestFunc register_guest_hook(uint32_t va, GuestFunc hook_fn) {
    GuestFunc prev = lookup_guest_function(va);
    set_guest_function(va, hook_fn);
    return prev;
}

GuestFunc lookup_guest_function(uint32_t va) {
    if (va < GUEST_CODE_MIN || va >= GUEST_CODE_MAX) return nullptr;
    uint32_t off  = va - GUEST_CODE_MIN;
    uint32_t page = off >> PAGE_BITS;
    GuestFunc* tbl = g_guest_pages[page];
    return tbl ? tbl[off & (PAGE_SIZE - 1)] : nullptr;
}

uint32_t register_host_thunk(const char* name, HostFunc fn) {
    std::lock_guard<std::mutex> lock(g_dispatch_mutex);
    uint32_t idx = g_next_host_idx++;
    if (idx >= MAX_HOST_THUNKS) {
        std::fprintf(stderr, "[scarborough] Out of host thunk slots!\n");
        std::abort();
    }
    g_host_thunks[idx] = HostThunk{ fn, name };
    return HOST_BRIDGE_BASE + idx * 4u;
}

uint32_t register_host_thunk_at(uint32_t synthetic_va, const char* name, HostFunc fn) {
    std::lock_guard<std::mutex> lock(g_dispatch_mutex);
    uint32_t idx = (synthetic_va - HOST_BRIDGE_BASE) >> 2;
    if (idx >= MAX_HOST_THUNKS) return 0;
    g_host_thunks[idx] = HostThunk{ fn, name };
    if (idx >= g_next_host_idx) g_next_host_idx = idx + 1;
    return synthetic_va;
}

const char* lookup_host_thunk_name(uint32_t synthetic_va) {
    if (synthetic_va < HOST_BRIDGE_BASE) return nullptr;
    uint32_t idx = (synthetic_va - HOST_BRIDGE_BASE) >> 2;
    if (idx >= MAX_HOST_THUNKS) return nullptr;
    return g_host_thunks[idx].name;
}

void dispatch_call(CpuCtx* __restrict ctx, uint32_t target_va) {
    if (target_va >= HOST_BRIDGE_BASE) {
        uint32_t idx = (target_va - HOST_BRIDGE_BASE) >> 2;
        if (idx < MAX_HOST_THUNKS && g_host_thunks[idx].fn) {
            if (g_config.trace_api) {
                uint32_t ret_va = rd32(ctx->mem, ctx->esp);
                std::fprintf(stderr, "[api T%u] %s (ret=0x%08x, a0=0x%08x, a1=0x%08x, a2=0x%08x)\n",
                             ctx->thread_id, g_host_thunks[idx].name ? g_host_thunks[idx].name : "?",
                             ret_va, arg32(ctx, 0), arg32(ctx, 1), arg32(ctx, 2));
            }
            g_host_thunks[idx].fn(ctx);
            return;
        }
        std::fprintf(stderr, "[scarborough] FATAL: invalid host thunk 0x%08x (from eip=0x%08x)\n", target_va, ctx->eip);
        std::abort();
    }

    GuestFunc fn = lookup_guest_function(target_va);
    if (fn) {
        fn(ctx);
        return;
    }

    uint32_t ret_va = rd32(ctx->mem, ctx->esp);
    std::fprintf(stderr, "[scarborough] FATAL: unknown guest function 0x%08x (called from 0x%08x, ret=0x%08x)\n",
                 target_va, ctx->eip, ret_va);
    std::abort();
}

void dispatch_tail(CpuCtx* __restrict ctx, uint32_t target_va) {
    dispatch_call(ctx, target_va);
}

uint32_t guest_call_stdcall(CpuCtx* ctx, uint32_t func_va, const uint32_t* args, uint32_t num_args) {
    for (int i = static_cast<int>(num_args) - 1; i >= 0; --i) {
        push32(ctx, args[i]);
    }
    push32(ctx, GUEST_SENTINEL_RET);
    dispatch_call(ctx, func_va);
    return ctx->eax;
}

uint32_t guest_call_cdecl(CpuCtx* ctx, uint32_t func_va, const uint32_t* args, uint32_t num_args) {
    uint32_t saved_esp = ctx->esp;
    for (int i = static_cast<int>(num_args) - 1; i >= 0; --i) {
        push32(ctx, args[i]);
    }
    push32(ctx, GUEST_SENTINEL_RET);
    dispatch_call(ctx, func_va);
    ctx->esp = saved_esp;
    return ctx->eax;
}

uint32_t guest_call_thiscall(CpuCtx* ctx, uint32_t func_va, uint32_t this_ptr, const uint32_t* args, uint32_t num_args) {
    uint32_t saved_ecx = ctx->ecx;
    ctx->ecx = this_ptr;
    for (int i = static_cast<int>(num_args) - 1; i >= 0; --i) {
        push32(ctx, args[i]);
    }
    push32(ctx, GUEST_SENTINEL_RET);
    dispatch_call(ctx, func_va);
    ctx->ecx = saved_ecx;
    return ctx->eax;
}

void report_unimplemented_host(CpuCtx* ctx, const char* name) {
    std::lock_guard<std::mutex> lock(g_warn_mutex);
    int& cnt = g_warn_counts[name ? name : "?"];
    ++cnt;
    if (cnt <= 3) {
        uint32_t ret_va = rd32(ctx->mem, ctx->esp);
        std::fprintf(stderr, "[scarborough WARN] Unimplemented API: %s (ret=0x%08x, count=%d)\n",
                     name ? name : "?", ret_va, cnt);
    }
}

void register_dll_export(const char* dll_lower, const char* name, HostFunc fn) {
    std::string key = to_lower_str(dll_lower) + "!" + (name ? name : "");
    g_dll_exports[key] = fn;
}

void register_dll_ordinal(const char* dll_lower, uint16_t ordinal, HostFunc fn) {
    std::string key = to_lower_str(dll_lower) + "!#" + std::to_string(ordinal);
    g_dll_ordinals[key] = fn;
}

void register_dll_data(const char* dll_lower, const char* name, uint32_t guest_va) {
    std::string key = to_lower_str(dll_lower) + "!" + (name ? name : "");
    g_dll_data[key] = guest_va;
}

HostFunc lookup_dll_export(const char* dll, const char* name) {
    std::string key = to_lower_str(dll) + "!" + (name ? name : "");
    auto it = g_dll_exports.find(key);
    return it != g_dll_exports.end() ? it->second : nullptr;
}

HostFunc lookup_dll_ordinal(const char* dll, uint16_t ordinal) {
    std::string key = to_lower_str(dll) + "!#" + std::to_string(ordinal);
    auto it = g_dll_ordinals.find(key);
    return it != g_dll_ordinals.end() ? it->second : nullptr;
}

uint32_t lookup_dll_data(const char* dll, const char* name) {
    std::string key = to_lower_str(dll) + "!" + (name ? name : "");
    auto it = g_dll_data.find(key);
    return it != g_dll_data.end() ? it->second : 0;
}

static void stub_unimpl_cdecl(CpuCtx* ctx) {
    const char* name = "unknown";
    report_unimplemented_host(ctx, name);
    ret_cdecl(ctx, 0);
}

void register_iat_shims() {
    register_kernel32_shims();
    register_user32_shims();
    register_gdi_imm_shell_shims();
    register_crt_msvcr100_shims();
    register_crt_msvcp100_shims();
    register_steam_shims();
    register_input_shims();
    register_d3d9_shims();
    register_d3dx9_shims();
    register_xaudio2_shims();

    size_t count = 0;
    const IatSlotInfo* slots = get_iat_slots(&count);
    auto& mem = get_memory();

    size_t bound = 0, missing = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& s = slots[i];
        if (s.name) {
            if (uint32_t data_va = lookup_dll_data(s.dll, s.name)) {
                wr32(mem.base, s.iat_va, data_va);
                ++bound;
                continue;
            }
        }
        HostFunc fn = s.name ? lookup_dll_export(s.dll, s.name)
                             : lookup_dll_ordinal(s.dll, s.ordinal);
        std::string label = std::string(s.dll) + "!" +
                            (s.name ? std::string(s.name) : ("Ord(" + std::to_string(s.ordinal) + ")"));
        // Leak a permanent copy of the label string for diagnostics
        char* perm_label = new char[label.size() + 1];
        std::memcpy(perm_label, label.c_str(), label.size() + 1);
        if (fn) {
            uint32_t thunk_va = register_host_thunk(perm_label, fn);
            wr32(mem.base, s.iat_va, thunk_va);
            ++bound;
        } else {
            // Bind a diagnostic fallback that reports the exact missing import name!
            // Note: we encode the missing name in g_host_thunks[idx].name and look it up via a trampoline?
            // Even simpler: just bind stub_unimpl_cdecl and log at startup!
            uint32_t thunk_va = register_host_thunk(perm_label, stub_unimpl_cdecl);
            wr32(mem.base, s.iat_va, thunk_va);
            if (missing < 40) {
                std::fprintf(stderr, "[scarborough] Missing IAT shim: %s (slot 0x%08x)\n", perm_label, s.iat_va);
            }
            ++missing;
        }
    }
    std::fprintf(stderr, "[scarborough] IAT bound: %zu / %zu (%zu missing)\n", bound, count, missing);
}

#ifndef _WIN32
// Case-insensitive component-by-component lookup; components that match nothing are kept as they are.
static std::filesystem::path resolve_case_insensitive(const std::filesystem::path& path) {
    namespace fs = std::filesystem;
    fs::path cur = path.is_absolute() ? fs::path("/") : fs::path(g_config.game_dir);
    bool first = true;
    for (const auto& part : path) {
        if (first && part == "/") {
            first = false;
            continue;
        }
        first = false;
        fs::path next = cur / part;
        if (fs::exists(next)) {
            cur = next;
            continue;
        }
        // Scan directory for case-insensitive match
        std::string target_l = to_lower_str(part.string().c_str());
        bool matched = false;
        std::error_code ec;
        if (fs::is_directory(cur, ec)) {
            for (const auto& entry : fs::directory_iterator(cur, ec)) {
                if (to_lower_str(entry.path().filename().string().c_str()) == target_l) {
                    cur = entry.path();
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) {
            cur = next;
        }
    }
    return cur;
}
#endif

std::string translate_guest_path(const std::string& win_path) {
    namespace fs = std::filesystem;
    std::string p = win_path;
    for (char& c : p) {
        if (c == '\\') c = '/';
    }

    // Handle Windows drive prefix or absolute paths (e.g., C:/Users/... or Z:/home/...)
#ifdef _WIN32
    fs::path candidate;
    if (p.size() >= 2 && p[1] == ':') {
        candidate = fs::path(p);
    } else if (!p.empty() && p[0] == '/') {
        candidate = fs::path(p);
    } else {
        if (p.rfind("./", 0) == 0) p = p.substr(2);
        candidate = fs::path(g_config.game_dir) / p;
        if (!fs::exists(candidate)) {
            fs::path data_cand = fs::path(g_config.game_dir) / "data" / p;
            if (fs::exists(data_cand)) return data_cand.string();
        }
    }
    return candidate.string();
#else
    if (p.size() >= 2 && p[1] == ':') {
        if (p[0] == 'Z' || p[0] == 'z') {
            p = p.substr(2);
        } else {
            // Map C:/... into ~/.local/share/scarborough/drive_c/...
            p = (platform_data_dir() / "drive_c").string() + p.substr(2);
        }
    }

    // If relative path, resolve relative to game_dir (and fallback to game_dir/data)
    fs::path candidate, data_cand;
    if (!p.empty() && p[0] == '/') {
        candidate = p;
    } else {
        // Strip leading "./"
        if (p.rfind("./", 0) == 0) p = p.substr(2);
        candidate = fs::path(g_config.game_dir) / p;
        if (!fs::exists(candidate)) {
            data_cand = fs::path(g_config.game_dir) / "data" / p;
            if (fs::exists(data_cand)) {
                return data_cand.string();
            }
        }
    }

    if (fs::exists(candidate)) {
        return candidate.string();
    }

    const fs::path found = resolve_case_insensitive(candidate);
    if (!data_cand.empty() && !fs::exists(found)) {
        // The game asks for "movie\\ev21.sfd" and the Steam files have data/movie/EV21.sfd
        const fs::path in_data = resolve_case_insensitive(data_cand);
        if (fs::exists(in_data)) return in_data.string();
    }
    return found.string();
#endif
}

} // namespace scarborough

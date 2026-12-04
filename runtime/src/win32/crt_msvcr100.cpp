#include "scarborough/runtime.h"
#include "scarborough/dispatch.h"
#include "scarborough/memory.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <errno.h>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#else
#include <strings.h>
#include <unistd.h>
#endif

namespace scarborough {

// From kernel32.cpp
uint32_t spawn_guest_thread(uint32_t entry_va, uint32_t param, uint32_t stack_size, bool stdcall, bool suspended, uint32_t* out_tid);

namespace {

// Guest FILE* mapping (each MSVC 2010 FILE is 32 bytes; we map guest VA -> host FILE*)
std::mutex g_file_mtx;
std::unordered_map<uint32_t, FILE*> g_guest_files;
uint32_t g_iob_va = 0;

uint32_t wrap_host_file(FILE* f) {
    if (!f) return 0;
    uint32_t va = get_memory().heap_alloc(32, 16, true);
    std::lock_guard<std::mutex> lk(g_file_mtx);
    g_guest_files[va] = f;
    return va;
}

FILE* unwrap_guest_file(uint32_t va) {
    if (!va) return nullptr;
    if (va == g_iob_va) return stdin;
    if (va == g_iob_va + 32) return stdout;
    if (va == g_iob_va + 64) return stderr;
    std::lock_guard<std::mutex> lk(g_file_mtx);
    auto it = g_guest_files.find(va);
    return it != g_guest_files.end() ? it->second : nullptr;
}

// Guest errno & strtok & gmtime static buffers
uint32_t g_errno_va = 0;
uint32_t g_tm_va = 0;
uint32_t g_strtok_va = 0;
uint32_t g_strerror_va = 0;

// Clean 32-bit guest vsnprintf formatter
int guest_vsnprintf(uint8_t* mem, char* out, size_t cap, const char* fmt, uint32_t va_addr) {
    if (!out || cap == 0 || !fmt) return 0;
    std::string res;
    uint32_t cur = va_addr;
    auto next_u32 = [&]() -> uint32_t {
        uint32_t v = rd32(mem, cur);
        cur += 4;
        return v;
    };
    auto next_u64 = [&]() -> uint64_t {
        uint64_t v = rd64(mem, cur);
        cur += 8;
        return v;
    };
    auto next_f64 = [&]() -> double {
        double v = rdf64(mem, cur);
        cur += 8;
        return v;
    };

    const char* p = fmt;
    while (*p) {
        if (*p != '%') {
            res.push_back(*p++);
            continue;
        }
        const char* start = p++;
        if (*p == '%') {
            res.push_back('%');
            ++p;
            continue;
        }
        // Flags
        std::string spec = "%";
        while (*p && std::strchr("-+ #0", *p)) spec.push_back(*p++);
        // Width
        int dyn_w = -1;
        if (*p == '*') {
            dyn_w = static_cast<int>(next_u32());
            spec += std::to_string(dyn_w);
            ++p;
        } else {
            while (*p && std::isdigit(static_cast<unsigned char>(*p))) spec.push_back(*p++);
        }
        // Precision
        if (*p == '.') {
            spec.push_back(*p++);
            if (*p == '*') {
                int dyn_p = static_cast<int>(next_u32());
                spec += std::to_string(dyn_p);
                ++p;
            } else {
                while (*p && std::isdigit(static_cast<unsigned char>(*p))) spec.push_back(*p++);
            }
        }
        // Length modifier
        bool is64 = false;
        if (p[0] == 'I' && p[1] == '6' && p[2] == '4') {
            is64 = true;
            spec += "ll";
            p += 3;
        } else if (p[0] == 'l' && p[1] == 'l') {
            is64 = true;
            spec += "ll";
            p += 2;
        } else if (*p == 'l' || *p == 'h' || *p == 'z') {
            if (*p != 'l' || p[1] != 's') spec.push_back(*p);
            ++p;
        }
        char conv = *p ? *p++ : '\0';
        char buf[512];
        switch (conv) {
            case 'd': case 'i':
                spec.push_back(conv);
                if (is64) std::snprintf(buf, sizeof(buf), spec.c_str(), static_cast<long long>(next_u64()));
                else std::snprintf(buf, sizeof(buf), spec.c_str(), static_cast<int>(next_u32()));
                res += buf;
                break;
            case 'u': case 'x': case 'X': case 'o':
                spec.push_back(conv);
                if (is64) std::snprintf(buf, sizeof(buf), spec.c_str(), static_cast<unsigned long long>(next_u64()));
                else std::snprintf(buf, sizeof(buf), spec.c_str(), static_cast<unsigned int>(next_u32()));
                res += buf;
                break;
            case 'p':
                std::snprintf(buf, sizeof(buf), "%08X", next_u32());
                res += buf;
                break;
            case 'c':
                spec.push_back('c');
                std::snprintf(buf, sizeof(buf), spec.c_str(), static_cast<int>(next_u32()));
                res += buf;
                break;
            case 's': {
                spec.push_back('s');
                uint32_t sp = next_u32();
                const char* s = sp ? reinterpret_cast<const char*>(mem + sp) : "(null)";
                int need = std::snprintf(nullptr, 0, spec.c_str(), s);
                if (need > 0) {
                    std::string tmp(static_cast<size_t>(need) + 1, '\0');
                    std::snprintf(tmp.data(), tmp.size(), spec.c_str(), s);
                    res.append(tmp.data(), static_cast<size_t>(need));
                }
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
                spec.push_back(conv);
                std::snprintf(buf, sizeof(buf), spec.c_str(), next_f64());
                res += buf;
                break;
            default:
                res.append(start, p);
                break;
        }
    }
    size_t n = std::min(res.size(), cap - 1);
    std::memcpy(out, res.data(), n);
    out[n] = '\0';
    return static_cast<int>(res.size());
}

// ---------------- Memory & Strings ----------------
void crt_malloc(CpuCtx* ctx)  { ret_cdecl(ctx, get_memory().heap_alloc(arg32(ctx, 0), 16, false)); }
void crt_calloc(CpuCtx* ctx)  { ret_cdecl(ctx, get_memory().heap_alloc(arg32(ctx, 0) * arg32(ctx, 1), 16, true)); }
void crt_realloc(CpuCtx* ctx) { ret_cdecl(ctx, get_memory().heap_realloc(arg32(ctx, 0), arg32(ctx, 1))); }
void crt_free(CpuCtx* ctx)    { get_memory().heap_free(arg32(ctx, 0)); ret_cdecl(ctx, 0); }
void crt__strdup(CpuCtx* ctx) {
    const char* s = arg_cstr(ctx, 0);
    if (!s) { ret_cdecl(ctx, 0); return; }
    size_t len = std::strlen(s) + 1;
    uint32_t p = get_memory().heap_alloc(static_cast<uint32_t>(len), 16, false);
    if (p) std::memcpy(ctx->mem + p, s, len);
    ret_cdecl(ctx, p);
}

void crt_memcpy(CpuCtx* ctx) {
    uint32_t d = arg32(ctx, 0), s = arg32(ctx, 1), n = arg32(ctx, 2);
    if (d && s && n) std::memmove(ctx->mem + d, ctx->mem + s, n);
    ret_cdecl(ctx, d);
}
void crt_memcpy_s(CpuCtx* ctx) {
    uint32_t d = arg32(ctx, 0), dsz = arg32(ctx, 1), s = arg32(ctx, 2), n = arg32(ctx, 3);
    if (!d || !s || n > dsz) { ret_cdecl(ctx, 22); return; }
    if (n) std::memmove(ctx->mem + d, ctx->mem + s, n);
    ret_cdecl(ctx, 0);
}
void crt_memmove(CpuCtx* ctx) { crt_memcpy(ctx); }
void crt_memset(CpuCtx* ctx) {
    uint32_t d = arg32(ctx, 0), c = arg32(ctx, 1), n = arg32(ctx, 2);
    if (d && n) std::memset(ctx->mem + d, static_cast<int>(c & 0xFF), n);
    ret_cdecl(ctx, d);
}
void crt_memcmp(CpuCtx* ctx) {
    ret_cdecl(ctx, static_cast<uint32_t>(std::memcmp(arg_ptr(ctx, 0), arg_ptr(ctx, 1), arg32(ctx, 2))));
}
void crt_memchr(CpuCtx* ctx) {
    uint32_t base = arg32(ctx, 0);
    void* p = std::memchr(ctx->mem + base, argi32(ctx, 1), arg32(ctx, 2));
    ret_cdecl(ctx, p ? static_cast<uint32_t>(static_cast<uint8_t*>(p) - ctx->mem) : 0u);
}

void crt_strlen(CpuCtx* ctx)  { const char* s = arg_cstr(ctx, 0); ret_cdecl(ctx, s ? static_cast<uint32_t>(std::strlen(s)) : 0u); }
void crt_strcmp(CpuCtx* ctx)  { ret_cdecl(ctx, static_cast<uint32_t>(std::strcmp(arg_cstr(ctx, 0), arg_cstr(ctx, 1)))); }
void crt_strncmp(CpuCtx* ctx) { ret_cdecl(ctx, static_cast<uint32_t>(std::strncmp(arg_cstr(ctx, 0), arg_cstr(ctx, 1), arg32(ctx, 2)))); }
void crt__stricmp(CpuCtx* ctx) {
#ifdef _WIN32
    ret_cdecl(ctx, static_cast<uint32_t>(_stricmp(arg_cstr(ctx, 0), arg_cstr(ctx, 1))));
#else
    ret_cdecl(ctx, static_cast<uint32_t>(strcasecmp(arg_cstr(ctx, 0), arg_cstr(ctx, 1))));
#endif
}
void crt__strnicmp(CpuCtx* ctx) {
#ifdef _WIN32
    ret_cdecl(ctx, static_cast<uint32_t>(_strnicmp(arg_cstr(ctx, 0), arg_cstr(ctx, 1), arg32(ctx, 2))));
#else
    ret_cdecl(ctx, static_cast<uint32_t>(strncasecmp(arg_cstr(ctx, 0), arg_cstr(ctx, 1), arg32(ctx, 2))));
#endif
}

void crt_strncpy(CpuCtx* ctx) {
    uint32_t d = arg32(ctx, 0);
    std::strncpy(arg_cstr(ctx, 0), arg_cstr(ctx, 1), arg32(ctx, 2));
    ret_cdecl(ctx, d);
}
void crt_strcpy_s(CpuCtx* ctx) {
    char* d = arg_cstr(ctx, 0);
    uint32_t dsz = arg32(ctx, 1);
    const char* s = arg_cstr(ctx, 2);
    if (!d || !s || dsz == 0) { ret_cdecl(ctx, 22); return; }
    size_t len = std::strlen(s);
    if (len >= dsz) { d[0] = 0; ret_cdecl(ctx, 34); return; }
    std::memcpy(d, s, len + 1);
    ret_cdecl(ctx, 0);
}
void crt_strncpy_s(CpuCtx* ctx) {
    char* d = arg_cstr(ctx, 0);
    uint32_t dsz = arg32(ctx, 1);
    const char* s = arg_cstr(ctx, 2);
    uint32_t cnt = arg32(ctx, 3);
    if (!d || !s || dsz == 0) { ret_cdecl(ctx, 22); return; }
    size_t slen = std::strlen(s);
    size_t n = (cnt == 0xFFFFFFFFu) ? std::min<size_t>(slen, dsz - 1) : std::min<size_t>(std::min<size_t>(slen, cnt), dsz - 1);
    std::memcpy(d, s, n);
    d[n] = '\0';
    ret_cdecl(ctx, 0);
}
void crt_strcat_s(CpuCtx* ctx) {
    char* d = arg_cstr(ctx, 0);
    uint32_t dsz = arg32(ctx, 1);
    const char* s = arg_cstr(ctx, 2);
    if (!d || !s || dsz == 0) { ret_cdecl(ctx, 22); return; }
    size_t dl = std::strlen(d), sl = std::strlen(s);
    if (dl + sl >= dsz) { ret_cdecl(ctx, 34); return; }
    std::memcpy(d + dl, s, sl + 1);
    ret_cdecl(ctx, 0);
}
void crt_strncat_s(CpuCtx* ctx) {
    char* d = arg_cstr(ctx, 0);
    uint32_t dsz = arg32(ctx, 1);
    const char* s = arg_cstr(ctx, 2);
    uint32_t cnt = arg32(ctx, 3);
    if (!d || !s || dsz == 0) { ret_cdecl(ctx, 22); return; }
    size_t dl = std::strlen(d), sl = std::strlen(s);
    size_t n = (cnt == 0xFFFFFFFFu) ? sl : std::min<size_t>(sl, cnt);
    if (dl + n >= dsz) n = (dsz > dl + 1) ? (dsz - dl - 1) : 0;
    std::memcpy(d + dl, s, n);
    d[dl + n] = '\0';
    ret_cdecl(ctx, 0);
}
void crt_strchr(CpuCtx* ctx) {
    const char* s = arg_cstr(ctx, 0);
    const char* r = s ? std::strchr(s, argi32(ctx, 1)) : nullptr;
    ret_cdecl(ctx, r ? static_cast<uint32_t>(reinterpret_cast<const uint8_t*>(r) - ctx->mem) : 0u);
}
void crt_strrchr(CpuCtx* ctx) {
    const char* s = arg_cstr(ctx, 0);
    const char* r = s ? std::strrchr(s, argi32(ctx, 1)) : nullptr;
    ret_cdecl(ctx, r ? static_cast<uint32_t>(reinterpret_cast<const uint8_t*>(r) - ctx->mem) : 0u);
}
void crt_strstr(CpuCtx* ctx) {
    const char* s = arg_cstr(ctx, 0);
    const char* sub = arg_cstr(ctx, 1);
    const char* r = (s && sub) ? std::strstr(s, sub) : nullptr;
    ret_cdecl(ctx, r ? static_cast<uint32_t>(reinterpret_cast<const uint8_t*>(r) - ctx->mem) : 0u);
}
void crt_strpbrk(CpuCtx* ctx) {
    const char* s = arg_cstr(ctx, 0);
    const char* acc = arg_cstr(ctx, 1);
    const char* r = (s && acc) ? std::strpbrk(s, acc) : nullptr;
    ret_cdecl(ctx, r ? static_cast<uint32_t>(reinterpret_cast<const uint8_t*>(r) - ctx->mem) : 0u);
}
void crt_strtok(CpuCtx* ctx) {
    uint32_t s_va = arg32(ctx, 0);
    const char* delim = arg_cstr(ctx, 1);
    if (s_va) g_strtok_va = s_va;
    if (!g_strtok_va || !delim) { ret_cdecl(ctx, 0); return; }
    char* p = reinterpret_cast<char*>(ctx->mem + g_strtok_va);
    p += std::strspn(p, delim);
    if (*p == '\0') { g_strtok_va = 0; ret_cdecl(ctx, 0); return; }
    char* tok = p;
    p += std::strcspn(p, delim);
    if (*p != '\0') { *p++ = '\0'; g_strtok_va = static_cast<uint32_t>(reinterpret_cast<uint8_t*>(p) - ctx->mem); }
    else g_strtok_va = 0;
    ret_cdecl(ctx, static_cast<uint32_t>(reinterpret_cast<uint8_t*>(tok) - ctx->mem));
}
void crt__strlwr_s(CpuCtx* ctx) {
    char* s = arg_cstr(ctx, 0);
    uint32_t sz = arg32(ctx, 1);
    if (s) for (uint32_t i = 0; i < sz && s[i]; ++i) s[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    ret_cdecl(ctx, 0);
}
void crt__mbschr(CpuCtx* ctx)  { crt_strchr(ctx); }
void crt__mbspbrk(CpuCtx* ctx) { crt_strpbrk(ctx); }
void crt__mbsnbcpy(CpuCtx* ctx) { crt_strncpy(ctx); }
void crt__ismbblead(CpuCtx* ctx) { ret_cdecl(ctx, 0); }

void crt_wcscpy_s(CpuCtx* ctx) {
    uint16_t* d = arg_wstr(ctx, 0);
    uint32_t cap = arg32(ctx, 1);
    const uint16_t* s = arg_wstr(ctx, 2);
    if (!d || !s || cap == 0) { ret_cdecl(ctx, 22); return; }
    uint32_t i = 0;
    while (i + 1 < cap && s[i]) { d[i] = s[i]; ++i; }
    d[i] = 0;
    ret_cdecl(ctx, 0);
}
void crt_wcstombs(CpuCtx* ctx) {
    char* dst = arg_cstr(ctx, 0);
    const uint16_t* src = arg_wstr(ctx, 1);
    uint32_t maxn = arg32(ctx, 2);
    uint32_t i = 0;
    while (src && src[i] && (!dst || i < maxn)) {
        if (dst) dst[i] = static_cast<char>(src[i] <= 0xFF ? src[i] : '?'); // C locale: Latin-1 passes through
        ++i;
    }
    if (dst && i < maxn) dst[i] = '\0';
    ret_cdecl(ctx, i);
}

void crt__splitpath_s(CpuCtx* ctx) {
    const char* path = arg_cstr(ctx, 0);
    char* drive = arg_cstr(ctx, 1); uint32_t dsz = arg32(ctx, 2);
    char* dir   = arg_cstr(ctx, 3); uint32_t dirsz = arg32(ctx, 4);
    char* fname = arg_cstr(ctx, 5); uint32_t fsz = arg32(ctx, 6);
    char* ext   = arg_cstr(ctx, 7); uint32_t esz = arg32(ctx, 8);
    auto copy_out = [](char* dst, uint32_t cap, const std::string& v) {
        if (!dst || cap == 0) return;
        size_t n = std::min<size_t>(v.size(), cap - 1);
        std::memcpy(dst, v.data(), n);
        dst[n] = '\0';
    };
    std::string p = path ? path : "";
    std::string s_drv, s_dir, s_fn, s_ext;
    if (p.size() >= 2 && p[1] == ':') { s_drv = p.substr(0, 2); p = p.substr(2); }
    size_t sl = p.find_last_of("\\/");
    if (sl != std::string::npos) { s_dir = p.substr(0, sl + 1); p = p.substr(sl + 1); }
    size_t dot = p.find_last_of('.');
    if (dot != std::string::npos) { s_fn = p.substr(0, dot); s_ext = p.substr(dot); }
    else s_fn = p;
    copy_out(drive, dsz, s_drv);
    copy_out(dir, dirsz, s_dir);
    copy_out(fname, fsz, s_fn);
    copy_out(ext, esz, s_ext);
    ret_cdecl(ctx, 0);
}

// ---------------- Formatting & Parsing ----------------
void crt_sprintf(CpuCtx* ctx) {
    char* dst = arg_cstr(ctx, 0);
    const char* fmt = arg_cstr(ctx, 1);
    int n = guest_vsnprintf(ctx->mem, dst, 65536, fmt, ctx->esp + 12u);
    ret_cdecl(ctx, static_cast<uint32_t>(n));
}
void crt_sprintf_s(CpuCtx* ctx) {
    char* dst = arg_cstr(ctx, 0);
    uint32_t cap = arg32(ctx, 1);
    const char* fmt = arg_cstr(ctx, 2);
    int n = guest_vsnprintf(ctx->mem, dst, cap, fmt, ctx->esp + 16u);
    ret_cdecl(ctx, static_cast<uint32_t>(n));
}
void crt_vsprintf_s(CpuCtx* ctx) {
    char* dst = arg_cstr(ctx, 0);
    uint32_t cap = arg32(ctx, 1);
    const char* fmt = arg_cstr(ctx, 2);
    uint32_t va_list_va = arg32(ctx, 3);
    int n = guest_vsnprintf(ctx->mem, dst, cap, fmt, va_list_va);
    ret_cdecl(ctx, static_cast<uint32_t>(n));
}
void crt_vswprintf_s(CpuCtx* ctx) {
    uint16_t* dst = arg_wstr(ctx, 0);
    uint32_t cap = arg32(ctx, 1);
    const uint16_t* wfmt = arg_wstr(ctx, 2);
    uint32_t va_list_va = arg32(ctx, 3);
    std::string fmt;
    if (wfmt) for (size_t i = 0; wfmt[i]; ++i) fmt.push_back(static_cast<char>(wfmt[i] & 0x7F));
    std::vector<char> tmp(cap + 1, '\0');
    int n = guest_vsnprintf(ctx->mem, tmp.data(), cap, fmt.c_str(), va_list_va);
    if (dst && cap > 0) {
        size_t i = 0;
        for (; i + 1 < cap && tmp[i]; ++i) dst[i] = static_cast<uint8_t>(tmp[i]);
        dst[i] = 0;
    }
    ret_cdecl(ctx, static_cast<uint32_t>(n));
}
void crt_sscanf(CpuCtx* ctx) {
    const char* str = arg_cstr(ctx, 0);
    const char* fmt = arg_cstr(ctx, 1);
    if (!str || !fmt) { ret_cdecl(ctx, 0); return; }
    // Minimal safe sscanf supporting %d/%u/%x/%f/%s/%c
    uint32_t arg_idx = 2;
    int matched = 0;
    const char* s = str;
    const char* f = fmt;
    while (*f) {
        if (std::isspace(static_cast<unsigned char>(*f))) {
            while (std::isspace(static_cast<unsigned char>(*s))) ++s;
            ++f;
            continue;
        }
        if (*f != '%') {
            if (*s != *f) break;
            ++s; ++f;
            continue;
        }
        ++f;
        if (*f == '%') { if (*s != '%') break; ++s; ++f; continue; }
        bool suppress = (*f == '*'); if (suppress) ++f;
        int width = 0;
        while (std::isdigit(static_cast<unsigned char>(*f))) { width = width * 10 + (*f++ - '0'); }
        bool is_long = false;
        if (*f == 'l') { is_long = true; ++f; }
        char conv = *f ? *f++ : '\0';
        uint32_t out_va = suppress ? 0 : arg32(ctx, arg_idx++);
        while (conv != 'c' && std::isspace(static_cast<unsigned char>(*s))) ++s;
        if (!*s) break;
        char* endp = nullptr;
        if (conv == 'd' || conv == 'i') {
            long v = std::strtol(s, &endp, conv == 'i' ? 0 : 10);
            if (endp == s) break;
            s = endp;
            if (!suppress && out_va) wr32(ctx->mem, out_va, static_cast<uint32_t>(v));
            ++matched;
        } else if (conv == 'u' || conv == 'x' || conv == 'X') {
            unsigned long v = std::strtoul(s, &endp, conv == 'u' ? 10 : 16);
            if (endp == s) break;
            s = endp;
            if (!suppress && out_va) wr32(ctx->mem, out_va, static_cast<uint32_t>(v));
            ++matched;
        } else if (conv == 'f' || conv == 'g' || conv == 'e') {
            double v = std::strtod(s, &endp);
            if (endp == s) break;
            s = endp;
            if (!suppress && out_va) {
                if (is_long) wrf64(ctx->mem, out_va, v);
                else wrf32(ctx->mem, out_va, static_cast<float>(v));
            }
            ++matched;
        } else if (conv == 's') {
            int n = 0;
            char* dst = (!suppress && out_va) ? reinterpret_cast<char*>(ctx->mem + out_va) : nullptr;
            while (*s && !std::isspace(static_cast<unsigned char>(*s)) && (width == 0 || n < width)) {
                if (dst) dst[n] = *s;
                ++s; ++n;
            }
            if (dst) dst[n] = '\0';
            if (n == 0) break;
            ++matched;
        } else if (conv == 'c') {
            if (!suppress && out_va) ctx->mem[out_va] = static_cast<uint8_t>(*s);
            ++s; ++matched;
        } else break;
    }
    ret_cdecl(ctx, static_cast<uint32_t>(matched));
}

void crt_atoi(CpuCtx* ctx)   { const char* s = arg_cstr(ctx, 0); ret_cdecl(ctx, s ? static_cast<uint32_t>(std::atoi(s)) : 0u); }
void crt_strtol(CpuCtx* ctx) {
    const char* s = arg_cstr(ctx, 0);
    uint32_t end_va = arg32(ctx, 1);
    int base = argi32(ctx, 2);
    char* ep = nullptr;
    long v = std::strtol(s ? s : "", &ep, base);
    if (end_va && ep) wr32(ctx->mem, end_va, static_cast<uint32_t>(reinterpret_cast<uint8_t*>(ep) - ctx->mem));
    ret_cdecl(ctx, static_cast<uint32_t>(v));
}
void crt_strtoul(CpuCtx* ctx) {
    const char* s = arg_cstr(ctx, 0);
    uint32_t end_va = arg32(ctx, 1);
    int base = argi32(ctx, 2);
    char* ep = nullptr;
    unsigned long v = std::strtoul(s ? s : "", &ep, base);
    if (end_va && ep) wr32(ctx->mem, end_va, static_cast<uint32_t>(reinterpret_cast<uint8_t*>(ep) - ctx->mem));
    ret_cdecl(ctx, static_cast<uint32_t>(v));
}
void crt__strtoi64(CpuCtx* ctx) {
    const char* s = arg_cstr(ctx, 0);
    uint32_t end_va = arg32(ctx, 1);
    int base = argi32(ctx, 2);
    char* ep = nullptr;
    long long v = std::strtoll(s ? s : "", &ep, base);
    if (end_va && ep) wr32(ctx->mem, end_va, static_cast<uint32_t>(reinterpret_cast<uint8_t*>(ep) - ctx->mem));
    ret_cdecl64(ctx, static_cast<uint64_t>(v));
}
void crt_strtod(CpuCtx* ctx) {
    const char* s = arg_cstr(ctx, 0);
    uint32_t end_va = arg32(ctx, 1);
    char* ep = nullptr;
    double v = std::strtod(s ? s : "", &ep);
    if (end_va && ep) wr32(ctx->mem, end_va, static_cast<uint32_t>(reinterpret_cast<uint8_t*>(ep) - ctx->mem));
    ret_cdecl_fpu(ctx, v);
}

// ---------------- ctype ----------------
#define DEF_CTYPE(fn) void crt_##fn(CpuCtx* ctx) { ret_cdecl(ctx, std::fn(argi32(ctx, 0) & 0xFF) ? 1u : 0u); }
DEF_CTYPE(isalpha) DEF_CTYPE(isdigit) DEF_CTYPE(isalnum) DEF_CTYPE(isspace)
DEF_CTYPE(isupper) DEF_CTYPE(islower) DEF_CTYPE(isprint) DEF_CTYPE(isgraph) DEF_CTYPE(isxdigit)
#undef DEF_CTYPE
void crt_tolower(CpuCtx* ctx) { ret_cdecl(ctx, static_cast<uint32_t>(std::tolower(argi32(ctx, 0) & 0xFF))); }

// ---------------- Math (cdecl x87 + _CI* + __libm_sse2_*) ----------------
void crt_acos(CpuCtx* ctx)  { ret_cdecl_fpu(ctx, std::acos(argf64(ctx, 0))); }
void crt_cos(CpuCtx* ctx)   { ret_cdecl_fpu(ctx, std::cos(argf64(ctx, 0))); }
void crt_sin(CpuCtx* ctx)   { ret_cdecl_fpu(ctx, std::sin(argf64(ctx, 0))); }
void crt_tan(CpuCtx* ctx)   { ret_cdecl_fpu(ctx, std::tan(argf64(ctx, 0))); }
void crt_atan2(CpuCtx* ctx) { ret_cdecl_fpu(ctx, std::atan2(argf64(ctx, 0), argf64(ctx, 2))); }
void crt_exp(CpuCtx* ctx)   { ret_cdecl_fpu(ctx, std::exp(argf64(ctx, 0))); }
void crt_log(CpuCtx* ctx)   { ret_cdecl_fpu(ctx, std::log(argf64(ctx, 0))); }
void crt_log10(CpuCtx* ctx) { ret_cdecl_fpu(ctx, std::log10(argf64(ctx, 0))); }
void crt_pow(CpuCtx* ctx)   { ret_cdecl_fpu(ctx, std::pow(argf64(ctx, 0), argf64(ctx, 2))); }
void crt_sqrt(CpuCtx* ctx)  { ret_cdecl_fpu(ctx, std::sqrt(argf64(ctx, 0))); }
void crt_ceil(CpuCtx* ctx)  { ret_cdecl_fpu(ctx, std::ceil(argf64(ctx, 0))); }

// MSVC intrinsic _CI* calling convention: inputs on x87 stack, output on ST(0)
void crt__CIcos(CpuCtx* ctx) {
    fpu_st(ctx, 0) = std::cos(fpu_st(ctx, 0));
    ctx->esp += 4u;
}
void crt__CIpow(CpuCtx* ctx) {
    double y = fpu_pop(ctx);
    double x = fpu_pop(ctx);
    fpu_push(ctx, std::pow(x, y));
    ctx->esp += 4u;
}
void crt__CIfmod(CpuCtx* ctx) {
    double y = fpu_pop(ctx);
    double x = fpu_pop(ctx);
    fpu_push(ctx, std::fmod(x, y));
    ctx->esp += 4u;
}

// MSVC __libm_sse2_* calling convention: inputs in XMM0 (/ XMM1), output in XMM0
void crt___libm_sse2_cos(CpuCtx* ctx)    { ctx->xmm[0].f64[0] = std::cos(ctx->xmm[0].f64[0]); ctx->esp += 4u; }
void crt___libm_sse2_atan2(CpuCtx* ctx)  { ctx->xmm[0].f64[0] = std::atan2(ctx->xmm[0].f64[0], ctx->xmm[1].f64[0]); ctx->esp += 4u; }
void crt___libm_sse2_pow(CpuCtx* ctx)    { ctx->xmm[0].f64[0] = std::pow(ctx->xmm[0].f64[0], ctx->xmm[1].f64[0]); ctx->esp += 4u; }
void crt___libm_sse2_sinf(CpuCtx* ctx)   { ctx->xmm[0].f32[0] = sinf(ctx->xmm[0].f32[0]); ctx->esp += 4u; }
void crt___libm_sse2_cosf(CpuCtx* ctx)   { ctx->xmm[0].f32[0] = cosf(ctx->xmm[0].f32[0]); ctx->esp += 4u; }
void crt___libm_sse2_tanf(CpuCtx* ctx)   { ctx->xmm[0].f32[0] = tanf(ctx->xmm[0].f32[0]); ctx->esp += 4u; }
void crt___libm_sse2_asinf(CpuCtx* ctx)  { ctx->xmm[0].f32[0] = asinf(ctx->xmm[0].f32[0]); ctx->esp += 4u; }
void crt___libm_sse2_acosf(CpuCtx* ctx)  { ctx->xmm[0].f32[0] = acosf(ctx->xmm[0].f32[0]); ctx->esp += 4u; }
void crt___libm_sse2_log10f(CpuCtx* ctx) { ctx->xmm[0].f32[0] = log10f(ctx->xmm[0].f32[0]); ctx->esp += 4u; }
void crt___libm_sse2_powf(CpuCtx* ctx)   { ctx->xmm[0].f32[0] = powf(ctx->xmm[0].f32[0], ctx->xmm[1].f32[0]); ctx->esp += 4u; }

void crt_div(CpuCtx* ctx) {
    int n = argi32(ctx, 0), d = argi32(ctx, 1);
    auto r = std::div(n, d);
    ctx->eax = static_cast<uint32_t>(r.quot);
    ctx->edx = static_cast<uint32_t>(r.rem);
    ctx->esp += 4u;
}
void crt_ldiv(CpuCtx* ctx) { crt_div(ctx); }
void crt_srand(CpuCtx* ctx) { std::srand(arg32(ctx, 0)); ret_cdecl(ctx, 0); }
void crt_rand(CpuCtx* ctx)  { ret_cdecl(ctx, static_cast<uint32_t>(std::rand() & 0x7FFF)); }

// ---------------- Stdio & Low-level File I/O ----------------
void crt___iob_func(CpuCtx* ctx) { ret_cdecl(ctx, g_iob_va); }
void crt_fopen(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    const char* mode = arg_cstr(ctx, 1);
    if (!name || !mode) { ret_cdecl(ctx, 0); return; }
    std::string p = translate_guest_path(name);
    if (std::strchr(mode, 'w') || std::strchr(mode, 'a')) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(p).parent_path(), ec);
    }
    FILE* f = std::fopen(p.c_str(), mode);
    ret_cdecl(ctx, wrap_host_file(f));
}
void crt_fclose(CpuCtx* ctx) {
    uint32_t fva = arg32(ctx, 0);
    FILE* f = unwrap_guest_file(fva);
    int r = f ? std::fclose(f) : -1;
    if (fva >= 0x10000000u) {
        std::lock_guard<std::mutex> lk(g_file_mtx);
        g_guest_files.erase(fva);
        get_memory().heap_free(fva);
    }
    ret_cdecl(ctx, static_cast<uint32_t>(r));
}
void crt_fread(CpuCtx* ctx) {
    FILE* f = unwrap_guest_file(arg32(ctx, 3));
    size_t r = f ? std::fread(arg_ptr(ctx, 0), arg32(ctx, 1), arg32(ctx, 2), f) : 0;
    ret_cdecl(ctx, static_cast<uint32_t>(r));
}
void crt_fwrite(CpuCtx* ctx) {
    FILE* f = unwrap_guest_file(arg32(ctx, 3));
    size_t r = f ? std::fwrite(arg_ptr(ctx, 0), arg32(ctx, 1), arg32(ctx, 2), f) : 0;
    ret_cdecl(ctx, static_cast<uint32_t>(r));
}
void crt_fseek(CpuCtx* ctx) {
    FILE* f = unwrap_guest_file(arg32(ctx, 0));
    int r = f ? std::fseek(f, argi32(ctx, 1), argi32(ctx, 2)) : -1;
    ret_cdecl(ctx, static_cast<uint32_t>(r));
}
void crt_fflush(CpuCtx* ctx) {
    uint32_t fva = arg32(ctx, 0);
    int r = fva ? (unwrap_guest_file(fva) ? std::fflush(unwrap_guest_file(fva)) : 0) : std::fflush(nullptr);
    ret_cdecl(ctx, static_cast<uint32_t>(r));
}
void crt_fgets(CpuCtx* ctx) {
    uint32_t buf_va = arg32(ctx, 0);
    FILE* f = unwrap_guest_file(arg32(ctx, 2));
    char* r = f ? std::fgets(arg_cstr(ctx, 0), argi32(ctx, 1), f) : nullptr;
    ret_cdecl(ctx, r ? buf_va : 0u);
}
void crt_fputs(CpuCtx* ctx) {
    FILE* f = unwrap_guest_file(arg32(ctx, 1));
    int r = f ? std::fputs(arg_cstr(ctx, 0), f) : -1;
    ret_cdecl(ctx, static_cast<uint32_t>(r));
}
void crt_fputc(CpuCtx* ctx) {
    FILE* f = unwrap_guest_file(arg32(ctx, 1));
    int r = f ? std::fputc(argi32(ctx, 0), f) : -1;
    ret_cdecl(ctx, static_cast<uint32_t>(r));
}
void crt_feof(CpuCtx* ctx)   { FILE* f = unwrap_guest_file(arg32(ctx, 0)); ret_cdecl(ctx, f ? static_cast<uint32_t>(std::feof(f)) : 1u); }
void crt_ferror(CpuCtx* ctx) { FILE* f = unwrap_guest_file(arg32(ctx, 0)); ret_cdecl(ctx, f ? static_cast<uint32_t>(std::ferror(f)) : 1u); }

void crt__open(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    int oflag = argi32(ctx, 1);
#ifdef _WIN32
    int flags = _O_RDONLY | _O_BINARY;
    if ((oflag & 3) == 1) flags = _O_WRONLY | _O_BINARY;
    else if ((oflag & 3) == 2) flags = _O_RDWR | _O_BINARY;
    if (oflag & 0x0100) flags |= _O_CREAT;
    if (oflag & 0x0200) flags |= _O_TRUNC;
    if (oflag & 0x0008) flags |= _O_APPEND;
    int fd = name ? ::_open(translate_guest_path(name).c_str(), flags, _S_IREAD | _S_IWRITE) : -1;
#else
    int flags = O_RDONLY;
    if ((oflag & 3) == 1) flags = O_WRONLY;
    else if ((oflag & 3) == 2) flags = O_RDWR;
    if (oflag & 0x0100) flags |= O_CREAT;
    if (oflag & 0x0200) flags |= O_TRUNC;
    if (oflag & 0x0008) flags |= O_APPEND;
    int fd = name ? ::open(translate_guest_path(name).c_str(), flags, 0644) : -1;
#endif
    ret_cdecl(ctx, static_cast<uint32_t>(fd));
}
void crt__close(CpuCtx* ctx) {
#ifdef _WIN32
    ret_cdecl(ctx, static_cast<uint32_t>(::_close(argi32(ctx, 0))));
#else
    ret_cdecl(ctx, static_cast<uint32_t>(::close(argi32(ctx, 0))));
#endif
}
void crt__read(CpuCtx* ctx) {
#ifdef _WIN32
    ret_cdecl(ctx, static_cast<uint32_t>(::_read(argi32(ctx, 0), arg_ptr(ctx, 1), arg32(ctx, 2))));
#else
    ret_cdecl(ctx, static_cast<uint32_t>(::read(argi32(ctx, 0), arg_ptr(ctx, 1), arg32(ctx, 2))));
#endif
}
void crt__write(CpuCtx* ctx) {
#ifdef _WIN32
    ret_cdecl(ctx, static_cast<uint32_t>(::_write(argi32(ctx, 0), arg_ptr(ctx, 1), arg32(ctx, 2))));
#else
    ret_cdecl(ctx, static_cast<uint32_t>(::write(argi32(ctx, 0), arg_ptr(ctx, 1), arg32(ctx, 2))));
#endif
}
void crt__lseeki64(CpuCtx* ctx) {
#ifdef _WIN32
    int64_t r = ::_lseeki64(argi32(ctx, 0), static_cast<int64_t>(arg64(ctx, 1)), argi32(ctx, 3));
    ret_cdecl64(ctx, static_cast<uint64_t>(r));
#else
    off_t r = ::lseek(argi32(ctx, 0), static_cast<off_t>(arg64(ctx, 1)), argi32(ctx, 3));
    ret_cdecl64(ctx, static_cast<uint64_t>(r));
#endif
}
#ifdef _WIN32
void fill_win_stat64(uint8_t* mem, uint32_t va, const struct __stat64& st) {
    std::memset(mem + va, 0, 48);
    wr16(mem, va + 6, (st.st_mode & _S_IFDIR) ? 0040777 : 0100666);
    wr64(mem, va + 16, static_cast<uint64_t>(st.st_size));
    wr64(mem, va + 24, static_cast<uint64_t>(st.st_atime));
    wr64(mem, va + 32, static_cast<uint64_t>(st.st_mtime));
    wr64(mem, va + 40, static_cast<uint64_t>(st.st_ctime));
}
void crt__stat64(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    uint32_t st_va = arg32(ctx, 1);
    struct __stat64 st{};
    if (!name || ::_stat64(translate_guest_path(name).c_str(), &st) != 0) { ret_cdecl(ctx, 0xFFFFFFFFu); return; }
    fill_win_stat64(ctx->mem, st_va, st);
    ret_cdecl(ctx, 0);
}
void crt__fstat64(CpuCtx* ctx) {
    struct __stat64 st{};
    if (::_fstat64(argi32(ctx, 0), &st) != 0) { ret_cdecl(ctx, 0xFFFFFFFFu); return; }
    fill_win_stat64(ctx->mem, arg32(ctx, 1), st);
    ret_cdecl(ctx, 0);
}
#else
void fill_win_stat64(uint8_t* mem, uint32_t va, const struct stat& st) {
    std::memset(mem + va, 0, 48);
    wr16(mem, va + 6, S_ISDIR(st.st_mode) ? 0040777 : 0100666);
    wr64(mem, va + 16, static_cast<uint64_t>(st.st_size));
    wr64(mem, va + 24, static_cast<uint64_t>(st.st_atime));
    wr64(mem, va + 32, static_cast<uint64_t>(st.st_mtime));
    wr64(mem, va + 40, static_cast<uint64_t>(st.st_ctime));
}
void crt__stat64(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    uint32_t st_va = arg32(ctx, 1);
    struct stat st{};
    if (!name || ::stat(translate_guest_path(name).c_str(), &st) != 0) { ret_cdecl(ctx, 0xFFFFFFFFu); return; }
    fill_win_stat64(ctx->mem, st_va, st);
    ret_cdecl(ctx, 0);
}
void crt__fstat64(CpuCtx* ctx) {
    struct stat st{};
    if (::fstat(argi32(ctx, 0), &st) != 0) { ret_cdecl(ctx, 0xFFFFFFFFu); return; }
    fill_win_stat64(ctx->mem, arg32(ctx, 1), st);
    ret_cdecl(ctx, 0);
}
#endif
void crt__findfirst64i32(CpuCtx* ctx) { ret_cdecl(ctx, 0xFFFFFFFFu); }
void crt__findclose(CpuCtx* ctx)      { ret_cdecl(ctx, 0); }

// ---------------- qsort with guest comparator ----------------
void crt_qsort(CpuCtx* ctx) {
    uint32_t base_va = arg32(ctx, 0);
    uint32_t num     = arg32(ctx, 1);
    uint32_t width   = arg32(ctx, 2);
    uint32_t cmp_va  = arg32(ctx, 3);
    if (num <= 1 || width == 0 || !base_va || !cmp_va) { ret_cdecl(ctx, 0); return; }

    // Simple deterministic in-place merge/heapsort calling guest comparator cleanly
    std::vector<uint32_t> indices(num);
    for (uint32_t i = 0; i < num; ++i) indices[i] = i;
    std::stable_sort(indices.begin(), indices.end(), [&](uint32_t a, uint32_t b) {
        uint32_t args[2] = { base_va + a * width, base_va + b * width };
        int32_t c = static_cast<int32_t>(guest_call_cdecl(ctx, cmp_va, args, 2));
        return c < 0;
    });
    std::vector<uint8_t> tmp(static_cast<size_t>(num) * width);
    for (uint32_t i = 0; i < num; ++i) {
        std::memcpy(tmp.data() + static_cast<size_t>(i) * width, ctx->mem + base_va + indices[i] * width, width);
    }
    std::memcpy(ctx->mem + base_va, tmp.data(), tmp.size());
    ret_cdecl(ctx, 0);
}

// ---------------- Threads ----------------
void crt__beginthread(CpuCtx* ctx) {
    uint32_t fn = arg32(ctx, 0), stksz = arg32(ctx, 1), argp = arg32(ctx, 2);
    uint32_t h = spawn_guest_thread(fn, argp, stksz, false, false, nullptr);
    ret_cdecl(ctx, h);
}
void crt__beginthreadex(CpuCtx* ctx) {
    uint32_t stksz = arg32(ctx, 1), fn = arg32(ctx, 2), argp = arg32(ctx, 3), flags = arg32(ctx, 4), tid_ptr = arg32(ctx, 5);
    uint32_t tid = 0;
    uint32_t h = spawn_guest_thread(fn, argp, stksz, true, (flags & 4u) != 0, &tid);
    if (tid_ptr) wr32(ctx->mem, tid_ptr, tid);
    ret_cdecl(ctx, h);
}
void crt__endthread(CpuCtx* ctx)   { throw GuestThreadExit{ 0 }; }
void crt__endthreadex(CpuCtx* ctx) { throw GuestThreadExit{ arg32(ctx, 0) }; }

// ---------------- CRT Startup / Lifecycle / Time / Env ----------------
void crt__initterm(CpuCtx* ctx) {
    uint32_t first = arg32(ctx, 0), last = arg32(ctx, 1);
    for (uint32_t p = first; p < last; p += 4) {
        uint32_t fn = rd32(ctx->mem, p);
        if (fn) guest_call_cdecl(ctx, fn, nullptr, 0);
    }
    ret_cdecl(ctx, 0);
}
void crt__initterm_e(CpuCtx* ctx) {
    uint32_t first = arg32(ctx, 0), last = arg32(ctx, 1);
    for (uint32_t p = first; p < last; p += 4) {
        uint32_t fn = rd32(ctx->mem, p);
        if (fn) {
            uint32_t r = guest_call_cdecl(ctx, fn, nullptr, 0);
            if (r != 0) { ret_cdecl(ctx, r); return; }
        }
    }
    ret_cdecl(ctx, 0);
}
void crt___getmainargs(CpuCtx* ctx) {
    uint32_t argc_p = arg32(ctx, 0), argv_p = arg32(ctx, 1), env_p = arg32(ctx, 2);
    auto& mem = get_memory();
    uint32_t exe_str = mem.alloc_cstr("Bayonetta.exe");
    uint32_t argv_arr = mem.alloc_static(8, 4);
    wr32(mem.base, argv_arr, exe_str);
    wr32(mem.base, argv_arr + 4, 0);
    uint32_t env_arr = mem.alloc_static(4, 4);
    wr32(mem.base, env_arr, 0);
    if (argc_p) wr32(mem.base, argc_p, 1);
    if (argv_p) wr32(mem.base, argv_p, argv_arr);
    if (env_p)  wr32(mem.base, env_p, env_arr);
    ret_cdecl(ctx, 0);
}

void crt__onexit(CpuCtx* ctx)    { ret_cdecl(ctx, arg32(ctx, 0)); }
void crt___dllonexit(CpuCtx* ctx){ ret_cdecl(ctx, arg32(ctx, 0)); }
void crt__lock(CpuCtx* ctx)      { ret_cdecl(ctx, 0); }
void crt__unlock(CpuCtx* ctx)    { ret_cdecl(ctx, 0); }
void crt__configthreadlocale(CpuCtx* ctx) { ret_cdecl(ctx, 0); }
void crt___setusermatherr(CpuCtx* ctx) { ret_cdecl(ctx, 0); }
void crt___set_app_type(CpuCtx* ctx)   { ret_cdecl(ctx, 0); }
void crt__controlfp_s(CpuCtx* ctx) {
    if (uint32_t p = arg32(ctx, 0)) wr32(ctx->mem, p, 0);
    ret_cdecl(ctx, 0);
}
void crt__cexit(CpuCtx* ctx)     { ret_cdecl(ctx, 0); }
void crt__exit(CpuCtx* ctx)      { std::exit(argi32(ctx, 0)); }
void crt_exit(CpuCtx* ctx)       { std::exit(argi32(ctx, 0)); }
void crt__amsg_exit(CpuCtx* ctx) { std::fprintf(stderr, "[scarborough] CRT _amsg_exit(%d)\n", argi32(ctx, 0)); std::exit(1); }
void crt__XcptFilter(CpuCtx* ctx){ ret_cdecl(ctx, 0); }
void crt__except_handler4_common(CpuCtx* ctx) { ret_cdecl(ctx, 1); }
void crt___CxxFrameHandler3(CpuCtx* ctx)      { ret_cdecl(ctx, 1); }
void crt__CxxThrowException(CpuCtx* ctx) {
    std::fprintf(stderr, "[scarborough] C++ exception thrown from guest! (obj=0x%08x)\n", arg32(ctx, 0));
    std::abort();
}
void crt__purecall(CpuCtx* ctx)  { std::fprintf(stderr, "[scarborough] _purecall!\n"); std::abort(); }
void crt_terminate(CpuCtx* ctx)  { std::fprintf(stderr, "[scarborough] terminate!\n"); std::abort(); }
void crt__invoke_watson(CpuCtx* ctx) { std::fprintf(stderr, "[scarborough] _invoke_watson!\n"); std::abort(); }
void crt__crt_debugger_hook(CpuCtx* ctx) { ret_cdecl(ctx, 0); }

void crt__errno(CpuCtx* ctx) { ret_cdecl(ctx, g_errno_va); }
void crt_strerror(CpuCtx* ctx) {
    const char* s = std::strerror(argi32(ctx, 0));
    std::strncpy(reinterpret_cast<char*>(ctx->mem + g_strerror_va), s ? s : "error", 255);
    ret_cdecl(ctx, g_strerror_va);
}
void crt_getenv(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    const char* v = name ? std::getenv(name) : nullptr;
    ret_cdecl(ctx, v ? get_memory().alloc_cstr(v) : 0u);
}
void crt__getpid(CpuCtx* ctx) {
#ifdef _WIN32
    ret_cdecl(ctx, static_cast<uint32_t>(_getpid()));
#else
    ret_cdecl(ctx, static_cast<uint32_t>(getpid()));
#endif
}

void crt__time64(CpuCtx* ctx) {
    int64_t t = static_cast<int64_t>(std::time(nullptr));
    if (uint32_t p = arg32(ctx, 0)) wr64(ctx->mem, p, static_cast<uint64_t>(t));
    ret_cdecl64(ctx, static_cast<uint64_t>(t));
}
void fill_guest_tm(uint8_t* mem, uint32_t va, const std::tm& t) {
    wr32(mem, va + 0,  t.tm_sec);
    wr32(mem, va + 4,  t.tm_min);
    wr32(mem, va + 8,  t.tm_hour);
    wr32(mem, va + 12, t.tm_mday);
    wr32(mem, va + 16, t.tm_mon);
    wr32(mem, va + 20, t.tm_year);
    wr32(mem, va + 24, t.tm_wday);
    wr32(mem, va + 28, t.tm_yday);
    wr32(mem, va + 32, t.tm_isdst);
}
void crt__gmtime64(CpuCtx* ctx) {
    uint32_t tp = arg32(ctx, 0);
    std::time_t t = tp ? static_cast<std::time_t>(rd64(ctx->mem, tp)) : std::time(nullptr);
    std::tm out{};
#ifdef _WIN32
    gmtime_s(&out, &t);
#else
    gmtime_r(&t, &out);
#endif
    fill_guest_tm(ctx->mem, g_tm_va, out);
    ret_cdecl(ctx, g_tm_va);
}
void crt__gmtime64_s(CpuCtx* ctx) {
    uint32_t out_va = arg32(ctx, 0), tp = arg32(ctx, 1);
    std::time_t t = tp ? static_cast<std::time_t>(rd64(ctx->mem, tp)) : std::time(nullptr);
    std::tm out{};
#ifdef _WIN32
    gmtime_s(&out, &t);
#else
    gmtime_r(&t, &out);
#endif
    if (out_va) fill_guest_tm(ctx->mem, out_va, out);
    ret_cdecl(ctx, 0);
}
void crt_strftime(CpuCtx* ctx) {
    char* dst = arg_cstr(ctx, 0);
    uint32_t maxn = arg32(ctx, 1);
    const char* fmt = arg_cstr(ctx, 2);
    uint32_t tm_va = arg32(ctx, 3);
    std::tm t{};
    if (tm_va) {
        t.tm_sec = rd32(ctx->mem, tm_va + 0);
        t.tm_min = rd32(ctx->mem, tm_va + 4);
        t.tm_hour = rd32(ctx->mem, tm_va + 8);
        t.tm_mday = rd32(ctx->mem, tm_va + 12);
        t.tm_mon = rd32(ctx->mem, tm_va + 16);
        t.tm_year = rd32(ctx->mem, tm_va + 20);
        t.tm_wday = rd32(ctx->mem, tm_va + 24);
        t.tm_yday = rd32(ctx->mem, tm_va + 28);
        t.tm_isdst = rd32(ctx->mem, tm_va + 32);
    }
    size_t r = (dst && fmt) ? std::strftime(dst, maxn, fmt, &t) : 0;
    ret_cdecl(ctx, static_cast<uint32_t>(r));
}

// std::exception & type_info thiscall methods
void crt_exc_ctor_str(CpuCtx* ctx)  { ret_stdcall(ctx, 4, ctx->ecx); }
void crt_exc_ctor_copy(CpuCtx* ctx) { ret_stdcall(ctx, 4, ctx->ecx); }
void crt_exc_dtor(CpuCtx* ctx)      { ret_stdcall(ctx, 0, 0); }
void crt_exc_what(CpuCtx* ctx)      { ret_stdcall(ctx, 0, get_memory().alloc_cstr("std::exception")); }
void crt_type_info_dtor(CpuCtx* ctx){ ret_stdcall(ctx, 0, 0); }

} // namespace

void register_crt_msvcr100_shims() {
    auto& mem = get_memory();
    g_iob_va      = mem.alloc_static(32 * 3, 16);
    g_errno_va    = mem.alloc_static(4, 4);
    g_tm_va       = mem.alloc_static(64, 4);
    g_strerror_va = mem.alloc_static(256, 4);

    // Data exports!
    uint32_t cmdline_str = mem.alloc_cstr("\"Bayonetta.exe\"");
    uint32_t acmdln_va   = mem.alloc_static(4, 4);
    wr32(mem.base, acmdln_va, cmdline_str);
    uint32_t commode_va  = mem.alloc_static(4, 4);
    uint32_t fmode_va    = mem.alloc_static(4, 4);
    uint32_t sys_nerr_va = mem.alloc_static(4, 4);
    wr32(mem.base, sys_nerr_va, 43);

    register_dll_data("msvcr100.dll", "_acmdln",   acmdln_va);
    register_dll_data("msvcr100.dll", "_commode",  commode_va);
    register_dll_data("msvcr100.dll", "_fmode",    fmode_va);
    register_dll_data("msvcr100.dll", "__sys_nerr", sys_nerr_va);

#define CRT(name) register_dll_export("msvcr100.dll", #name, &crt_##name)
    CRT(acos); CRT(cos); CRT(sin); CRT(tan); CRT(atan2); CRT(exp); CRT(log); CRT(log10); CRT(pow); CRT(sqrt); CRT(ceil);
    CRT(_CIcos); CRT(_CIpow); CRT(_CIfmod);
    CRT(__libm_sse2_cos); CRT(__libm_sse2_atan2); CRT(__libm_sse2_pow);
    CRT(__libm_sse2_sinf); CRT(__libm_sse2_cosf); CRT(__libm_sse2_tanf);
    CRT(__libm_sse2_asinf); CRT(__libm_sse2_acosf); CRT(__libm_sse2_log10f); CRT(__libm_sse2_powf);
    CRT(malloc); CRT(calloc); CRT(realloc); CRT(free); CRT(_strdup);
    CRT(memcpy); CRT(memcpy_s); CRT(memmove); CRT(memset); CRT(memcmp); CRT(memchr);
    CRT(strlen); CRT(strcmp); CRT(strncmp); CRT(_stricmp); CRT(_strnicmp);
    CRT(strncpy); CRT(strcpy_s); CRT(strncpy_s); CRT(strcat_s); CRT(strncat_s);
    CRT(strchr); CRT(strrchr); CRT(strstr); CRT(strpbrk); CRT(strtok); CRT(_strlwr_s);
    CRT(_mbschr); CRT(_mbsnbcpy); CRT(_mbspbrk); CRT(_ismbblead);
    CRT(wcscpy_s); CRT(wcstombs); CRT(_splitpath_s);
    CRT(sprintf); CRT(sprintf_s); CRT(vsprintf_s); CRT(vswprintf_s); CRT(sscanf);
    CRT(atoi); CRT(strtol); CRT(strtoul); CRT(_strtoi64); CRT(strtod);
    CRT(isalpha); CRT(isdigit); CRT(isalnum); CRT(isspace); CRT(isupper); CRT(islower);
    CRT(isprint); CRT(isgraph); CRT(isxdigit); CRT(tolower);
    CRT(div); CRT(ldiv); CRT(srand); CRT(rand);
    CRT(__iob_func); CRT(fopen); CRT(fclose); CRT(fread); CRT(fwrite); CRT(fseek);
    CRT(fflush); CRT(fgets); CRT(fputs); CRT(fputc); CRT(feof); CRT(ferror);
    CRT(_open); CRT(_close); CRT(_read); CRT(_write); CRT(_lseeki64);
    CRT(_stat64); CRT(_fstat64); CRT(_findfirst64i32); CRT(_findclose);
    CRT(qsort);
    CRT(_beginthread); CRT(_beginthreadex); CRT(_endthread); CRT(_endthreadex);
    CRT(_initterm); CRT(_initterm_e); CRT(__getmainargs);
    CRT(_onexit); CRT(__dllonexit); CRT(_lock); CRT(_unlock);
    CRT(_configthreadlocale); CRT(__setusermatherr); CRT(__set_app_type); CRT(_controlfp_s);
    CRT(_cexit); CRT(_exit); CRT(exit); CRT(_amsg_exit);
    CRT(_XcptFilter); CRT(_except_handler4_common); CRT(__CxxFrameHandler3); CRT(_CxxThrowException);
    CRT(_purecall); CRT(_invoke_watson); CRT(_crt_debugger_hook);
    CRT(_errno); CRT(strerror); CRT(getenv); CRT(_getpid);
    CRT(_time64); CRT(_gmtime64); CRT(_gmtime64_s); CRT(strftime);
#undef CRT

    register_dll_export("msvcr100.dll", "?terminate@@YAXXZ", &crt_terminate);
    register_dll_export("msvcr100.dll", "??0exception@std@@QAE@ABQBD@Z", &crt_exc_ctor_str);
    register_dll_export("msvcr100.dll", "??0exception@std@@QAE@ABV01@@Z", &crt_exc_ctor_copy);
    register_dll_export("msvcr100.dll", "??1exception@std@@UAE@XZ", &crt_exc_dtor);
    register_dll_export("msvcr100.dll", "?what@exception@std@@UBEPBDXZ", &crt_exc_what);
    register_dll_export("msvcr100.dll", "?_type_info_dtor_internal_method@type_info@@QAEXXZ", &crt_type_info_dtor);
}

} // namespace scarborough

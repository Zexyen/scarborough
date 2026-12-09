#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <bit>
#include <limits>

// The lifter writes lock-prefixed instructions as GCC/Clang __atomic builtins. MSVC has none, so it gets the two the
// lifter uses. Guest addresses can be unaligned, which locked x86-64 instructions allow.
#if defined(_MSC_VER) && !defined(__clang__)
#include <atomic>
#define __ATOMIC_SEQ_CST 5
template <class T> inline T __atomic_exchange_n(T* p, T v, int) { return std::atomic_ref<T>(*p).exchange(v); }
template <class T> inline T __atomic_fetch_add(T* p, T v, int) { return std::atomic_ref<T>(*p).fetch_add(v); }
#endif

namespace scarborough {

union alignas(16) XmmReg {
    uint8_t  u8[16];
    int8_t   i8[16];
    uint16_t u16[8];
    int16_t  i16[8];
    uint32_t u32[4];
    int32_t  i32[4];
    uint64_t u64[2];
    int64_t  i64[2];
    float    f32[4];
    double   f64[2];
};

union alignas(8) MmReg {
    uint8_t  u8[8];
    int8_t   i8[8];
    uint16_t u16[4];
    int16_t  i16[4];
    uint32_t u32[2];
    int32_t  i32[2];
    uint64_t u64;
    int64_t  i64;
    float    f32[2];
};

struct alignas(64) CpuCtx {
    uint8_t* mem = nullptr;

    // 32-bit GPRs
    uint32_t eax = 0;
    uint32_t ecx = 0;
    uint32_t edx = 0;
    uint32_t ebx = 0;
    uint32_t esp = 0;
    uint32_t ebp = 0;
    uint32_t esi = 0;
    uint32_t edi = 0;

    // Last guest EIP (useful for crash diagnostics & indirect calls)
    uint32_t eip = 0;

    // Win32 TEB linear guest address (FS segment base)
    uint32_t fs_base = 0;

    // EFLAGS decomposed (0 or 1)
    uint8_t cf = 0;
    uint8_t pf = 0;
    uint8_t af = 0;
    uint8_t zf = 0;
    uint8_t sf = 0;
    uint8_t of = 0;
    uint8_t df = 0;

    // x87 FPU state
    double   fpu_st[8] = {};
    int32_t  fpu_top   = 0;
    uint16_t fpu_cw    = 0x027Fu;
    uint16_t fpu_sw    = 0;

    // MMX & SSE registers
    MmReg  mm[8]  = {};
    XmmReg xmm[8] = {};
    uint32_t mxcsr = 0x1F80u;

    // Thread-local Win32 LastError
    uint32_t last_error = 0;
    uint32_t thread_id  = 1;
};

// ---------------- Memory Accessors ----------------

static inline uint8_t rd8(const uint8_t* __restrict mem, uint32_t addr) {
    return mem[addr];
}
static inline uint16_t rd16(const uint8_t* __restrict mem, uint32_t addr) {
    uint16_t v;
    std::memcpy(&v, mem + addr, 2);
    return v;
}
static inline uint32_t rd32(const uint8_t* __restrict mem, uint32_t addr) {
    uint32_t v;
    std::memcpy(&v, mem + addr, 4);
    return v;
}
static inline uint64_t rd64(const uint8_t* __restrict mem, uint32_t addr) {
    uint64_t v;
    std::memcpy(&v, mem + addr, 8);
    return v;
}
static inline float rdf32(const uint8_t* __restrict mem, uint32_t addr) {
    float v;
    std::memcpy(&v, mem + addr, 4);
    return v;
}
static inline double rdf64(const uint8_t* __restrict mem, uint32_t addr) {
    double v;
    std::memcpy(&v, mem + addr, 8);
    return v;
}
static inline XmmReg rd128(const uint8_t* __restrict mem, uint32_t addr) {
    XmmReg v;
    std::memcpy(&v, mem + addr, 16);
    return v;
}

static inline void wr8(uint8_t* __restrict mem, uint32_t addr, uint8_t v) {
    mem[addr] = v;
}
static inline void wr16(uint8_t* __restrict mem, uint32_t addr, uint16_t v) {
    std::memcpy(mem + addr, &v, 2);
}
static inline void wr32(uint8_t* __restrict mem, uint32_t addr, uint32_t v) {
    std::memcpy(mem + addr, &v, 4);
}
static inline void wr64(uint8_t* __restrict mem, uint32_t addr, uint64_t v) {
    std::memcpy(mem + addr, &v, 8);
}
static inline void wrf32(uint8_t* __restrict mem, uint32_t addr, float v) {
    std::memcpy(mem + addr, &v, 4);
}
static inline void wrf64(uint8_t* __restrict mem, uint32_t addr, double v) {
    std::memcpy(mem + addr, &v, 8);
}
static inline void wr128(uint8_t* __restrict mem, uint32_t addr, const XmmReg& v) {
    std::memcpy(mem + addr, &v, 16);
}

// ---------------- Register Sub-field Helpers ----------------

static inline uint8_t  get_lo8(uint32_t r)  { return static_cast<uint8_t>(r & 0xFFu); }
static inline uint8_t  get_hi8(uint32_t r)  { return static_cast<uint8_t>((r >> 8) & 0xFFu); }
static inline uint16_t get_lo16(uint32_t r) { return static_cast<uint16_t>(r & 0xFFFFu); }

static inline void set_lo8(uint32_t& r, uint8_t v)   { r = (r & 0xFFFFFF00u) | static_cast<uint32_t>(v); }
static inline void set_hi8(uint32_t& r, uint8_t v)   { r = (r & 0xFFFF00FFu) | (static_cast<uint32_t>(v) << 8); }
static inline void set_lo16(uint32_t& r, uint16_t v) { r = (r & 0xFFFF0000u) | static_cast<uint32_t>(v); }

// ---------------- Stack Helpers ----------------

static inline void push32(CpuCtx* __restrict ctx, uint32_t v) {
    ctx->esp -= 4;
    wr32(ctx->mem, ctx->esp, v);
}
static inline uint32_t pop32(CpuCtx* __restrict ctx) {
    uint32_t v = rd32(ctx->mem, ctx->esp);
    ctx->esp += 4;
    return v;
}
static inline void push16(CpuCtx* __restrict ctx, uint16_t v) {
    ctx->esp -= 2;
    wr16(ctx->mem, ctx->esp, v);
}
static inline uint16_t pop16(CpuCtx* __restrict ctx) {
    uint16_t v = rd16(ctx->mem, ctx->esp);
    ctx->esp += 2;
    return v;
}

// ---------------- EFLAGS Helpers ----------------

static inline uint8_t parity8(uint8_t v) {
    return static_cast<uint8_t>((std::popcount(v) & 1) == 0);
}

static inline uint32_t pack_eflags(const CpuCtx* __restrict ctx) {
    return 0x00000202u
        | (static_cast<uint32_t>(ctx->cf & 1) << 0)
        | (static_cast<uint32_t>(ctx->pf & 1) << 2)
        | (static_cast<uint32_t>(ctx->af & 1) << 4)
        | (static_cast<uint32_t>(ctx->zf & 1) << 6)
        | (static_cast<uint32_t>(ctx->sf & 1) << 7)
        | (static_cast<uint32_t>(ctx->df & 1) << 10)
        | (static_cast<uint32_t>(ctx->of & 1) << 11);
}

static inline void unpack_eflags(CpuCtx* __restrict ctx, uint32_t f) {
    ctx->cf = static_cast<uint8_t>((f >> 0) & 1);
    ctx->pf = static_cast<uint8_t>((f >> 2) & 1);
    ctx->af = static_cast<uint8_t>((f >> 4) & 1);
    ctx->zf = static_cast<uint8_t>((f >> 6) & 1);
    ctx->sf = static_cast<uint8_t>((f >> 7) & 1);
    ctx->df = static_cast<uint8_t>((f >> 10) & 1);
    ctx->of = static_cast<uint8_t>((f >> 11) & 1);
}

static inline uint8_t pack_lahf(const CpuCtx* __restrict ctx) {
    return static_cast<uint8_t>(
        0x02u
        | ((ctx->cf & 1) << 0)
        | ((ctx->pf & 1) << 2)
        | ((ctx->af & 1) << 4)
        | ((ctx->zf & 1) << 6)
        | ((ctx->sf & 1) << 7));
}

static inline void unpack_sahf(CpuCtx* __restrict ctx, uint8_t ah) {
    ctx->cf = (ah >> 0) & 1;
    ctx->pf = (ah >> 2) & 1;
    ctx->af = (ah >> 4) & 1;
    ctx->zf = (ah >> 6) & 1;
    ctx->sf = (ah >> 7) & 1;
}

// ---------------- ALU Flag Operations ----------------

static inline void set_szp8(CpuCtx* __restrict ctx, uint8_t r) {
    ctx->zf = (r == 0);
    ctx->sf = (r >> 7) & 1;
    ctx->pf = parity8(r);
}
static inline void set_szp16(CpuCtx* __restrict ctx, uint16_t r) {
    ctx->zf = (r == 0);
    ctx->sf = (r >> 15) & 1;
    ctx->pf = parity8(static_cast<uint8_t>(r));
}
static inline void set_szp32(CpuCtx* __restrict ctx, uint32_t r) {
    ctx->zf = (r == 0);
    ctx->sf = (r >> 31) & 1;
    ctx->pf = parity8(static_cast<uint8_t>(r));
}

static inline uint8_t alu_add8(CpuCtx* __restrict ctx, uint8_t a, uint8_t b) {
    uint16_t res = static_cast<uint16_t>(a) + static_cast<uint16_t>(b);
    uint8_t r = static_cast<uint8_t>(res);
    ctx->cf = (res > 0xFFu);
    ctx->of = ((~(a ^ b) & (a ^ r)) >> 7) & 1;
    ctx->af = (((a ^ b ^ r) >> 4) & 1);
    set_szp8(ctx, r);
    return r;
}
static inline uint16_t alu_add16(CpuCtx* __restrict ctx, uint16_t a, uint16_t b) {
    uint32_t res = static_cast<uint32_t>(a) + static_cast<uint32_t>(b);
    uint16_t r = static_cast<uint16_t>(res);
    ctx->cf = (res > 0xFFFFu);
    ctx->of = ((~(a ^ b) & (a ^ r)) >> 15) & 1;
    ctx->af = (((a ^ b ^ r) >> 4) & 1);
    set_szp16(ctx, r);
    return r;
}
static inline uint32_t alu_add32(CpuCtx* __restrict ctx, uint32_t a, uint32_t b) {
    uint64_t res = static_cast<uint64_t>(a) + static_cast<uint64_t>(b);
    uint32_t r = static_cast<uint32_t>(res);
    ctx->cf = (res > 0xFFFFFFFFull);
    ctx->of = ((~(a ^ b) & (a ^ r)) >> 31) & 1;
    ctx->af = (((a ^ b ^ r) >> 4) & 1);
    set_szp32(ctx, r);
    return r;
}

static inline uint8_t alu_adc8(CpuCtx* __restrict ctx, uint8_t a, uint8_t b) {
    uint16_t c = ctx->cf & 1;
    uint16_t res = static_cast<uint16_t>(a) + static_cast<uint16_t>(b) + c;
    uint8_t r = static_cast<uint8_t>(res);
    ctx->cf = (res > 0xFFu);
    ctx->of = ((~(a ^ b) & (a ^ r)) >> 7) & 1;
    ctx->af = (((a ^ b ^ r) >> 4) & 1);
    set_szp8(ctx, r);
    return r;
}
static inline uint16_t alu_adc16(CpuCtx* __restrict ctx, uint16_t a, uint16_t b) {
    uint32_t c = ctx->cf & 1;
    uint32_t res = static_cast<uint32_t>(a) + static_cast<uint32_t>(b) + c;
    uint16_t r = static_cast<uint16_t>(res);
    ctx->cf = (res > 0xFFFFu);
    ctx->of = ((~(a ^ b) & (a ^ r)) >> 15) & 1;
    ctx->af = (((a ^ b ^ r) >> 4) & 1);
    set_szp16(ctx, r);
    return r;
}
static inline uint32_t alu_adc32(CpuCtx* __restrict ctx, uint32_t a, uint32_t b) {
    uint64_t c = ctx->cf & 1;
    uint64_t res = static_cast<uint64_t>(a) + static_cast<uint64_t>(b) + c;
    uint32_t r = static_cast<uint32_t>(res);
    ctx->cf = (res > 0xFFFFFFFFull);
    ctx->of = ((~(a ^ b) & (a ^ r)) >> 31) & 1;
    ctx->af = (((a ^ b ^ r) >> 4) & 1);
    set_szp32(ctx, r);
    return r;
}

static inline uint8_t alu_sub8(CpuCtx* __restrict ctx, uint8_t a, uint8_t b) {
    uint8_t r = static_cast<uint8_t>(a - b);
    ctx->cf = (a < b);
    ctx->of = (((a ^ b) & (a ^ r)) >> 7) & 1;
    ctx->af = (((a ^ b ^ r) >> 4) & 1);
    set_szp8(ctx, r);
    return r;
}
static inline uint16_t alu_sub16(CpuCtx* __restrict ctx, uint16_t a, uint16_t b) {
    uint16_t r = static_cast<uint16_t>(a - b);
    ctx->cf = (a < b);
    ctx->of = (((a ^ b) & (a ^ r)) >> 15) & 1;
    ctx->af = (((a ^ b ^ r) >> 4) & 1);
    set_szp16(ctx, r);
    return r;
}
static inline uint32_t alu_sub32(CpuCtx* __restrict ctx, uint32_t a, uint32_t b) {
    uint32_t r = a - b;
    ctx->cf = (a < b);
    ctx->of = (((a ^ b) & (a ^ r)) >> 31) & 1;
    ctx->af = (((a ^ b ^ r) >> 4) & 1);
    set_szp32(ctx, r);
    return r;
}

static inline uint8_t alu_sbb8(CpuCtx* __restrict ctx, uint8_t a, uint8_t b) {
    uint16_t c = ctx->cf & 1;
    uint16_t sub = static_cast<uint16_t>(b) + c;
    uint8_t r = static_cast<uint8_t>(a - sub);
    ctx->cf = (static_cast<uint16_t>(a) < sub);
    ctx->of = (((a ^ b) & (a ^ r)) >> 7) & 1;
    ctx->af = (((a ^ b ^ r) >> 4) & 1);
    set_szp8(ctx, r);
    return r;
}
static inline uint16_t alu_sbb16(CpuCtx* __restrict ctx, uint16_t a, uint16_t b) {
    uint32_t c = ctx->cf & 1;
    uint32_t sub = static_cast<uint32_t>(b) + c;
    uint16_t r = static_cast<uint16_t>(a - sub);
    ctx->cf = (static_cast<uint32_t>(a) < sub);
    ctx->of = (((a ^ b) & (a ^ r)) >> 15) & 1;
    ctx->af = (((a ^ b ^ r) >> 4) & 1);
    set_szp16(ctx, r);
    return r;
}
static inline uint32_t alu_sbb32(CpuCtx* __restrict ctx, uint32_t a, uint32_t b) {
    uint64_t c = ctx->cf & 1;
    uint64_t sub = static_cast<uint64_t>(b) + c;
    uint32_t r = static_cast<uint32_t>(static_cast<uint64_t>(a) - sub);
    ctx->cf = (static_cast<uint64_t>(a) < sub);
    ctx->of = (((a ^ b) & (a ^ r)) >> 31) & 1;
    ctx->af = (((a ^ b ^ r) >> 4) & 1);
    set_szp32(ctx, r);
    return r;
}

static inline uint8_t alu_inc8(CpuCtx* __restrict ctx, uint8_t a) {
    uint8_t r = static_cast<uint8_t>(a + 1);
    ctx->of = (r == 0x80u);
    ctx->af = ((r & 0x0Fu) == 0);
    set_szp8(ctx, r);
    return r;
}
static inline uint16_t alu_inc16(CpuCtx* __restrict ctx, uint16_t a) {
    uint16_t r = static_cast<uint16_t>(a + 1);
    ctx->of = (r == 0x8000u);
    ctx->af = ((r & 0x0Fu) == 0);
    set_szp16(ctx, r);
    return r;
}
static inline uint32_t alu_inc32(CpuCtx* __restrict ctx, uint32_t a) {
    uint32_t r = a + 1;
    ctx->of = (r == 0x80000000u);
    ctx->af = ((r & 0x0Fu) == 0);
    set_szp32(ctx, r);
    return r;
}

static inline uint8_t alu_dec8(CpuCtx* __restrict ctx, uint8_t a) {
    uint8_t r = static_cast<uint8_t>(a - 1);
    ctx->of = (a == 0x80u);
    ctx->af = ((a & 0x0Fu) == 0);
    set_szp8(ctx, r);
    return r;
}
static inline uint16_t alu_dec16(CpuCtx* __restrict ctx, uint16_t a) {
    uint16_t r = static_cast<uint16_t>(a - 1);
    ctx->of = (a == 0x8000u);
    ctx->af = ((a & 0x0Fu) == 0);
    set_szp16(ctx, r);
    return r;
}
static inline uint32_t alu_dec32(CpuCtx* __restrict ctx, uint32_t a) {
    uint32_t r = a - 1;
    ctx->of = (a == 0x80000000u);
    ctx->af = ((a & 0x0Fu) == 0);
    set_szp32(ctx, r);
    return r;
}

static inline uint8_t alu_neg8(CpuCtx* __restrict ctx, uint8_t a) {
    return alu_sub8(ctx, 0, a);
}
static inline uint16_t alu_neg16(CpuCtx* __restrict ctx, uint16_t a) {
    return alu_sub16(ctx, 0, a);
}
static inline uint32_t alu_neg32(CpuCtx* __restrict ctx, uint32_t a) {
    return alu_sub32(ctx, 0, a);
}

static inline uint8_t alu_logic8(CpuCtx* __restrict ctx, uint8_t r) {
    ctx->cf = 0; ctx->of = 0; ctx->af = 0;
    set_szp8(ctx, r);
    return r;
}
static inline uint16_t alu_logic16(CpuCtx* __restrict ctx, uint16_t r) {
    ctx->cf = 0; ctx->of = 0; ctx->af = 0;
    set_szp16(ctx, r);
    return r;
}
static inline uint32_t alu_logic32(CpuCtx* __restrict ctx, uint32_t r) {
    ctx->cf = 0; ctx->of = 0; ctx->af = 0;
    set_szp32(ctx, r);
    return r;
}

// ---------------- Shifts & Rotates ----------------

static inline uint8_t alu_shl8(CpuCtx* __restrict ctx, uint8_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    uint32_t wide = static_cast<uint32_t>(a) << cnt;
    uint8_t r = static_cast<uint8_t>(wide);
    ctx->cf = (cnt <= 8) ? static_cast<uint8_t>((wide >> 8) & 1) : 0;
    if (cnt == 1) ctx->of = ((r >> 7) ^ ctx->cf) & 1;
    set_szp8(ctx, r);
    return r;
}
static inline uint16_t alu_shl16(CpuCtx* __restrict ctx, uint16_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    uint32_t wide = static_cast<uint32_t>(a) << cnt;
    uint16_t r = static_cast<uint16_t>(wide);
    ctx->cf = (cnt <= 16) ? static_cast<uint8_t>((wide >> 16) & 1) : 0;
    if (cnt == 1) ctx->of = ((r >> 15) ^ ctx->cf) & 1;
    set_szp16(ctx, r);
    return r;
}
static inline uint32_t alu_shl32(CpuCtx* __restrict ctx, uint32_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    uint32_t r = a << cnt;
    ctx->cf = static_cast<uint8_t>((a >> (32 - cnt)) & 1);
    if (cnt == 1) ctx->of = ((r >> 31) ^ ctx->cf) & 1;
    set_szp32(ctx, r);
    return r;
}

static inline uint8_t alu_shr8(CpuCtx* __restrict ctx, uint8_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    ctx->cf = (cnt <= 8) ? static_cast<uint8_t>((a >> (cnt - 1)) & 1) : 0;
    uint8_t r = (cnt < 8) ? static_cast<uint8_t>(a >> cnt) : 0;
    if (cnt == 1) ctx->of = (a >> 7) & 1;
    set_szp8(ctx, r);
    return r;
}
static inline uint16_t alu_shr16(CpuCtx* __restrict ctx, uint16_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    ctx->cf = (cnt <= 16) ? static_cast<uint8_t>((a >> (cnt - 1)) & 1) : 0;
    uint16_t r = (cnt < 16) ? static_cast<uint16_t>(a >> cnt) : 0;
    if (cnt == 1) ctx->of = (a >> 15) & 1;
    set_szp16(ctx, r);
    return r;
}
static inline uint32_t alu_shr32(CpuCtx* __restrict ctx, uint32_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    ctx->cf = static_cast<uint8_t>((a >> (cnt - 1)) & 1);
    uint32_t r = a >> cnt;
    if (cnt == 1) ctx->of = (a >> 31) & 1;
    set_szp32(ctx, r);
    return r;
}

static inline uint8_t alu_sar8(CpuCtx* __restrict ctx, uint8_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    int8_t sa = static_cast<int8_t>(a);
    ctx->cf = (cnt < 8) ? static_cast<uint8_t>((sa >> (cnt - 1)) & 1) : static_cast<uint8_t>(sa < 0);
    uint8_t r = static_cast<uint8_t>((cnt < 8) ? (sa >> cnt) : (sa < 0 ? -1 : 0));
    if (cnt == 1) ctx->of = 0;
    set_szp8(ctx, r);
    return r;
}
static inline uint16_t alu_sar16(CpuCtx* __restrict ctx, uint16_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    int16_t sa = static_cast<int16_t>(a);
    ctx->cf = (cnt < 16) ? static_cast<uint8_t>((sa >> (cnt - 1)) & 1) : static_cast<uint8_t>(sa < 0);
    uint16_t r = static_cast<uint16_t>((cnt < 16) ? (sa >> cnt) : (sa < 0 ? -1 : 0));
    if (cnt == 1) ctx->of = 0;
    set_szp16(ctx, r);
    return r;
}
static inline uint32_t alu_sar32(CpuCtx* __restrict ctx, uint32_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    int32_t sa = static_cast<int32_t>(a);
    ctx->cf = static_cast<uint8_t>((sa >> (cnt - 1)) & 1);
    uint32_t r = static_cast<uint32_t>(sa >> cnt);
    if (cnt == 1) ctx->of = 0;
    set_szp32(ctx, r);
    return r;
}

static inline uint8_t alu_rol8(CpuCtx* __restrict ctx, uint8_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    uint8_t c = cnt & 7u;
    uint8_t r = c ? static_cast<uint8_t>((a << c) | (a >> (8 - c))) : a;
    ctx->cf = r & 1;
    if (cnt == 1) ctx->of = ((r >> 7) ^ ctx->cf) & 1;
    return r;
}
static inline uint16_t alu_rol16(CpuCtx* __restrict ctx, uint16_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    uint8_t c = cnt & 15u;
    uint16_t r = c ? static_cast<uint16_t>((a << c) | (a >> (16 - c))) : a;
    ctx->cf = r & 1;
    if (cnt == 1) ctx->of = ((r >> 15) ^ ctx->cf) & 1;
    return r;
}
static inline uint32_t alu_rol32(CpuCtx* __restrict ctx, uint32_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    uint32_t r = (a << cnt) | (a >> (32 - cnt));
    ctx->cf = r & 1;
    if (cnt == 1) ctx->of = ((r >> 31) ^ ctx->cf) & 1;
    return r;
}

static inline uint8_t alu_ror8(CpuCtx* __restrict ctx, uint8_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    uint8_t c = cnt & 7u;
    uint8_t r = c ? static_cast<uint8_t>((a >> c) | (a << (8 - c))) : a;
    ctx->cf = (r >> 7) & 1;
    if (cnt == 1) ctx->of = (((r >> 7) ^ (r >> 6)) & 1);
    return r;
}
static inline uint16_t alu_ror16(CpuCtx* __restrict ctx, uint16_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    uint8_t c = cnt & 15u;
    uint16_t r = c ? static_cast<uint16_t>((a >> c) | (a << (16 - c))) : a;
    ctx->cf = (r >> 15) & 1;
    if (cnt == 1) ctx->of = (((r >> 15) ^ (r >> 14)) & 1);
    return r;
}
static inline uint32_t alu_ror32(CpuCtx* __restrict ctx, uint32_t a, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return a;
    uint32_t r = (a >> cnt) | (a << (32 - cnt));
    ctx->cf = (r >> 31) & 1;
    if (cnt == 1) ctx->of = (((r >> 31) ^ (r >> 30)) & 1);
    return r;
}

static inline uint32_t alu_rcl32(CpuCtx* __restrict ctx, uint32_t a, uint8_t cnt) {
    cnt = (cnt & 0x1Fu);
    if (cnt == 0) return a;
    uint32_t r = a;
    uint8_t cf = ctx->cf & 1;
    for (uint8_t i = 0; i < cnt; ++i) {
        uint8_t next_cf = (r >> 31) & 1;
        r = (r << 1) | cf;
        cf = next_cf;
    }
    ctx->cf = cf;
    if (cnt == 1) ctx->of = ((r >> 31) ^ cf) & 1;
    return r;
}
static inline uint32_t alu_rcr32(CpuCtx* __restrict ctx, uint32_t a, uint8_t cnt) {
    cnt = (cnt & 0x1Fu);
    if (cnt == 0) return a;
    uint32_t r = a;
    uint8_t cf = ctx->cf & 1;
    if (cnt == 1) ctx->of = ((r >> 31) ^ cf) & 1;
    for (uint8_t i = 0; i < cnt; ++i) {
        uint8_t next_cf = r & 1;
        r = (r >> 1) | (static_cast<uint32_t>(cf) << 31);
        cf = next_cf;
    }
    ctx->cf = cf;
    return r;
}

static inline uint32_t alu_shld32(CpuCtx* __restrict ctx, uint32_t dst, uint32_t src, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return dst;
    ctx->cf = static_cast<uint8_t>((dst >> (32 - cnt)) & 1);
    uint32_t r = (dst << cnt) | (src >> (32 - cnt));
    if (cnt == 1) ctx->of = ((r >> 31) ^ ctx->cf) & 1;
    set_szp32(ctx, r);
    return r;
}
static inline uint32_t alu_shrd32(CpuCtx* __restrict ctx, uint32_t dst, uint32_t src, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return dst;
    ctx->cf = static_cast<uint8_t>((dst >> (cnt - 1)) & 1);
    uint32_t r = (dst >> cnt) | (src << (32 - cnt));
    if (cnt == 1) ctx->of = ((r >> 31) ^ (dst >> 31)) & 1;
    set_szp32(ctx, r);
    return r;
}
static inline uint16_t alu_shld16(CpuCtx* __restrict ctx, uint16_t dst, uint16_t src, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return dst;
    uint32_t wide = (static_cast<uint32_t>(dst) << 16) | src;
    uint16_t r = (cnt <= 16) ? static_cast<uint16_t>((wide << cnt) >> 16) : static_cast<uint16_t>(src << (cnt - 16));
    ctx->cf = static_cast<uint8_t>((wide >> (32 - cnt)) & 1);
    if (cnt == 1) ctx->of = ((r >> 15) ^ ctx->cf) & 1;
    set_szp16(ctx, r);
    return r;
}
static inline uint16_t alu_shrd16(CpuCtx* __restrict ctx, uint16_t dst, uint16_t src, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (cnt == 0) return dst;
    uint32_t wide = (static_cast<uint32_t>(src) << 16) | dst;
    uint16_t r = (cnt <= 16) ? static_cast<uint16_t>(wide >> cnt) : static_cast<uint16_t>(src >> (cnt - 16));
    ctx->cf = static_cast<uint8_t>((wide >> (cnt - 1)) & 1);
    if (cnt == 1) ctx->of = ((r >> 15) ^ (dst >> 15)) & 1;
    set_szp16(ctx, r);
    return r;
}

// ---------------- x87 FPU Helpers ----------------

static inline double& fpu_st(CpuCtx* __restrict ctx, int i) {
    return ctx->fpu_st[(ctx->fpu_top + i) & 7];
}
static inline void fpu_push(CpuCtx* __restrict ctx, double v) {
    ctx->fpu_top = (ctx->fpu_top - 1) & 7;
    ctx->fpu_st[ctx->fpu_top] = v;
}
static inline double fpu_pop(CpuCtx* __restrict ctx) {
    double v = ctx->fpu_st[ctx->fpu_top];
    ctx->fpu_top = (ctx->fpu_top + 1) & 7;
    return v;
}
static inline uint16_t fpu_get_sw(const CpuCtx* __restrict ctx) {
    return static_cast<uint16_t>((ctx->fpu_sw & ~0x3800u) | ((static_cast<uint16_t>(ctx->fpu_top) & 7u) << 11));
}
static inline void fpu_compare_sw(CpuCtx* __restrict ctx, double a, double b) {
    ctx->fpu_sw &= ~0x4500u;
    if (std::isnan(a) || std::isnan(b)) {
        ctx->fpu_sw |= 0x4500u;
    } else if (a < b) {
        ctx->fpu_sw |= 0x0100u;
    } else if (a == b) {
        ctx->fpu_sw |= 0x4000u;
    }
}
static inline void fp_compare_eflags(CpuCtx* __restrict ctx, double a, double b) {
    ctx->of = 0; ctx->sf = 0; ctx->af = 0;
    if (std::isnan(a) || std::isnan(b)) {
        ctx->zf = 1; ctx->pf = 1; ctx->cf = 1;
    } else if (a < b) {
        ctx->zf = 0; ctx->pf = 0; ctx->cf = 1;
    } else if (a == b) {
        ctx->zf = 1; ctx->pf = 0; ctx->cf = 0;
    } else {
        ctx->zf = 0; ctx->pf = 0; ctx->cf = 0;
    }
}
static inline int64_t fpu_round_to_int(const CpuCtx* __restrict ctx, double v) {
    uint16_t rc = (ctx->fpu_cw >> 10) & 3u;
    double r;
    switch (rc) {
        case 0: r = std::nearbyint(v); break;
        case 1: r = std::floor(v); break;
        case 2: r = std::ceil(v); break;
        default: r = std::trunc(v); break;
    }
    if (std::isnan(r) || r < -9223372036854775808.0 || r >= 9223372036854775808.0) {
        return static_cast<int64_t>(0x8000000000000000ull);
    }
    return static_cast<int64_t>(r);
}

// ---------------- SSE / MMX Helpers ----------------

static inline int16_t sat_i16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return static_cast<int16_t>(v);
}
static inline uint8_t sat_u8(int32_t v) {
    if (v > 255) return 255;
    if (v < 0) return 0;
    return static_cast<uint8_t>(v);
}
static inline int8_t sat_i8(int32_t v) {
    if (v > 127) return 127;
    if (v < -128) return -128;
    return static_cast<int8_t>(v);
}
static inline uint16_t sat_u16(int32_t v) {
    if (v > 65535) return 65535;
    if (v < 0) return 0;
    return static_cast<uint16_t>(v);
}

static inline uint32_t sse_cmp_f32(float a, float b, uint8_t pred) {
    bool res = false;
    switch (pred & 7u) {
        case 0: res = (a == b); break;
        case 1: res = (a < b); break;
        case 2: res = (a <= b); break;
        case 3: res = (std::isnan(a) || std::isnan(b)); break;
        case 4: res = !(a == b); break;
        case 5: res = !(a < b); break;
        case 6: res = !(a <= b); break;
        case 7: res = !(std::isnan(a) || std::isnan(b)); break;
    }
    return res ? 0xFFFFFFFFu : 0u;
}
static inline uint64_t sse_cmp_f64(double a, double b, uint8_t pred) {
    bool res = false;
    switch (pred & 7u) {
        case 0: res = (a == b); break;
        case 1: res = (a < b); break;
        case 2: res = (a <= b); break;
        case 3: res = (std::isnan(a) || std::isnan(b)); break;
        case 4: res = !(a == b); break;
        case 5: res = !(a < b); break;
        case 6: res = !(a <= b); break;
        case 7: res = !(std::isnan(a) || std::isnan(b)); break;
    }
    return res ? 0xFFFFFFFFFFFFFFFFull : 0ull;
}

} // namespace scarborough

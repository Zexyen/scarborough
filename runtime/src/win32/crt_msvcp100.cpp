#include "scarborough/runtime.h"
#include "scarborough/dispatch.h"
#include "scarborough/memory.h"
#include "scarborough/com.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace scarborough {

namespace {

void msvcp_Xout_of_range(CpuCtx* ctx) {
    std::fprintf(stderr, "[scarborough] std::_Xout_of_range: %s\n", arg_cstr(ctx, 0) ? arg_cstr(ctx, 0) : "");
    ret_cdecl(ctx, 0);
}
void msvcp_Xlength_error(CpuCtx* ctx) {
    std::fprintf(stderr, "[scarborough] std::_Xlength_error: %s\n", arg_cstr(ctx, 0) ? arg_cstr(ctx, 0) : "");
    ret_cdecl(ctx, 0);
}

// MSVC 2010 std::basic_streambuf<char> layout (0x3C bytes):
// +0x00 vtable
// +0x04 _Pmutex (unused)
// +0x08 _Gfirst,  +0x0C _Pfirst,  +0x10 _IGfirst(&+0x08), +0x14 _IPfirst(&+0x0C)
// +0x18 _Gnext,   +0x1C _Pnext,   +0x20 _IGnext(&+0x18),  +0x24 _IPnext(&+0x1C)
// +0x28 _Gcount,  +0x2C _Pcount,  +0x30 _IGcount(&+0x28), +0x34 _IPcount(&+0x2C)
// +0x38 _Plocale
void msvcp_streambuf_ctor(CpuCtx* ctx) {
    uint32_t self = ctx->ecx;
    if (self) {
        std::memset(ctx->mem + self + 4, 0, 0x38);
        wr32(ctx->mem, self + 0x10, self + 0x08);
        wr32(ctx->mem, self + 0x14, self + 0x0C);
        wr32(ctx->mem, self + 0x20, self + 0x18);
        wr32(ctx->mem, self + 0x24, self + 0x1C);
        wr32(ctx->mem, self + 0x30, self + 0x28);
        wr32(ctx->mem, self + 0x34, self + 0x2C);
    }
    ret_stdcall(ctx, 0, self);
}

void msvcp_basic_ios_ctor(CpuCtx* ctx) {
    uint32_t self = ctx->ecx;
    if (self) {
        std::memset(ctx->mem + self + 4, 0, 0x44);
    }
    ret_stdcall(ctx, 0, self);
}

void msvcp_basic_iostream_ctor(CpuCtx* ctx) {
    uint32_t self = ctx->ecx;
    uint32_t sb   = arg32(ctx, 0);
    if (self) {
        uint32_t vbptr = rd32(ctx->mem, self);
        if (vbptr >= 0x00400000u && vbptr < 0x10000000u) {
            int32_t vb_off = static_cast<int32_t>(rd32(ctx->mem, vbptr + 4));
            uint32_t ios = self + static_cast<uint32_t>(vb_off);
            wr32(ctx->mem, ios + 0x0C, 0);  // _Mystate = goodbit
            wr32(ctx->mem, ios + 0x38, sb); // _Mystrbuf = sb
            wr32(ctx->mem, ios + 0x3C, 0);  // _Tiestr = nullptr
        }
    }
    ret_stdcall(ctx, 8, self);
}

void msvcp_streambuf_Pninc(CpuCtx* ctx) {
    uint32_t self = ctx->ecx;
    if (!self) { ret_stdcall(ctx, 0, 0); return; }
    uint32_t pnext_ptr = rd32(ctx->mem, self + 0x24);
    uint32_t pcnt_ptr  = rd32(ctx->mem, self + 0x34);
    uint32_t pnext = pnext_ptr ? rd32(ctx->mem, pnext_ptr) : 0;
    if (pcnt_ptr) wr32(ctx->mem, pcnt_ptr, rd32(ctx->mem, pcnt_ptr) - 1u);
    if (pnext_ptr) wr32(ctx->mem, pnext_ptr, pnext + 1u);
    ret_stdcall(ctx, 0, pnext);
}

// Generic thiscall stubs with exact stack cleanup
template <uint32_t ArgBytes>
void thiscall_ret_this(CpuCtx* ctx) { ret_stdcall(ctx, ArgBytes, ctx->ecx); }
template <uint32_t ArgBytes>
void thiscall_ret_zero(CpuCtx* ctx) { ret_stdcall(ctx, ArgBytes, 0); }
template <uint32_t ArgBytes>
void thiscall_ret_zero64(CpuCtx* ctx) { ret_stdcall64(ctx, ArgBytes, 0); }

void cdecl_ret_arg0(CpuCtx* ctx) { ret_cdecl(ctx, arg32(ctx, 0)); }
void cdecl_ret_zero(CpuCtx* ctx) { ret_cdecl(ctx, 0); }

uint32_t g_setw_pfun_va = 0;

void msvcp_setw_apply(CpuCtx* ctx) {
    // void __cdecl _Setw(ios_base&, int64_t)
    ret_cdecl(ctx, 0);
}

// setw(int64_t) returns _Smanip<int64_t> { _Pfun (4B), pad (4B), _Manarg (8B) } by hidden sret pointer at arg0
void msvcp_setw(CpuCtx* ctx) {
    uint32_t sret = arg32(ctx, 0);
    uint64_t width = arg64(ctx, 1);
    if (sret) {
        wr32(ctx->mem, sret + 0, g_setw_pfun_va);
        wr32(ctx->mem, sret + 4, 0);
        wr64(ctx->mem, sret + 8, width);
    }
    ret_cdecl(ctx, sret);
}

} // namespace

void register_crt_msvcp100_shims() {
    auto& mem = get_memory();
    g_setw_pfun_va = register_host_thunk("std::_Setw", &msvcp_setw_apply);

    // Data exports
    uint32_t badoff_va = mem.alloc_static(8, 8);
    wr64(mem.base, badoff_va, static_cast<uint64_t>(-1LL));
    uint32_t vt_ios_base = com_create_vtable("std::ios_base", { { "dtor", &thiscall_ret_zero<4> } });
    uint32_t vt_basic_ios = com_create_vtable("std::basic_ios", { { "dtor", &thiscall_ret_zero<4> } });

    register_dll_data("msvcp100.dll", "?_BADOFF@std@@3_JB", badoff_va);
    register_dll_data("msvcp100.dll", "??_7ios_base@std@@6B@", vt_ios_base);
    register_dll_data("msvcp100.dll", "??_7?$basic_ios@DU?$char_traits@D@std@@@std@@6B@", vt_basic_ios);

#define MSVCP(sym, fn) register_dll_export("msvcp100.dll", sym, fn)
    MSVCP("?_Xout_of_range@std@@YAXPBD@Z", &msvcp_Xout_of_range);
    MSVCP("?_Xlength_error@std@@YAXPBD@Z", &msvcp_Xlength_error);
    MSVCP("?_Orphan_all@_Container_base0@std@@QAEXXZ", &thiscall_ret_zero<0>);
    MSVCP("?_Ios_base_dtor@ios_base@std@@CAXPAV12@@Z", &cdecl_ret_zero);

    // basic_streambuf<char>
    MSVCP("??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAE@XZ", &msvcp_streambuf_ctor);
    MSVCP("??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAE@XZ", &thiscall_ret_zero<0>);
    MSVCP("?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ", &thiscall_ret_zero<0>);
    MSVCP("?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ", &thiscall_ret_zero<0>);
    MSVCP("?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JXZ", &thiscall_ret_zero64<0>);
    MSVCP("?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ", &thiscall_ret_zero<0>);
    MSVCP("?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPAD_J@Z", &thiscall_ret_zero64<12>);
    MSVCP("?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPBD_J@Z", &thiscall_ret_zero64<12>);
    MSVCP("?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEPAV12@PAD_J@Z", &thiscall_ret_this<12>);
    MSVCP("?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ", &thiscall_ret_zero<0>);
    MSVCP("?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEXABVlocale@2@@Z", &thiscall_ret_zero<4>);
    MSVCP("?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z", &thiscall_ret_zero64<12>);
    MSVCP("?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z", &thiscall_ret_zero<4>);
    MSVCP("?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEPADXZ", &msvcp_streambuf_Pninc);

    // basic_ios / basic_ostream / basic_iostream
    MSVCP("??0?$basic_ios@DU?$char_traits@D@std@@@std@@IAE@XZ", &msvcp_basic_ios_ctor);
    MSVCP("??1?$basic_ios@DU?$char_traits@D@std@@@std@@UAE@XZ", &thiscall_ret_zero<0>);
    MSVCP("?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z", &thiscall_ret_zero<8>);
    MSVCP("?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z", &thiscall_ret_zero<8>);
    MSVCP("?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ", &thiscall_ret_this<0>);
    MSVCP("?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEXXZ", &thiscall_ret_zero<0>);
    MSVCP("??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", &msvcp_basic_iostream_ctor);
    MSVCP("??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UAE@XZ", &thiscall_ret_zero<0>);
    MSVCP("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@H@Z", &thiscall_ret_this<4>);
    MSVCP("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@G@Z", &thiscall_ret_this<4>);
    MSVCP("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@K@Z", &thiscall_ret_this<4>);
    MSVCP("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@I@Z", &thiscall_ret_this<4>);
    MSVCP("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@_K@Z", &thiscall_ret_this<8>);
    MSVCP("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAVios_base@1@AAV21@@Z@Z", &thiscall_ret_this<4>);
    MSVCP("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAV01@AAV01@@Z@Z", &thiscall_ret_this<4>);
    MSVCP("?setw@std@@YA?AU?$_Smanip@_J@1@_J@Z", &msvcp_setw);
    MSVCP("?endl@std@@YAAAV?$basic_ostream@DU?$char_traits@D@std@@@1@AAV21@@Z", &cdecl_ret_arg0);
#undef MSVCP
}

} // namespace scarborough

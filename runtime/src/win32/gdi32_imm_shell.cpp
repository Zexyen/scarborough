#include "scarborough/runtime.h"
#include "scarborough/dispatch.h"
#include "scarborough/memory.h"
#include "scarborough/mods.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>

namespace scarborough {

// From audio/xaudio2.cpp
uint32_t create_xaudio2_object();
uint32_t create_mmdevice_enumerator_object();

namespace {

static auto g_mm_start = std::chrono::steady_clock::now();

// WINMM
void winmm_timeGetTime(CpuCtx* ctx) {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - g_mm_start)
                  .count();
    ret_stdcall(ctx, 0, static_cast<uint32_t>(ms));
}
void winmm_timeBeginPeriod(CpuCtx* ctx) { ret_stdcall(ctx, 4, 0); }
void winmm_timeEndPeriod(CpuCtx* ctx)   { ret_stdcall(ctx, 4, 0); }

// GDI32
void gdi_GetDeviceCaps(CpuCtx* ctx) {
    int idx = argi32(ctx, 1);
    int val = 0;
    if (idx == 8) val = get_config().width;       // HORZRES
    else if (idx == 10) val = get_config().height;// VERTRES
    else if (idx == 12) val = 32;                 // BITSPIXEL
    else if (idx == 88 || idx == 90) val = 96;    // LOGPIXELSX/Y
    else if (idx == 116) val = 60;                // VREFRESH
    ret_stdcall(ctx, 8, static_cast<uint32_t>(val));
}
void gdi_GetObjectA(CpuCtx* ctx) { ret_stdcall(ctx, 12, 0); }

// IMM32
void imm_ImmGetContext(CpuCtx* ctx)     { ret_stdcall(ctx, 4, 0); }
void imm_ImmReleaseContext(CpuCtx* ctx) { ret_stdcall(ctx, 8, 1); }
void imm_ImmNotifyIME(CpuCtx* ctx)      { ret_stdcall(ctx, 16, 1); }

// SHELL32
void shell_SHGetSpecialFolderPathA(CpuCtx* ctx) {
    uint32_t dst_va = arg32(ctx, 1);
    std::filesystem::path dir = platform_data_dir() / "saves";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::string win_dir = platform_to_guest_win_path(dir.string());
    if (dst_va) std::strcpy(reinterpret_cast<char*>(ctx->mem + dst_va), win_dir.c_str());
    ret_stdcall(ctx, 16, 1);
}

// OLE32
void ole_CoInitializeEx(CpuCtx* ctx) { ret_stdcall(ctx, 8, 0); }
void ole_CoUninitialize(CpuCtx* ctx) { ret_stdcall(ctx, 0, 0); }
void ole_OleInitialize(CpuCtx* ctx)  { ret_stdcall(ctx, 4, 0); }
void ole_OleUninitialize(CpuCtx* ctx){ ret_stdcall(ctx, 0, 0); }
void ole_CoTaskMemFree(CpuCtx* ctx)  { get_memory().heap_free(arg32(ctx, 0)); ret_stdcall(ctx, 4, 0); }
void ole_CoCreateGuid(CpuCtx* ctx) {
    uint32_t p = arg32(ctx, 0);
    if (p) {
        std::mt19937 rng(std::random_device{}());
        for (int i = 0; i < 4; ++i) wr32(ctx->mem, p + i * 4, rng());
    }
    ret_stdcall(ctx, 4, 0);
}
void ole_CreateStreamOnHGlobal(CpuCtx* ctx) {
    if (uint32_t out = arg32(ctx, 2)) wr32(ctx->mem, out, 0);
    ret_stdcall(ctx, 12, 0x80004001u); // E_NOTIMPL
}
void ole_CoCreateInstance(CpuCtx* ctx) {
    uint32_t clsid_va = arg32(ctx, 0);
    uint32_t ppv_va   = arg32(ctx, 4);
    uint32_t d1 = clsid_va ? rd32(ctx->mem, clsid_va) : 0;
    // CLSID_MMDeviceEnumerator (WASAPI): {bcde0395-e52f-467c-8e3d-c4579291692e}
    if (d1 == 0xbcde0395u) {
        uint32_t obj = create_mmdevice_enumerator_object();
        if (ppv_va) wr32(ctx->mem, ppv_va, obj);
        std::fprintf(stderr, "[scarborough] CoCreateInstance(MMDeviceEnumerator/WASAPI) -> 0x%08x\n", obj);
        ret_stdcall(ctx, 20, 0); // S_OK
        return;
    }
    // CLSID_XAudio2 (2.7): {5a508685-a254-4fba-9b82-9a24b00306af} or debug {db05ea35-...}
    if (d1 == 0x5a508685u || d1 == 0xdb05ea35u || d1 == 0xb802058au || d1 == 0x4c5e637au) {
        uint32_t obj = create_xaudio2_object();
        if (ppv_va) wr32(ctx->mem, ppv_va, obj);
        std::fprintf(stderr, "[scarborough] CoCreateInstance(XAudio2) -> 0x%08x\n", obj);
        ret_stdcall(ctx, 20, 0); // S_OK
        return;
    }
    std::fprintf(stderr, "[scarborough] CoCreateInstance(clsid Data1=0x%08x) -> E_NOINTERFACE\n", d1);
    if (ppv_va) wr32(ctx->mem, ppv_va, 0);
    ret_stdcall(ctx, 20, 0x80004002u);
}

// OLEPRO32
void olepro_ord251(CpuCtx* ctx) { ret_stdcall(ctx, 4, 0); }

// ADVAPI32
// The game's only registry read is HKCU\Software\SEGA\Bayonetta\PreserveAspect (0xc56780, at boot and on
// Graphics apply): nonzero clamps the render area to 16:9. Answer it from the Scarborough aspect setting.
constexpr uint32_t kBayoKey = 0x0000BA70u; // fake HKEY; the game never calls RegCloseKey on it
void adv_RegOpenKeyExA(CpuCtx* ctx)   { ret_stdcall(ctx, 20, 2); } // ERROR_FILE_NOT_FOUND
void adv_RegCreateKeyExA(CpuCtx* ctx) {
    const char* sub = arg_cstr(ctx, 1);
    if (sub && std::strcmp(sub, "Software\\SEGA\\Bayonetta\\") == 0) {
        if (uint32_t phk = arg32(ctx, 7)) wr32(ctx->mem, phk, kBayoKey);
        if (uint32_t disp = arg32(ctx, 8)) wr32(ctx->mem, disp, 2); // REG_OPENED_EXISTING_KEY
        ret_stdcall(ctx, 36, 0);
        return;
    }
    ret_stdcall(ctx, 36, 5);
}
void adv_RegQueryValueExA(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 1);
    if (arg32(ctx, 0) == kBayoKey && name && std::strcmp(name, "PreserveAspect") == 0) {
        uint32_t preserve = (mods_get_settings().aspect_mode == AspectMode::Standard16_9) ? 1u : 0u;
        if (uint32_t type = arg32(ctx, 3)) wr32(ctx->mem, type, 4); // REG_DWORD
        if (uint32_t data = arg32(ctx, 4)) wr32(ctx->mem, data, preserve);
        if (uint32_t cb = arg32(ctx, 5)) wr32(ctx->mem, cb, 4);
        mods_note_game_aspect(preserve != 0);
        ret_stdcall(ctx, 24, 0);
        return;
    }
    ret_stdcall(ctx, 24, 2);
}
void adv_CryptAcquireContextA(CpuCtx* ctx) { if (uint32_t p = arg32(ctx, 0)) wr32(ctx->mem, p, 0x101u); ret_stdcall(ctx, 20, 1); }
void adv_CryptReleaseContext(CpuCtx* ctx)  { ret_stdcall(ctx, 8, 1); }
void adv_CryptGenRandom(CpuCtx* ctx) {
    uint32_t len = arg32(ctx, 1), buf = arg32(ctx, 2);
    std::mt19937 rng(std::random_device{}());
    for (uint32_t i = 0; i < len; ++i) ctx->mem[buf + i] = static_cast<uint8_t>(rng() & 0xFF);
    ret_stdcall(ctx, 12, 1);
}
void adv_CryptCreateHash(CpuCtx* ctx)  { if (uint32_t p = arg32(ctx, 4)) wr32(ctx->mem, p, 0x102u); ret_stdcall(ctx, 20, 1); }
void adv_CryptDestroyHash(CpuCtx* ctx) { ret_stdcall(ctx, 4, 1); }
void adv_CryptHashData(CpuCtx* ctx)    { ret_stdcall(ctx, 16, 1); }
void adv_CryptGetHashParam(CpuCtx* ctx){ ret_stdcall(ctx, 20, 1); }
void adv_CryptImportKey(CpuCtx* ctx)   { if (uint32_t p = arg32(ctx, 5)) wr32(ctx->mem, p, 0x103u); ret_stdcall(ctx, 24, 1); }
void adv_CryptEncrypt(CpuCtx* ctx)     { ret_stdcall(ctx, 28, 1); }
void adv_CryptDestroyKey(CpuCtx* ctx)  { ret_stdcall(ctx, 4, 1); }

// CRYPT32
void crypt_CertFreeCertificateContext(CpuCtx* ctx) { ret_stdcall(ctx, 4, 1); }

// WS2_32 & WLDAP32 (safe offline/stub implementations; Bayonetta is single-player)
template <uint32_t ArgBytes, uint32_t RetVal = 0>
void stub_stdcall(CpuCtx* ctx) { ret_stdcall(ctx, ArgBytes, RetVal); }

void ws_htons(CpuCtx* ctx) { uint16_t v = static_cast<uint16_t>(arg32(ctx, 0)); ret_stdcall(ctx, 4, static_cast<uint16_t>((v << 8) | (v >> 8))); }
void ws_htonl(CpuCtx* ctx) {
    uint32_t v = arg32(ctx, 0);
    uint32_t swapped = ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
                       ((v & 0x00FF0000u) >> 8)  | ((v & 0xFF000000u) >> 24);
    ret_stdcall(ctx, 4, swapped);
}

} // namespace

void register_gdi_imm_shell_shims() {
    register_dll_export("winmm.dll", "timeGetTime", &winmm_timeGetTime);
    register_dll_export("winmm.dll", "timeBeginPeriod", &winmm_timeBeginPeriod);
    register_dll_export("winmm.dll", "timeEndPeriod", &winmm_timeEndPeriod);

    register_dll_export("gdi32.dll", "GetDeviceCaps", &gdi_GetDeviceCaps);
    register_dll_export("gdi32.dll", "GetObjectA", &gdi_GetObjectA);

    register_dll_export("imm32.dll", "ImmGetContext", &imm_ImmGetContext);
    register_dll_export("imm32.dll", "ImmReleaseContext", &imm_ImmReleaseContext);
    register_dll_export("imm32.dll", "ImmNotifyIME", &imm_ImmNotifyIME);

    register_dll_export("shell32.dll", "SHGetSpecialFolderPathA", &shell_SHGetSpecialFolderPathA);

    register_dll_export("ole32.dll", "CoInitializeEx", &ole_CoInitializeEx);
    register_dll_export("ole32.dll", "CoUninitialize", &ole_CoUninitialize);
    register_dll_export("ole32.dll", "OleInitialize", &ole_OleInitialize);
    register_dll_export("ole32.dll", "OleUninitialize", &ole_OleUninitialize);
    register_dll_export("ole32.dll", "CoTaskMemFree", &ole_CoTaskMemFree);
    register_dll_export("ole32.dll", "CoCreateGuid", &ole_CoCreateGuid);
    register_dll_export("ole32.dll", "CreateStreamOnHGlobal", &ole_CreateStreamOnHGlobal);
    register_dll_export("ole32.dll", "CoCreateInstance", &ole_CoCreateInstance);

    register_dll_ordinal("olepro32.dll", 251, &olepro_ord251);

    register_dll_export("advapi32.dll", "RegOpenKeyExA", &adv_RegOpenKeyExA);
    register_dll_export("advapi32.dll", "RegCreateKeyExA", &adv_RegCreateKeyExA);
    register_dll_export("advapi32.dll", "RegQueryValueExA", &adv_RegQueryValueExA);
    register_dll_export("advapi32.dll", "CryptAcquireContextA", &adv_CryptAcquireContextA);
    register_dll_export("advapi32.dll", "CryptReleaseContext", &adv_CryptReleaseContext);
    register_dll_export("advapi32.dll", "CryptGenRandom", &adv_CryptGenRandom);
    register_dll_export("advapi32.dll", "CryptCreateHash", &adv_CryptCreateHash);
    register_dll_export("advapi32.dll", "CryptDestroyHash", &adv_CryptDestroyHash);
    register_dll_export("advapi32.dll", "CryptHashData", &adv_CryptHashData);
    register_dll_export("advapi32.dll", "CryptGetHashParam", &adv_CryptGetHashParam);
    register_dll_export("advapi32.dll", "CryptImportKey", &adv_CryptImportKey);
    register_dll_export("advapi32.dll", "CryptEncrypt", &adv_CryptEncrypt);
    register_dll_export("advapi32.dll", "CryptDestroyKey", &adv_CryptDestroyKey);

    register_dll_export("crypt32.dll", "CertFreeCertificateContext", &crypt_CertFreeCertificateContext);

    // WS2_32 exports (named + ordinal)
    register_dll_export("ws2_32.dll", "WSAStartup",      &stub_stdcall<8, 0>);
    register_dll_export("ws2_32.dll", "WSACleanup",      &stub_stdcall<0, 0>);
    register_dll_export("ws2_32.dll", "WSAGetLastError", &stub_stdcall<0, 10060>);
    register_dll_export("ws2_32.dll", "WSASetLastError", &stub_stdcall<4, 0>);
    register_dll_export("ws2_32.dll", "WSAIoctl",        &stub_stdcall<36, 0xFFFFFFFFu>);
    register_dll_export("ws2_32.dll", "socket",          &stub_stdcall<12, 0xFFFFFFFFu>);
    register_dll_export("ws2_32.dll", "closesocket",     &stub_stdcall<4, 0>);
    register_dll_export("ws2_32.dll", "connect",         &stub_stdcall<12, 0xFFFFFFFFu>);
    register_dll_export("ws2_32.dll", "bind",            &stub_stdcall<12, 0xFFFFFFFFu>);
    register_dll_export("ws2_32.dll", "listen",          &stub_stdcall<8, 0xFFFFFFFFu>);
    register_dll_export("ws2_32.dll", "accept",          &stub_stdcall<12, 0xFFFFFFFFu>);
    register_dll_export("ws2_32.dll", "send",            &stub_stdcall<16, 0xFFFFFFFFu>);
    register_dll_export("ws2_32.dll", "recv",            &stub_stdcall<16, 0xFFFFFFFFu>);
    register_dll_export("ws2_32.dll", "sendto",          &stub_stdcall<24, 0xFFFFFFFFu>);
    register_dll_export("ws2_32.dll", "recvfrom",        &stub_stdcall<24, 0xFFFFFFFFu>);
    register_dll_export("ws2_32.dll", "select",          &stub_stdcall<20, 0>);
    register_dll_export("ws2_32.dll", "setsockopt",      &stub_stdcall<20, 0>);
    register_dll_export("ws2_32.dll", "getsockopt",      &stub_stdcall<20, 0>);
    register_dll_export("ws2_32.dll", "getsockname",     &stub_stdcall<12, 0xFFFFFFFFu>);
    register_dll_export("ws2_32.dll", "getpeername",     &stub_stdcall<12, 0xFFFFFFFFu>);
    register_dll_export("ws2_32.dll", "gethostname",     &stub_stdcall<8, 0>);
    register_dll_export("ws2_32.dll", "ioctlsocket",     &stub_stdcall<12, 0>);
    register_dll_export("ws2_32.dll", "htons",           &ws_htons);
    register_dll_export("ws2_32.dll", "ntohs",           &ws_htons);
    register_dll_export("ws2_32.dll", "htonl",           &ws_htonl);
    register_dll_export("ws2_32.dll", "ntohl",           &ws_htonl);
    register_dll_export("ws2_32.dll", "getaddrinfo",     &stub_stdcall<16, 11001>);
    register_dll_export("ws2_32.dll", "freeaddrinfo",    &stub_stdcall<4, 0>);
    register_dll_export("ws2_32.dll", "__WSAFDIsSet",    &stub_stdcall<8, 0>);

    // Also register WS2_32 by standard Windows ordinals (Bayonetta imports many by ordinal!)
    register_dll_ordinal("ws2_32.dll", 1,   &stub_stdcall<12, 0xFFFFFFFFu>); // accept
    register_dll_ordinal("ws2_32.dll", 2,   &stub_stdcall<12, 0xFFFFFFFFu>); // bind
    register_dll_ordinal("ws2_32.dll", 3,   &stub_stdcall<4, 0>);            // closesocket
    register_dll_ordinal("ws2_32.dll", 4,   &stub_stdcall<12, 0xFFFFFFFFu>); // connect
    register_dll_ordinal("ws2_32.dll", 5,   &stub_stdcall<12, 0xFFFFFFFFu>); // getpeername
    register_dll_ordinal("ws2_32.dll", 6,   &stub_stdcall<12, 0xFFFFFFFFu>); // getsockname
    register_dll_ordinal("ws2_32.dll", 7,   &stub_stdcall<20, 0>);           // getsockopt
    register_dll_ordinal("ws2_32.dll", 8,   &ws_htonl);                      // htonl
    register_dll_ordinal("ws2_32.dll", 9,   &ws_htons);                      // htons
    register_dll_ordinal("ws2_32.dll", 10,  &stub_stdcall<4, 0xFFFFFFFFu>);  // inet_addr
    register_dll_ordinal("ws2_32.dll", 12,  &stub_stdcall<12, 0>);           // ioctlsocket
    register_dll_ordinal("ws2_32.dll", 13,  &stub_stdcall<8, 0xFFFFFFFFu>);  // listen
    register_dll_ordinal("ws2_32.dll", 14,  &ws_htonl);                      // ntohl
    register_dll_ordinal("ws2_32.dll", 15,  &ws_htons);                      // ntohs
    register_dll_ordinal("ws2_32.dll", 16,  &stub_stdcall<16, 0xFFFFFFFFu>); // recv
    register_dll_ordinal("ws2_32.dll", 17,  &stub_stdcall<24, 0xFFFFFFFFu>); // recvfrom
    register_dll_ordinal("ws2_32.dll", 18,  &stub_stdcall<20, 0>);           // select
    register_dll_ordinal("ws2_32.dll", 19,  &stub_stdcall<16, 0xFFFFFFFFu>); // send
    register_dll_ordinal("ws2_32.dll", 20,  &stub_stdcall<24, 0xFFFFFFFFu>); // sendto
    register_dll_ordinal("ws2_32.dll", 21,  &stub_stdcall<20, 0>);           // setsockopt
    register_dll_ordinal("ws2_32.dll", 23,  &stub_stdcall<12, 0xFFFFFFFFu>); // socket
    register_dll_ordinal("ws2_32.dll", 57,  &stub_stdcall<8, 0>);            // gethostname
    register_dll_ordinal("ws2_32.dll", 111, &stub_stdcall<0, 10060>);        // WSAGetLastError
    register_dll_ordinal("ws2_32.dll", 112, &stub_stdcall<4, 0>);            // WSASetLastError
    register_dll_ordinal("ws2_32.dll", 115, &stub_stdcall<8, 0>);            // WSAStartup
    register_dll_ordinal("ws2_32.dll", 116, &stub_stdcall<0, 0>);            // WSACleanup
    register_dll_ordinal("ws2_32.dll", 151, &stub_stdcall<8, 0>);            // __WSAFDIsSet

    // WLDAP32 ordinals (cdecl in wldap32; used only by libcurl LDAP URLs)
    const uint16_t ldap_ords[] = { 22, 26, 27, 30, 32, 33, 35, 41, 46, 50, 60, 79, 143, 200, 211, 301 };
    for (uint16_t ord : ldap_ords) {
        register_dll_ordinal("wldap32.dll", ord, [](CpuCtx* ctx) { ret_cdecl(ctx, 0); });
    }
}

} // namespace scarborough

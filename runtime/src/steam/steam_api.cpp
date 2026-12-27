#include "scarborough/runtime.h"
#include "scarborough/dispatch.h"
#include "scarborough/memory.h"
#include "scarborough/com.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace scarborough {

namespace {

static constexpr uint32_t BAYONETTA_APPID = 460790u;

// ---------------- Native 64-bit Host Steamworks ABI Types ----------------
// Steamworks uses #pragma pack(push, 8) on Windows and #pragma pack(push, 4) on Linux/macOS.

using HSteamPipe     = int32_t;
using HSteamUser     = int32_t;
using SteamAPICall_t = uint64_t;

#ifdef _WIN32
#pragma pack(push, 8)
#else
#pragma pack(push, 4)
#endif
struct CallbackMsg_t {
    HSteamUser m_hSteamUser;
    int32_t    m_iCallback;
    uint8_t*   m_pubParam;
    int32_t    m_cubParam;
};

struct Host_SteamAPICallCompleted_t {
    SteamAPICall_t m_hAsyncCall;
    int32_t        m_iCallback;
    uint32_t       m_cubParam;
};

struct Host_UserStatsReceived_t {
    uint64_t m_nGameID;
    int32_t  m_eResult;
    uint64_t m_steamIDUser;
};

struct Host_LeaderboardScoreUploaded_t {
    uint8_t  m_bSuccess;
    uint64_t m_hSteamLeaderboard;
    int32_t  m_nScore;
    uint8_t  m_bScoreChanged;
    int32_t  m_nGlobalRankNew;
    int32_t  m_nGlobalRankPrevious;
};

struct Host_LeaderboardEntry_t {
    uint64_t m_steamIDUser;
    int32_t  m_nGlobalRank;
    int32_t  m_nScore;
    int32_t  m_cDetails;
    uint64_t m_hUGC;
};
#pragma pack(pop)

// Helpers to invoke a native 64-bit C++ virtual method by vtable index
template <typename Ret, typename... Args>
static inline Ret vcall(void* obj, size_t idx, Args... args) {
    auto** vt = *reinterpret_cast<void***>(obj);
    auto fn = reinterpret_cast<Ret (*)(void*, Args...)>(vt[idx]);
    return fn(obj, args...);
}

// Helper for virtual methods returning non-POD CSteamID (8B class with constructors):
// Windows x64 MSVC ABI uses a hidden sret pointer in RDX; Linux x64 SysV ABI returns in RAX.
template <typename... Args>
static inline uint64_t vcall_csteamid(void* obj, size_t idx, Args... args) {
#ifdef _WIN32
    uint64_t out = 0;
    auto** vt = *reinterpret_cast<void***>(obj);
    auto fn = reinterpret_cast<uint64_t* (*)(void*, uint64_t*, Args...)>(vt[idx]);
    fn(obj, &out, args...);
    return out;
#else
    return vcall<uint64_t>(obj, idx, args...);
#endif
}

using PFN_CreateInterface        = void* (*)(const char* pName, int* pReturnCode);
using PFN_Steam_BGetCallback     = bool  (*)(HSteamPipe hSteamPipe, CallbackMsg_t* pCallbackMsg);
using PFN_Steam_FreeLastCallback = void  (*)(HSteamPipe hSteamPipe);
using PFN_Steam_GetAPICallResult = bool  (*)(HSteamPipe hSteamPipe, SteamAPICall_t hSteamAPICall,
                                             void* pCallback, int cubCallback, int iCallbackExpected, bool* pbFailed);

// ---------------- Native Steam Client State ----------------

struct NativeSteam {
    void* so = nullptr;
    PFN_CreateInterface        create_interface = nullptr;
    PFN_Steam_BGetCallback     b_get_callback = nullptr;
    PFN_Steam_FreeLastCallback free_last_callback = nullptr;
    PFN_Steam_GetAPICallResult get_api_call_result = nullptr;

    void* client  = nullptr; // ISteamClient017
    void* user    = nullptr; // ISteamUser019
    void* friends = nullptr; // ISteamFriends015
    void* utils   = nullptr; // ISteamUtils008
    void* stats   = nullptr; // ISteamUserStats011
    void* storage = nullptr; // ISteamRemoteStorage013
    void* apps    = nullptr; // ISteamApps008
    void* ctrl    = nullptr; // ISteamController003
    void* shots   = nullptr; // ISteamScreenshots002

    HSteamPipe pipe = 0;
    HSteamUser huser = 0;
    bool online = false;
    bool init_attempted = false;

    bool try_init() {
        if (init_attempted) return online;
        init_attempted = true;

        if (std::getenv("SCARBOROUGH_OFFLINE") != nullptr) {
            std::fprintf(stderr, "[scarborough steam] SCARBOROUGH_OFFLINE set -> offline mode\n");
            return false;
        }

        // Tell steamclient which Steam AppID we are. Always overwrite: a non-Steam shortcut that
        // starts us passes its own id down, and ConnectToGlobalUser fails with it (#95).
#ifdef _WIN32
        SetEnvironmentVariableA("SteamAppId", "460790");
        SetEnvironmentVariableA("SteamGameId", "460790");

        std::vector<std::string> candidates;
        if (const char* env_so = std::getenv("SCARBOROUGH_STEAMCLIENT"); env_so && env_so[0]) {
            candidates.emplace_back(env_so);
        }
        for (const auto& reg_p : {
                platform_win_reg_string(HKEY_CURRENT_USER, "Software\\Valve\\Steam\\ActiveProcess", "SteamClientDll64"),
                platform_win_reg_string(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath"),
                platform_win_reg_string(HKEY_LOCAL_MACHINE, "SOFTWARE\\WOW6432Node\\Valve\\Steam", "InstallPath") }) {
            if (reg_p.empty()) continue;
            if (reg_p.ends_with(".dll") || reg_p.ends_with(".DLL")) candidates.push_back(reg_p);
            else candidates.push_back((std::filesystem::path(reg_p) / "steamclient64.dll").string());
        }
        candidates.emplace_back("C:\\Program Files (x86)\\Steam\\steamclient64.dll");
        candidates.emplace_back("C:\\Program Files\\Steam\\steamclient64.dll");
        candidates.emplace_back("steamclient64.dll");

        std::string loaded_path;
        for (const auto& p : candidates) {
            if (p != "steamclient64.dll" && !std::filesystem::exists(p)) continue;
            HMODULE hm = LoadLibraryExA(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (hm) { so = static_cast<void*>(hm); loaded_path = p; break; }
        }
        if (!so) {
            std::fprintf(stderr, "[scarborough steam] steamclient64.dll not found -> offline fallback\n");
            return false;
        }
        auto get_sym = [&](const char* name) -> void* {
            return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(so), name));
        };
        auto close_lib = [&]() {
            if (so) { FreeLibrary(static_cast<HMODULE>(so)); so = nullptr; }
        };
#else
        setenv("SteamAppId", "460790", 1);
        setenv("SteamGameId", "460790", 1);

        const char* home = std::getenv("HOME");
        std::vector<std::string> candidates;
        if (const char* env_so = std::getenv("SCARBOROUGH_STEAMCLIENT"); env_so && env_so[0]) {
            candidates.emplace_back(env_so);
        }
        if (home && home[0]) {
            std::string h(home);
            candidates.push_back(h + "/.steam/sdk64/steamclient.so");
            candidates.push_back(h + "/.local/share/Steam/linux64/steamclient.so");
            candidates.push_back(h + "/.steam/debian-installation/linux64/steamclient.so");
            candidates.push_back(h + "/.var/app/com.valvesoftware.Steam/.local/share/Steam/linux64/steamclient.so");
        }
        candidates.emplace_back("steamclient.so");

        std::string loaded_path;
        for (const auto& p : candidates) {
            if (p != "steamclient.so" && !std::filesystem::exists(p)) continue;
            so = dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (so) { loaded_path = p; break; }
        }
        if (!so) {
            std::fprintf(stderr, "[scarborough steam] steamclient.so not found -> offline fallback\n");
            return false;
        }
        auto get_sym = [&](const char* name) -> void* { return dlsym(so, name); };
        auto close_lib = [&]() { if (so) { dlclose(so); so = nullptr; } };
#endif

        create_interface    = reinterpret_cast<PFN_CreateInterface>(get_sym("CreateInterface"));
        b_get_callback      = reinterpret_cast<PFN_Steam_BGetCallback>(get_sym("Steam_BGetCallback"));
        free_last_callback  = reinterpret_cast<PFN_Steam_FreeLastCallback>(get_sym("Steam_FreeLastCallback"));
        get_api_call_result = reinterpret_cast<PFN_Steam_GetAPICallResult>(get_sym("Steam_GetAPICallResult"));
        if (!create_interface || !b_get_callback || !free_last_callback || !get_api_call_result) {
            std::fprintf(stderr, "[scarborough steam] Missing exports in %s -> offline fallback\n", loaded_path.c_str());
            close_lib();
            return false;
        }

        int rc = 0;
        client = create_interface("SteamClient017", &rc);
        if (!client) {
            std::fprintf(stderr, "[scarborough steam] CreateInterface(SteamClient017) failed -> offline fallback\n");
            close_lib();
            return false;
        }

        // ISteamClient017: [0]=CreateSteamPipe, [1]=BReleaseSteamPipe, [2]=ConnectToGlobalUser
        pipe = vcall<HSteamPipe>(client, 0);
        if (!pipe) {
            std::fprintf(stderr, "[scarborough steam] CreateSteamPipe failed (is Steam running?) -> offline fallback\n");
            return false;
        }
        huser = vcall<HSteamUser>(client, 2, pipe);
        if (!huser) {
            std::fprintf(stderr, "[scarborough steam] ConnectToGlobalUser failed (is Steam logged in?) -> offline fallback\n");
            vcall<bool>(client, 1, pipe);
            pipe = 0;
            return false;
        }

        // Fetch native 64-bit Steamworks interfaces matching Bayonetta's exact versions
        user    = vcall<void*>(client, 5,  huser, pipe, "SteamUser019");
        friends = vcall<void*>(client, 8,  huser, pipe, "SteamFriends015");
        utils   = vcall<void*>(client, 9,  pipe,        "SteamUtils008");
        stats   = vcall<void*>(client, 13, huser, pipe, "STEAMUSERSTATS_INTERFACE_VERSION011");
        apps    = vcall<void*>(client, 15, huser, pipe, "STEAMAPPS_INTERFACE_VERSION008");
        storage = vcall<void*>(client, 17, huser, pipe, "STEAMREMOTESTORAGE_INTERFACE_VERSION013");
        shots   = vcall<void*>(client, 18, huser, pipe, "STEAMSCREENSHOTS_INTERFACE_VERSION002");
        ctrl    = vcall<void*>(client, 25, huser, pipe, "SteamController003");

        if (!user || !stats || !utils) {
            std::fprintf(stderr, "[scarborough steam] Core Steam interfaces unavailable -> offline fallback\n");
            shutdown();
            return false;
        }

        online = true;
        uint64_t sid = vcall_csteamid(user, 2); // ISteamUser019::GetSteamID
        const char* persona = friends ? vcall<const char*>(friends, 0) : "Unknown";
        const char* lang = apps ? vcall<const char*>(apps, 4) : "english";
        uint32_t ach_cnt = stats ? vcall<uint32_t>(stats, 14) : 0; // GetNumAchievements
        bool cloud_acct = storage ? vcall<bool>(storage, 21) : false;
        bool cloud_app  = storage ? vcall<bool>(storage, 22) : false;
        std::fprintf(stderr,
                     "[scarborough steam] Native 64-bit Steamworks ONLINE! (%s)\n"
                     "[scarborough steam]   User='%s' SteamID=%llu AppID=%u Lang=%s Achievements=%u Cloud=%s/%s\n",
                     loaded_path.c_str(),
                     persona ? persona : "",
                     static_cast<unsigned long long>(sid),
                     utils ? vcall<uint32_t>(utils, 9) : BAYONETTA_APPID,
                     lang ? lang : "english",
                     ach_cnt,
                     cloud_acct ? "ON" : "OFF",
                     cloud_app ? "ON" : "OFF");
        return true;
    }

    void shutdown() {
        if (client && pipe) {
            if (huser) {
                vcall<void>(client, 4, pipe, huser); // ReleaseUser
                huser = 0;
            }
            vcall<bool>(client, 1, pipe); // BReleaseSteamPipe
            pipe = 0;
        }
        online = false;
        user = friends = utils = stats = storage = apps = ctrl = shots = nullptr;
    }
};

static NativeSteam g_steam;

// ---------------- Guest String Pool & Callback Registry ----------------

static std::mutex g_str_mtx;
static std::unordered_map<std::string, uint32_t> g_cstr_pool;

static uint32_t intern_guest_cstr(const char* s) {
    if (!s) s = "";
    std::lock_guard<std::mutex> lk(g_str_mtx);
    auto it = g_cstr_pool.find(s);
    if (it != g_cstr_pool.end()) return it->second;
    uint32_t va = get_memory().alloc_cstr(s);
    g_cstr_pool.emplace(s, va);
    return va;
}

struct RegisteredCallback {
    uint32_t cb_va = 0;
    int32_t  id = 0;
};

struct RegisteredCallResult {
    uint32_t       cb_va = 0;
    SteamAPICall_t call = 0;
};

static std::mutex g_cb_mtx;
static std::vector<RegisteredCallback>   g_callbacks;
static std::vector<RegisteredCallResult> g_call_results;
static uint32_t g_cb_scratch_va = 0; // 4 KB scratch buffer in guest memory for callback payloads
static bool     g_offline_stats_pending = false;

// Offline async calls finish at once; the next SteamAPI_RunCallbacks delivers their call results
struct OfflineCallResult {
    SteamAPICall_t call = 0;
    int32_t        id = 0;
    int32_t        result = 0; // EResult, the only field of the results we fake
};
static std::vector<OfflineCallResult> g_offline_call_results;
static SteamAPICall_t g_offline_next_call = 1;

// Removes and returns the CCallResults registered for hcall
static std::vector<uint32_t> take_call_result_targets(SteamAPICall_t hcall) {
    std::vector<uint32_t> targets;
    std::lock_guard<std::mutex> lk(g_cb_mtx);
    size_t keep = 0;
    for (size_t i = 0; i < g_call_results.size(); ++i) {
        if (g_call_results[i].call == hcall) {
            targets.push_back(g_call_results[i].cb_va);
        } else {
            if (keep != i) g_call_results[keep] = g_call_results[i];
            ++keep;
        }
    }
    g_call_results.resize(keep);
    return targets;
}

static uint32_t get_cb_scratch() {
    if (!g_cb_scratch_va) {
        g_cb_scratch_va = get_memory().heap_alloc(4096, 16, true);
    }
    return g_cb_scratch_va;
}

// Marshal a host Steam callback struct into Win32 pack(8) layout in guest memory
static uint32_t marshal_callback_to_win32(CpuCtx* ctx, int32_t id, const uint8_t* src, uint32_t src_len) {
    uint32_t dst_va = get_cb_scratch();
    uint8_t* dst = ctx->mem + dst_va;
    std::memset(dst, 0, 512);

#ifndef _WIN32
    if (id == 1101 && src_len >= sizeof(Host_UserStatsReceived_t)) {
        // UserStatsReceived_t: Linux pack(4) (20B) -> Win32 pack(8) (24B: u64@0, i32@8, pad@12, u64@16)
        Host_UserStatsReceived_t in{};
        std::memcpy(&in, src, sizeof(in));
        wr64(ctx->mem, dst_va + 0,  in.m_nGameID);
        wr32(ctx->mem, dst_va + 8,  static_cast<uint32_t>(in.m_eResult));
        wr64(ctx->mem, dst_va + 16, in.m_steamIDUser);
        return dst_va;
    }
    if (id == 1106 && src_len >= sizeof(Host_LeaderboardScoreUploaded_t)) {
        // LeaderboardScoreUploaded_t: Linux pack(4) (28B) -> Win32 pack(8) (32B: u64 aligned to +8)
        Host_LeaderboardScoreUploaded_t in{};
        std::memcpy(&in, src, sizeof(in));
        wr8 (ctx->mem, dst_va + 0,  in.m_bSuccess);
        wr64(ctx->mem, dst_va + 8,  in.m_hSteamLeaderboard);
        wr32(ctx->mem, dst_va + 16, static_cast<uint32_t>(in.m_nScore));
        wr8 (ctx->mem, dst_va + 20, in.m_bScoreChanged);
        wr32(ctx->mem, dst_va + 24, static_cast<uint32_t>(in.m_nGlobalRankNew));
        wr32(ctx->mem, dst_va + 28, static_cast<uint32_t>(in.m_nGlobalRankPrevious));
        return dst_va;
    }
#else
    (void)id;
#endif

    // On Windows x64, steamclient64.dll already uses pack(8) matching Win32 guest structs directly.
    // On Linux, all other Bayonetta callbacks share identical field offsets.
    uint32_t copy_n = std::min<uint32_t>(src_len, 4096u);
    if (src && copy_n > 0) std::memcpy(dst, src, copy_n);
    return dst_va;
}

static void invoke_guest_callback(CpuCtx* ctx, uint32_t cb_va, uint32_t param_va) {
    if (!cb_va) return;
    uint32_t vt = rd32(ctx->mem, cb_va);
    if (!vt) return;
    uint32_t run_fn = rd32(ctx->mem, vt + 0); // CCallbackBase::Run(void* pvParam)
    if (!run_fn) return;
    uint32_t args[1] = { param_va };
    guest_call_thiscall(ctx, run_fn, cb_va, args, 1);
}

static void invoke_guest_call_result(CpuCtx* ctx, uint32_t cb_va, uint32_t param_va, bool failed, SteamAPICall_t hcall) {
    if (!cb_va) return;
    uint32_t vt = rd32(ctx->mem, cb_va);
    if (!vt) return;
    uint32_t run_fn = rd32(ctx->mem, vt + 4); // CCallbackBase::Run(void* pvParam, bool bIOFailure, SteamAPICall_t hCall)
    if (!run_fn) return;
    uint32_t args[4] = {
        param_va,
        failed ? 1u : 0u,
        static_cast<uint32_t>(hcall & 0xFFFFFFFFu),
        static_cast<uint32_t>(hcall >> 32)
    };
    guest_call_thiscall(ctx, run_fn, cb_va, args, 4);
}

// ---------------- Guest COM Object Handles ----------------

static uint32_t g_steam_client_obj  = 0;
static uint32_t g_steam_user_obj    = 0;
static uint32_t g_steam_friends_obj = 0;
static uint32_t g_steam_utils_obj   = 0;
static uint32_t g_steam_stats_obj   = 0;
static uint32_t g_steam_storage_obj = 0;
static uint32_t g_steam_apps_obj    = 0;
static uint32_t g_steam_ctrl_obj    = 0;
static uint32_t g_steam_shots_obj   = 0;
static uint32_t g_steam_dummy_obj   = 0;

template <uint32_t ArgBytes, uint32_t RetVal = 0>
void steam_tc(CpuCtx* ctx) { ret_stdcall(ctx, ArgBytes, RetVal); }

template <uint32_t ArgBytes, uint64_t RetVal = 0>
void steam_tc64(CpuCtx* ctx) { ret_stdcall64(ctx, ArgBytes, RetVal); }

static std::string offline_save_dir() {
    auto d = platform_data_dir() / "steam_saves";
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    return d.string();
}

static inline uint32_t return_csteamid_msvc(CpuCtx* ctx, uint64_t id, uint32_t extra_arg_bytes = 0) {
    // MSVC 32-bit __thiscall returns CSteamID (non-POD with constructor) via hidden sret pointer as arg0!
    uint32_t sret = arg32(ctx, 0);
    if (sret >= 0x00400000u && sret < 0x80000000u) {
        wr64(ctx->mem, sret, id);
        ret_stdcall(ctx, 4u + extra_arg_bytes, sret);
        return sret;
    }
    ret_stdcall64(ctx, extra_arg_bytes, id);
    return 0;
}

// ---------------- ISteamUser019 Bridges ----------------

void su_GetHSteamUser(CpuCtx* ctx) {
    uint32_t r = g_steam.online ? static_cast<uint32_t>(vcall<HSteamUser>(g_steam.user, 0)) : 1u;
    ret_stdcall(ctx, 0, r);
}
void su_BLoggedOn(CpuCtx* ctx) {
    uint32_t r = g_steam.online ? (vcall<bool>(g_steam.user, 1) ? 1u : 0u) : 1u;
    ret_stdcall(ctx, 0, r);
}
void su_GetSteamID(CpuCtx* ctx) {
    uint64_t id = g_steam.online ? vcall_csteamid(g_steam.user, 2) : 76561198000000001ull;
    return_csteamid_msvc(ctx, id);
}
void su_GetUserDataFolder(CpuCtx* ctx) {
    char* buf = arg_cstr(ctx, 0);
    int32_t sz = argi32(ctx, 1);
    if (g_steam.online && buf && sz > 0) {
        bool ok = vcall<bool>(g_steam.user, 6, buf, sz);
        ret_stdcall(ctx, 8, ok ? 1u : 0u);
        return;
    }
    if (buf && sz > 0) {
        std::string d = offline_save_dir();
        std::strncpy(buf, d.c_str(), static_cast<size_t>(sz - 1));
        buf[sz - 1] = '\0';
        ret_stdcall(ctx, 8, 1);
        return;
    }
    ret_stdcall(ctx, 8, 0);
}
void su_GetAuthSessionTicket(CpuCtx* ctx) {
    void* p = arg_ptr(ctx, 0);
    int32_t max_cb = argi32(ctx, 1);
    uint32_t* pcb = static_cast<uint32_t*>(arg_ptr(ctx, 2));
    uint32_t r = (g_steam.online && p && pcb) ? vcall<uint32_t>(g_steam.user, 13, p, max_cb, pcb) : 1u;
    ret_stdcall(ctx, 12, r);
}
void su_CancelAuthTicket(CpuCtx* ctx) {
    if (g_steam.online) vcall<void>(g_steam.user, 16, arg32(ctx, 0));
    ret_stdcall(ctx, 4, 0);
}
void su_UserHasLicenseForApp(CpuCtx* ctx) {
    uint64_t sid = arg64(ctx, 0);
    uint32_t app = arg32(ctx, 2);
    uint32_t r = g_steam.online ? static_cast<uint32_t>(vcall<int32_t>(g_steam.user, 17, sid, app)) : 0u;
    ret_stdcall(ctx, 12, r);
}
void su_BIsBehindNAT(CpuCtx* ctx) {
    uint32_t r = g_steam.online ? (vcall<bool>(g_steam.user, 18) ? 1u : 0u) : 0u;
    ret_stdcall(ctx, 0, r);
}

// ---------------- ISteamFriends015 Bridges ----------------

void sf_GetPersonaName(CpuCtx* ctx) {
    const char* name = (g_steam.online && g_steam.friends) ? vcall<const char*>(g_steam.friends, 0) : "Bayonetta";
    ret_stdcall(ctx, 0, intern_guest_cstr(name));
}
void sf_GetPersonaState(CpuCtx* ctx) {
    int32_t st = (g_steam.online && g_steam.friends) ? vcall<int32_t>(g_steam.friends, 2) : 1;
    ret_stdcall(ctx, 0, static_cast<uint32_t>(st));
}
void sf_GetFriendCount(CpuCtx* ctx) {
    int32_t c = (g_steam.online && g_steam.friends) ? vcall<int32_t>(g_steam.friends, 3, argi32(ctx, 0)) : 0;
    ret_stdcall(ctx, 4, static_cast<uint32_t>(c));
}
void sf_GetFriendByIndex(CpuCtx* ctx) {
    // MSVC hidden sret = arg0, iFriend = arg1, iFriendFlags = arg2
    int32_t idx = argi32(ctx, 1), flags = argi32(ctx, 2);
    uint64_t id = (g_steam.online && g_steam.friends) ? vcall_csteamid(g_steam.friends, 4, idx, flags) : 0ull;
    return_csteamid_msvc(ctx, id, 8);
}
void sf_GetFriendPersonaName(CpuCtx* ctx) {
    uint64_t sid = arg64(ctx, 0);
    const char* name = (g_steam.online && g_steam.friends) ? vcall<const char*>(g_steam.friends, 7, sid) : "";
    ret_stdcall(ctx, 8, intern_guest_cstr(name));
}
void sf_ActivateGameOverlay(CpuCtx* ctx) {
    if (g_steam.online && g_steam.friends) vcall<void>(g_steam.friends, 27, arg_cstr(ctx, 0));
    ret_stdcall(ctx, 4, 0);
}
void sf_ActivateGameOverlayToUser(CpuCtx* ctx) {
    if (g_steam.online && g_steam.friends) vcall<void>(g_steam.friends, 28, arg_cstr(ctx, 0), arg64(ctx, 1));
    ret_stdcall(ctx, 12, 0);
}
void sf_ActivateGameOverlayToWebPage(CpuCtx* ctx) {
    if (g_steam.online && g_steam.friends) vcall<void>(g_steam.friends, 29, arg_cstr(ctx, 0));
    ret_stdcall(ctx, 4, 0);
}
void sf_ActivateGameOverlayToStore(CpuCtx* ctx) {
    if (g_steam.online && g_steam.friends) vcall<void>(g_steam.friends, 30, arg32(ctx, 0), argi32(ctx, 1));
    ret_stdcall(ctx, 8, 0);
}

// ---------------- ISteamUtils008 Bridges ----------------

void sutil_GetSecondsSinceAppActive(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, g_steam.online ? vcall<uint32_t>(g_steam.utils, 0) : 1u);
}
void sutil_GetSecondsSinceComputerActive(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, g_steam.online ? vcall<uint32_t>(g_steam.utils, 1) : 1u);
}
void sutil_GetConnectedUniverse(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, g_steam.online ? static_cast<uint32_t>(vcall<int32_t>(g_steam.utils, 2)) : 1u);
}
void sutil_GetServerRealTime(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, g_steam.online ? vcall<uint32_t>(g_steam.utils, 3) : 0u);
}
void sutil_GetIPCountry(CpuCtx* ctx) {
    const char* c = g_steam.online ? vcall<const char*>(g_steam.utils, 4) : "US";
    ret_stdcall(ctx, 0, intern_guest_cstr(c));
}
void sutil_GetImageSize(CpuCtx* ctx) {
    int32_t img = argi32(ctx, 0);
    uint32_t* pw = static_cast<uint32_t*>(arg_ptr(ctx, 1));
    uint32_t* ph = static_cast<uint32_t*>(arg_ptr(ctx, 2));
    bool ok = (g_steam.online && pw && ph) ? vcall<bool>(g_steam.utils, 5, img, pw, ph) : false;
    ret_stdcall(ctx, 12, ok ? 1u : 0u);
}
void sutil_GetImageRGBA(CpuCtx* ctx) {
    int32_t img = argi32(ctx, 0);
    uint8_t* dst = static_cast<uint8_t*>(arg_ptr(ctx, 1));
    int32_t sz = argi32(ctx, 2);
    bool ok = (g_steam.online && dst && sz > 0) ? vcall<bool>(g_steam.utils, 6, img, dst, sz) : false;
    ret_stdcall(ctx, 12, ok ? 1u : 0u);
}
void sutil_GetAppID(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, g_steam.online ? vcall<uint32_t>(g_steam.utils, 9) : BAYONETTA_APPID);
}
void sutil_SetOverlayNotificationPosition(CpuCtx* ctx) {
    if (g_steam.online) vcall<void>(g_steam.utils, 10, argi32(ctx, 0));
    ret_stdcall(ctx, 4, 0);
}
void sutil_IsAPICallCompleted(CpuCtx* ctx) {
    SteamAPICall_t h = arg64(ctx, 0);
    bool* pf = static_cast<bool*>(arg_ptr(ctx, 2));
    bool ok = g_steam.online ? vcall<bool>(g_steam.utils, 11, h, pf) : true;
    ret_stdcall(ctx, 12, ok ? 1u : 0u);
}
void sutil_GetAPICallFailureReason(CpuCtx* ctx) {
    SteamAPICall_t h = arg64(ctx, 0);
    int32_t r = g_steam.online ? vcall<int32_t>(g_steam.utils, 12, h) : 0;
    ret_stdcall(ctx, 8, static_cast<uint32_t>(r));
}
void sutil_GetAPICallResult(CpuCtx* ctx) {
    SteamAPICall_t h = arg64(ctx, 0);
    uint32_t dst_va = arg32(ctx, 2);
    int32_t cub = argi32(ctx, 3);
    int32_t id = argi32(ctx, 4);
    bool* pf = static_cast<bool*>(arg_ptr(ctx, 5));
    if (g_steam.online && dst_va && cub > 0) {
        std::vector<uint8_t> tmp(static_cast<size_t>(cub), 0);
        bool failed = false;
        bool ok = vcall<bool>(g_steam.utils, 13, h, tmp.data(), cub, id, &failed);
        if (pf) *pf = failed;
        if (ok) {
            uint32_t mva = marshal_callback_to_win32(ctx, id, tmp.data(), static_cast<uint32_t>(cub));
            std::memcpy(ctx->mem + dst_va, ctx->mem + mva, static_cast<size_t>(cub));
        }
        ret_stdcall(ctx, 24, ok ? 1u : 0u);
        return;
    }
    ret_stdcall(ctx, 24, 0);
}
void sutil_IsOverlayEnabled(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, g_steam.online ? (vcall<bool>(g_steam.utils, 17) ? 1u : 0u) : 0u);
}
void sutil_BOverlayNeedsPresent(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, g_steam.online ? (vcall<bool>(g_steam.utils, 18) ? 1u : 0u) : 0u);
}
void sutil_GetSteamUILanguage(CpuCtx* ctx) {
    const char* l = g_steam.online ? vcall<const char*>(g_steam.utils, 23) : "english";
    ret_stdcall(ctx, 0, intern_guest_cstr(l));
}
void sutil_IsSteamRunningInVR(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, g_steam.online ? (vcall<bool>(g_steam.utils, 24) ? 1u : 0u) : 0u);
}
void sutil_SetOverlayNotificationInset(CpuCtx* ctx) {
    if (g_steam.online) vcall<void>(g_steam.utils, 25, argi32(ctx, 0), argi32(ctx, 1));
    ret_stdcall(ctx, 8, 0);
}
void sutil_IsSteamInBigPictureMode(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, g_steam.online ? (vcall<bool>(g_steam.utils, 26) ? 1u : 0u) : 0u);
}

// ---------------- ISteamUserStats011 Bridges (Achievements & Leaderboards!) ----------------
// NOTE: MSVC reverses overloaded virtual methods in vtable vs Itanium (Linux GCC/Clang):
//   Win32 slot 1 = GetStat(const char*, float*)  <-> Linux slot 2
//   Win32 slot 2 = GetStat(const char*, int32*)  <-> Linux slot 1
//   Win32 slot 3 = SetStat(const char*, float)   <-> Linux slot 4
//   Win32 slot 4 = SetStat(const char*, int32)   <-> Linux slot 3

void sustat_RequestCurrentStats(CpuCtx* ctx) {
    if (g_steam.online) {
        bool ok = vcall<bool>(g_steam.stats, 0);
        std::fprintf(stderr, "[scarborough steam] RequestCurrentStats() -> %d\n", ok ? 1 : 0);
        ret_stdcall(ctx, 0, ok ? 1u : 0u);
    } else {
        g_offline_stats_pending = true;
        ret_stdcall(ctx, 0, 1);
    }
}
void sustat_GetStat_float(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    float* pdata = static_cast<float*>(arg_ptr(ctx, 1));
    bool ok = (g_steam.online && name && pdata) ? vcall<bool>(g_steam.stats, 2, name, pdata) : false;
    ret_stdcall(ctx, 8, ok ? 1u : 0u);
}
void sustat_GetStat_int(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    int32_t* pdata = static_cast<int32_t*>(arg_ptr(ctx, 1));
    bool ok = (g_steam.online && name && pdata) ? vcall<bool>(g_steam.stats, 1, name, pdata) : false;
    ret_stdcall(ctx, 8, ok ? 1u : 0u);
}
void sustat_SetStat_float(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    float val = argf32(ctx, 1);
    bool ok = (g_steam.online && name) ? vcall<bool>(g_steam.stats, 4, name, val) : true;
    ret_stdcall(ctx, 8, ok ? 1u : 0u);
}
void sustat_SetStat_int(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    int32_t val = argi32(ctx, 1);
    bool ok = (g_steam.online && name) ? vcall<bool>(g_steam.stats, 3, name, val) : true;
    ret_stdcall(ctx, 8, ok ? 1u : 0u);
}
void sustat_UpdateAvgRateStat(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    float count = argf32(ctx, 1);
    double dur = argf64(ctx, 2);
    bool ok = (g_steam.online && name) ? vcall<bool>(g_steam.stats, 5, name, count, dur) : true;
    ret_stdcall(ctx, 16, ok ? 1u : 0u);
}
void sustat_GetAchievement(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    uint8_t* pb = static_cast<uint8_t*>(arg_ptr(ctx, 1));
    if (g_steam.online && name && pb) {
        bool achieved = false;
        bool ok = vcall<bool>(g_steam.stats, 6, name, &achieved);
        *pb = achieved ? 1u : 0u;
        ret_stdcall(ctx, 8, ok ? 1u : 0u);
        return;
    }
    if (pb) *pb = 0;
    ret_stdcall(ctx, 8, 0);
}
void sustat_SetAchievement(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    bool ok = (g_steam.online && name) ? vcall<bool>(g_steam.stats, 7, name) : true;
    std::fprintf(stderr, "[scarborough steam] SetAchievement('%s') -> %d\n", name ? name : "", ok ? 1 : 0);
    ret_stdcall(ctx, 4, ok ? 1u : 0u);
}
void sustat_ClearAchievement(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    bool ok = (g_steam.online && name) ? vcall<bool>(g_steam.stats, 8, name) : true;
    ret_stdcall(ctx, 4, ok ? 1u : 0u);
}
void sustat_GetAchievementAndUnlockTime(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    uint8_t* pb = static_cast<uint8_t*>(arg_ptr(ctx, 1));
    uint32_t* pt = static_cast<uint32_t*>(arg_ptr(ctx, 2));
    if (g_steam.online && name && pb && pt) {
        bool achieved = false;
        bool ok = vcall<bool>(g_steam.stats, 9, name, &achieved, pt);
        *pb = achieved ? 1u : 0u;
        ret_stdcall(ctx, 12, ok ? 1u : 0u);
        return;
    }
    ret_stdcall(ctx, 12, 0);
}
void sustat_StoreStats(CpuCtx* ctx) {
    bool ok = g_steam.online ? vcall<bool>(g_steam.stats, 10) : true;
    std::fprintf(stderr, "[scarborough steam] StoreStats() -> %d\n", ok ? 1 : 0);
    ret_stdcall(ctx, 0, ok ? 1u : 0u);
}
void sustat_GetAchievementIcon(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    int32_t r = (g_steam.online && name) ? vcall<int32_t>(g_steam.stats, 11, name) : 0;
    ret_stdcall(ctx, 4, static_cast<uint32_t>(r));
}
void sustat_GetAchievementDisplayAttribute(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    const char* key  = arg_cstr(ctx, 1);
    const char* val  = (g_steam.online && name && key) ? vcall<const char*>(g_steam.stats, 12, name, key) : "";
    ret_stdcall(ctx, 8, intern_guest_cstr(val));
}
void sustat_IndicateAchievementProgress(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    uint32_t cur = arg32(ctx, 1), mx = arg32(ctx, 2);
    bool ok = (g_steam.online && name) ? vcall<bool>(g_steam.stats, 13, name, cur, mx) : true;
    ret_stdcall(ctx, 12, ok ? 1u : 0u);
}
void sustat_GetNumAchievements(CpuCtx* ctx) {
    uint32_t n = g_steam.online ? vcall<uint32_t>(g_steam.stats, 14) : 0u;
    ret_stdcall(ctx, 0, n);
}
void sustat_GetAchievementName(CpuCtx* ctx) {
    const char* s = g_steam.online ? vcall<const char*>(g_steam.stats, 15, arg32(ctx, 0)) : "";
    ret_stdcall(ctx, 4, intern_guest_cstr(s));
}
void sustat_ResetAllStats(CpuCtx* ctx) {
    bool ok = g_steam.online ? vcall<bool>(g_steam.stats, 21, arg32(ctx, 0) != 0) : true;
    ret_stdcall(ctx, 4, ok ? 1u : 0u);
}
void sustat_FindOrCreateLeaderboard(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    int32_t sort_m = argi32(ctx, 1), disp_t = argi32(ctx, 2);
    SteamAPICall_t h = (g_steam.online && name) ? vcall<SteamAPICall_t>(g_steam.stats, 22, name, sort_m, disp_t) : 0ull;
    ret_stdcall64(ctx, 12, h);
}
void sustat_FindLeaderboard(CpuCtx* ctx) {
    const char* name = arg_cstr(ctx, 0);
    SteamAPICall_t h = (g_steam.online && name) ? vcall<SteamAPICall_t>(g_steam.stats, 23, name) : 0ull;
    ret_stdcall64(ctx, 4, h);
}
void sustat_GetLeaderboardName(CpuCtx* ctx) {
    const char* s = g_steam.online ? vcall<const char*>(g_steam.stats, 24, arg64(ctx, 0)) : "";
    ret_stdcall(ctx, 8, intern_guest_cstr(s));
}
void sustat_GetLeaderboardEntryCount(CpuCtx* ctx) {
    int32_t c = g_steam.online ? vcall<int32_t>(g_steam.stats, 25, arg64(ctx, 0)) : 0;
    ret_stdcall(ctx, 8, static_cast<uint32_t>(c));
}
void sustat_GetLeaderboardSortMethod(CpuCtx* ctx) {
    int32_t c = g_steam.online ? vcall<int32_t>(g_steam.stats, 26, arg64(ctx, 0)) : 0;
    ret_stdcall(ctx, 8, static_cast<uint32_t>(c));
}
void sustat_GetLeaderboardDisplayType(CpuCtx* ctx) {
    int32_t c = g_steam.online ? vcall<int32_t>(g_steam.stats, 27, arg64(ctx, 0)) : 0;
    ret_stdcall(ctx, 8, static_cast<uint32_t>(c));
}
void sustat_DownloadLeaderboardEntries(CpuCtx* ctx) {
    uint64_t lb = arg64(ctx, 0);
    int32_t req = argi32(ctx, 2), rstart = argi32(ctx, 3), rend = argi32(ctx, 4);
    SteamAPICall_t h = g_steam.online ? vcall<SteamAPICall_t>(g_steam.stats, 28, lb, req, rstart, rend) : 0ull;
    ret_stdcall64(ctx, 20, h);
}
void sustat_DownloadLeaderboardEntriesForUsers(CpuCtx* ctx) {
    uint64_t lb = arg64(ctx, 0);
    uint64_t* users = static_cast<uint64_t*>(arg_ptr(ctx, 2));
    int32_t cnt = argi32(ctx, 3);
    SteamAPICall_t h = (g_steam.online && users) ? vcall<SteamAPICall_t>(g_steam.stats, 29, lb, users, cnt) : 0ull;
    ret_stdcall64(ctx, 16, h);
}
void sustat_GetDownloadedLeaderboardEntry(CpuCtx* ctx) {
    uint64_t entries = arg64(ctx, 0);
    int32_t idx = argi32(ctx, 2);
    uint32_t out_entry_va = arg32(ctx, 3);
    int32_t* details = static_cast<int32_t*>(arg_ptr(ctx, 4));
    int32_t max_det = argi32(ctx, 5);
    if (g_steam.online && out_entry_va) {
        Host_LeaderboardEntry_t le{};
        bool ok = vcall<bool>(g_steam.stats, 30, entries, idx, &le, details, max_det);
        if (ok) {
            // Marshal host entry -> Win32 pack(8) (32B: m_hUGC aligned to +24)
            wr64(ctx->mem, out_entry_va + 0,  le.m_steamIDUser);
            wr32(ctx->mem, out_entry_va + 8,  static_cast<uint32_t>(le.m_nGlobalRank));
            wr32(ctx->mem, out_entry_va + 12, static_cast<uint32_t>(le.m_nScore));
            wr32(ctx->mem, out_entry_va + 16, static_cast<uint32_t>(le.m_cDetails));
            wr32(ctx->mem, out_entry_va + 20, 0);
            wr64(ctx->mem, out_entry_va + 24, le.m_hUGC);
        }
        ret_stdcall(ctx, 24, ok ? 1u : 0u);
        return;
    }
    ret_stdcall(ctx, 24, 0);
}
void sustat_UploadLeaderboardScore(CpuCtx* ctx) {
    uint64_t lb = arg64(ctx, 0);
    int32_t method = argi32(ctx, 2), score = argi32(ctx, 3);
    const int32_t* details = static_cast<const int32_t*>(arg_ptr(ctx, 4));
    int32_t cnt = argi32(ctx, 5);
    SteamAPICall_t h = g_steam.online ? vcall<SteamAPICall_t>(g_steam.stats, 31, lb, method, score, details, cnt) : 0ull;
    ret_stdcall64(ctx, 24, h);
}
void sustat_AttachLeaderboardUGC(CpuCtx* ctx) {
    uint64_t lb = arg64(ctx, 0), ugc = arg64(ctx, 2);
    SteamAPICall_t h = g_steam.online ? vcall<SteamAPICall_t>(g_steam.stats, 32, lb, ugc) : 0ull;
    ret_stdcall64(ctx, 16, h);
}
void sustat_GetNumberOfCurrentPlayers(CpuCtx* ctx) {
    SteamAPICall_t h = g_steam.online ? vcall<SteamAPICall_t>(g_steam.stats, 33) : 0ull;
    ret_stdcall64(ctx, 0, h);
}

// ---------------- ISteamRemoteStorage013 Bridges (Steam Cloud Saves!) ----------------

void srs_FileWrite(CpuCtx* ctx) {
    const char* fname = arg_cstr(ctx, 0);
    const void* data  = arg_ptr(ctx, 1);
    int32_t sz        = argi32(ctx, 2);
    if (!fname || !data || sz < 0) { ret_stdcall(ctx, 12, 0); return; }
    if (g_steam.online && g_steam.storage) {
        bool ok = vcall<bool>(g_steam.storage, 0, fname, data, sz);
        ret_stdcall(ctx, 12, ok ? 1u : 0u);
        return;
    }
    std::ofstream f(offline_save_dir() + "/" + fname, std::ios::binary);
    if (!f) { ret_stdcall(ctx, 12, 0); return; }
    f.write(reinterpret_cast<const char*>(data), sz);
    ret_stdcall(ctx, 12, 1);
}
void srs_FileRead(CpuCtx* ctx) {
    const char* fname = arg_cstr(ctx, 0);
    void* data        = arg_ptr(ctx, 1);
    int32_t sz        = argi32(ctx, 2);
    if (!fname || !data || sz <= 0) { ret_stdcall(ctx, 12, 0); return; }
    if (g_steam.online && g_steam.storage) {
        int32_t r = vcall<int32_t>(g_steam.storage, 1, fname, data, sz);
        ret_stdcall(ctx, 12, static_cast<uint32_t>(r));
        return;
    }
    std::ifstream f(offline_save_dir() + "/" + fname, std::ios::binary);
    if (!f) { ret_stdcall(ctx, 12, 0); return; }
    f.read(reinterpret_cast<char*>(data), sz);
    ret_stdcall(ctx, 12, static_cast<uint32_t>(f.gcount()));
}
void srs_FileWriteAsync(CpuCtx* ctx) {
    const char* fname = arg_cstr(ctx, 0);
    const void* data  = arg_ptr(ctx, 1);
    uint32_t sz       = arg32(ctx, 2);
    if (!fname || !data) { ret_stdcall64(ctx, 12, 0ull); return; }
    if (g_steam.online && g_steam.storage) {
        ret_stdcall64(ctx, 12, vcall<SteamAPICall_t>(g_steam.storage, 2, fname, data, sz));
        return;
    }
    // Offline: the game marks its save slot busy before this call and only clears it from the call result,
    // so a null handle here leaves it busy and the next save waits forever.
    std::ofstream f(offline_save_dir() + "/" + fname, std::ios::binary);
    const bool ok = f && f.write(reinterpret_cast<const char*>(data), sz);
    std::lock_guard<std::mutex> lk(g_cb_mtx);
    const SteamAPICall_t h = g_offline_next_call++;
    g_offline_call_results.push_back({ h, 1331 /*RemoteStorageFileWriteAsyncComplete_t*/, ok ? 1 /*k_EResultOK*/ : 2 /*k_EResultFail*/ });
    ret_stdcall64(ctx, 12, h);
}
void srs_FileReadAsync(CpuCtx* ctx) {
    const char* fname = arg_cstr(ctx, 0);
    uint32_t off = arg32(ctx, 1), sz = arg32(ctx, 2);
    SteamAPICall_t h = (g_steam.online && g_steam.storage && fname)
                       ? vcall<SteamAPICall_t>(g_steam.storage, 3, fname, off, sz) : 0ull;
    ret_stdcall64(ctx, 12, h);
}
void srs_FileReadAsyncComplete(CpuCtx* ctx) {
    SteamAPICall_t h = arg64(ctx, 0);
    void* buf = arg_ptr(ctx, 2);
    uint32_t sz = arg32(ctx, 3);
    bool ok = (g_steam.online && g_steam.storage && buf)
              ? vcall<bool>(g_steam.storage, 4, h, buf, sz) : false;
    ret_stdcall(ctx, 16, ok ? 1u : 0u);
}
void srs_FileForget(CpuCtx* ctx) {
    const char* fname = arg_cstr(ctx, 0);
    bool ok = (g_steam.online && g_steam.storage && fname) ? vcall<bool>(g_steam.storage, 5, fname) : true;
    ret_stdcall(ctx, 4, ok ? 1u : 0u);
}
void srs_FileDelete(CpuCtx* ctx) {
    const char* fname = arg_cstr(ctx, 0);
    if (g_steam.online && g_steam.storage && fname) {
        ret_stdcall(ctx, 4, vcall<bool>(g_steam.storage, 6, fname) ? 1u : 0u);
        return;
    }
    if (fname) { std::error_code ec; std::filesystem::remove(offline_save_dir() + "/" + fname, ec); }
    ret_stdcall(ctx, 4, 1);
}
void srs_FileShare(CpuCtx* ctx) {
    const char* fname = arg_cstr(ctx, 0);
    SteamAPICall_t h = (g_steam.online && g_steam.storage && fname) ? vcall<SteamAPICall_t>(g_steam.storage, 7, fname) : 0ull;
    ret_stdcall64(ctx, 4, h);
}
void srs_SetSyncPlatforms(CpuCtx* ctx) {
    const char* fname = arg_cstr(ctx, 0);
    bool ok = (g_steam.online && g_steam.storage && fname) ? vcall<bool>(g_steam.storage, 8, fname, argi32(ctx, 1)) : true;
    ret_stdcall(ctx, 8, ok ? 1u : 0u);
}
void srs_FileExists(CpuCtx* ctx) {
    const char* fname = arg_cstr(ctx, 0);
    if (!fname) { ret_stdcall(ctx, 4, 0); return; }
    if (g_steam.online && g_steam.storage) {
        ret_stdcall(ctx, 4, vcall<bool>(g_steam.storage, 13, fname) ? 1u : 0u);
        return;
    }
    ret_stdcall(ctx, 4, std::filesystem::exists(offline_save_dir() + "/" + fname) ? 1u : 0u);
}
void srs_FilePersisted(CpuCtx* ctx) {
    const char* fname = arg_cstr(ctx, 0);
    if (!fname) { ret_stdcall(ctx, 4, 0); return; }
    if (g_steam.online && g_steam.storage) {
        ret_stdcall(ctx, 4, vcall<bool>(g_steam.storage, 14, fname) ? 1u : 0u);
        return;
    }
    ret_stdcall(ctx, 4, std::filesystem::exists(offline_save_dir() + "/" + fname) ? 1u : 0u);
}
void srs_GetFileSize(CpuCtx* ctx) {
    const char* fname = arg_cstr(ctx, 0);
    if (!fname) { ret_stdcall(ctx, 4, 0); return; }
    if (g_steam.online && g_steam.storage) {
        ret_stdcall(ctx, 4, static_cast<uint32_t>(vcall<int32_t>(g_steam.storage, 15, fname)));
        return;
    }
    std::error_code ec;
    auto sz = std::filesystem::file_size(offline_save_dir() + "/" + fname, ec);
    ret_stdcall(ctx, 4, ec ? 0u : static_cast<uint32_t>(sz));
}
void srs_GetFileTimestamp(CpuCtx* ctx) {
    const char* fname = arg_cstr(ctx, 0);
    int64_t ts = (g_steam.online && g_steam.storage && fname) ? vcall<int64_t>(g_steam.storage, 16, fname) : 0;
    ret_stdcall64(ctx, 4, static_cast<uint64_t>(ts));
}
void srs_GetFileCount(CpuCtx* ctx) {
    int32_t c = (g_steam.online && g_steam.storage) ? vcall<int32_t>(g_steam.storage, 18) : 0;
    ret_stdcall(ctx, 0, static_cast<uint32_t>(c));
}
void srs_GetFileNameAndSize(CpuCtx* ctx) {
    int32_t idx = argi32(ctx, 0);
    int32_t* psz = static_cast<int32_t*>(arg_ptr(ctx, 1));
    const char* s = (g_steam.online && g_steam.storage) ? vcall<const char*>(g_steam.storage, 19, idx, psz) : "";
    ret_stdcall(ctx, 8, intern_guest_cstr(s));
}
void srs_GetQuota(CpuCtx* ctx) {
    int32_t* tot = static_cast<int32_t*>(arg_ptr(ctx, 0));
    int32_t* avail = static_cast<int32_t*>(arg_ptr(ctx, 1));
    if (g_steam.online && g_steam.storage && tot && avail) {
        bool ok = vcall<bool>(g_steam.storage, 20, tot, avail);
        ret_stdcall(ctx, 8, ok ? 1u : 0u);
        return;
    }
    if (tot) *tot = 100 * 1024 * 1024;
    if (avail) *avail = 100 * 1024 * 1024;
    ret_stdcall(ctx, 8, 1);
}
void srs_IsCloudEnabledForAccount(CpuCtx* ctx) {
    bool ok = (g_steam.online && g_steam.storage) ? vcall<bool>(g_steam.storage, 21) : false;
    ret_stdcall(ctx, 0, ok ? 1u : 0u);
}
void srs_IsCloudEnabledForApp(CpuCtx* ctx) {
    bool ok = (g_steam.online && g_steam.storage) ? vcall<bool>(g_steam.storage, 22) : false;
    ret_stdcall(ctx, 0, ok ? 1u : 0u);
}
void srs_SetCloudEnabledForApp(CpuCtx* ctx) {
    if (g_steam.online && g_steam.storage) vcall<void>(g_steam.storage, 23, arg32(ctx, 0) != 0);
    ret_stdcall(ctx, 4, 0);
}
void srs_UGCDownload(CpuCtx* ctx) {
    uint64_t h = arg64(ctx, 0);
    uint32_t prio = arg32(ctx, 2);
    SteamAPICall_t r = (g_steam.online && g_steam.storage) ? vcall<SteamAPICall_t>(g_steam.storage, 24, h, prio) : 0ull;
    ret_stdcall64(ctx, 12, r);
}
void srs_UGCRead(CpuCtx* ctx) {
    uint64_t h = arg64(ctx, 0);
    void* dst = arg_ptr(ctx, 2);
    int32_t sz = argi32(ctx, 3);
    uint32_t off = arg32(ctx, 4);
    int32_t act = argi32(ctx, 5);
    int32_t r = (g_steam.online && g_steam.storage && dst) ? vcall<int32_t>(g_steam.storage, 27, h, dst, sz, off, act) : 0;
    ret_stdcall(ctx, 24, static_cast<uint32_t>(r));
}

// ---------------- ISteamApps008 Bridges ----------------

void sapps_BIsSubscribed(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, (g_steam.online && g_steam.apps) ? (vcall<bool>(g_steam.apps, 0) ? 1u : 0u) : 1u);
}
void sapps_BIsLowViolence(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, (g_steam.online && g_steam.apps) ? (vcall<bool>(g_steam.apps, 1) ? 1u : 0u) : 0u);
}
void sapps_BIsCybercafe(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, (g_steam.online && g_steam.apps) ? (vcall<bool>(g_steam.apps, 2) ? 1u : 0u) : 0u);
}
void sapps_BIsVACBanned(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, (g_steam.online && g_steam.apps) ? (vcall<bool>(g_steam.apps, 3) ? 1u : 0u) : 0u);
}
// Without a Steam connection: the language picked in the game's Steam properties, as Steam saved it beside the game (#128).
std::string offline_game_language() {
    std::ifstream f(std::filesystem::path(get_config().game_dir) / "../../appmanifest_460790.acf");
    std::string line, lang;
    bool user_config = false;
    while (lang.empty() && std::getline(f, line)) {
        if (line.find("\"UserConfig\"") != std::string::npos) user_config = true;
        else if (user_config && line.find('}') != std::string::npos) break;
        else if (user_config && line.find("\"language\"") != std::string::npos) {
            const size_t end = line.rfind('"');
            const size_t begin = line.rfind('"', end - 1) + 1;
            lang = line.substr(begin, end - begin);
        }
    }
    if (lang.empty() || lang == "language") lang = "english";
    std::fprintf(stderr, "[scarborough steam] Offline game language: %s\n", lang.c_str());
    return lang;
}
void sapps_GetCurrentGameLanguage(CpuCtx* ctx) {
    if (g_steam.online && g_steam.apps) {
        ret_stdcall(ctx, 0, intern_guest_cstr(vcall<const char*>(g_steam.apps, 4)));
        return;
    }
    static const std::string offline = offline_game_language();
    ret_stdcall(ctx, 0, intern_guest_cstr(offline.c_str()));
}
void sapps_GetAvailableGameLanguages(CpuCtx* ctx) {
    const char* l = (g_steam.online && g_steam.apps) ? vcall<const char*>(g_steam.apps, 5) : "english";
    ret_stdcall(ctx, 0, intern_guest_cstr(l));
}
void sapps_BIsSubscribedApp(CpuCtx* ctx) {
    ret_stdcall(ctx, 4, (g_steam.online && g_steam.apps) ? (vcall<bool>(g_steam.apps, 6, arg32(ctx, 0)) ? 1u : 0u) : 1u);
}
void sapps_BIsDlcInstalled(CpuCtx* ctx) {
    ret_stdcall(ctx, 4, (g_steam.online && g_steam.apps) ? (vcall<bool>(g_steam.apps, 7, arg32(ctx, 0)) ? 1u : 0u) : 1u);
}
void sapps_GetAppBuildId(CpuCtx* ctx) {
    ret_stdcall(ctx, 0, (g_steam.online && g_steam.apps) ? static_cast<uint32_t>(vcall<int32_t>(g_steam.apps, 22)) : 1u);
}

// ---------------- VTable Setup ----------------

void init_steam_objects() {
    if (g_steam_client_obj) return;

    // ISteamUser019
    uint32_t vt_user = com_create_vtable("ISteamUser019", {
        { "GetHSteamUser",            &su_GetHSteamUser },
        { "BLoggedOn",                &su_BLoggedOn },
        { "GetSteamID",               &su_GetSteamID },
        { "InitiateGameConnection",   &steam_tc<20, 0> },
        { "TerminateGameConnection",  &steam_tc<8, 0> },
        { "TrackAppUsageEvent",       &steam_tc<12, 0> },
        { "GetUserDataFolder",        &su_GetUserDataFolder },
        { "StartVoiceRecording",      &steam_tc<0, 0> },
        { "StopVoiceRecording",       &steam_tc<0, 0> },
        { "GetAvailableVoice",        &steam_tc<12, 0> },
        { "GetVoice",                 &steam_tc<36, 0> },
        { "DecompressVoice",          &steam_tc<24, 0> },
        { "GetVoiceOptimalSampleRate",&steam_tc<0, 24000> },
        { "GetAuthSessionTicket",     &su_GetAuthSessionTicket },
        { "BeginAuthSession",         &steam_tc<16, 0> },
        { "EndAuthSession",           &steam_tc<8, 0> },
        { "CancelAuthTicket",         &su_CancelAuthTicket },
        { "UserHasLicenseForApp",     &su_UserHasLicenseForApp },
        { "BIsBehindNAT",             &su_BIsBehindNAT },
        { "AdvertiseGame",            &steam_tc<16, 0> },
        { "RequestEncryptedAppTicket",&steam_tc64<8, 0> },
        { "GetEncryptedAppTicket",    &steam_tc<12, 0> },
    });
    g_steam_user_obj = com_create_object(vt_user, nullptr);

    // ISteamFriends015
    std::vector<ComMethodDef> friends_m(50, { "Stub", &steam_tc<0, 0> });
    friends_m[0]  = { "GetPersonaName",             &sf_GetPersonaName };
    friends_m[1]  = { "SetPersonaName",             &steam_tc64<4, 0> };
    friends_m[2]  = { "GetPersonaState",            &sf_GetPersonaState };
    friends_m[3]  = { "GetFriendCount",             &sf_GetFriendCount };
    friends_m[4]  = { "GetFriendByIndex",           &sf_GetFriendByIndex };
    friends_m[7]  = { "GetFriendPersonaName",       &sf_GetFriendPersonaName };
    friends_m[27] = { "ActivateGameOverlay",        &sf_ActivateGameOverlay };
    friends_m[28] = { "ActivateGameOverlayToUser",  &sf_ActivateGameOverlayToUser };
    friends_m[29] = { "ActivateGameOverlayToWebPage",&sf_ActivateGameOverlayToWebPage };
    friends_m[30] = { "ActivateGameOverlayToStore", &sf_ActivateGameOverlayToStore };
    g_steam_friends_obj = com_create_object(com_create_vtable("ISteamFriends015", friends_m), nullptr);

    // ISteamUtils008
    std::vector<ComMethodDef> utils_m(32, { "Stub", &steam_tc<0, 0> });
    utils_m[0]  = { "GetSecondsSinceAppActive",      &sutil_GetSecondsSinceAppActive };
    utils_m[1]  = { "GetSecondsSinceComputerActive", &sutil_GetSecondsSinceComputerActive };
    utils_m[2]  = { "GetConnectedUniverse",          &sutil_GetConnectedUniverse };
    utils_m[3]  = { "GetServerRealTime",             &sutil_GetServerRealTime };
    utils_m[4]  = { "GetIPCountry",                  &sutil_GetIPCountry };
    utils_m[5]  = { "GetImageSize",                  &sutil_GetImageSize };
    utils_m[6]  = { "GetImageRGBA",                  &sutil_GetImageRGBA };
    utils_m[9]  = { "GetAppID",                      &sutil_GetAppID };
    utils_m[10] = { "SetOverlayNotificationPosition",&sutil_SetOverlayNotificationPosition };
    utils_m[11] = { "IsAPICallCompleted",            &sutil_IsAPICallCompleted };
    utils_m[12] = { "GetAPICallFailureReason",       &sutil_GetAPICallFailureReason };
    utils_m[13] = { "GetAPICallResult",              &sutil_GetAPICallResult };
    utils_m[17] = { "IsOverlayEnabled",              &sutil_IsOverlayEnabled };
    utils_m[18] = { "BOverlayNeedsPresent",          &sutil_BOverlayNeedsPresent };
    utils_m[23] = { "GetSteamUILanguage",            &sutil_GetSteamUILanguage };
    utils_m[24] = { "IsSteamRunningInVR",            &sutil_IsSteamRunningInVR };
    utils_m[25] = { "SetOverlayNotificationInset",   &sutil_SetOverlayNotificationInset };
    utils_m[26] = { "IsSteamInBigPictureMode",       &sutil_IsSteamInBigPictureMode };
    g_steam_utils_obj = com_create_object(com_create_vtable("ISteamUtils008", utils_m), nullptr);

    // ISteamUserStats011 (exact Win32 MSVC vtable layout including reversed overloads!)
    std::vector<ComMethodDef> stats_m(44, { "Stub", &steam_tc<0, 0> });
    stats_m[0]  = { "RequestCurrentStats",                 &sustat_RequestCurrentStats };
    stats_m[1]  = { "GetStat_float",                       &sustat_GetStat_float };
    stats_m[2]  = { "GetStat_int",                         &sustat_GetStat_int };
    stats_m[3]  = { "SetStat_float",                       &sustat_SetStat_float };
    stats_m[4]  = { "SetStat_int",                         &sustat_SetStat_int };
    stats_m[5]  = { "UpdateAvgRateStat",                   &sustat_UpdateAvgRateStat };
    stats_m[6]  = { "GetAchievement",                      &sustat_GetAchievement };
    stats_m[7]  = { "SetAchievement",                      &sustat_SetAchievement };
    stats_m[8]  = { "ClearAchievement",                    &sustat_ClearAchievement };
    stats_m[9]  = { "GetAchievementAndUnlockTime",         &sustat_GetAchievementAndUnlockTime };
    stats_m[10] = { "StoreStats",                          &sustat_StoreStats };
    stats_m[11] = { "GetAchievementIcon",                  &sustat_GetAchievementIcon };
    stats_m[12] = { "GetAchievementDisplayAttribute",      &sustat_GetAchievementDisplayAttribute };
    stats_m[13] = { "IndicateAchievementProgress",         &sustat_IndicateAchievementProgress };
    stats_m[14] = { "GetNumAchievements",                  &sustat_GetNumAchievements };
    stats_m[15] = { "GetAchievementName",                  &sustat_GetAchievementName };
    stats_m[16] = { "RequestUserStats",                    &steam_tc64<8, 0> };
    stats_m[21] = { "ResetAllStats",                       &sustat_ResetAllStats };
    stats_m[22] = { "FindOrCreateLeaderboard",             &sustat_FindOrCreateLeaderboard };
    stats_m[23] = { "FindLeaderboard",                     &sustat_FindLeaderboard };
    stats_m[24] = { "GetLeaderboardName",                  &sustat_GetLeaderboardName };
    stats_m[25] = { "GetLeaderboardEntryCount",            &sustat_GetLeaderboardEntryCount };
    stats_m[26] = { "GetLeaderboardSortMethod",            &sustat_GetLeaderboardSortMethod };
    stats_m[27] = { "GetLeaderboardDisplayType",           &sustat_GetLeaderboardDisplayType };
    stats_m[28] = { "DownloadLeaderboardEntries",          &sustat_DownloadLeaderboardEntries };
    stats_m[29] = { "DownloadLeaderboardEntriesForUsers",  &sustat_DownloadLeaderboardEntriesForUsers };
    stats_m[30] = { "GetDownloadedLeaderboardEntry",       &sustat_GetDownloadedLeaderboardEntry };
    stats_m[31] = { "UploadLeaderboardScore",              &sustat_UploadLeaderboardScore };
    stats_m[32] = { "AttachLeaderboardUGC",                &sustat_AttachLeaderboardUGC };
    stats_m[33] = { "GetNumberOfCurrentPlayers",           &sustat_GetNumberOfCurrentPlayers };
    g_steam_stats_obj = com_create_object(com_create_vtable("ISteamUserStats011", stats_m), nullptr);

    // ISteamRemoteStorage013 (exact SDK v1.39 layout)
    std::vector<ComMethodDef> rs_m(36, { "Stub", &steam_tc<0, 0> });
    rs_m[0]  = { "FileWrite",                 &srs_FileWrite };
    rs_m[1]  = { "FileRead",                  &srs_FileRead };
    rs_m[2]  = { "FileWriteAsync",            &srs_FileWriteAsync };
    rs_m[3]  = { "FileReadAsync",             &srs_FileReadAsync };
    rs_m[4]  = { "FileReadAsyncComplete",     &srs_FileReadAsyncComplete };
    rs_m[5]  = { "FileForget",                &srs_FileForget };
    rs_m[6]  = { "FileDelete",                &srs_FileDelete };
    rs_m[7]  = { "FileShare",                 &srs_FileShare };
    rs_m[8]  = { "SetSyncPlatforms",          &srs_SetSyncPlatforms };
    rs_m[9]  = { "FileWriteStreamOpen",       &steam_tc64<4, 0> };
    rs_m[10] = { "FileWriteStreamWriteChunk", &steam_tc<16, 0> };
    rs_m[11] = { "FileWriteStreamClose",      &steam_tc<8, 0> };
    rs_m[12] = { "FileWriteStreamCancel",     &steam_tc<8, 0> };
    rs_m[13] = { "FileExists",                &srs_FileExists };
    rs_m[14] = { "FilePersisted",             &srs_FilePersisted };
    rs_m[15] = { "GetFileSize",               &srs_GetFileSize };
    rs_m[16] = { "GetFileTimestamp",          &srs_GetFileTimestamp };
    rs_m[17] = { "GetSyncPlatforms",          &steam_tc<4, 0> };
    rs_m[18] = { "GetFileCount",              &srs_GetFileCount };
    rs_m[19] = { "GetFileNameAndSize",        &srs_GetFileNameAndSize };
    rs_m[20] = { "GetQuota",                  &srs_GetQuota };
    rs_m[21] = { "IsCloudEnabledForAccount",  &srs_IsCloudEnabledForAccount };
    rs_m[22] = { "IsCloudEnabledForApp",      &srs_IsCloudEnabledForApp };
    rs_m[23] = { "SetCloudEnabledForApp",     &srs_SetCloudEnabledForApp };
    rs_m[24] = { "UGCDownload",               &srs_UGCDownload };
    rs_m[25] = { "GetUGCDownloadProgress",    &steam_tc<16, 0> };
    rs_m[26] = { "GetUGCDetails",             &steam_tc<24, 0> };
    rs_m[27] = { "UGCRead",                   &srs_UGCRead };
    g_steam_storage_obj = com_create_object(com_create_vtable("ISteamRemoteStorage013", rs_m), nullptr);

    // ISteamApps008
    std::vector<ComMethodDef> apps_m(28, { "Stub", &steam_tc<0, 0> });
    apps_m[0]  = { "BIsSubscribed",             &sapps_BIsSubscribed };
    apps_m[1]  = { "BIsLowViolence",            &sapps_BIsLowViolence };
    apps_m[2]  = { "BIsCybercafe",              &sapps_BIsCybercafe };
    apps_m[3]  = { "BIsVACBanned",              &sapps_BIsVACBanned };
    apps_m[4]  = { "GetCurrentGameLanguage",    &sapps_GetCurrentGameLanguage };
    apps_m[5]  = { "GetAvailableGameLanguages", &sapps_GetAvailableGameLanguages };
    apps_m[6]  = { "BIsSubscribedApp",          &sapps_BIsSubscribedApp };
    apps_m[7]  = { "BIsDlcInstalled",           &sapps_BIsDlcInstalled };
    apps_m[22] = { "GetAppBuildId",             &sapps_GetAppBuildId };
    g_steam_apps_obj = com_create_object(com_create_vtable("ISteamApps008", apps_m), nullptr);

    // ISteamController003 (SDL3 gamepad handles XInput natively; report 0 SteamInput controllers to avoid double input)
    std::vector<ComMethodDef> ctrl_m(32, { "Stub", &steam_tc<0, 0> });
    ctrl_m[0] = { "Init", &steam_tc<0, 1> };
    ctrl_m[1] = { "Shutdown", &steam_tc<0, 1> };
    ctrl_m[2] = { "RunFrame", &steam_tc<0, 0> };
    ctrl_m[3] = { "GetConnectedControllers", &steam_tc<4, 0> };
    g_steam_ctrl_obj = com_create_object(com_create_vtable("ISteamController003", ctrl_m), nullptr);

    std::vector<ComMethodDef> dummy_m(64, { "Stub", &steam_tc<0, 0> });
    g_steam_dummy_obj = com_create_object(com_create_vtable("ISteamGeneric", dummy_m), nullptr);
    g_steam_shots_obj = g_steam_dummy_obj;

    // ISteamClient017
    uint32_t vt_client = com_create_vtable("ISteamClient017", {
        { "CreateSteamPipe",              [](CpuCtx* c) { ret_stdcall(c, 0, g_steam.online ? static_cast<uint32_t>(g_steam.pipe) : 1u); } },
        { "BReleaseSteamPipe",            &steam_tc<4, 1> },
        { "ConnectToGlobalUser",          [](CpuCtx* c) { ret_stdcall(c, 4, g_steam.online ? static_cast<uint32_t>(g_steam.huser) : 1u); } },
        { "CreateLocalUser",              &steam_tc<8, 1> },
        { "ReleaseUser",                  &steam_tc<8, 0> },
        { "GetISteamUser",                [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_user_obj); } },
        { "GetISteamGameServer",          [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "SetLocalIPBinding",            &steam_tc<8, 0> },
        { "GetISteamFriends",             [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_friends_obj); } },
        { "GetISteamUtils",               [](CpuCtx* c) { ret_stdcall(c, 8,  g_steam_utils_obj); } },
        { "GetISteamMatchmaking",         [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamMatchmakingServers",  [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamGenericInterface",    [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_utils_obj); } },
        { "GetISteamUserStats",           [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_stats_obj); } },
        { "GetISteamGameServerStats",     [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamApps",                [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_apps_obj); } },
        { "GetISteamNetworking",          [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamRemoteStorage",       [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_storage_obj); } },
        { "GetISteamScreenshots",         [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_shots_obj); } },
        { "RunFrame",                     &steam_tc<0, 0> },
        { "GetIPCCallCount",              &steam_tc<0, 0> },
        { "SetWarningMessageHook",        &steam_tc<4, 0> },
        { "BShutdownIfAllPipesClosed",    &steam_tc<0, 1> },
        { "GetISteamHTTP",                [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamUnifiedMessages",     [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamController",          [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_ctrl_obj); } },
        { "GetISteamUGC",                 [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamAppList",             [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamMusic",               [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamMusicRemote",         [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamHTMLSurface",         [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "DEPRECATED_Set_SteamAPI_CPostAPIResultInProcess", &steam_tc<4, 0> },
        { "DEPRECATED_Remove_SteamAPI_CPostAPIResultInProcess", &steam_tc<4, 0> },
        { "Set_SteamAPI_CCheckCallbackRegisteredInProcess", &steam_tc<4, 0> },
        { "GetISteamInventory",           [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamVideo",               [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamParentalSettings",    [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamExtra1",              [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
        { "GetISteamExtra2",              [](CpuCtx* c) { ret_stdcall(c, 12, g_steam_dummy_obj); } },
    });
    g_steam_client_obj = com_create_object(vt_client, nullptr);
}

// ---------------- Exported steam_api.dll C Functions ----------------

void steam_Init(CpuCtx* ctx) {
    init_steam_objects();
    if (g_steam.try_init()) {
        static bool reg = false;
        if (!reg) { reg = true; std::atexit([]() { g_steam.shutdown(); }); }
    } else {
        std::fprintf(stderr, "[scarborough steam] SteamAPI_Init() -> true (offline fallback)\n");
    }
    ret_cdecl(ctx, 1);
}

void steam_Shutdown(CpuCtx* ctx) {
    g_steam.shutdown();
    ret_cdecl(ctx, 0);
}

void steam_RestartAppIfNecessary(CpuCtx* ctx) {
    // Return false so Bayonetta never kills itself when launched directly outside Steam
    ret_cdecl(ctx, 0);
}

void steam_GetHSteamPipe(CpuCtx* ctx) {
    ret_cdecl(ctx, g_steam.online ? static_cast<uint32_t>(g_steam.pipe) : 1u);
}

void steam_GetHSteamUser(CpuCtx* ctx) {
    ret_cdecl(ctx, g_steam.online ? static_cast<uint32_t>(g_steam.huser) : 1u);
}

void steam_RegisterCallback(CpuCtx* ctx) {
    uint32_t cb_va = arg32(ctx, 0);
    int32_t  id    = argi32(ctx, 1);
    if (cb_va) {
        wr8(ctx->mem, cb_va + 4, rd8(ctx->mem, cb_va + 4) | 0x01u); // k_ECallbackFlagsRegistered
        wr32(ctx->mem, cb_va + 8, static_cast<uint32_t>(id));
        std::lock_guard<std::mutex> lk(g_cb_mtx);
        g_callbacks.push_back({ cb_va, id });
    }
    ret_cdecl(ctx, 0);
}

void steam_UnregisterCallback(CpuCtx* ctx) {
    uint32_t cb_va = arg32(ctx, 0);
    if (cb_va) {
        wr8(ctx->mem, cb_va + 4, rd8(ctx->mem, cb_va + 4) & ~0x01u);
        std::lock_guard<std::mutex> lk(g_cb_mtx);
        g_callbacks.erase(
            std::remove_if(g_callbacks.begin(), g_callbacks.end(),
                           [cb_va](const RegisteredCallback& r) { return r.cb_va == cb_va; }),
            g_callbacks.end());
    }
    ret_cdecl(ctx, 0);
}

void steam_RegisterCallResult(CpuCtx* ctx) {
    uint32_t cb_va = arg32(ctx, 0);
    SteamAPICall_t hcall = arg64(ctx, 1);
    if (cb_va && hcall) {
        wr8(ctx->mem, cb_va + 4, rd8(ctx->mem, cb_va + 4) | 0x01u);
        std::lock_guard<std::mutex> lk(g_cb_mtx);
        g_call_results.push_back({ cb_va, hcall });
    }
    ret_cdecl(ctx, 0);
}

void steam_UnregisterCallResult(CpuCtx* ctx) {
    uint32_t cb_va = arg32(ctx, 0);
    SteamAPICall_t hcall = arg64(ctx, 1);
    if (cb_va) {
        std::lock_guard<std::mutex> lk(g_cb_mtx);
        g_call_results.erase(
            std::remove_if(g_call_results.begin(), g_call_results.end(),
                           [cb_va, hcall](const RegisteredCallResult& r) {
                               return r.cb_va == cb_va && (hcall == 0 || r.call == hcall);
                           }),
            g_call_results.end());
    }
    ret_cdecl(ctx, 0);
}

void steam_RunCallbacks(CpuCtx* ctx) {
    if (!g_steam.online) {
        // Offline fallback: synthesize UserStatsReceived_t once after RequestCurrentStats()
        if (g_offline_stats_pending) {
            g_offline_stats_pending = false;
            Host_UserStatsReceived_t payload{ BAYONETTA_APPID, 1 /*k_EResultOK*/, 76561198000000001ull };
            uint32_t pva = marshal_callback_to_win32(ctx, 1101, reinterpret_cast<const uint8_t*>(&payload), sizeof(payload));
            std::vector<uint32_t> targets;
            {
                std::lock_guard<std::mutex> lk(g_cb_mtx);
                for (const auto& c : g_callbacks) if (c.id == 1101) targets.push_back(c.cb_va);
            }
            for (uint32_t cb : targets) invoke_guest_callback(ctx, cb, pva);
        }
        std::vector<OfflineCallResult> done;
        {
            std::lock_guard<std::mutex> lk(g_cb_mtx);
            done.swap(g_offline_call_results);
        }
        for (const auto& r : done) {
            std::vector<uint32_t> targets = take_call_result_targets(r.call);
            if (targets.empty()) { // not registered yet: keep it for the next pump
                std::lock_guard<std::mutex> lk(g_cb_mtx);
                g_offline_call_results.push_back(r);
                continue;
            }
            uint32_t pva = marshal_callback_to_win32(ctx, r.id, reinterpret_cast<const uint8_t*>(&r.result), sizeof(r.result));
            for (uint32_t cb : targets) invoke_guest_call_result(ctx, cb, pva, false, r.call);
        }
        ret_cdecl(ctx, 0);
        return;
    }

    CallbackMsg_t msg{};
    while (g_steam.b_get_callback(g_steam.pipe, &msg)) {
        if (msg.m_iCallback == 703 && msg.m_pubParam &&
            msg.m_cubParam >= static_cast<int32_t>(sizeof(Host_SteamAPICallCompleted_t))) {
            // SteamAPICallCompleted_t -> dispatch to matching CCallResult(s)
            Host_SteamAPICallCompleted_t comp{};
            std::memcpy(&comp, msg.m_pubParam, sizeof(comp));

            std::vector<uint32_t> targets = take_call_result_targets(comp.m_hAsyncCall);

            if (!targets.empty()) {
                std::vector<uint8_t> buf(std::max<uint32_t>(comp.m_cubParam, 4u), 0);
                bool failed = false;
                g_steam.get_api_call_result(g_steam.pipe, comp.m_hAsyncCall, buf.data(),
                                            static_cast<int>(comp.m_cubParam), comp.m_iCallback, &failed);
                uint32_t pva = marshal_callback_to_win32(ctx, comp.m_iCallback, buf.data(), comp.m_cubParam);
                for (uint32_t cb : targets) {
                    invoke_guest_call_result(ctx, cb, pva, failed, comp.m_hAsyncCall);
                }
            }
        } else {
            // Broadcast callback -> dispatch to all registered CCallbacks with matching m_iCallback
            std::vector<uint32_t> targets;
            {
                std::lock_guard<std::mutex> lk(g_cb_mtx);
                for (const auto& c : g_callbacks) {
                    if (c.id == msg.m_iCallback) targets.push_back(c.cb_va);
                }
            }
            if (!targets.empty()) {
                if (msg.m_iCallback == 1101 || msg.m_iCallback == 1102 || msg.m_iCallback == 1103 || msg.m_iCallback == 331) {
                    std::fprintf(stderr, "[scarborough steam] Dispatching native callback id=%d (cub=%d) to %zu handler(s)\n",
                                 msg.m_iCallback, msg.m_cubParam, targets.size());
                }
                uint32_t pva = marshal_callback_to_win32(ctx, msg.m_iCallback, msg.m_pubParam,
                                                         static_cast<uint32_t>(std::max(0, msg.m_cubParam)));
                for (uint32_t cb : targets) invoke_guest_callback(ctx, cb, pva);
            }
        }
        g_steam.free_last_callback(g_steam.pipe);
    }
    ret_cdecl(ctx, 0);
}

void steam_CreateInterface(CpuCtx* ctx) {
    init_steam_objects();
    const char* ver = arg_cstr(ctx, 0);
    std::fprintf(stderr, "[scarborough steam] SteamInternal_CreateInterface('%s')\n", ver ? ver : "");
    ret_cdecl(ctx, g_steam_client_obj);
}

} // namespace

void register_steam_shims() {
    register_dll_export("steam_api.dll", "SteamAPI_Init", &steam_Init);
    register_dll_export("steam_api.dll", "SteamAPI_Shutdown", &steam_Shutdown);
    register_dll_export("steam_api.dll", "SteamAPI_RestartAppIfNecessary", &steam_RestartAppIfNecessary);
    register_dll_export("steam_api.dll", "SteamAPI_RunCallbacks", &steam_RunCallbacks);
    register_dll_export("steam_api.dll", "SteamAPI_GetHSteamPipe", &steam_GetHSteamPipe);
    register_dll_export("steam_api.dll", "SteamAPI_GetHSteamUser", &steam_GetHSteamUser);
    register_dll_export("steam_api.dll", "SteamAPI_RegisterCallback", &steam_RegisterCallback);
    register_dll_export("steam_api.dll", "SteamAPI_UnregisterCallback", &steam_UnregisterCallback);
    register_dll_export("steam_api.dll", "SteamAPI_RegisterCallResult", &steam_RegisterCallResult);
    register_dll_export("steam_api.dll", "SteamAPI_UnregisterCallResult", &steam_UnregisterCallResult);
    register_dll_export("steam_api.dll", "SteamInternal_CreateInterface", &steam_CreateInterface);
}

} // namespace scarborough

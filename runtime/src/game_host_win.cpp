// Windows release: loads build/game.dll from beside this program and binds it (scarborough/game_dll.h). Built into
// scarborough.exe instead of the lifted code when SCARBOROUGH_GAME_DLL is on (CMakeLists.txt).
#include "scarborough/game_dll.h"

#include <windows.h>
#include <cstdio>
#include <string>

namespace scarborough {

static GameExports g_game;

bool load_game_dll() {
    wchar_t exe[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(sizeof(exe) / sizeof(exe[0])));
    if (n == 0 || n >= sizeof(exe) / sizeof(exe[0])) {
        std::fprintf(stderr, "[scarborough] Failed to load game.dll: cannot find this program's folder\n");
        return false;
    }
    std::wstring path(exe, n);
    path.resize(path.find_last_of(L"\\/") + 1);
    path += L"game.dll";

    HMODULE dll = LoadLibraryW(path.c_str());
    if (!dll) {
        std::fprintf(stderr, "[scarborough] Failed to load %ls (error %lu): build the game in the launcher first\n",
                     path.c_str(), GetLastError());
        return false;
    }
    auto bind = reinterpret_cast<ScarboroughGameBind>(reinterpret_cast<void*>(GetProcAddress(dll, SCARBOROUGH_GAME_BIND)));
    if (!bind) {
        std::fprintf(stderr, "[scarborough] Failed to load %ls: it has no %s, rebuild the game in the launcher\n",
                     path.c_str(), SCARBOROUGH_GAME_BIND);
        return false;
    }
    const GameHost host{ &dispatch_call, &dispatch_tail, &register_guest_function };
    bind(&host, &g_game);
    std::fprintf(stderr, "[scarborough] Loaded %ls\n", path.c_str());
    return true;
}

void register_all_guest_functions() { g_game.register_all_guest_functions(); }
const IatSlotInfo* get_iat_slots(size_t* out_count) { return g_game.get_iat_slots(out_count); }

} // namespace scarborough

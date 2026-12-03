#pragma once

#include <string>
#include "scarborough/cpu.h"
#include "scarborough/dispatch.h"

namespace scarborough {

struct RuntimeConfig {
    std::string game_dir = "/home/kalvarez/.local/share/Steam/steamapps/common/Bayonetta";
    std::string exe_path;
    int width  = 1280;
    int height = 720;
    bool trace_api = false;
    bool headless  = false;
};

const RuntimeConfig& get_config();
RuntimeConfig& get_config_mut();

// Global subsystem registration (binds all 453 IAT slots to native Linux shims)
void register_iat_shims();
void register_kernel32_shims();
void register_user32_shims();
void register_gdi_imm_shell_shims();
void register_crt_msvcr100_shims();
void register_crt_msvcp100_shims();
void register_steam_shims();
void register_input_shims();
void register_d3d9_shims();
void register_d3dx9_shims();
void register_xaudio2_shims();

// Dynamic symbol registry (used by IAT binding + GetProcAddress)
void register_dll_export(const char* dll_lower, const char* name, HostFunc fn);
void register_dll_ordinal(const char* dll_lower, uint16_t ordinal, HostFunc fn);
void register_dll_data(const char* dll_lower, const char* name, uint32_t guest_va);
HostFunc lookup_dll_export(const char* dll, const char* name);
HostFunc lookup_dll_ordinal(const char* dll, uint16_t ordinal);
uint32_t lookup_dll_data(const char* dll, const char* name);

// Install SIGSEGV/SIGILL diagnostic signal handler
void install_crash_handler();

// Thread-local current CpuCtx (for crash diagnostics & Win32 callbacks)
CpuCtx* get_current_ctx();
void set_current_ctx(CpuCtx* ctx);

// Guest path translation (Windows backslashes, case-insensitive lookup in game_dir)
std::string translate_guest_path(const std::string& win_path);

struct GuestThreadExit {
    uint32_t exit_code = 0;
};

} // namespace scarborough

#include "scarborough/mods.h"
#include "scarborough/dispatch.h"
#include "scarborough/memory.h"
#include "scarborough/runtime.h"

#include <SDL3/SDL.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace scarborough {

namespace {

// ============================================================================
// Bayonetta 1 PC Verified Guest Memory Addresses
// ============================================================================
constexpr uint32_t VA_OPTIONS_STATE_TABLE = 0x00f3e88cu; // [0]=init, [1]=0x00b3dff0 (main options select)
constexpr uint32_t VA_OPTIONS_SELECT_FN   = 0x00b3dff0u;
constexpr uint32_t VA_PLAY_SFX_FN         = 0x005160f0u; // cdecl(const char* bank, uint32_t id)
constexpr uint32_t VA_SFX_BANK_SYS        = 0x00d9d71cu; // "sys"
constexpr uint32_t VA_CAM_GET_ACTIVE_FN   = 0x00aaa2c0u; // thiscall(0x5b29050) -> cCamera*
constexpr uint32_t VA_CAM_REBUILD_PROJ_FN = 0x00aab900u; // thiscall(cCamera*)
constexpr uint32_t VA_CAM_MANAGER         = 0x05b29050u;

constexpr uint32_t VA_SHADOW_DESIRED_RES  = 0x05abbe6cu;
constexpr uint32_t VA_SHADOW_CURRENT_RES  = 0x05abbe70u;
constexpr uint32_t VA_OPT_SSAO            = 0x00fde184u;
constexpr uint32_t VA_ASPECT_16_9         = 0x00e23cecu; // float 16/9
constexpr uint32_t VA_ASPECT_9_16         = 0x00e52c80u; // float 9/16

constexpr uint32_t VA_GAME_SPEED          = 0x00ef6588u; // float 1.0f
constexpr uint32_t VA_PLAYER_PTR          = 0x00ef5a60u; // cPl0000*
constexpr uint32_t VA_CAMERA_SPEED        = 0x05a97fc0u; // float (cGameData + 0xf0)
constexpr uint32_t VA_DIFFICULTY          = 0x05a985a0u; // int32 (VA_GAMEDATA + 0x6d0)
constexpr uint32_t VA_WT_TIMER_A          = 0x05aa749cu; // uint32
constexpr uint32_t VA_WT_TIMER_B          = 0x05aa74a0u; // uint32
constexpr uint32_t VA_MAGIC_GAUGE         = 0x05aa74acu; // float (VA_GAMEDATA + 0xf5dc)
constexpr uint32_t VA_MAX_MAGIC_ORBS      = 0x05aa74b0u; // uint32 (VA_GAMEDATA + 0xf5e0)
constexpr uint32_t VA_HALOS               = 0x05aa74b4u; // int32 (VA_GAMEDATA + 0xf5e4)
constexpr uint32_t VA_HALOS_TOTAL         = 0x05aa74b8u; // int32 (VA_GAMEDATA + 0xf5e8)
constexpr uint32_t VA_ACC_SLOT_3          = 0x05aa74c4u; // int32 (3rd accessory slot)
constexpr uint32_t VA_COMBO_TIMER         = 0x050a3edcu; // float (400.0f -> 0.0f combo decay timer)
constexpr uint32_t VA_TAKE_DAMAGE_FN      = 0x00457240u; // Behavior::TakeDamage(int32 dmg, int32 nonlethal, int32 unk)

constexpr uint32_t VA_FLAG_GRAPHIC        = 0x051ade54u; // PlatinumGames GRAPHIC flags (bit 0x4 = GRAPHIC_NO_DISP_HUD)
constexpr uint32_t FLAG_GRAPHIC_NO_HUD    = 0x00000004u;

constexpr uint32_t SFX_CONFIRM = 0x1eu;
constexpr uint32_t SFX_CURSOR  = 0x1fu;
constexpr uint32_t SFX_CANCEL  = 0x20u;

// Valid guest heap pointer check
inline bool is_valid_guest_ptr(uint32_t va) {
    return va >= 0x00400000u && va < 0x7F000000u && (va & 3u) == 0;
}

// ============================================================================
// State & Settings
// ============================================================================

ScarboroughSettings g_settings{};
std::atomic<bool>   g_menu_open{ false };
std::atomic<bool>   g_dof_dirty{ false };
std::atomic<bool>   g_vsync_dirty{ false };

uint64_t g_frame_counter       = 0;
uint64_t g_options_seen_frame  = 0;
uint32_t g_pending_sfx         = 0;

int      g_active_tab          = 0; // 0=Graphics & Fixes, 1=Combat & Cheats, 2=Player & Tools
int      g_cursor[3]           = { 0, 0, 0 };
int      g_scroll[3]           = { 0, 0, 0 };

std::string g_toast_text;
int         g_toast_frames     = 0;

int32_t     g_tracked_max_hp   = 0;
uint32_t    g_prev_player_ptr  = 0;
bool        g_trigger_wt_req   = false;
bool        g_refill_req       = false;
int32_t     g_add_halos_req    = 0;
bool        g_max_halos_req    = false;
bool        g_hud_flag_forced  = false;
GuestFunc   g_orig_take_damage = nullptr;

constexpr float kGameSpeeds[] = { 0.25f, 0.50f, 0.75f, 1.00f, 1.10f, 1.20f, 1.25f, 1.50f, 2.00f };
constexpr const char* kGameSpeedLabels[] = {
    "0.25x", "0.50x", "0.75x", "1.00x (Normal)", "1.10x", "1.20x", "1.25x", "1.50x", "2.00x"
};
constexpr int kNumGameSpeeds = static_cast<int>(sizeof(kGameSpeeds) / sizeof(kGameSpeeds[0]));

struct AccessoryChoice {
    int32_t     id;
    const char* name;
};
constexpr AccessoryChoice kAccessories[] = {
    { -1, "None" },
    { 0,  "Gaze of Despair" },
    { 1,  "Moon of Mahaa-Kalaa" },
    { 2,  "Eternal Testimony" },
    { 3,  "Pulley's Butterfly" },
    { 4,  "Selene's Light" },
    { 5,  "Star of Dineta" },
    { 6,  "Evil Harvest Rosary" },
    { 7,  "Infernal Communicator" },
    { 8,  "Bracelet of Time" },
    { 9,  "Climax Brace" },
    { 10, "Immortal Marionette" },
};
constexpr int kNumAccessories = static_cast<int>(sizeof(kAccessories) / sizeof(kAccessories[0]));

// ============================================================================
// INI Persistence (~/.config/scarborough/settings.ini)
// ============================================================================

std::string get_settings_path() {
    return (platform_config_dir() / "settings.ini").string();
}

void save_settings() {
    std::ofstream f(get_settings_path());
    if (!f) return;
    f << "# Scarborough In-Game Settings\n";
    f << "dof_mode="        << static_cast<int>(g_settings.dof_mode) << "\n";
    f << "shadow_res="      << static_cast<int>(g_settings.shadow_res) << "\n";
    f << "shadow_blur="     << static_cast<int>(g_settings.shadow_blur) << "\n";
    f << "aspect_mode="     << static_cast<int>(g_settings.aspect_mode) << "\n";
    f << "fov_deg="         << g_settings.fov_deg << "\n";
    f << "vsync_mode="      << static_cast<int>(g_settings.vsync_mode) << "\n";
    f << "ssao_enabled="    << (g_settings.ssao_enabled ? 1 : 0) << "\n";
    f << "hide_hud="        << (g_settings.hide_hud ? 1 : 0) << "\n";
    f << "god_mode="        << (g_settings.god_mode ? 1 : 0) << "\n";
    f << "inf_magic="       << (g_settings.inf_magic ? 1 : 0) << "\n";
    f << "inf_witch_time="  << (g_settings.inf_witch_time ? 1 : 0) << "\n";
    f << "inf_jumps="       << (g_settings.inf_jumps ? 1 : 0) << "\n";
    f << "one_hit_kill="    << (g_settings.one_hit_kill ? 1 : 0) << "\n";
    f << "enemies_no_die="  << (g_settings.enemies_no_die ? 1 : 0) << "\n";
    f << "deal_no_damage="  << (g_settings.deal_no_damage ? 1 : 0) << "\n";
    f << "no_combo_drop="   << (g_settings.no_combo_drop ? 1 : 0) << "\n";
    f << "one_hp_mode="     << (g_settings.one_hp_mode ? 1 : 0) << "\n";
    f << "game_speed_idx="  << g_settings.game_speed_idx << "\n";
    f << "difficulty_ovr="  << g_settings.difficulty_ovr << "\n";
    f << "third_accessory=" << g_settings.third_accessory << "\n";
    f << "camera_speed="    << g_settings.camera_speed << "\n";
}

void load_settings() {
    std::ifstream f(get_settings_path());
    if (!f) return;
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        int v = std::atoi(line.substr(eq + 1).c_str());
        if (k == "dof_mode")        g_settings.dof_mode = static_cast<DofScaleMode>(std::clamp(v, 0, 5));
        else if (k == "shadow_res") g_settings.shadow_res = static_cast<ShadowResMode>(std::clamp(v, 0, 4));
        else if (k == "shadow_blur") g_settings.shadow_blur = static_cast<ShadowBlurMode>(std::clamp(v, 0, 1));
        else if (k == "aspect_mode") g_settings.aspect_mode = static_cast<AspectMode>(std::clamp(v, 0, 1));
        else if (k == "fov_deg")    g_settings.fov_deg = (v == 0) ? 0 : std::clamp(v, 45, 90);
        else if (k == "vsync_mode") g_settings.vsync_mode = static_cast<VSyncMode>(std::clamp(v, 0, 2));
        else if (k == "ssao_enabled") g_settings.ssao_enabled = (v != 0);
        else if (k == "hide_hud")   g_settings.hide_hud = (v != 0);
        else if (k == "god_mode")   g_settings.god_mode = (v != 0);
        else if (k == "inf_magic")  g_settings.inf_magic = (v != 0);
        else if (k == "inf_witch_time") g_settings.inf_witch_time = (v != 0);
        else if (k == "inf_jumps")  g_settings.inf_jumps = (v != 0);
        else if (k == "one_hit_kill") g_settings.one_hit_kill = (v != 0);
        else if (k == "enemies_no_die") g_settings.enemies_no_die = (v != 0);
        else if (k == "deal_no_damage") g_settings.deal_no_damage = (v != 0);
        else if (k == "no_combo_drop") g_settings.no_combo_drop = (v != 0);
        else if (k == "one_hp_mode") g_settings.one_hp_mode = (v != 0);
        else if (k == "game_speed_idx") g_settings.game_speed_idx = std::clamp(v, 0, kNumGameSpeeds - 1);
        else if (k == "difficulty_ovr") g_settings.difficulty_ovr = std::clamp(v, -1, 4);
        else if (k == "third_accessory") g_settings.third_accessory = std::clamp(v, -1, 10);
        else if (k == "camera_speed") g_settings.camera_speed = std::clamp(v, 0, 3);
    }
}

void show_toast(const std::string& msg) {
    g_toast_text = msg;
    g_toast_frames = 140;
}

// ============================================================================
// High-DPI Native Serif Font Atlas (FreeType2, Bayonetta Gothic Serif Style)
// ============================================================================

struct GlyphMetric {
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
    float w = 0, h = 0;
    float bx = 0, by = 0;
    float adv = 0;
    bool  valid = false;
};

constexpr uint32_t kAtlasW = 1024;
constexpr uint32_t kAtlasH = 512;
constexpr int      kFontPx = 44; // Crisp at 4K and super-sampled at 1080p

std::vector<uint8_t> g_atlas_pixels;
GlyphMetric          g_glyphs[128] = {};
float                g_font_ascent = 34.0f;
bool                 g_font_built  = false;

void build_font_atlas() {
    if (g_font_built) return;
    g_font_built = true;
    g_atlas_pixels.assign(kAtlasW * kAtlasH, 0u);

    FT_Library ft = nullptr;
    if (FT_Init_FreeType(&ft) != 0) {
        std::fprintf(stderr, "[scarborough mods] FT_Init_FreeType failed\n");
        return;
    }

    const char* candidates[] = {
#ifdef _WIN32
        "C:\\Windows\\Fonts\\georgiab.ttf",
        "C:\\Windows\\Fonts\\timesbd.ttf",
        "C:\\Windows\\Fonts\\palab.ttf",
        "C:\\Windows\\Fonts\\cambriab.ttf",
        "C:\\Windows\\Fonts\\georgia.ttf",
        "C:\\Windows\\Fonts\\arialbd.ttf",
#else
        "/usr/share/fonts/liberation/LiberationSerif-Bold.ttf",
        "/usr/share/fonts/liberation/LiberationSerif-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSerif-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSerif-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSerif-Bold.ttf",
        "/usr/share/fonts/noto/NotoSerif-Bold.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
#endif
    };

    FT_Face face = nullptr;
    for (const char* path : candidates) {
        if (FT_New_Face(ft, path, 0, &face) == 0) {
            std::fprintf(stderr, "[scarborough mods] Loaded native UI serif font: %s (%dpx)\n", path, kFontPx);
            break;
        }
    }
    if (!face) {
        std::fprintf(stderr, "[scarborough mods] Warning: no serif TTF found; UI text will be blank\n");
        FT_Done_FreeType(ft);
        return;
    }

    FT_Set_Pixel_Sizes(face, 0, kFontPx);
    g_font_ascent = static_cast<float>(face->size->metrics.ascender >> 6);

    uint32_t pen_x = 4;
    uint32_t pen_y = 4;
    uint32_t row_h = 0;

    for (int ch = 32; ch < 127; ++ch) {
        if (FT_Load_Char(face, static_cast<FT_ULong>(ch), FT_LOAD_RENDER) != 0) continue;
        FT_GlyphSlot g = face->glyph;
        uint32_t bw = g->bitmap.width;
        uint32_t bh = g->bitmap.rows;

        if (pen_x + bw + 4 >= kAtlasW) {
            pen_x = 4;
            pen_y += row_h + 4;
            row_h = 0;
        }
        if (pen_y + bh + 4 >= kAtlasH) break;

        for (uint32_t y = 0; y < bh; ++y) {
            const uint8_t* src = g->bitmap.buffer + y * g->bitmap.pitch;
            uint8_t* dst = g_atlas_pixels.data() + (pen_y + y) * kAtlasW + pen_x;
            std::memcpy(dst, src, bw);
        }

        GlyphMetric& m = g_glyphs[ch];
        m.u0    = static_cast<float>(pen_x) / static_cast<float>(kAtlasW);
        m.v0    = static_cast<float>(pen_y) / static_cast<float>(kAtlasH);
        m.u1    = static_cast<float>(pen_x + bw) / static_cast<float>(kAtlasW);
        m.v1    = static_cast<float>(pen_y + bh) / static_cast<float>(kAtlasH);
        m.w     = static_cast<float>(bw);
        m.h     = static_cast<float>(bh);
        m.bx    = static_cast<float>(g->bitmap_left);
        m.by    = static_cast<float>(g->bitmap_top);
        m.adv   = static_cast<float>(g->advance.x >> 6);
        m.valid = true;

        pen_x += bw + 4;
        if (bh > row_h) row_h = bh;
    }

    FT_Done_Face(face);
    FT_Done_FreeType(ft);
}

// ============================================================================
// Native Bayonetta Options Menu Hook & Native SFX Playback
// ============================================================================

void play_native_sfx(CpuCtx* ctx, uint32_t sfx_id) {
    if (!ctx || !ctx->mem || !sfx_id) return;
    // Save guest registers around cdecl call to sub_005160f0("sys", sfx_id)
    uint32_t saved_eax = ctx->eax, saved_ecx = ctx->ecx, saved_edx = ctx->edx;
    uint32_t saved_esp = ctx->esp;
    push32(ctx, sfx_id);
    push32(ctx, VA_SFX_BANK_SYS);
    push32(ctx, GUEST_SENTINEL_RET);
    dispatch_call(ctx, VA_PLAY_SFX_FN);
    ctx->esp = saved_esp;
    ctx->eax = saved_eax;
    ctx->ecx = saved_ecx;
    ctx->edx = saved_edx;
}

void hook_options_menu_select(CpuCtx* ctx) {
    // Runs inside Bayonetta's native Options Menu active selection state (0x00b3dff0)
    g_options_seen_frame = g_frame_counter;
    if (g_menu_open.load(std::memory_order_relaxed)) {
        // Freeze the underlying Options menu while our native Scarborough submenu is open
        ctx->esp += 4u;
        return;
    }
    dispatch_tail(ctx, VA_OPTIONS_SELECT_FN);
}

void hook_take_damage(CpuCtx* __restrict ctx) {
    // Behavior::TakeDamage(int32_t damage, int32_t nonlethal, int32_t unk) at 0x00457240
    // Virtual method shared across Bayonetta + 909 enemy/behavior classes!
    if (ctx && ctx->mem) {
        uint32_t self_ptr = ctx->ecx;
        uint32_t pl_ptr   = rd32(ctx->mem, VA_PLAYER_PTR);
        int32_t  dmg      = static_cast<int32_t>(rd32(ctx->mem, ctx->esp + 4u));
        if (pl_ptr != 0 && self_ptr == pl_ptr) {
            if (g_settings.god_mode && dmg > 0) {
                wr32(ctx->mem, ctx->esp + 4u, 0u);
            }
        } else {
            if (g_settings.deal_no_damage && dmg > 0) {
                wr32(ctx->mem, ctx->esp + 4u, 0u);
            } else if (g_settings.one_hit_kill && dmg > 0) {
                wr32(ctx->mem, ctx->esp + 4u, 999999u);
                wr32(ctx->mem, ctx->esp + 8u, 0u);
            }
            if (g_settings.enemies_no_die) {
                // Set Bayonetta's native nonlethal parameter so enemy HP clamps to 1
                wr32(ctx->mem, ctx->esp + 8u, 1u);
            }
        }
    }
    if (g_orig_take_damage) {
        g_orig_take_damage(ctx);
    } else {
        ctx->esp += 16u;
    }
}

// ============================================================================
// Submenu Item Definitions (3 Native Tabs)
// ============================================================================

struct MenuItemDef {
    const char* label;
    const char* desc;
    std::string (*get_value)();
    void        (*adjust)(int delta); // delta = -1, +1, or 0 for Enter/A press
    bool        is_action = false;
};

static std::string yes_no(bool b) { return b ? "On" : "Off"; }

static const MenuItemDef kTab0Items[] = {
    {
        "Depth of Field Resolution",
        "Fixes the 720p hardcoded DoF/Bloom pyramid (320x176) by scaling render targets to match display resolution.",
        []() -> std::string {
            switch (g_settings.dof_mode) {
                case DofScaleMode::Auto:     return "Auto (Native)";
                case DofScaleMode::Original: return "1x (720p Original)";
                case DofScaleMode::Scale2x:  return "2x (1440p)";
                case DofScaleMode::Scale3x:  return "3x (4K)";
                case DofScaleMode::Scale4x:  return "4x (Ultra)";
                case DofScaleMode::Off:      return "Off";
            }
            return "Auto";
        },
        [](int d) {
            int cur = static_cast<int>(g_settings.dof_mode);
            cur = (cur + (d == 0 ? 1 : d) + 6) % 6;
            g_settings.dof_mode = static_cast<DofScaleMode>(cur);
            g_dof_dirty.store(true, std::memory_order_relaxed);
            save_settings();
        },
        false
    },
    {
        "Shadow Map Resolution",
        "Controls the primary directional shadow map size. Higher values eliminate jagged shadows at 1440p and 4K.",
        []() -> std::string {
            switch (g_settings.shadow_res) {
                case ShadowResMode::Auto:  return "Auto (4096)";
                case ShadowResMode::R1024: return "1024 (Low)";
                case ShadowResMode::R2048: return "2048 (High)";
                case ShadowResMode::R4096: return "4096 (Ultra)";
                case ShadowResMode::R8192: return "8192 (Extreme)";
            }
            return "Auto";
        },
        [](int d) {
            int cur = static_cast<int>(g_settings.shadow_res);
            cur = (cur + (d == 0 ? 1 : d) + 5) % 5;
            g_settings.shadow_res = static_cast<ShadowResMode>(cur);
            save_settings();
        },
        false
    },
    {
        "Shadow Filter Sharpness",
        "Scales Bayonetta's shadow filter buffers so high-resolution shadows remain crisp instead of over-blurred.",
        []() -> std::string {
            return (g_settings.shadow_blur == ShadowBlurMode::Sharp) ? "Sharp (High-Res)" : "Standard (Original)";
        },
        [](int d) {
            (void)d;
            g_settings.shadow_blur = (g_settings.shadow_blur == ShadowBlurMode::Sharp)
                                         ? ShadowBlurMode::Standard : ShadowBlurMode::Sharp;
            g_dof_dirty.store(true, std::memory_order_relaxed);
            save_settings();
        },
        false
    },
    {
        "Aspect Ratio / Ultrawide",
        "Automatically adapts projection and viewport to your native display aspect ratio (16:10, 21:9, 32:9).",
        []() -> std::string {
            return (g_settings.aspect_mode == AspectMode::AutoNative) ? "Auto (Native Hor+)" : "16:9 Standard";
        },
        [](int d) {
            (void)d;
            g_settings.aspect_mode = (g_settings.aspect_mode == AspectMode::AutoNative)
                                         ? AspectMode::Standard16_9 : AspectMode::AutoNative;
            save_settings();
        },
        false
    },
    {
        "Camera Field of View (FOV)",
        "Overrides the vertical camera FOV live in gameplay. Set to Default for original Bayonetta framing.",
        []() -> std::string {
            if (g_settings.fov_deg == 0) return "Default";
            return std::to_string(g_settings.fov_deg) + " deg";
        },
        [](int d) {
            static constexpr int kFovs[] = { 0, 45, 50, 55, 60, 65, 70, 75, 80, 85, 90 };
            constexpr int n = static_cast<int>(sizeof(kFovs) / sizeof(kFovs[0]));
            int idx = 0;
            for (int i = 0; i < n; ++i) if (kFovs[i] == g_settings.fov_deg) { idx = i; break; }
            idx = (idx + (d == 0 ? 1 : d) + n) % n;
            g_settings.fov_deg = kFovs[idx];
            save_settings();
        },
        false
    },
    {
        "Vulkan Present / V-Sync",
        "Mailbox gives tear-free lowest latency. FIFO enforces classic V-Sync. Immediate disables presentation sync.",
        []() -> std::string {
            switch (g_settings.vsync_mode) {
                case VSyncMode::Mailbox:   return "Mailbox (Low Latency)";
                case VSyncMode::Fifo:      return "FIFO (V-Sync)";
                case VSyncMode::Immediate: return "Immediate (Off)";
            }
            return "Mailbox";
        },
        [](int d) {
            int cur = static_cast<int>(g_settings.vsync_mode);
            cur = (cur + (d == 0 ? 1 : d) + 3) % 3;
            g_settings.vsync_mode = static_cast<VSyncMode>(cur);
            g_vsync_dirty.store(true, std::memory_order_relaxed);
            save_settings();
        },
        false
    },
    {
        "Ambient Occlusion (SSAO)",
        "Toggles screen-space ambient occlusion shading in real time.",
        []() -> std::string { return yes_no(g_settings.ssao_enabled); },
        [](int) { g_settings.ssao_enabled = !g_settings.ssao_enabled; save_settings(); },
        false
    },
    {
        "Hide Gameplay HUD",
        "Hides the in-game health bar, magic gauge, and combo HUD for clean screenshots or immersive play.",
        []() -> std::string { return yes_no(g_settings.hide_hud); },
        [](int) { g_settings.hide_hud = !g_settings.hide_hud; save_settings(); },
        false
    },
};

static const MenuItemDef kTab1Items[] = {
    {
        "God Mode (Invincibility)",
        "Keeps Bayonetta's health permanently full so you cannot die during combat or practice.",
        []() -> std::string { return yes_no(g_settings.god_mode); },
        [](int) {
            g_settings.god_mode = !g_settings.god_mode;
            if (g_settings.god_mode) g_settings.one_hp_mode = false;
            save_settings();
        },
        false
    },
    {
        "Infinite Magic",
        "Continuously refills the Umbran Magic gauge to maximum orbs for unlimited Torture Attacks & Climax.",
        []() -> std::string { return yes_no(g_settings.inf_magic); },
        [](int) { g_settings.inf_magic = !g_settings.inf_magic; save_settings(); },
        false
    },
    {
        "Infinite Witch Time",
        "Extends active Witch Time indefinitely once triggered.",
        []() -> std::string { return yes_no(g_settings.inf_witch_time); },
        [](int) { g_settings.inf_witch_time = !g_settings.inf_witch_time; save_settings(); },
        false
    },
    {
        "Infinite Jumps",
        "Resets Bayonetta's mid-air jump limit so you can jump endlessly in the air.",
        []() -> std::string { return yes_no(g_settings.inf_jumps); },
        [](int) { g_settings.inf_jumps = !g_settings.inf_jumps; save_settings(); },
        false
    },
    {
        "Game Speed (Turbo / Slow-Mo)",
        "Adjusts the native engine simulation speed (Turbo Mode at 1.20x-1.50x, or Slow-Mo for combo study).",
        []() -> std::string { return kGameSpeedLabels[std::clamp(g_settings.game_speed_idx, 0, kNumGameSpeeds - 1)]; },
        [](int d) {
            int cur = g_settings.game_speed_idx;
            cur = std::clamp(cur + (d == 0 ? 1 : d), 0, kNumGameSpeeds - 1);
            g_settings.game_speed_idx = cur;
            save_settings();
        },
        false
    },
    {
        "No Combo Drop",
        "Prevents the combo timer from decaying between hits while practicing strings.",
        []() -> std::string { return yes_no(g_settings.no_combo_drop); },
        [](int) { g_settings.no_combo_drop = !g_settings.no_combo_drop; save_settings(); },
        false
    },
    {
        "1 HP Challenge (No-Hit Mode)",
        "Locks Bayonetta's HP to 1 for pure no-hit challenge runs.",
        []() -> std::string { return yes_no(g_settings.one_hp_mode); },
        [](int) {
            g_settings.one_hp_mode = !g_settings.one_hp_mode;
            if (g_settings.one_hp_mode) g_settings.god_mode = false;
            save_settings();
        },
        false
    },
    {
        "One-Hit Kill",
        "Sets enemy resistance/health down on hit so enemies are defeated in a single blow.",
        []() -> std::string { return yes_no(g_settings.one_hit_kill); },
        [](int) {
            g_settings.one_hit_kill = !g_settings.one_hit_kill;
            if (g_settings.one_hit_kill) { g_settings.enemies_no_die = false; g_settings.deal_no_damage = false; }
            save_settings();
        },
        false
    },
    {
        "Enemies Don't Die (Training)",
        "Keeps enemies alive at 1 HP in combat for endless combo training (BayoHook practice mode).",
        []() -> std::string { return yes_no(g_settings.enemies_no_die); },
        [](int) {
            g_settings.enemies_no_die = !g_settings.enemies_no_die;
            if (g_settings.enemies_no_die) g_settings.one_hit_kill = false;
            save_settings();
        },
        false
    },
    {
        "Deal No Damage (Practice)",
        "Attacks register hits, launch, and build combo without reducing enemy HP.",
        []() -> std::string { return yes_no(g_settings.deal_no_damage); },
        [](int) {
            g_settings.deal_no_damage = !g_settings.deal_no_damage;
            if (g_settings.deal_no_damage) g_settings.one_hit_kill = false;
            save_settings();
        },
        false
    },
    {
        "Trigger Witch Time Now",
        "Immediately activates Witch Time for testing or combo setups.",
        []() -> std::string { return "ACTIVATE"; },
        [](int d) {
            if (d == 0) {
                g_trigger_wt_req = true;
                show_toast("WITCH TIME ACTIVATED");
            }
        },
        true
    },
};

static const MenuItemDef kTab2Items[] = {
    {
        "3rd Accessory Slot",
        "Equips a third accessory simultaneously in Bayonetta's hidden 3rd accessory slot (BayoHook classic).",
        []() -> std::string {
            for (int i = 0; i < kNumAccessories; ++i)
                if (kAccessories[i].id == g_settings.third_accessory) return kAccessories[i].name;
            return "None";
        },
        [](int d) {
            int idx = 0;
            for (int i = 0; i < kNumAccessories; ++i)
                if (kAccessories[i].id == g_settings.third_accessory) { idx = i; break; }
            idx = (idx + (d == 0 ? 1 : d) + kNumAccessories) % kNumAccessories;
            g_settings.third_accessory = kAccessories[idx].id;
            save_settings();
        },
        false
    },
    {
        "Difficulty Override",
        "Changes the active difficulty live without returning to chapter select.",
        []() -> std::string {
            switch (g_settings.difficulty_ovr) {
                case -1: return "Game Default";
                case 0:  return "Very Easy";
                case 1:  return "Easy";
                case 2:  return "Normal";
                case 3:  return "Hard";
                case 4:  return "Non-Stop Infinite Climax";
            }
            return "Game Default";
        },
        [](int d) {
            int cur = g_settings.difficulty_ovr + 1; // 0..5
            cur = (cur + (d == 0 ? 1 : d) + 6) % 6;
            g_settings.difficulty_ovr = cur - 1;
            save_settings();
        },
        false
    },
    {
        "Camera Rotation Speed",
        "Adjusts right-stick / mouse camera turn responsiveness in gameplay.",
        []() -> std::string {
            static constexpr const char* kCamSpds[] = { "Slow", "Normal", "Fast", "Very Fast" };
            return kCamSpds[std::clamp(g_settings.camera_speed, 0, 3)];
        },
        [](int d) {
            g_settings.camera_speed = (g_settings.camera_speed + (d == 0 ? 1 : d) + 4) % 4;
            save_settings();
        },
        false
    },
    {
        "Refill HP & Magic Now",
        "Immediately restores Bayonetta's health and Umbran Magic gauge to maximum.",
        []() -> std::string { return "REFILL"; },
        [](int d) {
            if (d == 0) {
                g_refill_req = true;
                show_toast("HP & MAGIC RESTORED");
            }
        },
        true
    },
    {
        "Add +100,000 Halos",
        "Grants 100,000 Halos for Rodin's Gates of Hell shop.",
        []() -> std::string { return "+100,000"; },
        [](int d) {
            if (d == 0) {
                g_add_halos_req += 100000;
                show_toast("+100,000 HALOS GRANTED");
            }
        },
        true
    },
    {
        "Max Halos (99,999,999)",
        "Sets Halos to the maximum cap of 99,999,999.",
        []() -> std::string { return "SET MAX"; },
        [](int d) {
            if (d == 0) {
                g_max_halos_req = true;
                show_toast("HALOS SET TO 99,999,999");
            }
        },
        true
    },
    {
        "Reset All Settings to Defaults",
        "Restores all Scarborough graphics fixes and BayoHook toggles to recommended defaults.",
        []() -> std::string { return "RESET"; },
        [](int d) {
            if (d == 0) {
                g_settings = ScarboroughSettings{};
                g_dof_dirty.store(true, std::memory_order_relaxed);
                g_vsync_dirty.store(true, std::memory_order_relaxed);
                save_settings();
                show_toast("SETTINGS RESET TO DEFAULTS");
            }
        },
        true
    },
};

struct TabDef {
    const char*        title;
    const MenuItemDef* items;
    int                count;
};

static const TabDef kTabs[3] = {
    { "GRAPHICS & FIXES", kTab0Items, static_cast<int>(sizeof(kTab0Items) / sizeof(kTab0Items[0])) },
    { "COMBAT & CHEATS",  kTab1Items, static_cast<int>(sizeof(kTab1Items) / sizeof(kTab1Items[0])) },
    { "PLAYER & TOOLS",   kTab2Items, static_cast<int>(sizeof(kTab2Items) / sizeof(kTab2Items[0])) },
};

constexpr int kVisibleRows = 8;

// ============================================================================
// Input Polling for Native Submenu (Keyboard + SDL3 Gamepad, edge-triggered)
// ============================================================================

struct NavState {
    bool prev_toggle = false;
    bool prev_up     = false;
    bool prev_down   = false;
    bool prev_left   = false;
    bool prev_right  = false;
    bool prev_ok     = false;
    bool prev_back   = false;
    bool prev_tab_l  = false;
    bool prev_tab_r  = false;
    int  hold_up     = 0;
    int  hold_down   = 0;
    int  hold_left   = 0;
    int  hold_right  = 0;
};
NavState g_nav{};

bool edge_or_repeat(bool cur, bool& prev, int& hold) {
    bool fire = false;
    if (cur) {
        if (!prev) { fire = true; hold = 0; }
        else {
            ++hold;
            if (hold >= 22 && ((hold - 22) % 5) == 0) fire = true;
        }
    } else {
        hold = 0;
    }
    prev = cur;
    return fire;
}

void poll_menu_input(CpuCtx* ctx) {
    int numkeys = 0;
    const bool* ks = SDL_GetKeyboardState(&numkeys);
    auto key_down = [&](SDL_Scancode sc) -> bool {
        return ks && static_cast<int>(sc) < numkeys && ks[sc];
    };

    // Check first connected SDL gamepad if any
    SDL_Gamepad* pad = nullptr;
    int pad_count = 0;
    SDL_JoystickID* pad_ids = SDL_GetGamepads(&pad_count);
    if (pad_ids && pad_count > 0) {
        pad = SDL_GetGamepadFromID(pad_ids[0]);
    }
    if (pad_ids) SDL_free(pad_ids);

    auto pad_btn = [&](SDL_GamepadButton b) -> bool {
        return pad && SDL_GetGamepadButton(pad, b);
    };
    int16_t lx = pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX) : 0;
    int16_t ly = pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY) : 0;

    bool in_options = mods_is_options_menu_active();
    bool open = g_menu_open.load(std::memory_order_relaxed);

    // Toggle hotkey:
    //   - F1 or F2 anywhere
    //   - Tab or RB while inside Bayonetta's native Options menu
    //   - L3 + R3 on gamepad anywhere
    bool toggle_now = key_down(SDL_SCANCODE_F1) || key_down(SDL_SCANCODE_F2) ||
                      (pad_btn(SDL_GAMEPAD_BUTTON_LEFT_STICK) && pad_btn(SDL_GAMEPAD_BUTTON_RIGHT_STICK)) ||
                      (in_options && !open && (key_down(SDL_SCANCODE_TAB) || pad_btn(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)));

    bool toggle_edge = toggle_now && !g_nav.prev_toggle;
    g_nav.prev_toggle = toggle_now;

    if (toggle_edge) {
        open = !open;
        g_menu_open.store(open, std::memory_order_relaxed);
        g_pending_sfx = open ? SFX_CONFIRM : SFX_CANCEL;
        // Reset edge states so opening button doesn't also trigger an action on the same frame
        g_nav.prev_ok = g_nav.prev_back = g_nav.prev_tab_r = g_nav.prev_tab_l = true;
        return;
    }

    if (!open) {
        g_nav.prev_up = g_nav.prev_down = g_nav.prev_left = g_nav.prev_right = false;
        g_nav.prev_ok = g_nav.prev_back = g_nav.prev_tab_l = g_nav.prev_tab_r = false;
        return;
    }

    bool up    = key_down(SDL_SCANCODE_UP)    || key_down(SDL_SCANCODE_W) || pad_btn(SDL_GAMEPAD_BUTTON_DPAD_UP)    || (ly < -18000);
    bool down  = key_down(SDL_SCANCODE_DOWN)  || key_down(SDL_SCANCODE_S) || pad_btn(SDL_GAMEPAD_BUTTON_DPAD_DOWN)  || (ly >  18000);
    bool left  = key_down(SDL_SCANCODE_LEFT)  || key_down(SDL_SCANCODE_A) || pad_btn(SDL_GAMEPAD_BUTTON_DPAD_LEFT)  || (lx < -18000);
    bool right = key_down(SDL_SCANCODE_RIGHT) || key_down(SDL_SCANCODE_D) || pad_btn(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || (lx >  18000);
    bool ok    = key_down(SDL_SCANCODE_RETURN) || key_down(SDL_SCANCODE_SPACE) || pad_btn(SDL_GAMEPAD_BUTTON_SOUTH);
    bool back  = key_down(SDL_SCANCODE_ESCAPE) || key_down(SDL_SCANCODE_BACKSPACE) || pad_btn(SDL_GAMEPAD_BUTTON_EAST);
    bool tab_l = key_down(SDL_SCANCODE_Q) || pad_btn(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    bool tab_r = key_down(SDL_SCANCODE_E) || key_down(SDL_SCANCODE_TAB) || pad_btn(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);

    if (back && !g_nav.prev_back) {
        g_menu_open.store(false, std::memory_order_relaxed);
        g_pending_sfx = SFX_CANCEL;
        g_nav.prev_back = true;
        return;
    }
    g_nav.prev_back = back;

    if (tab_l && !g_nav.prev_tab_l) {
        g_active_tab = (g_active_tab + 2) % 3;
        g_pending_sfx = SFX_CURSOR;
    }
    g_nav.prev_tab_l = tab_l;

    if (tab_r && !g_nav.prev_tab_r) {
        g_active_tab = (g_active_tab + 1) % 3;
        g_pending_sfx = SFX_CURSOR;
    }
    g_nav.prev_tab_r = tab_r;

    const TabDef& tab = kTabs[g_active_tab];
    int& cur = g_cursor[g_active_tab];
    int& scr = g_scroll[g_active_tab];

    if (edge_or_repeat(up, g_nav.prev_up, g_nav.hold_up)) {
        cur = (cur - 1 + tab.count) % tab.count;
        g_pending_sfx = SFX_CURSOR;
    }
    if (edge_or_repeat(down, g_nav.prev_down, g_nav.hold_down)) {
        cur = (cur + 1) % tab.count;
        g_pending_sfx = SFX_CURSOR;
    }

    if (cur < scr) scr = cur;
    if (cur >= scr + kVisibleRows) scr = cur - kVisibleRows + 1;
    scr = std::clamp(scr, 0, std::max(0, tab.count - kVisibleRows));

    const MenuItemDef& item = tab.items[cur];
    if (edge_or_repeat(left, g_nav.prev_left, g_nav.hold_left) && !item.is_action) {
        item.adjust(-1);
        g_pending_sfx = SFX_CURSOR;
    }
    if (edge_or_repeat(right, g_nav.prev_right, g_nav.hold_right) && !item.is_action) {
        item.adjust(+1);
        g_pending_sfx = SFX_CURSOR;
    }
    if (ok && !g_nav.prev_ok) {
        item.adjust(0);
        g_pending_sfx = SFX_CONFIRM;
    }
    g_nav.prev_ok = ok;
    (void)ctx;
}

// ============================================================================
// Apply Live PC Fixes & Native BayoHook Engine Patches Each Frame
// ============================================================================

void apply_engine_mods(CpuCtx* ctx, uint32_t fb_w, uint32_t fb_h) {
    if (!ctx || !ctx->mem) return;
    uint8_t* mem = ctx->mem;

    // 1. Shadow Map Resolution (0x5abbe6c -> Bayonetta's sub_0045b320 automatically recreates shadow RTs!)
    uint32_t desired_shadow = 2048;
    switch (g_settings.shadow_res) {
        case ShadowResMode::Auto:  desired_shadow = (fb_h >= 1440) ? 4096u : 2048u; break;
        case ShadowResMode::R1024: desired_shadow = 1024u; break;
        case ShadowResMode::R2048: desired_shadow = 2048u; break;
        case ShadowResMode::R4096: desired_shadow = 4096u; break;
        case ShadowResMode::R8192: desired_shadow = 8192u; break;
    }
    // Only apply after the renderer has created its initial shadow map (0x5abbe70 != 0)
    if (rd32(mem, VA_SHADOW_CURRENT_RES) != 0 && rd32(mem, VA_SHADOW_DESIRED_RES) != desired_shadow) {
        wr32(mem, VA_SHADOW_DESIRED_RES, desired_shadow);
    }

    // 2. Aspect Ratio (Ultrawide Hor+ support)
    float target_aspect = 16.0f / 9.0f;
    if (g_settings.aspect_mode == AspectMode::AutoNative && fb_w > 0 && fb_h > 0) {
        target_aspect = static_cast<float>(fb_w) / static_cast<float>(fb_h);
    }
    wrf32(mem, VA_ASPECT_16_9, target_aspect);
    wrf32(mem, VA_ASPECT_9_16, 1.0f / std::max(0.1f, target_aspect));

    // Apply Aspect Ratio & Custom FOV directly to active cCamera (0x5b29050)
    bool custom_aspect = (g_settings.aspect_mode == AspectMode::AutoNative) && (std::fabs(target_aspect - (16.0f / 9.0f)) > 0.02f);
    if (custom_aspect || g_settings.fov_deg > 0) {
        uint32_t saved_eax = ctx->eax, saved_ecx = ctx->ecx, saved_edx = ctx->edx, saved_esp = ctx->esp;
        ctx->ecx = VA_CAM_MANAGER;
        push32(ctx, GUEST_SENTINEL_RET);
        dispatch_call(ctx, VA_CAM_GET_ACTIVE_FN);
        uint32_t cam_va = ctx->eax;
        ctx->esp = saved_esp;
        if (is_valid_guest_ptr(cam_va)) {
            if (custom_aspect) {
                wrf32(mem, cam_va + 0x90u, target_aspect);
                wr32(mem, cam_va + 0xa0u, 1u);
            }
            if (g_settings.fov_deg > 0) {
                float fovy_rad = static_cast<float>(g_settings.fov_deg) * (3.14159265f / 180.0f);
                wrf32(mem, cam_va + 0x94u, fovy_rad);
            }
            ctx->ecx = cam_va;
            push32(ctx, GUEST_SENTINEL_RET);
            dispatch_call(ctx, VA_CAM_REBUILD_PROJ_FN);
            ctx->esp = saved_esp;
        }
        ctx->eax = saved_eax; ctx->ecx = saved_ecx; ctx->edx = saved_edx;
    }

    // 3. SSAO toggle (0xfde184) & Native Hide HUD flag (0x051ade54 bit 0x4 = GRAPHIC_NO_DISP_HUD)
    wr32(mem, VA_OPT_SSAO, g_settings.ssao_enabled ? 1u : 0u);
    if (g_settings.hide_hud) {
        wr32(mem, VA_FLAG_GRAPHIC, rd32(mem, VA_FLAG_GRAPHIC) | FLAG_GRAPHIC_NO_HUD);
        g_hud_flag_forced = true;
    } else if (g_hud_flag_forced) {
        wr32(mem, VA_FLAG_GRAPHIC, rd32(mem, VA_FLAG_GRAPHIC) & ~FLAG_GRAPHIC_NO_HUD);
        g_hud_flag_forced = false;
    }

    // 3b. No Combo Drop (0x050a3edc = combo decay float 400.0f -> 0.0f)
    if (g_settings.no_combo_drop) {
        float combo_t = rdf32(mem, VA_COMBO_TIMER);
        if (combo_t > 0.0f && combo_t < 395.0f) {
            wrf32(mem, VA_COMBO_TIMER, 400.0f);
        }
    }

    // 4. Game Speed / Turbo Multiplier (0xef6588)
    float speed = kGameSpeeds[std::clamp(g_settings.game_speed_idx, 0, kNumGameSpeeds - 1)];
    if (g_menu_open.load(std::memory_order_relaxed)) {
        // Gently pause simulation while submenu is open during active gameplay
        if (!mods_is_options_menu_active() && is_valid_guest_ptr(rd32(mem, VA_PLAYER_PTR))) {
            speed = 0.0f;
        }
    }
    wrf32(mem, VA_GAME_SPEED, speed);

    // 5. Camera Speed (0x5a97fc0)
    static constexpr float kCamSpeedVals[] = { 0.65f, 1.00f, 1.50f, 2.20f };
    if (g_settings.camera_speed != 1) {
        wrf32(mem, VA_CAMERA_SPEED, kCamSpeedVals[std::clamp(g_settings.camera_speed, 0, 3)]);
    }

    // 6. Difficulty Override (0x5a985a0)
    if (g_settings.difficulty_ovr >= 0 && g_settings.difficulty_ovr <= 4) {
        wr32(mem, VA_DIFFICULTY, static_cast<uint32_t>(g_settings.difficulty_ovr));
    }

    // 7. 3rd Accessory Slot (0x5aa74c4)
    if (g_settings.third_accessory >= 0) {
        wr32(mem, VA_ACC_SLOT_3, static_cast<uint32_t>(g_settings.third_accessory));
    }

    // 8. Halos Actions
    if (g_add_halos_req > 0) {
        int32_t cur = static_cast<int32_t>(rd32(mem, VA_HALOS));
        int32_t next = std::min<int32_t>(99999999, cur + g_add_halos_req);
        wr32(mem, VA_HALOS, static_cast<uint32_t>(next));
        wr32(mem, VA_HALOS_TOTAL, static_cast<uint32_t>(std::max<int32_t>(next, static_cast<int32_t>(rd32(mem, VA_HALOS_TOTAL)))));
        g_add_halos_req = 0;
    }
    if (g_max_halos_req) {
        wr32(mem, VA_HALOS, 99999999u);
        wr32(mem, VA_HALOS_TOTAL, 99999999u);
        g_max_halos_req = false;
    }

    // 9. Magic Gauge (0x5aa74ac)
    float max_magic = static_cast<float>(std::max<uint32_t>(8u, rd32(mem, VA_MAX_MAGIC_ORBS))) * 100.0f;
    if (g_settings.inf_magic || g_refill_req) {
        wrf32(mem, VA_MAGIC_GAUGE, max_magic);
    }

    // 10. Witch Time Timer (0x5aa749c / 0x5aa74a0)
    if (g_trigger_wt_req) {
        wr32(mem, VA_WT_TIMER_A, 600u);
        wr32(mem, VA_WT_TIMER_B, 300u);
        g_trigger_wt_req = false;
    } else if (g_settings.inf_witch_time) {
        uint32_t wt_a = rd32(mem, VA_WT_TIMER_A);
        uint32_t wt_b = rd32(mem, VA_WT_TIMER_B);
        if (wt_a > 0 && wt_a < 240u) wr32(mem, VA_WT_TIMER_A, 300u);
        if (wt_b > 0 && wt_b < 120u) wr32(mem, VA_WT_TIMER_B, 180u);
    }

    // 11. Player Object Cheats (cPl0000* at 0xef5a60: +0x6b4 = cur_hp, +0x6bc = max_hp)
    uint32_t pl = rd32(mem, VA_PLAYER_PTR);
    if (is_valid_guest_ptr(pl)) {
        if (pl != g_prev_player_ptr) {
            g_prev_player_ptr = pl;
            g_tracked_max_hp = static_cast<int32_t>(rd32(mem, pl + 0x6bcu));
        }
        int32_t cur_hp = static_cast<int32_t>(rd32(mem, pl + 0x6b4u));
        int32_t native_max_hp = static_cast<int32_t>(rd32(mem, pl + 0x6bcu));
        if (native_max_hp >= 100 && native_max_hp < 100000) {
            g_tracked_max_hp = native_max_hp;
        } else if (cur_hp > g_tracked_max_hp && cur_hp < 100000) {
            g_tracked_max_hp = cur_hp;
        }
        int32_t full_hp = (g_tracked_max_hp >= 100) ? g_tracked_max_hp : 1000;

        if (g_refill_req && cur_hp > 0) {
            wr32(mem, pl + 0x6b4u, static_cast<uint32_t>(full_hp));
        }
        if (g_settings.god_mode && cur_hp > 0) {
            if (cur_hp < full_hp) wr32(mem, pl + 0x6b4u, static_cast<uint32_t>(full_hp));
            wr32(mem, pl + 0x94c08u, 0u);
        } else if (g_settings.one_hp_mode && cur_hp > 1) {
            wr32(mem, pl + 0x6b4u, 1u);
        }

        if (g_settings.inf_jumps) {
            // Reset mid-air jump counter on cPl0000
            wr32(mem, pl + 0x95d88u, 0u);
        }
    } else {
        g_prev_player_ptr = 0;
        g_tracked_max_hp = 0;
    }
    g_refill_req = false;

    // 12. Play queued native Bayonetta UI SFX safely on game thread
    if (g_pending_sfx) {
        uint32_t s = g_pending_sfx;
        g_pending_sfx = 0;
        play_native_sfx(ctx, s);
    }

    if (g_toast_frames > 0) --g_toast_frames;
}

// ============================================================================
// Native Bayonetta Gothic-Gold UI Geometry Builder (Zero ImGui!)
// ============================================================================

inline uint32_t pack_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(g) << 8)  |
           static_cast<uint32_t>(r);
}

struct UiBuilder {
    std::vector<NativeUiVertex>& verts;
    float fb_w, fb_h;
    // Uniformly scaled 1280x720 virtual UI coordinate frame centered on screen
    float scale, ox, oy;

    UiBuilder(std::vector<NativeUiVertex>& v, uint32_t w, uint32_t h)
        : verts(v), fb_w(static_cast<float>(w)), fb_h(static_cast<float>(h)) {
        scale = std::min(fb_w / 1280.0f, fb_h / 720.0f);
        ox = (fb_w - 1280.0f * scale) * 0.5f;
        oy = (fb_h - 720.0f  * scale) * 0.5f;
    }

    float to_ndc_x(float vx) const { return ((ox + vx * scale) / fb_w) * 2.0f - 1.0f; }
    float to_ndc_y(float vy) const { return ((oy + vy * scale) / fb_h) * 2.0f - 1.0f; }

    void quad_raw(float nx0, float ny0, float nx1, float ny1,
                  float u0, float v0, float u1, float v1,
                  uint32_t c_tl, uint32_t c_tr, uint32_t c_bl, uint32_t c_br,
                  uint32_t textured) {
        NativeUiVertex tl{ nx0, ny0, u0, v0, c_tl, textured };
        NativeUiVertex tr{ nx1, ny0, u1, v0, c_tr, textured };
        NativeUiVertex bl{ nx0, ny1, u0, v1, c_bl, textured };
        NativeUiVertex br{ nx1, ny1, u1, v1, c_br, textured };
        verts.push_back(tl); verts.push_back(tr); verts.push_back(br);
        verts.push_back(tl); verts.push_back(br); verts.push_back(bl);
    }

    void fullscreen_rect(uint32_t col) {
        quad_raw(-1.0f, -1.0f, 1.0f, 1.0f, 0, 0, 0, 0, col, col, col, col, 0);
    }

    void rect(float x, float y, float w, float h, uint32_t col) {
        quad_raw(to_ndc_x(x), to_ndc_y(y), to_ndc_x(x + w), to_ndc_y(y + h),
                 0, 0, 0, 0, col, col, col, col, 0);
    }

    void rect_grad_h(float x, float y, float w, float h, uint32_t col_l, uint32_t col_r) {
        quad_raw(to_ndc_x(x), to_ndc_y(y), to_ndc_x(x + w), to_ndc_y(y + h),
                 0, 0, 0, 0, col_l, col_r, col_l, col_r, 0);
    }

    void rect_grad_v(float x, float y, float w, float h, uint32_t col_t, uint32_t col_b) {
        quad_raw(to_ndc_x(x), to_ndc_y(y), to_ndc_x(x + w), to_ndc_y(y + h),
                 0, 0, 0, 0, col_t, col_t, col_b, col_b, 0);
    }

    void border(float x, float y, float w, float h, float t, uint32_t col) {
        rect(x, y, w, t, col);
        rect(x, y + h - t, w, t, col);
        rect(x, y + t, t, h - 2.0f * t, col);
        rect(x + w - t, y + t, t, h - 2.0f * t, col);
    }

    void diamond(float cx, float cy, float r, uint32_t col) {
        float x0 = to_ndc_x(cx),     y0 = to_ndc_y(cy - r);
        float x1 = to_ndc_x(cx + r), y1 = to_ndc_y(cy);
        float x2 = to_ndc_x(cx),     y2 = to_ndc_y(cy + r);
        float x3 = to_ndc_x(cx - r), y3 = to_ndc_y(cy);
        NativeUiVertex top{ x0, y0, 0, 0, col, 0 };
        NativeUiVertex rgt{ x1, y1, 0, 0, col, 0 };
        NativeUiVertex bot{ x2, y2, 0, 0, col, 0 };
        NativeUiVertex lft{ x3, y3, 0, 0, col, 0 };
        verts.push_back(top); verts.push_back(rgt); verts.push_back(bot);
        verts.push_back(top); verts.push_back(bot); verts.push_back(lft);
    }

    float measure_text(const char* s, float px_size) const {
        if (!s || !g_font_built) return 0.0f;
        float sc = px_size / static_cast<float>(kFontPx);
        float w = 0.0f;
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
            uint8_t c = (*p < 128) ? *p : '?';
            if (g_glyphs[c].valid) w += g_glyphs[c].adv * sc;
        }
        return w;
    }

    void draw_text_raw(const char* s, float x, float y, float px_size, uint32_t col) {
        if (!s || !g_font_built) return;
        float sc = px_size / static_cast<float>(kFontPx);
        float pen_x = x;
        float base_y = y + g_font_ascent * sc;
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
            uint8_t c = (*p < 128) ? *p : '?';
            const GlyphMetric& g = g_glyphs[c];
            if (!g.valid) continue;
            if (g.w > 0 && g.h > 0) {
                float gx0 = pen_x + g.bx * sc;
                float gy0 = base_y - g.by * sc;
                float gx1 = gx0 + g.w * sc;
                float gy1 = gy0 + g.h * sc;
                quad_raw(to_ndc_x(gx0), to_ndc_y(gy0), to_ndc_x(gx1), to_ndc_y(gy1),
                         g.u0, g.v0, g.u1, g.v1, col, col, col, col, 1);
            }
            pen_x += g.adv * sc;
        }
    }

    void text(const char* s, float x, float y, float px_size, uint32_t col) {
        uint8_t a = static_cast<uint8_t>(col >> 24);
        uint32_t shadow = pack_rgba(0, 0, 0, static_cast<uint8_t>(a * 0.85f));
        draw_text_raw(s, x + 1.6f, y + 1.8f, px_size, shadow);
        draw_text_raw(s, x, y, px_size, col);
    }

    void text_centered(const char* s, float cx, float y, float px_size, uint32_t col) {
        float w = measure_text(s, px_size);
        text(s, cx - w * 0.5f, y, px_size, col);
    }

    void text_right(const char* s, float rx, float y, float px_size, uint32_t col) {
        float w = measure_text(s, px_size);
        text(s, rx - w, y, px_size, col);
    }
};

} // namespace

// ============================================================================
// Public API
// ============================================================================

void mods_init(uint8_t* guest_mem) {
    load_settings();
    build_font_atlas();

    if (guest_mem) {
        // Hook Bayonetta's native Options Menu state handler (0x00f3e88c[1] = sub_00b3dff0)
        uint32_t orig_fn = rd32(guest_mem, VA_OPTIONS_STATE_TABLE + 4u);
        if (orig_fn == VA_OPTIONS_SELECT_FN) {
            uint32_t thunk = register_host_thunk("scarborough_options_hook", &hook_options_menu_select);
            wr32(guest_mem, VA_OPTIONS_STATE_TABLE + 4u, thunk);
            std::fprintf(stderr, "[scarborough mods] Hooked native Options menu (0x%08x -> 0x%08x)\n",
                         VA_OPTIONS_SELECT_FN, thunk);
        }

        // Hook virtual Behavior::TakeDamage (0x00457240, shared across Bayonetta + 909 enemy classes)
        g_orig_take_damage = register_guest_hook(VA_TAKE_DAMAGE_FN, &hook_take_damage);
        if (g_orig_take_damage) {
            std::fprintf(stderr, "[scarborough mods] Hooked Behavior::TakeDamage (0x%08x)\n", VA_TAKE_DAMAGE_FN);
        }
    }
    std::fprintf(stderr, "[scarborough mods] Initialized (DoF=%d, Shadows=%d, Aspect=%d, FOV=%d, VSync=%d)\n",
                 static_cast<int>(g_settings.dof_mode),
                 static_cast<int>(g_settings.shadow_res),
                 static_cast<int>(g_settings.aspect_mode),
                 g_settings.fov_deg,
                 static_cast<int>(g_settings.vsync_mode));
}

void mods_on_frame(CpuCtx* ctx, uint32_t fb_w, uint32_t fb_h) {
    ++g_frame_counter;
    poll_menu_input(ctx);
    apply_engine_mods(ctx, fb_w, fb_h);
}

const ScarboroughSettings& mods_get_settings() { return g_settings; }

uint32_t mods_get_effective_dof_scale(uint32_t fb_h) {
    switch (g_settings.dof_mode) {
        case DofScaleMode::Auto: {
            uint32_t s = (fb_h + 360u) / 720u; // 720p->1x, 1080p->2x, 1440p->2x, 2160p->3x
            return std::clamp(s, 1u, 4u);
        }
        case DofScaleMode::Original: return 1u;
        case DofScaleMode::Scale2x:  return 2u;
        case DofScaleMode::Scale3x:  return 3u;
        case DofScaleMode::Scale4x:  return 4u;
        case DofScaleMode::Off:      return 1u;
    }
    return 1u;
}

uint32_t mods_get_effective_shadow_blur_scale() {
    return (g_settings.shadow_blur == ShadowBlurMode::Sharp) ? 2u : 1u;
}

bool mods_is_dof_disabled() {
    return g_settings.dof_mode == DofScaleMode::Off;
}

bool mods_is_menu_open() {
    return g_menu_open.load(std::memory_order_relaxed);
}

bool mods_is_options_menu_active() {
    return g_options_seen_frame > 0 && (g_frame_counter <= g_options_seen_frame + 3);
}

bool mods_consume_dof_dirty() {
    return g_dof_dirty.exchange(false, std::memory_order_relaxed);
}

bool mods_consume_vsync_dirty() {
    return g_vsync_dirty.exchange(false, std::memory_order_relaxed);
}

NativeFontAtlas mods_get_font_atlas() {
    build_font_atlas();
    return NativeFontAtlas{ kAtlasW, kAtlasH, g_atlas_pixels.data() };
}

void mods_build_ui_vertices(uint32_t fb_w, uint32_t fb_h, std::vector<NativeUiVertex>& out_verts) {
    out_verts.clear();
    if (fb_w == 0 || fb_h == 0) return;

    bool open = g_menu_open.load(std::memory_order_relaxed);
    bool in_options = mods_is_options_menu_active();
    if (!open && !in_options) return;

    UiBuilder ui(out_verts, fb_w, fb_h);

    // Bayonetta Umbran Gold / Obsidian Palette
    const uint32_t col_gold_bright = pack_rgba(248, 220, 142, 255);
    const uint32_t col_gold_mid    = pack_rgba(208, 168,  86, 255);
    const uint32_t col_gold_dim    = pack_rgba(128,  98,  48, 220);
    const uint32_t col_ivory       = pack_rgba(238, 232, 218, 245);
    const uint32_t col_pewter      = pack_rgba(154, 146, 138, 230);
    const uint32_t col_panel_top   = pack_rgba( 17,  13,  22, 240);
    const uint32_t col_panel_bot   = pack_rgba( 10,   8,  14, 245);
    const uint32_t col_crimson_glow= pack_rgba(110,  24,  48, 135);

    // ------------------------------------------------------------------------
    // Case A: Native Options Menu is visible -> draw native Scarborough entry badge
    // ------------------------------------------------------------------------
    if (!open && in_options) {
        float bx = 370.0f, by = 560.0f, bw = 540.0f, bh = 44.0f;
        float pulse = 0.78f + 0.22f * std::sin(static_cast<float>(g_frame_counter) * 0.08f);
        uint32_t border_c = pack_rgba(224, 184, 96, static_cast<uint8_t>(220 * pulse));

        ui.rect_grad_h(bx, by, bw, bh, pack_rgba(20, 15, 26, 228), pack_rgba(32, 22, 34, 228));
        ui.border(bx, by, bw, bh, 1.5f, border_c);
        ui.diamond(bx + 18.0f, by + bh * 0.5f, 5.5f, col_gold_bright);
        ui.diamond(bx + bw - 18.0f, by + bh * 0.5f, 5.5f, col_gold_bright);
        ui.text_centered("[ RB / TAB ]   SCARBOROUGH  SETTINGS", bx + bw * 0.5f, by + 10.0f, 20.0f, col_gold_bright);
        return;
    }

    // ------------------------------------------------------------------------
    // Case B: Native Scarborough Submenu (Bayonetta Gothic-Gold Panel)
    // ------------------------------------------------------------------------
    ui.fullscreen_rect(pack_rgba(5, 4, 9, 178));

    const float px = 148.0f, py = 58.0f, pw = 984.0f, ph = 604.0f;

    // Outer drop shadow & gothic obsidian panel body
    ui.rect(px + 6.0f, py + 8.0f, pw, ph, pack_rgba(0, 0, 0, 140));
    ui.rect_grad_v(px, py, pw, ph, col_panel_top, col_panel_bot);

    // Subtle crimson-gold atmospheric accent band across header
    ui.rect_grad_h(px + 3.0f, py + 3.0f, pw - 6.0f, 64.0f,
                   pack_rgba(46, 16, 28, 155), pack_rgba(28, 18, 34, 130));

    // Ornate double antique-gold border + corner diamonds
    ui.border(px, py, pw, ph, 2.0f, col_gold_mid);
    ui.border(px + 5.0f, py + 5.0f, pw - 10.0f, ph - 10.0f, 1.0f, col_gold_dim);
    ui.diamond(px + 5.0f,      py + 5.0f,      6.5f, col_gold_bright);
    ui.diamond(px + pw - 5.0f, py + 5.0f,      6.5f, col_gold_bright);
    ui.diamond(px + 5.0f,      py + ph - 5.0f, 6.5f, col_gold_bright);
    ui.diamond(px + pw - 5.0f, py + ph - 5.0f, 6.5f, col_gold_bright);

    // Header Title + Version / Renderer tag
    ui.text("SCARBOROUGH", px + 34.0f, py + 17.0f, 30.0f, col_gold_bright);
    ui.text_right("NATIVE SUBMENU  |  VULKAN 1.3", px + pw - 34.0f, py + 24.0f, 16.0f, col_gold_mid);

    // Ornamental divider under header
    ui.rect_grad_h(px + 24.0f, py + 66.0f, pw - 48.0f, 1.5f,
                   pack_rgba(208, 168, 86, 40), col_gold_mid);

    // Category Tabs Bar
    const float tab_y = py + 76.0f;
    const float tab_h = 38.0f;
    const float tab_w = (pw - 68.0f) / 3.0f;
    for (int t = 0; t < 3; ++t) {
        float tx = px + 34.0f + t * tab_w;
        bool active = (t == g_active_tab);
        if (active) {
            ui.rect_grad_v(tx + 4.0f, tab_y, tab_w - 8.0f, tab_h,
                           pack_rgba(126, 90, 34, 115), pack_rgba(72, 46, 20, 155));
            ui.rect(tx + 12.0f, tab_y + tab_h - 2.5f, tab_w - 24.0f, 2.5f, col_gold_bright);
            ui.diamond(tx + 16.0f, tab_y + tab_h * 0.5f, 4.5f, col_gold_bright);
            ui.diamond(tx + tab_w - 16.0f, tab_y + tab_h * 0.5f, 4.5f, col_gold_bright);
        } else {
            ui.rect(tx + 4.0f, tab_y, tab_w - 8.0f, tab_h, pack_rgba(24, 20, 30, 130));
            ui.rect(tx + 12.0f, tab_y + tab_h - 1.0f, tab_w - 24.0f, 1.0f, col_gold_dim);
        }
        ui.text_centered(kTabs[t].title, tx + tab_w * 0.5f, tab_y + 8.0f, 18.0f,
                         active ? col_gold_bright : col_pewter);
    }

    // Option Rows Area
    const TabDef& tab = kTabs[g_active_tab];
    const int cur = g_cursor[g_active_tab];
    const int scr = g_scroll[g_active_tab];
    const float list_x = px + 34.0f;
    const float list_y = py + 128.0f;
    const float list_w = (tab.count > kVisibleRows) ? (pw - 86.0f) : (pw - 68.0f);
    const float row_h  = 43.0f;

    int visible = std::min(kVisibleRows, tab.count - scr);
    for (int i = 0; i < visible; ++i) {
        int idx = scr + i;
        const MenuItemDef& item = tab.items[idx];
        bool sel = (idx == cur);
        float ry = list_y + i * row_h;

        if (sel) {
            float glow = 0.85f + 0.15f * std::sin(static_cast<float>(g_frame_counter) * 0.10f);
            ui.rect_grad_h(list_x, ry + 1.0f, list_w, row_h - 3.0f,
                           pack_rgba(168, 120, 44, static_cast<uint8_t>(145 * glow)),
                           pack_rgba( 74,  28, 42, static_cast<uint8_t>(120 * glow)));
            ui.rect(list_x, ry + 1.0f, list_w, 1.5f, col_gold_bright);
            ui.rect(list_x, ry + row_h - 3.5f, list_w, 1.5f, col_gold_mid);
            ui.diamond(list_x + 14.0f, ry + row_h * 0.5f - 1.0f, 5.0f, col_gold_bright);
        } else {
            ui.rect(list_x, ry + 1.0f, list_w, row_h - 3.0f,
                    (i % 2 == 0) ? pack_rgba(24, 20, 30, 90) : pack_rgba(18, 15, 24, 70));
            ui.rect(list_x, ry + row_h - 2.5f, list_w, 1.0f, pack_rgba(128, 98, 48, 45));
        }

        // Left-aligned option label
        ui.text(item.label, list_x + 30.0f, ry + 9.0f, 20.0f, sel ? col_gold_bright : col_ivory);

        // Right-aligned value with native < > chevrons
        std::string val = item.get_value();
        uint32_t val_col = col_ivory;
        if (item.is_action) {
            val = "[ " + val + " ]";
            val_col = sel ? col_gold_bright : col_gold_mid;
        } else {
            if (val == "On") val_col = col_gold_bright;
            else if (val == "Off" || val == "None") val_col = sel ? col_ivory : col_pewter;
            else val_col = sel ? col_gold_bright : col_ivory;

            if (sel) val = "<   " + val + "   >";
        }
        ui.text_right(val.c_str(), list_x + list_w - 20.0f, ry + 9.0f, 20.0f, val_col);
    }

    // Native Gold Scrollbar (when tab has more than kVisibleRows items)
    if (tab.count > kVisibleRows) {
        float sb_x = list_x + list_w + 12.0f;
        float sb_y = list_y + 2.0f;
        float sb_h = kVisibleRows * row_h - 6.0f;
        ui.rect(sb_x, sb_y, 6.0f, sb_h, pack_rgba(40, 32, 48, 180));
        ui.border(sb_x, sb_y, 6.0f, sb_h, 1.0f, col_gold_dim);
        float thumb_h = std::max(28.0f, sb_h * (static_cast<float>(kVisibleRows) / static_cast<float>(tab.count)));
        float max_scr = static_cast<float>(tab.count - kVisibleRows);
        float thumb_y = sb_y + (sb_h - thumb_h) * (static_cast<float>(scr) / std::max(1.0f, max_scr));
        ui.rect(sb_x + 1.0f, thumb_y, 4.0f, thumb_h, col_gold_bright);
    }

    // Optional Toast Notification Banner
    if (g_toast_frames > 0 && !g_toast_text.empty()) {
        float alpha = std::min(1.0f, static_cast<float>(g_toast_frames) / 25.0f);
        uint8_t a8 = static_cast<uint8_t>(230 * alpha);
        float ty = py + ph - 126.0f;
        ui.rect_grad_h(px + 200.0f, ty, pw - 400.0f, 30.0f,
                       pack_rgba(120, 26, 52, a8), pack_rgba(148, 102, 34, a8));
        ui.border(px + 200.0f, ty, pw - 400.0f, 30.0f, 1.0f, pack_rgba(248, 220, 142, a8));
        ui.text_centered(g_toast_text.c_str(), px + pw * 0.5f, ty + 5.0f, 17.0f,
                         pack_rgba(255, 242, 200, static_cast<uint8_t>(255 * alpha)));
    }

    // Bottom Native Description Box
    const float desc_x = px + 34.0f;
    const float desc_y = py + ph - 88.0f;
    const float desc_w = pw - 68.0f;
    const float desc_h = 46.0f;
    ui.rect(desc_x, desc_y, desc_w, desc_h, pack_rgba(12, 10, 18, 215));
    ui.border(desc_x, desc_y, desc_w, desc_h, 1.0f, col_gold_dim);
    ui.rect(desc_x, desc_y, 4.0f, desc_h, col_crimson_glow);
    if (cur >= 0 && cur < tab.count) {
        ui.text(tab.items[cur].desc, desc_x + 16.0f, desc_y + 12.0f, 16.5f, col_ivory);
    }

    // Bottom Native Button Legend
    ui.text_centered("UP/DOWN: Select     LEFT/RIGHT: Change     ENTER/A: Toggle     Q/E or LB/RB: Switch Tab     ESC/B/F1: Close",
                     px + pw * 0.5f, py + ph - 32.0f, 15.0f, col_gold_mid);
}

} // namespace scarborough

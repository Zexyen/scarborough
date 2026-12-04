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
#include <initializer_list>
#include <sstream>
#include <string>
#include <vector>

namespace scarborough {

extern SDL_Window* g_main_sdl_window;

namespace {

// ============================================================================
// Bayonetta 1 PC Verified Guest Memory Addresses
// ============================================================================
constexpr uint32_t VA_OPTIONS_STATE_TABLE = 0x00f3e88cu; // [0..4] = init, select, subpanel, fadeout, done
constexpr uint32_t VA_OPTIONS_INIT_FN     = 0x00b3dc00u;
constexpr uint32_t VA_OPTIONS_SELECT_FN   = 0x00b3dff0u;
constexpr uint32_t VA_OPTIONS_SUBPANEL_FN = 0x00b3de20u;
constexpr uint32_t VA_OPTIONS_EXIT_FN     = 0x00b3d940u;
constexpr uint32_t VA_OPTIONS_DONE_FN     = 0x00b3dae0u;

constexpr uint32_t VA_OPT_REFRESH_LEFT    = 0x00b3d670u; // thiscall(opt) -> updates left tabs + native desc
constexpr uint32_t VA_OPT_SPAWN_RIGHT     = 0x00b3d810u; // thiscall(opt) -> destroys/spawns [opt+0x8c]
constexpr uint32_t VA_OPT_DESTROY_OBJ     = 0x00b32c00u; // cdecl(void** slot) -> destroys *slot & sets 0
constexpr uint32_t VA_OPT_DIM_LEFT        = 0x00b3d870u; // thiscall(opt, uint32_t flag) -> dims left tabs
constexpr uint32_t VA_OPT_HIDE_SPRITE     = 0x00b32f70u; // thiscall(opt, uint32_t slot) -> hides highlight sprite
constexpr uint32_t VA_OPT_SET_STATE       = 0x00ad11c0u; // thiscall(opt, state, sub, a, b)
constexpr uint32_t VA_OPT_PLAY_SFX        = 0x00acf590u; // thiscall(opt, sfx_id)
constexpr uint32_t VA_OPT_DESC_MGR        = 0x05b6a6c0u;
constexpr uint32_t VA_OPT_HIDE_DESC       = 0x00b32060u; // thiscall(0x5b6a6c0)
constexpr uint32_t VA_OPT_PROMPT_MGR      = 0x05b6a714u;
constexpr uint32_t VA_OPT_PROMPT_MAIN     = 0x00b324d0u; // thiscall(0x5b6a714)
constexpr uint32_t VA_OPT_PROMPT_SUB      = 0x00b32500u; // thiscall(0x5b6a714)
constexpr uint32_t VA_OPT_CLOSE_MGR       = 0x05b6a724u;
constexpr uint32_t VA_OPT_CHECK_CLOSE     = 0x00b32610u; // thiscall(0x5b6a724) -> uint32_t
constexpr uint32_t VA_OPT_EXIT_SUB        = 0x00b32630u; // thiscall(0x5b6a724)
constexpr uint32_t VA_OPT_ENTER_SUB       = 0x00b32640u; // thiscall(0x5b6a724)

constexpr uint32_t VA_UI_BTN_EDGE         = 0x05acbfccu; // bit 0x10=Confirm, 0x60=Cancel
constexpr uint32_t VA_UI_DIR_REPEAT       = 0x05acbfd4u; // 0x1|0x10000=L, 0x2|0x20000=R, 0x4|0x80000=D, 0x8|0x40000=U
constexpr uint32_t VA_MOUSE_TABLE         = 0x05accbecu;
constexpr uint32_t VA_MOUSE_OWNER         = 0x05accbf8u;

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

// The dev pause menu's "Room Jump" (0x00a65a70) survives in the retail exe, but nothing enables it
// and its text routine (0x00c58ee0) is a bare ret, so SCARBOROUGH_ROOM_JUMP drives the same call.
constexpr uint32_t VA_SCENE_MGR           = 0x00ef5a50u;
constexpr uint32_t VA_ROOM_JUMP_FN        = 0x00506390u; // thiscall(scene, (stage << 8) | room, phase, 0)
constexpr uint32_t SCENE_STATE_RUNNING    = 3u;          // [scene + 0x20]; requests made before the first room runs are wiped
constexpr uint32_t VA_FLAG_SYSTEM         = 0x051ade24u;
constexpr uint32_t FLAG_SYSTEM_PAUSED     = 0x04000000u;

constexpr uint32_t SFX_CONFIRM = 0x1eu;
constexpr uint32_t SFX_CURSOR  = 0x1fu;
constexpr uint32_t SFX_CANCEL  = 0x20u;

constexpr uint32_t kNativeTabCount      = 6u; // Bayonetta native tabs 0..5
constexpr uint32_t kGraphicsTabIndex    = 5u; // Native Graphics tab (hosts Game Graphics + Scarborough Fixes)
constexpr uint32_t kScarboroughTabIndex = 6u; // Embedded 7th tab (hosts Combat & Cheats + Player & Tools)

// Valid guest heap pointer check
inline bool is_valid_guest_ptr(uint32_t va) {
    return va >= 0x00400000u && va < 0x7F000000u && (va & 3u) == 0;
}

// ============================================================================
// State & Settings
// ============================================================================

ScarboroughSettings g_settings{};
std::atomic<bool>   g_dof_dirty{ false };
std::atomic<bool>   g_vsync_dirty{ false };
std::atomic<int>    g_mouse_wheel_steps{ 0 };

uint64_t g_frame_counter       = 0;
uint64_t g_options_seen_frame  = 0;
uint64_t g_state_change_frame  = 0;
uint32_t g_opt_this            = 0;
uint32_t g_opt_state           = 4;     // 0=init, 1=left select, 2=right edit, 3=fadeout, 4=done
uint32_t g_opt_cursor          = 0;     // 0..5 = native tab (5=Graphics), 6 = Scarborough tab
bool     g_opt_visible         = false;
bool     g_opt_in_custom_pane  = false; // true when editing Scarborough Fixes (tab 5) or Scarborough (tab 6) in State 2
float    g_opt_alpha           = 0.0f;

int      g_gfx_subtab          = 0;     // Inside native Graphics tab (5): 0=Game Graphics, 1=Scarborough Fixes
int      g_scarb_subtab        = 0;     // Inside Scarborough tab (6):     0=Combat & Cheats, 1=Player & Tools
int      g_cursor[3]           = { 0, 0, 0 }; // 0=Graphics & Fixes, 1=Combat & Cheats, 2=Player & Tools
int      g_scroll[3]           = { 0, 0, 0 };

std::string g_toast_text;
int         g_toast_frames     = 0;

int32_t     g_tracked_max_hp   = 0;
uint32_t    g_prev_player_ptr  = 0;
bool        g_trigger_wt_req   = false;
bool        g_refill_req       = false;
int32_t     g_add_halos_req    = 0;
bool        g_max_halos_req    = false;
int64_t     g_room_jump_room   = -1;    // SCARBOROUGH_ROOM_JUMP=<room hex>[:<phase>], e.g. 110:0 (testing only, no UI)
uint32_t    g_room_jump_phase  = 0;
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
        if (k == "aspect_mode")     g_settings.aspect_mode = static_cast<AspectMode>(std::clamp(v, 0, 1));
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
    // Always keep DoF scaling, Shadow Map Resolution, and Shadow Filter Sharpness enabled
    g_settings.dof_mode    = DofScaleMode::Auto;
    g_settings.shadow_res  = ShadowResMode::Auto;
    g_settings.shadow_blur = ShadowBlurMode::Sharp;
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
// Guest Call Helpers & Native Options Menu Layout Constants (1280x720 virtual)
// ============================================================================

uint32_t call_thiscall(CpuCtx* ctx, uint32_t fn_va, uint32_t this_ptr,
                       std::initializer_list<uint32_t> args = {}) {
    if (!ctx || !ctx->mem || !fn_va || !this_ptr) return 0;
    uint32_t saved_eax = ctx->eax, saved_ecx = ctx->ecx, saved_edx = ctx->edx;
    uint32_t saved_esp = ctx->esp;
    uint32_t arg_buf[8] = {};
    uint32_t n = 0;
    for (uint32_t a : args) {
        if (n < 8) arg_buf[n++] = a;
    }
    uint32_t ret = guest_call_thiscall(ctx, fn_va, this_ptr, n ? arg_buf : nullptr, n);
    ctx->esp = saved_esp;
    ctx->eax = saved_eax;
    ctx->ecx = saved_ecx;
    ctx->edx = saved_edx;
    return ret;
}

uint32_t call_cdecl(CpuCtx* ctx, uint32_t fn_va, std::initializer_list<uint32_t> args = {}) {
    if (!ctx || !ctx->mem || !fn_va) return 0;
    uint32_t saved_eax = ctx->eax, saved_ecx = ctx->ecx, saved_edx = ctx->edx;
    uint32_t saved_esp = ctx->esp;
    uint32_t arg_buf[8] = {};
    uint32_t n = 0;
    for (uint32_t a : args) {
        if (n < 8) arg_buf[n++] = a;
    }
    uint32_t ret = guest_call_cdecl(ctx, fn_va, n ? arg_buf : nullptr, n);
    ctx->esp = saved_esp;
    ctx->eax = saved_eax;
    ctx->ecx = saved_ecx;
    ctx->edx = saved_edx;
    return ret;
}

// Bayonetta native Options Menu (0x60300100) measured 1280x720 virtual coordinates:
//   Dark left card: x = 116..444, bottom rounds around y = 472 (extended cleanly to y = 528)
//   Left native tabs 0..5: icon center x = 167, text left-aligned x = 202.5, cy = 141 + i * 59
//     Tab 0 (Controller):       cy = 141
//     Tab 1 (Keyboard/Mouse):   cy = 200
//     Tab 2 (Camera):           cy = 259
//     Tab 3 (Sound Settings):   cy = 318
//     Tab 4 (Display Settings): cy = 377
//     Tab 5 (Graphics):         cy = 435
//     Tab 6 (Scarborough):      cy = 494 (y = 465..524, icon cx = 167, text x = 202.5, size 35px)
//   Right settings pane: x = 490..1188 (Graphics sub-tabs at y = 66..100, list at y = 116..438;
//                                       Scarborough sub-tabs at y = 112..146, list at y = 158..480)
//   Bottom native description band: y = 556..620
//   Bottom native Back prompt: x = 1010..1175, y = 650..685
constexpr float kLeftCardX0     = 118.0f;
constexpr float kLeftCardX1     = 444.0f;
constexpr float kLeftTabHitX0   = 126.0f;
constexpr float kLeftTabHitX1   = 442.0f;
constexpr float kLeftIconCx     = 167.0f;
constexpr float kLeftTextX      = 202.5f;
constexpr float kLeftTabY0      = 112.0f;
constexpr float kLeftTabPitch   = 59.0f;
constexpr float kScarbTabCy     = 494.0f;
constexpr float kScarbTabY0     = 465.0f;
constexpr float kScarbTabY1     = 524.0f;

constexpr float kRightX0        = 490.0f;
constexpr float kRightX1        = 1188.0f;
constexpr float kRightW         = kRightX1 - kRightX0; // 698.0f
constexpr float kSubTabH        = 34.0f;
constexpr float kGfxSubTabY0    = 66.0f;  // Cleanly above Bayonetta's native Graphics list (y=125)
constexpr float kGfxListY0      = 116.0f; // Matches native Graphics list vertical alignment
constexpr float kScarbSubTabY0  = 112.0f;
constexpr float kScarbListY0    = 158.0f;
constexpr float kRowH           = 46.0f;
constexpr int   kVisibleRows    = 7;      // Matches native Bayonetta Graphics tab (7 rows)

constexpr float kBackBtnX0      = 1010.0f;
constexpr float kBackBtnY0      = 650.0f;
constexpr float kBackBtnX1      = 1175.0f;
constexpr float kBackBtnY1      = 685.0f;

struct UiViewport {
    float ox = 0.0f, oy = 0.0f;
    float vp_w = 1280.0f, vp_h = 720.0f;
    float sx = 1.0f, sy = 1.0f;
};

// Matches Bayonetta's sub_00c56816 2D UI viewport projection onto the active framebuffer
UiViewport compute_ui_viewport(float w, float h) {
    UiViewport vp{};
    if (w <= 0.0f || h <= 0.0f) return vp;
    float target_aspect = 16.0f / 9.0f;
    if (g_settings.aspect_mode == AspectMode::AutoNative) {
        target_aspect = w / h;
    }
    float fb_aspect = w / h;
    vp.vp_w = w;
    vp.vp_h = h;
    if (fb_aspect > target_aspect + 0.001f) {
        vp.vp_w = vp.vp_h * target_aspect;
    } else if (fb_aspect < target_aspect - 0.001f) {
        vp.vp_h = vp.vp_w / target_aspect;
    }
    vp.ox = (w - vp.vp_w) * 0.5f;
    vp.oy = (h - vp.vp_h) * 0.5f;
    vp.sx = vp.vp_w / 1280.0f;
    vp.sy = vp.vp_h / 720.0f;
    return vp;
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
// Scarborough Options Tab Item Definitions (3 Sub-Categories)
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
    { "Graphics & Fixes", kTab0Items, static_cast<int>(sizeof(kTab0Items) / sizeof(kTab0Items[0])) },
    { "Combat & Cheats",  kTab1Items, static_cast<int>(sizeof(kTab1Items) / sizeof(kTab1Items[0])) },
    { "Player & Tools",   kTab2Items, static_cast<int>(sizeof(kTab2Items) / sizeof(kTab2Items[0])) },
};

// ============================================================================
// Embedded Native Options Menu State Hooks (0x60300810 / 0x00f3e88c)
// ============================================================================

struct OptionsInputSnapshot {
    // Native Bayonetta UI directional repeat (0x05acbfd4) & button edge (0x05acbfcc)
    bool up      = false;
    bool down    = false;
    bool left    = false;
    bool right   = false;
    bool confirm = false;
    bool cancel  = false;
    // Sub-category switching (Q/E/Tab or LB/RB, edge-triggered via SDL)
    bool cat_l   = false;
    bool cat_r   = false;
    // Mouse in 1280x720 virtual UI space
    float mx     = -1.0f;
    float my     = -1.0f;
    bool  moved  = false;
    bool  lclick = false;
    bool  rclick = false;
    int   wheel  = 0;
};

struct EdgeTracker {
    bool  prev_cat_l  = false;
    bool  prev_cat_r  = false;
    bool  prev_lbtn   = false;
    bool  prev_rbtn   = false;
    float prev_mx     = -1000.0f;
    float prev_my     = -1000.0f;
    uint64_t last_poll_frame = 0;
    OptionsInputSnapshot cached{};
};
EdgeTracker g_edge{};

inline bool pt_in_rect(float x, float y, float x0, float y0, float x1, float y1) {
    return x >= x0 && x <= x1 && y >= y0 && y <= y1;
}

const OptionsInputSnapshot& poll_options_input(uint8_t* mem) {
    if (g_edge.last_poll_frame == g_frame_counter) {
        return g_edge.cached;
    }
    g_edge.last_poll_frame = g_frame_counter;
    OptionsInputSnapshot s{};

    // 1. Native Bayonetta UI input bitmasks (keyboard + gamepad + native key repeat)
    if (mem) {
        uint32_t dir = rd32(mem, VA_UI_DIR_REPEAT);
        uint32_t btn = rd32(mem, VA_UI_BTN_EDGE);
        s.left    = ((dir & 0x00001u) != 0) || ((dir & 0x10000u) != 0);
        s.right   = ((dir & 0x00002u) != 0) || ((dir & 0x20000u) != 0);
        s.down    = ((dir & 0x00004u) != 0) || ((dir & 0x80000u) != 0);
        s.up      = ((dir & 0x00008u) != 0) || ((dir & 0x40000u) != 0);
        s.confirm = (btn & 0x0010u) != 0;
        s.cancel  = (btn & 0x0060u) != 0;
    }

    // 2. Sub-category switching (Q/E/Tab + SDL gamepad LB/RB)
    int numkeys = 0;
    const bool* ks = SDL_GetKeyboardState(&numkeys);
    auto key_down = [&](SDL_Scancode sc) -> bool {
        return ks && static_cast<int>(sc) < numkeys && ks[sc];
    };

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

    bool cat_l_now = key_down(SDL_SCANCODE_Q) || pad_btn(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    bool cat_r_now = key_down(SDL_SCANCODE_E) || key_down(SDL_SCANCODE_TAB) || pad_btn(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    s.cat_l = cat_l_now && !g_edge.prev_cat_l;
    s.cat_r = cat_r_now && !g_edge.prev_cat_r;
    g_edge.prev_cat_l = cat_l_now;
    g_edge.prev_cat_r = cat_r_now;

    // 3. Mouse position in 1280x720 virtual UI space + click edges + wheel
    if (g_main_sdl_window) {
        int win_w = 0, win_h = 0;
        SDL_GetWindowSize(g_main_sdl_window, &win_w, &win_h);
        if (win_w > 0 && win_h > 0) {
            float raw_x = 0.0f, raw_y = 0.0f;
            uint32_t mbtns = SDL_GetMouseState(&raw_x, &raw_y);
            UiViewport vp = compute_ui_viewport(static_cast<float>(win_w), static_cast<float>(win_h));
            if (vp.sx > 0.0f && vp.sy > 0.0f) {
                s.mx = (raw_x - vp.ox) / vp.sx;
                s.my = (raw_y - vp.oy) / vp.sy;
                if (g_edge.prev_mx > -500.0f) {
                    s.moved = (std::fabs(s.mx - g_edge.prev_mx) > 1.0f || std::fabs(s.my - g_edge.prev_my) > 1.0f);
                }
                g_edge.prev_mx = s.mx;
                g_edge.prev_my = s.my;
            }
            bool l_now = (mbtns & SDL_BUTTON_LMASK) != 0;
            bool r_now = (mbtns & SDL_BUTTON_RMASK) != 0;
            s.lclick = l_now && !g_edge.prev_lbtn;
            s.rclick = r_now && !g_edge.prev_rbtn;
            g_edge.prev_lbtn = l_now;
            g_edge.prev_rbtn = r_now;
        }
    }
    s.wheel = g_mouse_wheel_steps.exchange(0, std::memory_order_relaxed);

    g_edge.cached = s;
    return g_edge.cached;
}

// Helper: map current left-column tab + subtab to kTabs index (0=Graphics & Fixes, 1=Combat & Cheats, 2=Player & Tools)
int get_active_custom_tab_index(uint32_t left_cursor) {
    if (left_cursor == kGraphicsTabIndex) return 0; // Scarborough Fixes inside native Graphics tab
    return (g_scarb_subtab == 0) ? 1 : 2;           // Combat & Cheats / Player & Tools inside Scarborough tab
}

void select_options_tab(CpuCtx* ctx, uint32_t opt_this, uint32_t new_tab) {
    uint8_t* mem = ctx->mem;
    uint32_t prev = rd32(mem, opt_this + 0x60u);
    wr32(mem, opt_this + 0x64u, prev);
    wr32(mem, opt_this + 0x60u, new_tab);
    g_opt_cursor = new_tab;
    if (new_tab != kGraphicsTabIndex) {
        g_gfx_subtab = 0;
    }

    call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CURSOR });
    call_thiscall(ctx, VA_OPT_REFRESH_LEFT, opt_this);
    if (new_tab == kScarboroughTabIndex) {
        // Hide both native left-tab highlight sprite slots & clear native description text
        call_thiscall(ctx, VA_OPT_HIDE_SPRITE, opt_this, { 4u });
        call_thiscall(ctx, VA_OPT_HIDE_SPRITE, opt_this, { 6u });
        call_thiscall(ctx, VA_OPT_HIDE_DESC, VA_OPT_DESC_MGR);
        // Cleanly destroy any active native right sub-panel without spawning an invalid ID
        call_cdecl(ctx, VA_OPT_DESTROY_OBJ, { opt_this + 0x8cu });
    } else if (new_tab == kGraphicsTabIndex && g_gfx_subtab == 1) {
        call_thiscall(ctx, VA_OPT_HIDE_DESC, VA_OPT_DESC_MGR);
        call_cdecl(ctx, VA_OPT_DESTROY_OBJ, { opt_this + 0x8cu });
    } else {
        // Destroys old [opt+0x8c] and spawns the selected native sub-panel (0..5)
        call_thiscall(ctx, VA_OPT_SPAWN_RIGHT, opt_this);
    }
}

void enter_custom_panel(CpuCtx* ctx, uint32_t opt_this) {
    call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CONFIRM });
    call_thiscall(ctx, VA_OPT_ENTER_SUB, VA_OPT_CLOSE_MGR);
    call_thiscall(ctx, VA_OPT_DIM_LEFT, opt_this, { 0u });
    call_thiscall(ctx, VA_OPT_HIDE_DESC, VA_OPT_DESC_MGR);
    call_thiscall(ctx, VA_OPT_PROMPT_SUB, VA_OPT_PROMPT_MGR);
    call_cdecl(ctx, VA_OPT_DESTROY_OBJ, { opt_this + 0x8cu });
    call_thiscall(ctx, VA_OPT_SET_STATE, opt_this, { 2u, 0u, 0u, 0u });
    g_opt_state          = 2u;
    g_opt_in_custom_pane = true;
    g_state_change_frame = g_frame_counter;
}

void exit_custom_panel_to_left(CpuCtx* ctx, uint32_t opt_this, bool play_cancel_sfx) {
    if (play_cancel_sfx) {
        call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CANCEL });
    }
    uint32_t cur = rd32(ctx->mem, opt_this + 0x60u);
    call_thiscall(ctx, VA_OPT_PROMPT_MAIN, VA_OPT_PROMPT_MGR);
    call_thiscall(ctx, VA_OPT_REFRESH_LEFT, opt_this);
    if (cur == kScarboroughTabIndex) {
        call_thiscall(ctx, VA_OPT_HIDE_SPRITE, opt_this, { 4u });
        call_thiscall(ctx, VA_OPT_HIDE_SPRITE, opt_this, { 6u });
        call_thiscall(ctx, VA_OPT_HIDE_DESC, VA_OPT_DESC_MGR);
    } else if (cur == kGraphicsTabIndex) {
        if (g_gfx_subtab == 1) {
            call_thiscall(ctx, VA_OPT_HIDE_DESC, VA_OPT_DESC_MGR);
        } else {
            call_thiscall(ctx, VA_OPT_SPAWN_RIGHT, opt_this);
        }
    }
    call_thiscall(ctx, VA_OPT_EXIT_SUB, VA_OPT_CLOSE_MGR);
    call_thiscall(ctx, VA_OPT_SET_STATE, opt_this, { 1u, 1u, 0u, 0u });
    g_opt_state          = 1u;
    g_opt_in_custom_pane = false;
    g_state_change_frame = g_frame_counter;
}

void clamp_scroll_for_tab(int t) {
    const TabDef& tab = kTabs[t];
    int& cur = g_cursor[t];
    int& scr = g_scroll[t];
    cur = std::clamp(cur, 0, tab.count - 1);
    if (cur < scr) scr = cur;
    if (cur >= scr + kVisibleRows) scr = cur - kVisibleRows + 1;
    scr = std::clamp(scr, 0, std::max(0, tab.count - kVisibleRows));
}

// Switch between Game Graphics (0) and Scarborough Fixes (1) inside native Graphics tab (cursor == 5)
void set_graphics_subtab(CpuCtx* ctx, uint32_t opt_this, int new_subtab, bool in_state2) {
    if (g_gfx_subtab == new_subtab) return;
    g_gfx_subtab = new_subtab;
    call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CURSOR });
    if (new_subtab == 1) {
        // Switch to Scarborough Fixes: destroy native Graphics panel & clear its description
        call_cdecl(ctx, VA_OPT_DESTROY_OBJ, { opt_this + 0x8cu });
        call_thiscall(ctx, VA_OPT_HIDE_DESC, VA_OPT_DESC_MGR);
        wr32(ctx->mem, VA_MOUSE_TABLE, 0u);
        wr32(ctx->mem, VA_MOUSE_OWNER, 0u);
        clamp_scroll_for_tab(0);
        g_opt_in_custom_pane = in_state2;
    } else {
        // Switch back to Bayonetta's native Game Graphics panel
        g_opt_in_custom_pane = false;
        call_thiscall(ctx, VA_OPT_SPAWN_RIGHT, opt_this);
        if (in_state2) {
            call_thiscall(ctx, VA_OPT_SET_STATE, opt_this, { 2u, 0u, 0u, 0u });
        } else {
            call_thiscall(ctx, VA_OPT_REFRESH_LEFT, opt_this);
        }
    }
    g_state_change_frame = g_frame_counter;
}

// State 0: Init / Load (0x00b3dc00)
void hook_options_state0(CpuCtx* ctx) {
    uint32_t opt_this = ctx->ecx;
    g_opt_this           = opt_this;
    g_opt_state          = 0u;
    g_opt_in_custom_pane = false;
    g_gfx_subtab         = 0;
    g_options_seen_frame = g_frame_counter;

    call_thiscall(ctx, VA_OPTIONS_INIT_FN, opt_this);

    if (ctx && ctx->mem && is_valid_guest_ptr(opt_this)) {
        g_opt_cursor  = rd32(ctx->mem, opt_this + 0x60u);
        uint32_t lay  = rd32(ctx->mem, opt_this + 0x88u);
        uint32_t rdy  = rd32(ctx->mem, opt_this + 0x84u);
        g_opt_visible = (lay != 0 && rdy != 0);
        g_opt_alpha   = g_opt_visible ? std::min(1.0f, g_opt_alpha + 0.16f) : 0.0f;
    }
    ctx->esp += 4u;
}

// State 1: Left Category List Select (0x00b3dff0) — Tabs 0..5 + Embedded Tab 6 (Scarborough)
void hook_options_state1(CpuCtx* ctx) {
    uint32_t opt_this = ctx->ecx;
    uint8_t* mem      = ctx->mem;
    g_opt_this           = opt_this;
    g_opt_state          = 1u;
    g_opt_in_custom_pane = false;
    g_options_seen_frame = g_frame_counter;
    g_opt_alpha          = std::min(1.0f, g_opt_alpha + 0.16f);

    uint32_t lay      = rd32(mem, opt_this + 0x88u);
    uint32_t ready    = rd32(mem, opt_this + 0x84u);
    uint32_t substate = rd32(mem, opt_this + 0x24u);
    uint32_t cur      = rd32(mem, opt_this + 0x60u);
    bool input_en     = (rd32(mem, opt_this + 0x68u) != 0);
    g_opt_visible     = (lay != 0 && ready != 0);
    g_opt_cursor      = cur;

    if (cur != kGraphicsTabIndex) {
        g_gfx_subtab = 0;
    }

    const OptionsInputSnapshot& in = poll_options_input(mem);

    // Case A: Native Graphics Tab (5) while previewing Scarborough Fixes sub-tab (g_gfx_subtab == 1)
    if (cur == kGraphicsTabIndex && g_gfx_subtab == 1) {
        wr32(mem, VA_MOUSE_TABLE, 0u);
        wr32(mem, VA_MOUSE_OWNER, 0u);
        wr32(mem, opt_this + 0x64u, kGraphicsTabIndex);

        if (g_frame_counter == g_state_change_frame) {
            ctx->esp += 4u;
            return;
        }

        bool click_back = in.lclick && pt_in_rect(in.mx, in.my, kBackBtnX0, kBackBtnY0, kBackBtnX1, kBackBtnY1);
        if (ready != 0 && input_en && (in.cancel || in.rclick || click_back)) {
            g_gfx_subtab = 0;
            call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CANCEL });
            call_thiscall(ctx, VA_OPT_SET_STATE, opt_this, { 3u, 0u, 0u, 0u });
            g_opt_state          = 3u;
            g_state_change_frame = g_frame_counter;
            ctx->esp += 4u;
            return;
        }

        if (input_en) {
            if (in.up) {
                select_options_tab(ctx, opt_this, kGraphicsTabIndex - 1u);
                g_state_change_frame = g_frame_counter;
                ctx->esp += 4u;
                return;
            }
            if (in.down) {
                select_options_tab(ctx, opt_this, kScarboroughTabIndex);
                g_state_change_frame = g_frame_counter;
                ctx->esp += 4u;
                return;
            }
            if (in.cat_l || in.cat_r) {
                set_graphics_subtab(ctx, opt_this, 0, false);
                ctx->esp += 4u;
                return;
            }
            if (in.confirm || in.right) {
                enter_custom_panel(ctx, opt_this);
                ctx->esp += 4u;
                return;
            }
            // Mouse hover/click on left tabs 0..4 or 6
            for (uint32_t i = 0; i < kNativeTabCount; ++i) {
                if (i == kGraphicsTabIndex) continue;
                float ty0 = kLeftTabY0 + static_cast<float>(i) * kLeftTabPitch;
                if (pt_in_rect(in.mx, in.my, kLeftTabHitX0, ty0, kLeftTabHitX1, ty0 + kLeftTabPitch)) {
                    if (in.moved || in.lclick) {
                        select_options_tab(ctx, opt_this, i);
                        if (in.lclick) {
                            call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CONFIRM });
                            call_thiscall(ctx, VA_OPT_SET_STATE, opt_this, { 2u, 0u, 0u, 0u });
                        }
                        g_state_change_frame = g_frame_counter;
                        ctx->esp += 4u;
                        return;
                    }
                }
            }
            if (pt_in_rect(in.mx, in.my, kLeftTabHitX0, kScarbTabY0, kLeftTabHitX1, kScarbTabY1)) {
                if (in.moved || in.lclick) {
                    select_options_tab(ctx, opt_this, kScarboroughTabIndex);
                    if (in.lclick) enter_custom_panel(ctx, opt_this);
                    else g_state_change_frame = g_frame_counter;
                    ctx->esp += 4u;
                    return;
                }
            }
            if (in.lclick) {
                float half_w = kRightW * 0.5f;
                // Click Game Graphics sub-tab -> switch back to native Game Graphics
                if (pt_in_rect(in.mx, in.my, kRightX0, kGfxSubTabY0, kRightX0 + half_w, kGfxSubTabY0 + kSubTabH)) {
                    set_graphics_subtab(ctx, opt_this, 0, false);
                    ctx->esp += 4u;
                    return;
                }
                // Click Scarborough Fixes sub-tab or Graphics left tab -> enter State 2
                float gfx_y0 = kLeftTabY0 + static_cast<float>(kGraphicsTabIndex) * kLeftTabPitch;
                if (pt_in_rect(in.mx, in.my, kRightX0 + half_w, kGfxSubTabY0, kRightX1, kGfxSubTabY0 + kSubTabH) ||
                    pt_in_rect(in.mx, in.my, kLeftTabHitX0, gfx_y0, kLeftTabHitX1, gfx_y0 + kLeftTabPitch)) {
                    enter_custom_panel(ctx, opt_this);
                    ctx->esp += 4u;
                    return;
                }
                // Click directly on a previewed setting row -> focus it in State 2
                const TabDef& tab = kTabs[0];
                int vis = std::min(kVisibleRows, tab.count - g_scroll[0]);
                for (int i = 0; i < vis; ++i) {
                    float ry0 = kGfxListY0 + i * kRowH;
                    if (pt_in_rect(in.mx, in.my, kRightX0, ry0, kRightX1, ry0 + kRowH)) {
                        g_cursor[0] = g_scroll[0] + i;
                        enter_custom_panel(ctx, opt_this);
                        ctx->esp += 4u;
                        return;
                    }
                }
            }
        }
        ctx->esp += 4u;
        return;
    }

    // Case B: One of Bayonetta's 6 native tabs (0..5) is selected (with Graphics on native subtab 0)
    if (cur < kScarboroughTabIndex) {
        if (substate == 1u && input_en && g_frame_counter > g_state_change_frame) {
            // Down from Tab 5 (Graphics) moves seamlessly onto embedded Tab 6 (Scarborough)
            if (cur == kNativeTabCount - 1u && in.down) {
                select_options_tab(ctx, opt_this, kScarboroughTabIndex);
                g_state_change_frame = g_frame_counter;
                ctx->esp += 4u;
                return;
            }
            // Inside Graphics tab (5) State 1: Q/E/LB/RB or clicking Scarborough Fixes switches sub-tab
            if (cur == kGraphicsTabIndex) {
                if (in.cat_l || in.cat_r) {
                    set_graphics_subtab(ctx, opt_this, 1, false);
                    ctx->esp += 4u;
                    return;
                }
                float half_w = kRightW * 0.5f;
                if (in.lclick && pt_in_rect(in.mx, in.my, kRightX0 + half_w, kGfxSubTabY0, kRightX1, kGfxSubTabY0 + kSubTabH)) {
                    g_gfx_subtab = 1;
                    clamp_scroll_for_tab(0);
                    enter_custom_panel(ctx, opt_this);
                    ctx->esp += 4u;
                    return;
                }
            }
            // Mouse hover or click on embedded Tab 6 (Scarborough)
            if (pt_in_rect(in.mx, in.my, kLeftTabHitX0, kScarbTabY0, kLeftTabHitX1, kScarbTabY1)) {
                if (in.moved || in.lclick) {
                    select_options_tab(ctx, opt_this, kScarboroughTabIndex);
                    if (in.lclick) {
                        enter_custom_panel(ctx, opt_this);
                    } else {
                        g_state_change_frame = g_frame_counter;
                    }
                    ctx->esp += 4u;
                    return;
                }
            }
        }
        // Run Bayonetta's native State 1 untouched for Tabs 0..5
        call_thiscall(ctx, VA_OPTIONS_SELECT_FN, opt_this);
        g_opt_cursor = rd32(mem, opt_this + 0x60u);
        ctx->esp += 4u;
        return;
    }

    // Case C: Embedded Tab 6 (Scarborough) is highlighted in the left column
    wr32(mem, VA_MOUSE_TABLE, 0u);
    wr32(mem, VA_MOUSE_OWNER, 0u);
    wr32(mem, opt_this + 0x64u, kScarboroughTabIndex);

    if (g_frame_counter == g_state_change_frame) {
        ctx->esp += 4u;
        return;
    }

    // Cancel (Esc / B / Right Click / Back button click) exits native Options menu cleanly
    bool click_back = in.lclick && pt_in_rect(in.mx, in.my, kBackBtnX0, kBackBtnY0, kBackBtnX1, kBackBtnY1);
    if (ready != 0 && input_en && (in.cancel || in.rclick || click_back)) {
        call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CANCEL });
        call_thiscall(ctx, VA_OPT_SET_STATE, opt_this, { 3u, 0u, 0u, 0u });
        g_opt_state          = 3u;
        g_state_change_frame = g_frame_counter;
        ctx->esp += 4u;
        return;
    }

    if (input_en) {
        // Up returns smoothly to native Tab 5 (Graphics)
        if (in.up) {
            select_options_tab(ctx, opt_this, kNativeTabCount - 1u);
            g_state_change_frame = g_frame_counter;
            ctx->esp += 4u;
            return;
        }

        // Q/E/LB/RB toggles Scarborough preview sub-tab (Combat & Cheats / Player & Tools)
        if (in.cat_l || in.cat_r) {
            g_scarb_subtab = 1 - g_scarb_subtab;
            clamp_scroll_for_tab(get_active_custom_tab_index(kScarboroughTabIndex));
            call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CURSOR });
            ctx->esp += 4u;
            return;
        }

        // Confirm / Right enters State 2 (editing inside the Scarborough right-hand pane)
        if (in.confirm || in.right) {
            enter_custom_panel(ctx, opt_this);
            ctx->esp += 4u;
            return;
        }

        // Mouse hover/click on native Tabs 0..5 returns seamlessly to that native tab
        for (uint32_t i = 0; i < kNativeTabCount; ++i) {
            float ty0 = kLeftTabY0 + static_cast<float>(i) * kLeftTabPitch;
            float ty1 = ty0 + kLeftTabPitch;
            if (pt_in_rect(in.mx, in.my, kLeftTabHitX0, ty0, kLeftTabHitX1, ty1)) {
                if (in.moved || in.lclick) {
                    select_options_tab(ctx, opt_this, i);
                    if (in.lclick) {
                        call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CONFIRM });
                        call_thiscall(ctx, VA_OPT_SET_STATE, opt_this, { 2u, 0u, 0u, 0u });
                    }
                    g_state_change_frame = g_frame_counter;
                    ctx->esp += 4u;
                    return;
                }
            }
        }

        // Clicking on Tab 6 or anywhere in the Scarborough right-hand preview pane enters State 2
        if (in.lclick) {
            if (pt_in_rect(in.mx, in.my, kLeftTabHitX0, kScarbTabY0, kLeftTabHitX1, kScarbTabY1)) {
                enter_custom_panel(ctx, opt_this);
                ctx->esp += 4u;
                return;
            }
            float half_w = kRightW * 0.5f;
            for (int t = 0; t < 2; ++t) {
                float sx0 = kRightX0 + t * half_w;
                if (pt_in_rect(in.mx, in.my, sx0, kScarbSubTabY0, sx0 + half_w, kScarbSubTabY0 + kSubTabH)) {
                    g_scarb_subtab = t;
                    clamp_scroll_for_tab(get_active_custom_tab_index(kScarboroughTabIndex));
                    enter_custom_panel(ctx, opt_this);
                    ctx->esp += 4u;
                    return;
                }
            }
            int tab_idx = get_active_custom_tab_index(kScarboroughTabIndex);
            const TabDef& tab = kTabs[tab_idx];
            int vis = std::min(kVisibleRows, tab.count - g_scroll[tab_idx]);
            for (int i = 0; i < vis; ++i) {
                float ry0 = kScarbListY0 + i * kRowH;
                if (pt_in_rect(in.mx, in.my, kRightX0, ry0, kRightX1, ry0 + kRowH)) {
                    g_cursor[tab_idx] = g_scroll[tab_idx] + i;
                    enter_custom_panel(ctx, opt_this);
                    ctx->esp += 4u;
                    return;
                }
            }
        }
    }

    ctx->esp += 4u;
}

// State 2: Editing Right Sub-Panel (0x00b3de20)
void hook_options_state2(CpuCtx* ctx) {
    uint32_t opt_this = ctx->ecx;
    uint8_t* mem      = ctx->mem;
    g_opt_this           = opt_this;
    g_opt_state          = 2u;
    g_options_seen_frame = g_frame_counter;
    g_opt_alpha          = 1.0f;

    uint32_t lay = rd32(mem, opt_this + 0x88u);
    uint32_t rdy = rd32(mem, opt_this + 0x84u);
    uint32_t cur = rd32(mem, opt_this + 0x60u);
    g_opt_visible = (lay != 0 && rdy != 0);
    g_opt_cursor  = cur;

    const OptionsInputSnapshot& in = poll_options_input(mem);

    // Native Tabs 0..4 always run Bayonetta's original sub-panel untouched
    if (cur < kGraphicsTabIndex) {
        g_opt_in_custom_pane = false;
        call_thiscall(ctx, VA_OPTIONS_SUBPANEL_FN, opt_this);
        ctx->esp += 4u;
        return;
    }

    // Native Graphics Tab (5) on Game Graphics sub-tab (0): run Bayonetta's native Graphics panel,
    // and allow Q/E/LB/RB or clicking "Scarborough Fixes" when not in a confirmation modal!
    if (cur == kGraphicsTabIndex && g_gfx_subtab == 0) {
        g_opt_in_custom_pane = false;
        if (g_frame_counter > g_state_change_frame) {
            uint32_t sub = rd32(mem, opt_this + 0x8cu);
            bool gfx_browsing = is_valid_guest_ptr(sub) && rd32(mem, sub + 0x20u) == 2u;
            if (gfx_browsing) {
                float half_w = kRightW * 0.5f;
                bool click_fixes = in.lclick &&
                                   pt_in_rect(in.mx, in.my, kRightX0 + half_w, kGfxSubTabY0, kRightX1, kGfxSubTabY0 + kSubTabH);
                if (in.cat_l || in.cat_r || click_fixes) {
                    set_graphics_subtab(ctx, opt_this, 1, true);
                    ctx->esp += 4u;
                    return;
                }
            }
        }
        call_thiscall(ctx, VA_OPTIONS_SUBPANEL_FN, opt_this);
        ctx->esp += 4u;
        return;
    }

    // Focus is inside a Scarborough-rendered right pane:
    //   - cur == 5 (Graphics) with g_gfx_subtab == 1 -> kTabs[0] (Graphics & Fixes)
    //   - cur == 6 (Scarborough)                     -> kTabs[1..2] (Combat & Cheats / Player & Tools)
    const bool in_gfx_fixes = (cur == kGraphicsTabIndex);
    const float sub_y0      = in_gfx_fixes ? kGfxSubTabY0 : kScarbSubTabY0;
    const float list_y0     = in_gfx_fixes ? kGfxListY0   : kScarbListY0;
    g_opt_in_custom_pane    = true;
    wr32(mem, VA_MOUSE_TABLE, 0u);
    wr32(mem, VA_MOUSE_OWNER, 0u);

    // Honor native forced-close requests (e.g. closing Pause menu via Start)
    if (call_thiscall(ctx, VA_OPT_CHECK_CLOSE, VA_OPT_CLOSE_MGR) != 0) {
        g_gfx_subtab = 0;
        call_thiscall(ctx, VA_OPT_EXIT_SUB, VA_OPT_CLOSE_MGR);
        call_thiscall(ctx, VA_OPT_SET_STATE, opt_this, { 3u, 0u, 0u, 0u });
        g_opt_in_custom_pane = false;
        g_opt_state          = 3u;
        g_state_change_frame = g_frame_counter;
        ctx->esp += 4u;
        return;
    }

    if (g_frame_counter == g_state_change_frame) {
        ctx->esp += 4u;
        return;
    }

    // Back / Esc / B / Right Click / Back button returns focus to the left column
    bool click_back = in.lclick && pt_in_rect(in.mx, in.my, kBackBtnX0, kBackBtnY0, kBackBtnX1, kBackBtnY1);
    if (in.cancel || in.rclick || click_back) {
        if (in_gfx_fixes) g_gfx_subtab = 0;
        exit_custom_panel_to_left(ctx, opt_this, true);
        ctx->esp += 4u;
        return;
    }

    // Clicking another left tab switches cleanly back to State 1 on that tab
    if (in.lclick) {
        for (uint32_t i = 0; i < kNativeTabCount; ++i) {
            if (i == cur) continue;
            float ty0 = kLeftTabY0 + static_cast<float>(i) * kLeftTabPitch;
            if (pt_in_rect(in.mx, in.my, kLeftTabHitX0, ty0, kLeftTabHitX1, ty0 + kLeftTabPitch)) {
                g_gfx_subtab = 0;
                exit_custom_panel_to_left(ctx, opt_this, false);
                select_options_tab(ctx, opt_this, i);
                ctx->esp += 4u;
                return;
            }
        }
        if (cur != kScarboroughTabIndex &&
            pt_in_rect(in.mx, in.my, kLeftTabHitX0, kScarbTabY0, kLeftTabHitX1, kScarbTabY1)) {
            g_gfx_subtab = 0;
            exit_custom_panel_to_left(ctx, opt_this, false);
            select_options_tab(ctx, opt_this, kScarboroughTabIndex);
            ctx->esp += 4u;
            return;
        }
    }

    // Sub-tab switching (Q / E / Tab / LB / RB or clicking the 2-tab bar)
    const float half_w = kRightW * 0.5f;
    if (in_gfx_fixes) {
        bool click_game_gfx = in.lclick && pt_in_rect(in.mx, in.my, kRightX0, sub_y0, kRightX0 + half_w, sub_y0 + kSubTabH);
        if (in.cat_l || in.cat_r || click_game_gfx) {
            set_graphics_subtab(ctx, opt_this, 0, true);
            ctx->esp += 4u;
            return;
        }
    } else {
        if (in.cat_l || in.cat_r) {
            g_scarb_subtab = 1 - g_scarb_subtab;
            clamp_scroll_for_tab(get_active_custom_tab_index(cur));
            call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CURSOR });
        }
        if (in.lclick) {
            for (int t = 0; t < 2; ++t) {
                float sx0 = kRightX0 + t * half_w;
                if (pt_in_rect(in.mx, in.my, sx0, sub_y0, sx0 + half_w, sub_y0 + kSubTabH)) {
                    if (g_scarb_subtab != t) {
                        g_scarb_subtab = t;
                        clamp_scroll_for_tab(get_active_custom_tab_index(cur));
                        call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CURSOR });
                    }
                    ctx->esp += 4u;
                    return;
                }
            }
        }
    }

    const int tab_idx = get_active_custom_tab_index(cur);
    const TabDef& tab = kTabs[tab_idx];
    int& row_cur = g_cursor[tab_idx];
    int& row_scr = g_scroll[tab_idx];

    // Up / Down navigation (native Bayonetta repeat)
    if (in.up) {
        row_cur = (row_cur - 1 + tab.count) % tab.count;
        call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CURSOR });
    } else if (in.down) {
        row_cur = (row_cur + 1) % tab.count;
        call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CURSOR });
    }

    // Mouse wheel scroll
    if (in.wheel != 0 && tab.count > kVisibleRows) {
        int max_scr = std::max(0, tab.count - kVisibleRows);
        int next_scr = std::clamp(row_scr - in.wheel, 0, max_scr);
        if (next_scr != row_scr) {
            row_scr = next_scr;
            row_cur = std::clamp(row_cur, row_scr, row_scr + kVisibleRows - 1);
            call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CURSOR });
        }
    }

    clamp_scroll_for_tab(tab_idx);

    // Mouse hover & click on visible rows
    int vis = std::min(kVisibleRows, tab.count - row_scr);
    for (int i = 0; i < vis; ++i) {
        float ry0 = list_y0 + i * kRowH;
        if (pt_in_rect(in.mx, in.my, kRightX0, ry0, kRightX1, ry0 + kRowH)) {
            int idx = row_scr + i;
            if (in.moved && row_cur != idx) {
                row_cur = idx;
                call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CURSOR });
            }
            if (in.lclick) {
                row_cur = idx;
                const MenuItemDef& clicked = tab.items[row_cur];
                clicked.adjust(0);
                call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CONFIRM });
                ctx->esp += 4u;
                return;
            }
            break;
        }
    }

    // Left / Right / Confirm value adjustment
    const MenuItemDef& item = tab.items[row_cur];
    if (in.left && !item.is_action) {
        item.adjust(-1);
        call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CURSOR });
    } else if (in.right && !item.is_action) {
        item.adjust(+1);
        call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CURSOR });
    } else if (in.confirm) {
        item.adjust(0);
        call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CONFIRM });
    }

    ctx->esp += 4u;
}

// State 3: Fade Out / Close (0x00b3d940)
void hook_options_state3(CpuCtx* ctx) {
    uint32_t opt_this = ctx->ecx;
    g_opt_this           = opt_this;
    g_opt_state          = 3u;
    g_opt_in_custom_pane = false;
    g_options_seen_frame = g_frame_counter;

    call_thiscall(ctx, VA_OPTIONS_EXIT_FN, opt_this);

    if (ctx && ctx->mem && is_valid_guest_ptr(opt_this)) {
        uint32_t lay = rd32(ctx->mem, opt_this + 0x88u);
        if (lay == 0) {
            g_opt_visible = false;
            g_opt_alpha   = 0.0f;
            g_gfx_subtab  = 0;
        } else {
            g_opt_alpha = std::clamp(rdf32(ctx->mem, opt_this + 0x98u), 0.0f, 1.0f);
        }
    }
    ctx->esp += 4u;
}

// State 4: Done (0x00b3dae0)
void hook_options_state4(CpuCtx* ctx) {
    g_opt_state          = 4u;
    g_opt_visible        = false;
    g_opt_in_custom_pane = false;
    g_gfx_subtab         = 0;
    g_opt_alpha          = 0.0f;
    call_thiscall(ctx, VA_OPTIONS_DONE_FN, ctx->ecx);
    ctx->esp += 4u;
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

    // 12. Room Jump (SCARBOROUGH_ROOM_JUMP), fired once
    if (g_room_jump_room >= 0 && !(rd32(mem, VA_FLAG_SYSTEM) & FLAG_SYSTEM_PAUSED) &&
        rd32(mem, VA_SCENE_MGR + 0x20u) == SCENE_STATE_RUNNING) {
        call_thiscall(ctx, VA_ROOM_JUMP_FN, VA_SCENE_MGR,
                      { static_cast<uint32_t>(g_room_jump_room), g_room_jump_phase, 0u });
        std::fprintf(stderr, "[mods] room jump -> r%03x phase %u\n",
                     static_cast<uint32_t>(g_room_jump_room), g_room_jump_phase);
        g_room_jump_room = -1;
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

inline uint32_t scale_alpha(uint32_t rgba, float factor) {
    uint8_t a = static_cast<uint8_t>(rgba >> 24);
    uint8_t na = static_cast<uint8_t>(std::clamp(static_cast<float>(a) * factor, 0.0f, 255.0f));
    return (rgba & 0x00FFFFFFu) | (static_cast<uint32_t>(na) << 24);
}

struct UiBuilder {
    std::vector<NativeUiVertex>& verts;
    float fb_w, fb_h;
    UiViewport vp;
    float alpha = 1.0f;

    UiBuilder(std::vector<NativeUiVertex>& v, uint32_t w, uint32_t h, float master_alpha)
        : verts(v),
          fb_w(static_cast<float>(w)),
          fb_h(static_cast<float>(h)),
          vp(compute_ui_viewport(static_cast<float>(w), static_cast<float>(h))),
          alpha(std::clamp(master_alpha, 0.0f, 1.0f)) {}

    float to_ndc_x(float vx) const { return ((vp.ox + vx * vp.sx) / fb_w) * 2.0f - 1.0f; }
    float to_ndc_y(float vy) const { return ((vp.oy + vy * vp.sy) / fb_h) * 2.0f - 1.0f; }

    void quad_raw(float nx0, float ny0, float nx1, float ny1,
                  float u0, float v0, float u1, float v1,
                  uint32_t c_tl, uint32_t c_tr, uint32_t c_bl, uint32_t c_br,
                  uint32_t textured) {
        c_tl = scale_alpha(c_tl, alpha);
        c_tr = scale_alpha(c_tr, alpha);
        c_bl = scale_alpha(c_bl, alpha);
        c_br = scale_alpha(c_br, alpha);
        NativeUiVertex tl{ nx0, ny0, u0, v0, c_tl, textured };
        NativeUiVertex tr{ nx1, ny0, u1, v0, c_tr, textured };
        NativeUiVertex bl{ nx0, ny1, u0, v1, c_bl, textured };
        NativeUiVertex br{ nx1, ny1, u1, v1, c_br, textured };
        verts.push_back(tl); verts.push_back(tr); verts.push_back(br);
        verts.push_back(tl); verts.push_back(br); verts.push_back(bl);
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

    // Soft horizontally feathered band (transparent -> center_col -> transparent)
    void rect_feathered_h(float x, float y, float w, float h, uint32_t center_col) {
        uint32_t edge_col = center_col & 0x00FFFFFFu;
        float half = w * 0.5f;
        rect_grad_h(x,        y, half, h, edge_col, center_col);
        rect_grad_h(x + half, y, half, h, center_col, edge_col);
    }

    void border(float x, float y, float w, float h, float t, uint32_t col) {
        rect(x, y, w, t, col);
        rect(x, y + h - t, w, t, col);
        rect(x, y + t, t, h - 2.0f * t, col);
        rect(x + w - t, y + t, t, h - 2.0f * t, col);
    }

    void diamond(float cx, float cy, float r, uint32_t col) {
        uint32_t c = scale_alpha(col, alpha);
        float x0 = to_ndc_x(cx),     y0 = to_ndc_y(cy - r);
        float x1 = to_ndc_x(cx + r), y1 = to_ndc_y(cy);
        float x2 = to_ndc_x(cx),     y2 = to_ndc_y(cy + r);
        float x3 = to_ndc_x(cx - r), y3 = to_ndc_y(cy);
        NativeUiVertex top{ x0, y0, 0, 0, c, 0 };
        NativeUiVertex rgt{ x1, y1, 0, 0, c, 0 };
        NativeUiVertex bot{ x2, y2, 0, 0, c, 0 };
        NativeUiVertex lft{ x3, y3, 0, 0, c, 0 };
        verts.push_back(top); verts.push_back(rgt); verts.push_back(bot);
        verts.push_back(top); verts.push_back(bot); verts.push_back(lft);
    }

    void tri(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t col) {
        uint32_t c = scale_alpha(col, alpha);
        verts.push_back(NativeUiVertex{ to_ndc_x(x0), to_ndc_y(y0), 0, 0, c, 0 });
        verts.push_back(NativeUiVertex{ to_ndc_x(x1), to_ndc_y(y1), 0, 0, c, 0 });
        verts.push_back(NativeUiVertex{ to_ndc_x(x2), to_ndc_y(y2), 0, 0, c, 0 });
    }

    void line_seg(float x0, float y0, float x1, float y1, float thickness, uint32_t col) {
        float dx = x1 - x0;
        float dy = y1 - y0;
        float len = std::sqrt(dx * dx + dy * dy);
        if (len < 0.001f) return;
        float nx = (-dy / len) * (thickness * 0.5f);
        float ny = ( dx / len) * (thickness * 0.5f);
        uint32_t c = scale_alpha(col, alpha);
        NativeUiVertex a{ to_ndc_x(x0 + nx), to_ndc_y(y0 + ny), 0, 0, c, 0 };
        NativeUiVertex b{ to_ndc_x(x1 + nx), to_ndc_y(y1 + ny), 0, 0, c, 0 };
        NativeUiVertex d{ to_ndc_x(x1 - nx), to_ndc_y(y1 - ny), 0, 0, c, 0 };
        NativeUiVertex e{ to_ndc_x(x0 - nx), to_ndc_y(y0 - ny), 0, 0, c, 0 };
        verts.push_back(a); verts.push_back(b); verts.push_back(d);
        verts.push_back(a); verts.push_back(d); verts.push_back(e);
    }

    // Crisp gothic Umbran Compass / 8-point Star Sigil icon matching Bayonetta's left-tab icon weight
    void draw_scarborough_icon_raw(float cx, float cy, float rx, float ry, uint32_t col) {
        constexpr int kSegs = 16;
        constexpr float kPi = 3.1415926535f;
        // Outer hollow medallion ring
        for (int i = 0; i < kSegs; ++i) {
            float a0 = (2.0f * kPi * i) / kSegs;
            float a1 = (2.0f * kPi * (i + 1)) / kSegs;
            line_seg(cx + std::cos(a0) * rx * 0.72f, cy + std::sin(a0) * ry * 0.72f,
                     cx + std::cos(a1) * rx * 0.72f, cy + std::sin(a1) * ry * 0.72f,
                     2.3f, col);
        }
        // 4 cardinal compass spikes (top, right, bottom, left)
        const float tip_x = rx * 1.04f, tip_y = ry * 1.04f;
        const float mid_x = rx * 0.24f, mid_y = ry * 0.24f;
        tri(cx, cy - tip_y, cx + mid_x, cy, cx - mid_x, cy, col);
        tri(cx, cy + tip_y, cx - mid_x, cy, cx + mid_x, cy, col);
        tri(cx + tip_x, cy, cx, cy + mid_y, cx, cy - mid_y, col);
        tri(cx - tip_x, cy, cx, cy - mid_y, cx, cy + mid_y, col);
        // 4 diagonal star needles
        const float diag = 0.70710678f;
        for (int s = 0; s < 4; ++s) {
            float sx_dir = (s == 0 || s == 3) ? 1.0f : -1.0f;
            float sy_dir = (s < 2) ? -1.0f : 1.0f;
            line_seg(cx + sx_dir * rx * 0.25f * diag, cy + sy_dir * ry * 0.25f * diag,
                     cx + sx_dir * rx * 0.90f * diag, cy + sy_dir * ry * 0.90f * diag,
                     2.4f, col);
        }
        // Hollow dark core jewel for gothic clockwork look
        diamond(cx, cy, 4.2f, pack_rgba(18, 12, 10, static_cast<uint8_t>(col >> 24)));
        diamond(cx, cy, 2.0f, col);
    }

    void draw_scarborough_icon(float cx, float cy, uint32_t col) {
        uint8_t a = static_cast<uint8_t>(col >> 24);
        uint32_t shadow = pack_rgba(0, 0, 0, static_cast<uint8_t>(a * 0.75f));
        draw_scarborough_icon_raw(cx + 1.6f, cy + 1.8f, 18.5f, 16.5f, shadow);
        draw_scarborough_icon_raw(cx,        cy,        18.5f, 16.5f, col);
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

    int text_wrapped(const char* s, float x, float y, float max_w, float line_h, float px_size, uint32_t col) {
        if (!s || !*s) return 0;
        std::istringstream iss(s);
        std::string word, line;
        int lines = 0;
        while (iss >> word) {
            std::string cand = line.empty() ? word : (line + " " + word);
            if (!line.empty() && measure_text(cand.c_str(), px_size) > max_w) {
                text(line.c_str(), x, y + lines * line_h, px_size, col);
                ++lines;
                line = word;
            } else {
                line = std::move(cand);
            }
        }
        if (!line.empty()) {
            text(line.c_str(), x, y + lines * line_h, px_size, col);
            ++lines;
        }
        return lines;
    }
};

} // namespace

// ============================================================================
// Public API
// ============================================================================

void mods_init(uint8_t* guest_mem) {
    load_settings();
    if (const char* rj = std::getenv("SCARBOROUGH_ROOM_JUMP")) {
        unsigned room = 0, phase = 0;
        if (std::sscanf(rj, "%x:%u", &room, &phase) >= 1) {
            g_room_jump_room  = room & 0xfffu;
            g_room_jump_phase = phase;
        }
    }
    build_font_atlas();

    if (guest_mem) {
        // Hook all 5 states of Bayonetta's native Options Menu (0x60300810 / 0x00f3e88c[0..4])
        struct OptHookDef {
            uint32_t    slot;
            uint32_t    expected_va;
            const char* name;
            HostFunc    fn;
        };
        static constexpr OptHookDef kOptHooks[5] = {
            { 0u, VA_OPTIONS_INIT_FN,     "scarborough_opt_state0", &hook_options_state0 },
            { 1u, VA_OPTIONS_SELECT_FN,   "scarborough_opt_state1", &hook_options_state1 },
            { 2u, VA_OPTIONS_SUBPANEL_FN, "scarborough_opt_state2", &hook_options_state2 },
            { 3u, VA_OPTIONS_EXIT_FN,     "scarborough_opt_state3", &hook_options_state3 },
            { 4u, VA_OPTIONS_DONE_FN,     "scarborough_opt_state4", &hook_options_state4 },
        };
        int hooked = 0;
        for (const auto& h : kOptHooks) {
            uint32_t table_va = VA_OPTIONS_STATE_TABLE + h.slot * 4u;
            uint32_t orig_fn  = rd32(guest_mem, table_va);
            if (orig_fn == h.expected_va) {
                uint32_t thunk = register_host_thunk(h.name, h.fn);
                wr32(guest_mem, table_va, thunk);
                ++hooked;
            }
        }
        if (hooked == 5) {
            std::fprintf(stderr, "[scarborough mods] Embedded Scarborough tab into native Options menu (0x%08x)\n",
                         VA_OPTIONS_STATE_TABLE);
        } else {
            std::fprintf(stderr, "[scarborough mods] Warning: hooked %d/5 native Options menu states\n", hooked);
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
    apply_engine_mods(ctx, fb_w, fb_h);
}

void mods_on_mouse_wheel(float delta_y) {
    if (delta_y > 0.1f)       g_mouse_wheel_steps.fetch_add(1, std::memory_order_relaxed);
    else if (delta_y < -0.1f) g_mouse_wheel_steps.fetch_sub(1, std::memory_order_relaxed);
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
    // Scarborough settings live directly inside Bayonetta's native Options menu;
    // never block Bayonetta's native input pipeline.
    return false;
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

    if (!mods_is_options_menu_active() || !g_opt_visible || g_opt_alpha <= 0.01f) {
        return;
    }

    UiBuilder ui(out_verts, fb_w, fb_h, g_opt_alpha);

    // Bayonetta Native Umbran Champagne-Bronze / Gold / Ivory Palette
    const uint32_t col_gold_bright   = pack_rgba(255, 232, 162, 255);
    const uint32_t col_gold_mid      = pack_rgba(218, 178, 102, 245);
    const uint32_t col_gold_dim      = pack_rgba(140, 108,  56, 200);
    const uint32_t col_native_tab    = pack_rgba(216, 178, 134, 242); // Matches unselected native tabs
    const uint32_t col_native_dim    = pack_rgba(179, 141, 103, 222); // Exact sampled State 2 dimmed tab RGB
    const uint32_t col_ivory         = pack_rgba(236, 228, 212, 242);
    const uint32_t col_ivory_soft    = pack_rgba(214, 206, 192, 210);
    const uint32_t col_pewter        = pack_rgba(156, 148, 138, 210);
    const uint32_t col_dim_txt       = pack_rgba(128, 120, 112, 155);

    const bool gfx_selected   = (g_opt_cursor == kGraphicsTabIndex);
    const bool scarb_selected = (g_opt_cursor == kScarboroughTabIndex);
    const bool in_state2      = (g_opt_state == 2u);
    const float pulse         = 0.86f + 0.14f * std::sin(static_cast<float>(g_frame_counter) * 0.09f);

    // ------------------------------------------------------------------------
    // 1. Left Category Column: Seamless Dark Panel Extension + 7th Native Tab ("Scarborough")
    //    Matches Bayonetta's 6 native tabs: icon cx=167, left-aligned text x=202.5, cy=494
    // ------------------------------------------------------------------------
    {
        // Softly feathered dark-obsidian extension beneath Bayonetta's left card (y=464..530)
        // so "Scarborough" sits naturally inside the dark rounded panel.
        const uint32_t card_dark = pack_rgba(14, 9, 8, 165);
        const uint32_t card_edge = pack_rgba(14, 9, 8, 0);
        const float ey0 = 464.0f, ey1 = 524.0f;
        // Core body
        ui.rect_grad_v(kLeftCardX0 + 10.0f, ey0, (kLeftCardX1 - kLeftCardX0) - 20.0f, ey1 - ey0,
                       pack_rgba(14, 9, 8, 95), card_dark);
        // Soft left & right vertical fades
        ui.rect_grad_h(kLeftCardX0 - 4.0f,  ey0, 14.0f, ey1 - ey0, card_edge, card_dark);
        ui.rect_grad_h(kLeftCardX1 - 10.0f, ey0, 14.0f, ey1 - ey0, card_dark, card_edge);
        // Rounded tapered bottom edge
        ui.rect_grad_v(kLeftCardX0 + 16.0f, ey1, (kLeftCardX1 - kLeftCardX0) - 32.0f, 10.0f, card_dark, card_edge);
    }

    const bool scarb_active_s2 = (scarb_selected && in_state2 && g_opt_in_custom_pane);
    uint32_t tab_col = col_native_tab;
    if (scarb_selected && !in_state2) {
        // Highlighted in left column (State 1): soft golden selection glow matching native highlight
        uint8_t glow_a = static_cast<uint8_t>(138.0f * pulse);
        ui.rect_feathered_h(kLeftTabHitX0 + 2.0f, kScarbTabY0 + 3.0f,
                            (kLeftTabHitX1 - kLeftTabHitX0) - 4.0f, (kScarbTabY1 - kScarbTabY0) - 6.0f,
                            pack_rgba(162, 114, 42, glow_a));
        ui.rect_feathered_h(kLeftTabHitX0 + 8.0f, kScarbTabY0 + 3.0f,
                            (kLeftTabHitX1 - kLeftTabHitX0) - 16.0f, 1.4f,
                            pack_rgba(250, 224, 146, static_cast<uint8_t>(215.0f * pulse)));
        ui.rect_feathered_h(kLeftTabHitX0 + 8.0f, kScarbTabY1 - 4.4f,
                            (kLeftTabHitX1 - kLeftTabHitX0) - 16.0f, 1.4f,
                            pack_rgba(216, 174, 88, static_cast<uint8_t>(190.0f * pulse)));
        tab_col = col_gold_bright;
    } else if (scarb_active_s2) {
        // Active tab indicator while editing Scarborough settings in State 2
        ui.rect_feathered_h(kLeftTabHitX0 + 6.0f, kScarbTabY0 + 5.0f,
                            (kLeftTabHitX1 - kLeftTabHitX0) - 12.0f, (kScarbTabY1 - kScarbTabY0) - 10.0f,
                            pack_rgba(132, 94, 38, 82));
        ui.rect_feathered_h(kLeftTabHitX0 + 18.0f, kScarbTabY1 - 5.0f,
                            (kLeftTabHitX1 - kLeftTabHitX0) - 36.0f, 1.4f, col_gold_mid);
        tab_col = col_gold_bright;
    } else if (in_state2) {
        // Dimmed in State 2 identically to the 6 native tabs above it
        tab_col = col_native_dim;
    }

    ui.draw_scarborough_icon(kLeftIconCx, kScarbTabCy, tab_col);
    ui.text("Scarborough", kLeftTextX, kScarbTabCy - 17.5f, 35.0f, tab_col);

    // ------------------------------------------------------------------------
    // Helper lambda to draw a clean 2-tab sub-category switcher bar
    // ------------------------------------------------------------------------
    auto draw_two_subtabs = [&](float y0, const char* label0, const char* label1, int active_idx, bool focused) {
        const float half_w = kRightW * 0.5f;
        const char* labels[2] = { label0, label1 };
        for (int t = 0; t < 2; ++t) {
            float tx = kRightX0 + t * half_w;
            bool active = (t == active_idx);
            if (active) {
                uint8_t fill_top = focused ? 105 : 58;
                uint8_t fill_bot = focused ? 138 : 74;
                ui.rect_grad_v(tx + 3.0f, y0, half_w - 6.0f, kSubTabH,
                               pack_rgba(128, 92, 36, fill_top), pack_rgba(74, 48, 22, fill_bot));
                ui.rect(tx + 12.0f, y0 + kSubTabH - 2.0f, half_w - 24.0f, 2.0f,
                        focused ? col_gold_bright : col_gold_mid);
                if (focused) {
                    ui.diamond(tx + 16.0f,          y0 + kSubTabH * 0.5f, 3.8f, col_gold_bright);
                    ui.diamond(tx + half_w - 16.0f, y0 + kSubTabH * 0.5f, 3.8f, col_gold_bright);
                }
            } else {
                ui.rect(tx + 3.0f, y0, half_w - 6.0f, kSubTabH, pack_rgba(18, 14, 24, focused ? 115 : 75));
                ui.rect(tx + 12.0f, y0 + kSubTabH - 1.0f, half_w - 24.0f, 1.0f, pack_rgba(140, 108, 56, 95));
            }
            uint32_t txt_c = active ? (focused ? col_gold_bright : col_gold_mid)
                                    : (focused ? col_pewter : col_dim_txt);
            ui.text_centered(labels[t], tx + half_w * 0.5f, y0 + 7.0f, 18.0f, txt_c);
        }
        ui.rect_feathered_h(kRightX0, y0 + kSubTabH + 4.0f, kRightW, 1.2f,
                            pack_rgba(208, 168, 86, focused ? 165 : 95));
    };

    // ------------------------------------------------------------------------
    // Helper lambda to draw a custom settings list (rows + scrollbar + toast + desc)
    // ------------------------------------------------------------------------
    auto draw_custom_list = [&](int tab_idx, float list_y0, bool focused,
                                const char* preview_l1, const char* preview_l2,
                                const char* focused_hint) {
        const TabDef& tab = kTabs[tab_idx];
        const int cur = std::clamp(g_cursor[tab_idx], 0, tab.count - 1);
        const int scr = std::clamp(g_scroll[tab_idx], 0, std::max(0, tab.count - kVisibleRows));
        const int vis = std::min(kVisibleRows, tab.count - scr);

        for (int i = 0; i < vis; ++i) {
            int idx = scr + i;
            const MenuItemDef& item = tab.items[idx];
            bool sel = focused && (idx == cur);
            float ry = list_y0 + i * kRowH;

            if (sel) {
                ui.rect_grad_h(kRightX0, ry + 1.0f, kRightW, kRowH - 3.0f,
                               pack_rgba(168, 120, 44, static_cast<uint8_t>(142.0f * pulse)),
                               pack_rgba( 74,  28, 42, static_cast<uint8_t>(112.0f * pulse)));
                ui.rect(kRightX0, ry + 1.0f, kRightW, 1.4f, col_gold_bright);
                ui.rect(kRightX0, ry + kRowH - 3.4f, kRightW, 1.4f, col_gold_mid);
                ui.diamond(kRightX0 + 13.0f, ry + kRowH * 0.5f - 1.0f, 4.5f, col_gold_bright);
            } else {
                uint8_t row_bg_a = focused ? ((i % 2 == 0) ? 72 : 52) : ((i % 2 == 0) ? 46 : 32);
                ui.rect(kRightX0, ry + 1.0f, kRightW, kRowH - 3.0f, pack_rgba(16, 12, 22, row_bg_a));
                ui.rect(kRightX0, ry + kRowH - 2.2f, kRightW, 1.0f, pack_rgba(140, 108, 56, focused ? 52 : 34));
            }

            uint32_t lbl_col = sel ? col_gold_bright : (focused ? col_ivory : col_ivory_soft);
            ui.text(item.label, kRightX0 + 28.0f, ry + 10.0f, 19.5f, lbl_col);

            std::string val = item.get_value();
            uint32_t val_col = focused ? col_ivory : col_ivory_soft;
            if (item.is_action) {
                val = "[ " + val + " ]";
                val_col = sel ? col_gold_bright : col_gold_mid;
            } else {
                if (val == "On") val_col = focused ? col_gold_bright : col_gold_mid;
                else if (val == "Off" || val == "None") val_col = sel ? col_ivory : col_pewter;
                else val_col = sel ? col_gold_bright : (focused ? col_ivory : col_ivory_soft);
                if (sel) val = "<   " + val + "   >";
            }
            ui.text_right(val.c_str(), kRightX1 - 16.0f, ry + 10.0f, 19.5f, val_col);
        }

        // Slim Native Gold Scrollbar when list exceeds 7 visible rows
        if (tab.count > kVisibleRows) {
            float sb_x = kRightX1 + 10.0f;
            float sb_y = list_y0 + 2.0f;
            float sb_h = kVisibleRows * kRowH - 6.0f;
            ui.rect(sb_x, sb_y, 5.0f, sb_h, pack_rgba(32, 26, 40, focused ? 165 : 105));
            ui.border(sb_x, sb_y, 5.0f, sb_h, 1.0f, col_gold_dim);
            float thumb_h = std::max(28.0f, sb_h * (static_cast<float>(kVisibleRows) / static_cast<float>(tab.count)));
            float max_scr = static_cast<float>(tab.count - kVisibleRows);
            float thumb_y = sb_y + (sb_h - thumb_h) * (static_cast<float>(scr) / std::max(1.0f, max_scr));
            ui.rect(sb_x + 1.0f, thumb_y, 3.0f, thumb_h, focused ? col_gold_bright : col_gold_mid);
        }

        // Optional Toast Notification Banner
        if (g_toast_frames > 0 && !g_toast_text.empty()) {
            float t_alpha = std::min(1.0f, static_cast<float>(g_toast_frames) / 25.0f);
            uint8_t a8 = static_cast<uint8_t>(220.0f * t_alpha);
            float ty = list_y0 + kVisibleRows * kRowH + 8.0f;
            ui.rect_grad_h(kRightX0 + 80.0f, ty, kRightW - 160.0f, 28.0f,
                           pack_rgba(116, 26, 50, a8), pack_rgba(146, 102, 34, a8));
            ui.border(kRightX0 + 80.0f, ty, kRightW - 160.0f, 28.0f, 1.0f, pack_rgba(248, 220, 142, a8));
            ui.text_centered(g_toast_text.c_str(), kRightX0 + kRightW * 0.5f, ty + 4.0f, 16.5f,
                             pack_rgba(255, 242, 200, static_cast<uint8_t>(255.0f * t_alpha)));
        }

        // Bottom Description Band (y=558..618)
        const float desc_x = 168.0f;
        const float desc_w = 1020.0f;
        if (focused) {
            int lines = ui.text_wrapped(tab.items[cur].desc, desc_x, 558.0f, desc_w, 22.0f, 17.5f, col_ivory);
            float hint_y = (lines > 1) ? 604.0f : 588.0f;
            ui.text(focused_hint, desc_x, hint_y, 15.0f, col_gold_mid);
        } else {
            ui.text(preview_l1, desc_x, 560.0f, 17.5f, col_ivory);
            ui.text(preview_l2, desc_x, 588.0f, 15.5f, col_gold_mid);
        }
    };

    // ------------------------------------------------------------------------
    // 2. Native Graphics Tab (cursor == 5):
    //    Hosts "Game Graphics" (native) + "Scarborough Fixes" (Graphics & Fixes)
    // ------------------------------------------------------------------------
    if (gfx_selected) {
        draw_two_subtabs(kGfxSubTabY0, "Game Graphics", "Scarborough Fixes", g_gfx_subtab, in_state2);
        // Subtle Q/E / LB/RB badge on the right end of the bar when on native Game Graphics
        if (g_gfx_subtab == 0) {
            ui.text_right("Q / E  or  LB / RB", kRightX1 - 6.0f, kGfxSubTabY0 - 20.0f, 13.5f,
                          in_state2 ? col_gold_mid : col_dim_txt);
            return;
        }
        // Scarborough Fixes sub-tab is active inside the native Graphics tab!
        draw_custom_list(
            0, kGfxListY0, in_state2 && g_opt_in_custom_pane,
            "Configure ultrawide aspect ratio, camera FOV, Vulkan V-Sync, ambient occlusion, and HUD visibility.",
            "Press Enter / A to edit, or Q / E (LB / RB) to switch back to Game Graphics.",
            "Q / E or LB / RB: Game Graphics     LEFT / RIGHT: Change     ENTER / A: Toggle");
        return;
    }

    // ------------------------------------------------------------------------
    // 3. Embedded Scarborough Tab (cursor == 6):
    //    Hosts "Combat & Cheats" and "Player & Tools"
    // ------------------------------------------------------------------------
    if (scarb_selected) {
        draw_two_subtabs(kScarbSubTabY0, "Combat & Cheats", "Player & Tools", g_scarb_subtab, scarb_active_s2);
        int tab_idx = get_active_custom_tab_index(kScarboroughTabIndex);
        draw_custom_list(
            tab_idx, kScarbListY0, scarb_active_s2,
            "Configure native BayoHook combat cheats, practice tools, game speed, 3rd accessory slot, and Halos.",
            "Press Enter / A to edit, or Q / E (LB / RB) to switch between Combat & Cheats and Player & Tools.",
            "Q / E or LB / RB: Switch Tab     LEFT / RIGHT: Change     ENTER / A: Toggle");
    }
}

} // namespace scarborough

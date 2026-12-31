#pragma once

#include "scarborough/cpu.h"
#include "scarborough/pad_remap.h"

#include <cstdint>
#include <string>
#include <vector>

namespace scarborough {

// ============================================================================
// Scarborough Native Options Tab, PC Port Fixes & Native BayoHook Engine
// ============================================================================

enum class DofScaleMode : int {
    Auto     = 0, // Matches display resolution (e.g. 2x @ 1440p, 3x @ 4K)
    Original = 1, // 1x (original hardcoded 720p 320x176 pyramid)
    Scale2x  = 2, // 2x (640x352)
    Scale3x  = 3, // 3x (960x528)
    Scale4x  = 4, // 4x (1280x704)
    Off      = 5, // Disable Depth of Field
};

enum class ShadowBlurMode : int {
    Sharp    = 0, // 2x shadow filter RT resolution for crisp 4K shadows
    Standard = 1, // Native shadow blur
};

enum class AspectMode : int {
    AutoNative = 0, // True Hor+ native display aspect ratio (16:10, 21:9, 32:9, etc.)
    Standard16_9 = 1,
};

enum class VSyncMode : int {
    Mailbox   = 0, // Tear-free, low-latency (recommended)
    Fifo      = 1, // Classic V-Sync
    Immediate = 2, // Uncapped / minimal latency
};

struct ScarboroughSettings {
    // --- Tab 1: Graphics & PC Port Fixes ---
    DofScaleMode   dof_mode        = DofScaleMode::Auto;
    ShadowBlurMode shadow_blur     = ShadowBlurMode::Sharp;
    AspectMode     aspect_mode     = AspectMode::AutoNative; // Fed to the game as the PreserveAspect registry value
    int            fov_deg         = 0;     // 0 = Game Default, else 45..90 deg
    bool           no_camera_roll  = false; // Chapter 14 missile flight: keep the horizon level
    VSyncMode      vsync_mode      = VSyncMode::Mailbox;
    bool           hide_hud        = false;
    bool           skip_intro_movies = true; // Hide the SEGA / PlatinumGames logos and the opening movie from the game
    bool           disable_gradient = false; // BayoHook's "Disable Gradient": no colour gradient over the 3D scene
    int            colour_filter_pct = 100; // How much of the scene's colour tint is kept, 0..100 %; 0 leaves its brightness only
    int            bloom_pct       = 100;   // Strength of the game's bloom, 0..100 %; replaces the game's HDR option, which is kept on
    bool           color_16bit     = false; // Render targets with 16 bits a colour instead of 8, dithered at the end; read at start
    bool           cutscenes_60fps = false; // BayoHook's "60 FPS Cutscenes": the game never drops to 30 fps

    // --- Tab 2: Combat & Cheats (Native BayoHook) ---
    bool           god_mode        = false; // Infinite HP / invincibility
    bool           inf_magic       = false; // Always full Magic gauge
    bool           one_hit_kill    = false; // Instant-kill enemies
    bool           enemies_no_die  = false; // Practice mode: enemies cannot die
    bool           deal_no_damage  = false; // Practice mode: attacks deal 0 HP damage
    bool           one_hp_mode     = false; // 1 HP no-hit challenge mode
    bool           easier_mashing  = false; // BayoHook's "Easier Mashing": mash prompts need far fewer presses
    bool           jeanne_witch_time = false; // Jeanne gets Witch Time from dodges the way Bayonetta does
    int            qte_mode        = 1;     // Quick Time Events: 0 = Original, 1 = Easier (an early press on a cutscene prompt counts), 2 = Automatic
    int            game_speed_idx  = 3;     // Index into {0.25, 0.5, 0.75, 1.0, 1.1, 1.2, 1.25, 1.5, 2.0}

    // --- Tab 3: Player & Tools ---
    int            difficulty_ovr  = -1;    // -1 = Keep Current, 0..4 = VE/E/N/H/NSIC (session only, not saved)
    int            third_accessory = -1;    // -1 = None, else accessory id 1..12 (12 = Immortal Marionette)
    bool           dpad_weapons    = false; // D-pad loads stored weapon pairs into the inactive weapon set
    int            dpad_pairs[4]   = { -1, -1, -1, -1 }; // Up, Down, Left, Right: hand id * 100 + leg id, -1 = empty

    // --- Controller tab: Button Mapping ---
    bool           pad_map_in_menus = false; // false: the Button Mapping applies only in gameplay (player present, not paused), so menu prompts stay true
    int            rumble_pct      = 100;   // Controller rumble strength, 10..100 % of what the game asks for
    bool           dpad_down_taunt = false; // In gameplay, D-pad Down sends the game's taunt input (LB), as in Bayonetta 2
    PadMap         pad_map         = { PadA, PadB, PadX, PadY, PadLB, PadRB, PadLT, PadRT, PadL3, PadR3, PadBack };
};

// Lightweight 2D quad primitive rendered by our native Vulkan 1.3 UI pass
struct NativeUiVertex {
    float    x, y;     // Clip-space [-1, 1] (top = -1, bottom = +1)
    float    u, v;     // Menu atlas UV (or 0,0 for untextured solid quads)
    uint32_t rgba;     // Packed ABGR8888 (R in low byte)
    uint32_t flags;    // kUiTextured | kUiAdditive
};
constexpr uint32_t kUiTextured = 1; // multiply by the menu atlas
constexpr uint32_t kUiAdditive = 2; // add to the picture instead of covering it
constexpr uint32_t kUiDither   = 4; // the finished 16-bit picture on its way to the screen (d3d9.cpp)

// Lifecycle & per-frame hooks
void mods_init(uint8_t* guest_mem);
void mods_on_frame(CpuCtx* ctx, uint32_t fb_w, uint32_t fb_h);
void mods_on_mouse_wheel(float delta_y);
// Freeze Frame hotkeys (user32.cpp): F9 pauses the game with no pause menu and no HUD, F10 runs one frame while frozen
void mods_toggle_freeze();
bool mods_is_frozen(); // from F9 until F9 again, step frames included
void mods_step_frame();
// True while Freeze Frame holds the game; the audio shim stops its output device so sound stays in sync
bool mods_is_frame_held();

// Settings access & queries for d3d9.cpp / input.cpp
const ScarboroughSettings& mods_get_settings();
void mods_note_game_aspect(bool preserve); // PreserveAspect value the game just read (registry shim)
// The game lays its 2D UI out for 1280x720 and stretches that over the whole screen. This is the horizontal scale about
// the screen centre that gives it its 16:9 shape back: 1 on a 16:9 or narrower picture, 0.75 at 2560x1080.
float mods_ui_squeeze();
bool  mods_is_drawing_ui_sprite(); // the current draw comes from the game's 2D sprite list
uint32_t mods_get_effective_dof_scale(uint32_t fb_h);
uint32_t mods_get_effective_shadow_blur_scale();
bool     mods_is_dof_disabled();
bool     mods_is_menu_open();
bool     mods_is_options_menu_active();
// True when Skip Intro Movies hides this host file from the game's file calls (it plays as if the file were deleted)
bool     mods_hide_game_file(const std::string& host_path);
// Called by the XInput shim with the pad's button bits; turns D-pad Down into taunt (Taunt on D-Pad Down) and
// clears the d-pad bits while D-Pad Weapon Sets owns them
uint16_t mods_filter_pad_buttons(uint16_t btns);
// Called by the XInput shim first: applies the Button Mapping (except inside the Options menu)
void     mods_remap_pad(uint16_t& btns, uint8_t& lt, uint8_t& rt);

// Dirty flags consumed by Vulkan backend (d3d9.cpp)
bool mods_consume_dof_dirty();
bool mods_consume_vsync_dirty();
void mods_mark_vsync_dirty();
void mods_set_display_refresh(double hz); // 0 when the picture is not shown with FIFO V-Sync or the rate is unknown

// Lettering and artwork from the game's own files, for the Scarborough menus
struct NativeFontAtlas {
    uint32_t width  = 0;
    uint32_t height = 0;
    const uint8_t* pixels = nullptr; // width * height RGBA8, premultiplied alpha
};
NativeFontAtlas mods_get_font_atlas();

// Build all 2D vertices (triangles, 6 verts per quad) for the embedded Scarborough tab in Bayonetta's Options menu
void mods_build_ui_vertices(uint32_t fb_w, uint32_t fb_h, std::vector<NativeUiVertex>& out_verts);

} // namespace scarborough

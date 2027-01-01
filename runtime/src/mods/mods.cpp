#include "scarborough/mods.h"
#include "scarborough/dispatch.h"
#include "scarborough/game_assets.h"
#include "scarborough/memory.h"
#include "scarborough/runtime.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <mutex>
#include <thread>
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
// thiscall(cCameraGame*): the gameplay camera update, reached only through the camera mode table (0x5b2901c, mode 1).
// It runs one function per camera type [cam+0xcf0], which leaves the eye, target and up vector it wants at
// [cam+0xb80], [cam+0xb90] and [cam+0xbb0]. Only the Chapter 14 missile flight asks for types 6, 0x3e and 0x3f
// (0x5f5d20, 0x600f9f), and their functions (0xa90b20, 0xa92330, 0xa92670) bank that up vector with the missile.
constexpr uint32_t VA_CAM_GAMEPLAY_FN     = 0x00aa55a0u;
// thiscall(cCamera*): builds the matrices and the culling frustum at the end of a camera's update, from the vertical
// FOV in radians at [cam+0x94]. The game camera calls it through its vtable, after it has worked out its own FOV.
constexpr uint32_t VA_CAM_BUILD_FN        = 0x00c4efa0u;
constexpr uint32_t VA_CAM_GAME            = 0x00f2dae0u; // cCameraGame, mode at +0x778 (1 = gameplay)


constexpr uint32_t VA_GAME_SPEED          = 0x00ef6588u; // float 1.0f
constexpr uint32_t VA_PLAYER_PTR          = 0x00ef5a60u; // cPl0000*
constexpr uint32_t VA_GAMEDATA            = 0x05a97ed0u; // cGameData, saved as system_data (0x690 bytes)
constexpr uint32_t VA_GAMEDATA_2          = 0x05aa9ab0u; // 2nd cGameData copy the Graphics tab saves to the same file
constexpr uint32_t SYSTEM_DATA_MAGIC      = 0x20090217u; // cGameData +0x0 once loaded
constexpr uint32_t VA_DIFFICULTY          = 0x05a985a0u; // int32 (VA_GAMEDATA + 0x6d0)
constexpr uint32_t VA_MAGIC_GAUGE         = 0x05aa74acu; // float (VA_GAMEDATA + 0xf5dc)
constexpr uint32_t VA_MAX_MAGIC_ORBS      = 0x05aa74b0u; // uint32 (VA_GAMEDATA + 0xf5e0)
constexpr uint32_t VA_HALOS               = 0x05aa74b4u; // int32 (VA_GAMEDATA + 0xf5e4)
constexpr uint32_t VA_HALOS_TOTAL         = 0x05aa74b8u; // int32 (VA_GAMEDATA + 0xf5e8)
constexpr uint32_t VA_ACC_SLOT_3          = 0x05aa7468u; // accessory slot[2] of 0x5aa7460[3]; 0 = empty, ids 1..12
// Weapon sets: [3] x 0x10 bytes, +0x0 = hand weapon id, +0x4 = leg weapon id (ids 0..18; set 2 is not a player loadout)
constexpr uint32_t VA_WEAPON_SETS         = 0x05aa741cu;
constexpr uint32_t VA_WEAPON_SET_ACTIVE   = 0x05aa744cu; // set in Bayonetta's hands
constexpr uint32_t VA_WEAPON_SET_PICKED   = 0x05aa7450u; // set asked for; the player object copies it to ACTIVE (0x9eb3f0)
constexpr uint32_t VA_WEAPON_SET_FN       = 0x00433140u; // cdecl(set, slot 0 = hand / 1 = leg, id)
constexpr uint32_t VA_WEAPON_RELOAD_FN    = 0x00433430u; // cdecl(1): reload weapon models, as the equip menu does (0xafc509)
constexpr uint32_t VA_WEAPON_LOADER_STATE = 0x05bb8b64u; // 0 = idle
constexpr uint32_t VA_TAKE_DAMAGE_FN      = 0x00457240u; // Behavior::TakeDamage(int32 dmg, int32 nonlethal, int32 unk)
// thiscall(player, int32 dmg, int32 nonlethal): what actually hurts the player, called directly instead of through the
// vtable. It takes the damage off PL_HP_LEFT right away, and the health bar (PL_HP) then drains down to that. In Alfheim
// it takes one of the hits you have left, whatever the damage is. HOOKED_FUNCS.
constexpr uint32_t VA_PLAYER_DAMAGE_FN    = 0x009d4260u;
constexpr uint32_t PL_HP                  = 0x6b4u;
constexpr uint32_t PL_HP_LEFT             = 0x93508u;
// thiscall: blends two keyframes of scene colour parameters into ecx. BayoHook's "Disable Gradient" zeroes the float at
// ecx+0x70 (its patch at 0x0043b06f, the only store to it; nothing after it in the function reads it back). The lifter
// calls it through dispatch (HOOKED_FUNCS in tools/recomp/src/lifter.rs), so this hook sees every call.
constexpr uint32_t VA_GRADIENT_BLEND_FN   = 0x0043ad90u;
// thiscall(scene filter): draws the bloom and adds it to the picture, times the colour at ecx+0x40 (alpha = strength).
// Only called through its vtable.
constexpr uint32_t VA_BLOOM_DRAW_FN       = 0x0043d030u;
// The game's own HDR option, which switches nothing but the bloom (its only reader is the bloom draw). The runtime
// keeps it on and leaves its row out of Game Graphics; Bloom Strength does the job under a clearer name.
constexpr uint32_t VA_HDR_FLAG            = 0x051adf14u;
constexpr uint32_t VA_GFX_BUILD_ROWS_FN   = 0x00407bd0u; // thiscall(list, count): makes the rows. HOOKED_FUNCS
constexpr uint32_t VA_GFX_ROW_INIT_FN     = 0x00407760u; // thiscall(row, option): the callers pass the row's index. HOOKED_FUNCS
constexpr uint32_t VA_GFX_EDIT_STATE_FN   = 0x004060b0u; // thiscall(panel): changing a row's value; called from a state table
constexpr uint32_t GFX_OPTION_HDR         = 9u;
constexpr uint32_t GFX_OPTION_VSYNC       = 10u;         // the last one
// Applies a pending frame rate request (0x51adefc) by setting or clearing the 30 fps bit of the system flags. BayoHook's
// "60 FPS Cutscenes" patches both of its branches (0x0045b4a7, 0x0045b4ba) so it always clears the bit. HOOKED_FUNCS.
constexpr uint32_t VA_FPS_APPLY_FN        = 0x0045b4a0u;
constexpr uint32_t VA_FPS_PENDING         = 0x051adefcu;
constexpr uint32_t FLAG_SYSTEM_30FPS      = 0x00200000u; // bit of VA_FLAG_SYSTEM
// cdecl(float out[3], motion, float frame, bone): rotation of a bone at a frame. Cutscenes read the rotation of a whole
// character with it, from 0x0053e6cc. HOOKED_FUNCS.
constexpr uint32_t VA_MOTION_ROT_FN       = 0x004ba2a0u;
constexpr uint32_t VA_CUTSCENE_ROT_RET    = 0x0053e6d1u; // return address of that call
// thiscall(cutscene player, group, number, mode): ends the running scene and starts another one. HOOKED_FUNCS.
// The player has the scene at +0x0 (its header comes from the first virtual of [scene+0x47d4], dword 0 = fps), the scene's
// type at +0x8, the previous frame's cut and time (a float) at +0x20, and 0x10 bytes per cut at +0x48, length first.
constexpr uint32_t VA_SCENE_CHANGE_FN     = 0x005359b0u;
constexpr uint32_t RET_SCRIPT_CHANGE      = 0x005389d3u; // return address of the call for a command in the scene's script
constexpr uint32_t VA_IS_LAST_CUT_FN      = 0x00535220u; // thiscall(cutscene player, cut) -> 1 if no cut follows
// cdecl(float fill, ...): draws a gauge. The mash prompt update (0x004a8bc0) calls it from 0x004a8f12 with
// fill = [esi+0x28] / [esi+0x30] + [esi+0x2c]. BayoHook's "Easier Mashing" sets the divisor [esi+0x30] to 1.5 just
// before that divide (its detour at 0x004a8eff). HOOKED_FUNCS.
constexpr uint32_t VA_GAUGE_DRAW_FN       = 0x00424b50u;
constexpr uint32_t VA_MASH_GAUGE_RET      = 0x004a8f17u; // return address of the mash prompt's call
// "Quick Time Events". The prompt manager (0x05a57f40) runs three kinds of prompt:
//   timing prompt at +0x34: +0x0 active, +0x4 state, +0x30 button mask. It shows for 77 frames (states 0, 1) and then
//     takes the press for 20 frames (states 2, 3); a press in the first 77 counts as a miss. Cutscenes use it for
//     the prompts that kill on a miss.
//   two mash gauges of 0x70 bytes at +0x6c: +0x0 active, +0x4 state, +0x40 button mask
//   two timed button prompts of 0x18 bytes at +0x14c: +0x0 active, +0x4 state, +0xc pressed
// Both updates read the pad's new presses from VA_PAD_STATE + 4. HOOKED_FUNCS.
constexpr uint32_t VA_PROMPT_MGR         = 0x05a57f40u;
constexpr uint32_t VA_TIMING_UPDATE_FN   = 0x004a89c0u; // thiscall(mgr)
constexpr uint32_t VA_MASH_UPDATE_FN     = 0x004a8bc0u; // thiscall(mgr), runs before the timed prompts' update
constexpr uint32_t VA_PAD_STATE          = 0x05acc0e8u;
// thiscall(player, button mask) -> float 0..1: the fill of a torture attack's gauge. It grows on a new press in the
// player's own copy of the pad (+0x94b48) and falls without one; in mode 1 (+0x93a1c) it wants the stick moved
// (0xf0000) in place of the button. The prompt manager only draws these gauges. HOOKED_FUNCS.
constexpr uint32_t VA_PLAYER_GAUGE_FN    = 0x009cd070u;
// thiscall(player): the updates of two dodge moves, called only through the move table (0x5b25848): 0x11, the ordinary dodge,
// and 0x12, the slower one that ends a row of dodges. A dodged attack starts Witch Time here, but when the character is Jeanne
// only if its type [player+0x90f04] is 0x178 (checks at 0x008ef3b2 and 0x008effe5). The first one also gives
// her 8 frames to dodge in on every difficulty, where Bayonetta gets 17, 12 or 8. BayoHook's "Standardized Witch Time" only skips the check at 0x008ef3b2.
constexpr uint32_t VA_DODGE_UPDATE_FN    = 0x008ee7f0u;
constexpr uint32_t VA_DODGE_UPDATE_2_FN  = 0x008efb90u;
constexpr uint32_t VA_CHARACTER          = 0x05aa7484u; // 0 = Bayonetta, 1 = Jeanne, 2 = Little King Zero
// cdecl(): the sound update. Two jobs that run side by side in every frame call it (0x49dc42 after the game update,
// 0x49dfb5 at the start of the audio job), and it has no lock. HOOKED_FUNCS.
constexpr uint32_t VA_SOUND_UPDATE_FN    = 0x00514160u;
// thiscall(listener): copies the active camera to the sound listener, first thing in the sound update. HOOKED_FUNCS.
constexpr uint32_t VA_LISTENER_UPDATE_FN = 0x00554680u;
constexpr uint32_t RET_AUDIO_JOB_SOUND   = 0x0049dfbau; // where the audio job's sound update returns to
constexpr uint32_t FLAG_SYSTEM_NO_UPDATE = 0x20000u;    // no game update, so no sound update after it (0x0049dc2c)
// cdecl(): the frame limiters for 60 and 30 fps. They sleep until the deadline and then add one frame to it. Both the
// deadline and the frame's length are float milliseconds, and the deadline counts from the start of the game. HOOKED_FUNCS.
constexpr uint32_t VA_LIMIT_60_FN        = 0x00c54b40u;
constexpr uint32_t VA_LIMIT_30_FN        = 0x00c54340u;
constexpr uint32_t VA_FRAME_DEADLINE     = 0x05bb9528u;
constexpr uint32_t VA_FRAME_MS_60        = 0x00da99b8u; // 16.683
constexpr uint32_t VA_FRAME_MS_30        = 0x00da99b4u; // 33.367
constexpr uint32_t VA_CUTSCENE_TRACK     = 0x00ee1e00u; // the audio track a cutscene is synced to, -1 = none
// thiscall(bank, id) -> 1 if a cutscene should prepare this track: start it paused while the cutscene loads and only
// release it on its frame. It is bit 6 of the track's entry, which the game's files set for 4 of their cutscene tracks.
// Only the cutscene code asks. The file data is at [bank+0x18]: name at +0x8, count at +0x18, u16 id map at [+0x1c],
// 0x50 byte entries at [+0x20], whose first dword is the flags (bit 4 = streamed). HOOKED_FUNCS.
constexpr uint32_t VA_TRACK_PREPARE_FN   = 0x0054e0c0u;
// cdecl(sound stream): waits until it has stopped and can be freed. Each pass asks if it is still busy, runs the
// sound engine's update itself and sleeps 10 ms. HOOKED_FUNCS.
constexpr uint32_t VA_STREAM_WAIT_FN     = 0x00caf139u;
constexpr uint32_t VA_STREAM_BUSY_FN     = 0x00caf2b1u; // cdecl(sound stream, 1) -> 0 once it has stopped
constexpr uint32_t VA_SOUND_STEP_1_FN    = 0x00c85d55u; // cdecl()
constexpr uint32_t VA_SOUND_STEP_2_FN    = 0x00c8b279u; // cdecl()
// cdecl() -> 0 on PC (it asked the console profile for the player's Y axis choice): the default options invert the
// camera's up/down when it returns 0. Only the code that builds default options calls it. HOOKED_FUNCS.
constexpr uint32_t VA_DEFAULT_NO_INVERT_FN = 0x0051a6e0u;
// Builds the vertex buffers of the screen quad (and two screen triangles) that the tone map pass draws, from constants
// laid out for 1280x720: the quad's corners are (-1,-1) and (1279,719), with texture coordinates (x + 0.5) / 1280.
// That is one unit short of the right and bottom edges, so a strip there (1 px at 720p, 3 px at 4K) keeps the picture
// from before tone mapping and shows as a darker edge. And the half texel is half a 720p texel, which above 720p is
// more than one pixel, so the pass reads one pixel to the right and below and wraps at the edge. HOOKED_FUNCS.
constexpr uint32_t VA_SCREEN_QUAD_INIT_FN = 0x00447850u;
// Route 666 bike motion blur depth-mask fix (issue #57): the motion-blur prepass runs the draw list twice, first for
// velocity (0x51adef4 == 0) and then into an R32F depth mask (0x51adef4 == 1). Every sibling model drawer checks
// 0x51adef4 and dispatches to vtable[+0xc] (depth pass), but sub_0042cbf0 (vtable 0x00da4920 slot +0x08, used by
// highway chunks) omits that check and draws diffuse colour into the R32F depth target instead. Slot 1 draw items also
// leave +0x08/+0x0c/+0x10 uninitialized (sub_0042cbf0 reads them from the model directly while vtable[+0xc] reads them
// from the item), so we populate them before tail-calling vtable[+0xc]. Called only via vtable dispatch.
constexpr uint32_t VA_BLUR_SRC_DRAW_FN       = 0x0042cbf0u;
constexpr uint32_t VA_DEPTH_PASS_FLAG        = 0x051adef4u; // non-zero during R32F depth/mask passes
// Depth/prepass override-shader BaseVertexIndex fix (issue #57): sub_00d6b3e0 (static models) and sub_00d6eb20
// (skinned models) bind the override shader at [this+0x34] when [this+0x38] != 0, but unconditionally write the batch's
// min_idx / num_verts / BaseVertexIndex (+0x10/+0x14/+0x18) to the normal shader slot [this + idx*0x2d4 + 0x3c]. That
// leaves the override shader with BaseVertexIndex = 0, so batches beyond vertex 65535 (such as Route 666's bridge) draw
// scrambled triangles across the sky in the prepass. Both are called only via vtable dispatch.
constexpr uint32_t VA_STAGE_OVERRIDE_DRAW_FN = 0x00d6b3e0u;
constexpr uint32_t VA_SKIN_OVERRIDE_DRAW_FN  = 0x00d6eb20u;
// thiscall(sprite): draws one entry of the 2D sprite list (HUD, menus, text, fades), whose vertices are in 1280x720
// screen units. Called only via vtable dispatch.
constexpr uint32_t VA_UI_SPRITE_DRAW_FN      = 0x00a6caf0u;
// thiscall(camera, float out[4], const float pos[4]): projects a world position to 1280x720 screen units. HOOKED_FUNCS.
constexpr uint32_t VA_WORLD_TO_UI_FN         = 0x00c4d240u;
// Return addresses of the calls that place a 2D sprite on a 3D point (0x00519050, 0x00c1e9c0, 0x00c1eb50, 0x00c1ec10) or
// compare one with the menu cursor (0x00c41ea0). The other callers want the real screen position: effects such as lens
// flares, which are not in the sprite list, and an on-screen test (0x00c01710).
constexpr uint32_t VA_WORLD_TO_UI_RETS[]     = { 0x00519140u, 0x00c1e9dfu, 0x00c1eb81u, 0x00c1ecf4u, 0x00c41f2cu, 0x00c41fcfu };

constexpr uint32_t VA_SAVE_BUSY           = 0x05bb1ac8u; // save manager busy flag (0 = idle)

constexpr uint32_t VA_FLAG_GRAPHIC        = 0x051ade54u; // PlatinumGames GRAPHIC flags (bit 0x4 = GRAPHIC_NO_DISP_HUD)
constexpr uint32_t FLAG_GRAPHIC_NO_HUD    = 0x00000004u;

// The dev pause menu's "Room Jump" (0x00a65a70) survives in the retail exe, but nothing enables it
// and its text routine (0x00c58ee0) is a bare ret, so SCARBOROUGH_ROOM_JUMP drives the same call.
constexpr uint32_t VA_SCENE_MGR           = 0x00ef5a50u;
constexpr uint32_t VA_ROOM_JUMP_FN        = 0x00506390u; // thiscall(scene, (stage << 8) | room, phase, 0)
// [scene + 0x34] = (stage << 8) | room of the scene. Stage 0xa is the front end, and its rooms keep a player object:
// world map a00, chapter select a10, results a20, continue a40, galleries a30 / a50 / a60 / a80.
constexpr uint32_t VA_SCENE_ROOM          = VA_SCENE_MGR + 0x34u;
constexpr uint32_t STAGE_FRONT_END        = 0xau;
constexpr uint32_t SCENE_STATE_RUNNING    = 3u;          // [scene + 0x20]; requests made before the first room runs are wiped
constexpr uint32_t VA_FLAG_SYSTEM         = 0x051ade24u;
constexpr uint32_t FLAG_SYSTEM_PAUSED     = 0x04000000u;

constexpr uint32_t SFX_CONFIRM = 0x1eu;
constexpr uint32_t SFX_CURSOR  = 0x1fu;
constexpr uint32_t SFX_CANCEL  = 0x20u;

constexpr uint32_t kNativeTabCount      = 6u; // Bayonetta native tabs 0..5
constexpr uint32_t kControllerTabIndex  = 0u; // Native Controller tab (hosts Controller + Button Mapping)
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
std::atomic<double> g_display_frame_ms{0.0}; // frame length that fits the screen, 0 = keep the game's
std::atomic<int>    g_mouse_wheel_steps{ 0 };
std::atomic<uint16_t> g_dpad_bits{ 0 };        // XInput d-pad bits last seen by the shim (1 = Up, 2 = Down, 4 = Left, 8 = Right)
std::atomic<bool>     g_dpad_captured{ false }; // true while D-Pad Weapon Sets hides the d-pad from the game
std::atomic<bool>     g_in_gameplay{ false };   // true while the player exists, the game is not paused and the room is not a front end one
std::atomic<bool>     g_frozen{ false };        // Freeze Frame (F9): game paused with no pause menu and no HUD, for clean screenshots
std::atomic<bool>     g_frame_held{ false };    // true while Freeze Frame holds the current frame (false on a step frame)
std::atomic<int>      g_step_frames{ 0 };       // 1 = run one frame while frozen (F10)

uint64_t g_frame_counter       = 0;
bool     g_game_preserve_aspect = false; // PreserveAspect value last handed to the game (latched until restart)
uint32_t g_fb_w                = 0;     // Backbuffer size the UI overlay is laid out in (from mods_on_frame)
uint32_t g_fb_h                = 0;
uint64_t g_options_seen_frame  = 0;
uint64_t g_state_change_frame  = 0;
uint32_t g_opt_this            = 0;
uint32_t g_opt_state           = 4;     // 0=init, 1=left select, 2=right edit, 3=fadeout, 4=done
uint32_t g_opt_cursor          = 0;     // 0..5 = native tab (5=Graphics), 6 = Scarborough tab
bool     g_opt_visible         = false;
bool     g_opt_in_custom_pane  = false; // true when editing Scarborough Fixes (tab 5) or Scarborough (tab 6) in State 2
float    g_opt_alpha           = 0.0f;

int      g_host_subtab         = 0;     // Inside a host tab (Controller 0 / Graphics 5): 0=native panel, 1=our list
int      g_scarb_subtab        = 0;     // Inside Scarborough tab (6):     0=Combat & Cheats, 1=Player & Tools
int      g_cursor[4]           = { 0, 0, 0, 0 }; // kTabs index: Graphics & Fixes, Combat & Cheats, Player & Tools, Button Mapping
int      g_scroll[4]           = { 0, 0, 0, 0 };

std::string g_toast_text;
int         g_toast_frames     = 0;

int32_t     g_tracked_max_hp   = 0;
uint32_t    g_prev_player_ptr  = 0;
bool        g_refill_req       = false;
int32_t     g_add_halos_req    = 0;
bool        g_max_halos_req    = false;
int64_t     g_room_jump_room   = -1;    // SCARBOROUGH_ROOM_JUMP=<room hex>[:<phase>], e.g. 110:0 (testing only, no UI)
uint32_t    g_room_jump_phase  = 0;
bool        g_hud_flag_forced  = false;
GuestFunc   g_orig_take_damage = nullptr;
GuestFunc   g_orig_player_damage = nullptr;
GuestFunc   g_orig_gradient_blend = nullptr;
GuestFunc   g_orig_bloom_draw     = nullptr;
GuestFunc   g_orig_gfx_build_rows = nullptr;
GuestFunc   g_orig_gfx_row_init   = nullptr;
GuestFunc   g_orig_gfx_edit_state = nullptr;
GuestFunc   g_orig_fps_apply   = nullptr;
GuestFunc   g_orig_gauge_draw  = nullptr;
GuestFunc   g_orig_timing_update = nullptr;
GuestFunc   g_orig_mash_update = nullptr;
GuestFunc   g_orig_player_gauge = nullptr;
GuestFunc   g_orig_dodge_update = nullptr;
GuestFunc   g_orig_dodge_update_2 = nullptr;
GuestFunc   g_orig_sound_update = nullptr;
GuestFunc   g_orig_listener_update = nullptr;
GuestFunc   g_orig_limit_60    = nullptr;
GuestFunc   g_orig_limit_30    = nullptr;
GuestFunc   g_orig_track_prepare = nullptr;
GuestFunc   g_orig_stream_wait = nullptr;
GuestFunc   g_orig_motion_rot = nullptr;
GuestFunc   g_orig_scene_change = nullptr;
GuestFunc   g_orig_cam_gameplay = nullptr;
GuestFunc   g_orig_cam_build = nullptr;
GuestFunc   g_orig_screen_quad_init = nullptr;
GuestFunc   g_orig_blur_src_draw = nullptr;
GuestFunc   g_orig_stage_override_draw = nullptr;
GuestFunc   g_orig_skin_override_draw = nullptr;
GuestFunc   g_orig_ui_sprite_draw = nullptr;
GuestFunc   g_orig_world_to_ui = nullptr;
thread_local bool g_drawing_ui_sprite = false;

constexpr float kGameSpeeds[] = { 0.25f, 0.50f, 0.75f, 1.00f, 1.10f, 1.20f, 1.25f, 1.50f, 2.00f };
constexpr const char* kGameSpeedLabels[] = {
    "0.25x", "0.50x", "0.75x", "1.00x (Normal)", "1.10x", "1.20x", "1.25x", "1.50x", "2.00x"
};
constexpr int kNumGameSpeeds = static_cast<int>(sizeof(kGameSpeeds) / sizeof(kGameSpeeds[0]));

struct AccessoryChoice {
    int32_t     id;
    const char* name;
};
// shortcut: only id 12 is confirmed from code (easy-mode auto-equip at 0x5028f0); the other names live in the
// CPK message files, so label them by id until someone reads them off the in-game accessory menu.
constexpr AccessoryChoice kAccessories[] = {
    { -1, "None" },
    { 1,  "Accessory #1" },  { 2,  "Accessory #2" },  { 3,  "Accessory #3" },
    { 4,  "Accessory #4" },  { 5,  "Accessory #5" },  { 6,  "Accessory #6" },
    { 7,  "Accessory #7" },  { 8,  "Accessory #8" },  { 9,  "Accessory #9" },
    { 10, "Accessory #10" }, { 11, "Accessory #11" }, { 12, "Immortal Marionette" },
};
constexpr int kNumAccessories = static_cast<int>(sizeof(kAccessories) / sizeof(kAccessories[0]));

// Button Mapping: settings.ini key, row label and value name per PadInput
constexpr const char* kPadKeys[kPadInputCount]   = { "a", "b", "x", "y", "lb", "rb", "lt", "rt", "l3", "r3", "back" };
constexpr const char* kPadRows[kPadInputCount]   = { "A Button", "B Button", "X Button", "Y Button", "Left Bumper (LB)",
                                                     "Right Bumper (RB)", "Left Trigger (LT)", "Right Trigger (RT)",
                                                     "Left Stick Click (L3)", "Right Stick Click (R3)", "Back Button" };
// Default actions from the Bayonetta PC manual
constexpr const char* kPadValues[kPadInputCount] = { "A (Jump)", "B (Kick)", "X (Shoot)", "Y (Punch)", "LB (Taunt)",
                                                     "RB (Lock On)", "LT (Change Weapons)", "RT (Evade)",
                                                     "L3 (Drop Weapon)", "R3 (Reset Camera)", "Back (Game Menu)" };
// Bayonetta 2's default (Type A) shoulders: lock on moves to LT and change weapons to RB. Its Umbran Climax (LB)
// has no Bayonetta 1 action, so taunt stays on LB. Its D-pad Down taunt is the separate Taunt on D-Pad Down row.
constexpr PadMap kPadLayoutBayo2 = { PadA, PadB, PadX, PadY, PadLB, PadLT, PadRB, PadRT, PadL3, PadR3, PadBack };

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
    f << "no_camera_roll="  << (g_settings.no_camera_roll ? 1 : 0) << "\n";
    f << "vsync_mode="      << static_cast<int>(g_settings.vsync_mode) << "\n";
    f << "hide_hud="        << (g_settings.hide_hud ? 1 : 0) << "\n";
    f << "skip_intro_movies=" << (g_settings.skip_intro_movies ? 1 : 0) << "\n";
    f << "disable_gradient=" << (g_settings.disable_gradient ? 1 : 0) << "\n";
    f << "colour_filter_pct=" << g_settings.colour_filter_pct << "\n";
    f << "bloom_pct="       << g_settings.bloom_pct << "\n";
    f << "color_16bit="     << (g_settings.color_16bit ? 1 : 0) << "\n";
    f << "cutscenes_60fps=" << (g_settings.cutscenes_60fps ? 1 : 0) << "\n";
    f << "easier_mashing=" << (g_settings.easier_mashing ? 1 : 0) << "\n";
    f << "jeanne_witch_time=" << (g_settings.jeanne_witch_time ? 1 : 0) << "\n";
    f << "qte_mode="        << g_settings.qte_mode << "\n";
    f << "god_mode="        << (g_settings.god_mode ? 1 : 0) << "\n";
    f << "inf_magic="       << (g_settings.inf_magic ? 1 : 0) << "\n";
    f << "one_hit_kill="    << (g_settings.one_hit_kill ? 1 : 0) << "\n";
    f << "enemies_no_die="  << (g_settings.enemies_no_die ? 1 : 0) << "\n";
    f << "deal_no_damage="  << (g_settings.deal_no_damage ? 1 : 0) << "\n";
    f << "one_hp_mode="     << (g_settings.one_hp_mode ? 1 : 0) << "\n";
    f << "game_speed_idx="  << g_settings.game_speed_idx << "\n";
    f << "accessory_slot3=" << g_settings.third_accessory << "\n";
    f << "dpad_weapons="    << (g_settings.dpad_weapons ? 1 : 0) << "\n";
    for (int i = 0; i < 4; ++i) f << "dpad_pair" << i << "=" << g_settings.dpad_pairs[i] << "\n";
    f << "pad_map_in_menus=" << (g_settings.pad_map_in_menus ? 1 : 0) << "\n";
    f << "dpad_down_taunt=" << (g_settings.dpad_down_taunt ? 1 : 0) << "\n";
    f << "rumble_pct="      << g_settings.rumble_pct << "\n";
    for (int i = 0; i < kPadInputCount; ++i) f << "pad_map_" << kPadKeys[i] << "=" << int{g_settings.pad_map[i]} << "\n";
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
        else if (k == "hide_hud")   g_settings.hide_hud = (v != 0);
        else if (k == "skip_intro_movies") g_settings.skip_intro_movies = (v != 0);
        else if (k == "disable_gradient") g_settings.disable_gradient = (v != 0);
        else if (k == "colour_filter_pct") g_settings.colour_filter_pct = std::clamp(v / 10 * 10, 0, 100);
        else if (k == "bloom_pct") g_settings.bloom_pct = std::clamp(v / 10 * 10, 0, 100);
        else if (k == "color_16bit") g_settings.color_16bit = (v != 0);
        else if (k == "cutscenes_60fps") g_settings.cutscenes_60fps = (v != 0);
        else if (k == "easier_mashing") g_settings.easier_mashing = (v != 0);
        else if (k == "jeanne_witch_time") g_settings.jeanne_witch_time = (v != 0);
        else if (k == "qte_mode")   g_settings.qte_mode = std::clamp(v, 0, 2);
        else if (k == "no_camera_roll") g_settings.no_camera_roll = (v != 0);
        else if (k == "god_mode")   g_settings.god_mode = (v != 0);
        else if (k == "inf_magic")  g_settings.inf_magic = (v != 0);
        else if (k == "one_hit_kill") g_settings.one_hit_kill = (v != 0);
        else if (k == "enemies_no_die") g_settings.enemies_no_die = (v != 0);
        else if (k == "deal_no_damage") g_settings.deal_no_damage = (v != 0);
        else if (k == "one_hp_mode") g_settings.one_hp_mode = (v != 0);
        else if (k == "game_speed_idx") g_settings.game_speed_idx = std::clamp(v, 0, kNumGameSpeeds - 1);
        // New key: the old "third_accessory" held item quick-slot ids, which mean nothing here
        else if (k == "accessory_slot3") g_settings.third_accessory = (v < 1 || v > 12) ? -1 : v;
        else if (k == "dpad_weapons") g_settings.dpad_weapons = (v != 0);
        else if (k == "pad_map_in_menus") g_settings.pad_map_in_menus = (v != 0);
        else if (k == "dpad_down_taunt") g_settings.dpad_down_taunt = (v != 0);
        else if (k == "rumble_pct") g_settings.rumble_pct = std::clamp(v / 10 * 10, 10, 100);
        else if (k.size() == 10 && k.compare(0, 9, "dpad_pair") == 0 && k[9] >= '0' && k[9] <= '3')
            g_settings.dpad_pairs[k[9] - '0'] = (v < 0 || v / 100 > 18 || v % 100 > 18) ? -1 : v;
        else if (k.compare(0, 8, "pad_map_") == 0) {
            for (int i = 0; i < kPadInputCount; ++i)
                if (k.compare(8, std::string::npos, kPadKeys[i]) == 0)
                    g_settings.pad_map[i] = static_cast<int8_t>((v < PadNone || v >= kPadInputCount) ? i : v);
        }
    }
    g_game_preserve_aspect = (g_settings.aspect_mode == AspectMode::Standard16_9);
    // Always keep DoF scaling and Shadow Filter Sharpness enabled
    g_settings.dof_mode    = DofScaleMode::Auto;
    g_settings.shadow_blur = ShadowBlurMode::Sharp;
}

void show_toast(const std::string& msg) {
    g_toast_text = msg;
    g_toast_frames = 140;
}

// ============================================================================
// Menu atlas: the game's own lettering and scrollbar, read from the player's data folder
// ============================================================================

struct GlyphMetric {
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0; // the cell with kGlyphPad around it
    float w = 0, h = 0;                   // the cell, in texels of the game's font sheet
};
enum FontStyle { kLabelFont, kDescFont, kFontStyles };

constexpr uint32_t kAtlasW   = 1024;
constexpr uint32_t kAtlasH   = 2048;
constexpr uint32_t kGlyphPad = 4; // room for the label outline
// Scrollbar art in subscr301.idd's sheet, copied to the left edge of the atlas
constexpr uint32_t kTrackW = 122, kTrackH = 1364, kThumbSrcX = 738, kThumbSrcY = 452, kThumbW = 108, kThumbH = 250;
constexpr uint32_t kThumbAtlasY = kTrackH + 4;
// The dark gold cap that shows past both ends of the track, lying on its side in the sheet; goes to a free atlas corner
constexpr uint32_t kCapSrcX = 1756, kCapSrcY = 959, kCapW = 244, kCapH = 252, kCapAtlasX = kAtlasW - kCapW, kCapAtlasY = kAtlasH - kCapH;

std::vector<uint8_t> g_atlas_pixels; // RGBA8, premultiplied
GlyphMetric          g_glyphs[kFontStyles][128] = {};
bool                 g_scrollbar_art = false;

// Glyph id in the message font. The game has no " $ + < = > @ or backslash in this lettering, so our texts avoid them.
int game_glyph_id(int c) {
    switch (c) {
        case '!': return 332;
        case '#': return 336;
        case '%': return 167;
        case '?': return 358;
        case '"': case '$': case '+': case '<': case '=': case '>': case '@': case '\\': return -1;
    }
    if (c < 35 || c > 126) return -1;
    return c + (c <= 42 ? 299 : c <= 59 ? 298 : 294);
}

// Grows a coverage mask by a soft-edged disk
std::vector<float> grow_mask(const std::vector<float>& in, int w, int h, float r) {
    std::vector<float> out = in;
    const int reach = static_cast<int>(std::ceil(r));
    for (int dy = -reach; dy <= reach; ++dy)
        for (int dx = -reach; dx <= reach; ++dx) {
            const float k = std::min(1.0f, r + 0.5f - std::hypot(static_cast<float>(dx), static_cast<float>(dy)));
            if (k <= 0.0f) continue;
            for (int y = std::max(0, dy); y < std::min(h, h + dy); ++y)
                for (int x = std::max(0, dx); x < std::min(w, w + dx); ++x)
                    out[y * w + x] = std::max(out[y * w + x], in[(y - dy) * w + x - dx] * k);
        }
    return out;
}

void build_menu_atlas() {
    if (!g_atlas_pixels.empty()) return;
    g_atlas_pixels.assign(size_t(kAtlasW) * kAtlasH * 4, 0u);
    auto put = [](uint32_t x, uint32_t y, float r, float g, float b, float a) {
        uint8_t* p = &g_atlas_pixels[(size_t(y) * kAtlasW + x) * 4];
        p[0] = static_cast<uint8_t>(r * 255.0f + 0.5f); p[1] = static_cast<uint8_t>(g * 255.0f + 0.5f);
        p[2] = static_cast<uint8_t>(b * 255.0f + 0.5f); p[3] = static_cast<uint8_t>(a * 255.0f + 0.5f);
    };

    // The scrollbar. Every language has the same art, but only the US package keeps the thumb at this spot.
    if (const auto sheet = find_dxt_image(read_cpk_file(translate_guest_path("data/data00_us.cpk"), "id/us", "subscr301.idd"))) {
        auto copy = [&](uint32_t sx, uint32_t sy, uint32_t w, uint32_t h, uint32_t dx, uint32_t dy, float r, float g, float b, bool turned = false) {
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x) {
                    const uint32_t t = turned ? sheet->texel(sx + y, sy + x) : sheet->texel(sx + x, sy + y);
                    const float a = (t >> 24) / 255.0f;
                    put(dx + x, dy + y, std::min(1.0f, (t & 255) / 255.0f * r) * a, std::min(1.0f, (t >> 8 & 255) / 255.0f * g) * a,
                        std::min(1.0f, (t >> 16 & 255) / 255.0f * b) * a, a);
                }
        };
        // The tints are the game's
        copy(0, 0, kTrackW, kTrackH, 0, 0, 1.0f, 0.98f, 0.92f);
        copy(kThumbSrcX, kThumbSrcY, kThumbW, kThumbH, 0, kThumbAtlasY, 1.0f, 0.98f, 0.92f);
        copy(kCapSrcX, kCapSrcY, kCapW, kCapH, kCapAtlasX, kCapAtlasY, 0.608f, 1.749f, 0.56f, true);
        g_scrollbar_art = true;
    }

    // The message font: 20-byte records (id, then the glyph's UVs) and a sheet with R = outline, G = outline + fill
    constexpr size_t kGlyphTable = 0x100c;
    const auto font = find_dxt_image(read_cpk_file(translate_guest_path("data/data13.cpk"), "mess/jp", "common.mes"));
    if (!font || font->blocks < kGlyphTable + 500 * 20) {
        std::fprintf(stderr, "[scarborough mods] Warning: the game's font was not found in data/data13.cpk; Scarborough menu text will be blank\n");
        return;
    }
    uint32_t pen_x = kTrackW + 4, pen_y = 0, row_h = 0;
    for (int style = 0; style < kFontStyles; ++style)
        for (int c = 33; c < 127; ++c) {
            const int id = game_glyph_id(c);
            if (id < 0) continue;
            float uv[4];
            std::memcpy(uv, &font->file[kGlyphTable + id * 20 + 4], sizeof(uv));
            if (!(uv[0] >= 0 && uv[1] >= 0 && uv[2] > uv[0] && uv[3] > uv[1] && uv[2] <= 1 && uv[3] <= 1)) continue;
            const int sx = static_cast<int>(std::lround(uv[0] * font->width)), sy = static_cast<int>(std::lround(uv[1] * font->height));
            const int cw = static_cast<int>(std::lround(uv[2] * font->width)) - sx, ch = static_cast<int>(std::lround(uv[3] * font->height)) - sy;
            const int pad = kGlyphPad, w = cw + 2 * pad, h = ch + 2 * pad;
            if (cw > 100 || ch > 100) continue;
            if (pen_x + w + 1 > kAtlasW) { pen_x = kTrackW + 4; pen_y += row_h + 1; row_h = 0; }
            if (pen_y + h > kCapAtlasY) return;

            std::vector<float> fill(w * h), edge(w * h);
            for (int y = 0; y < ch; ++y)
                for (int x = 0; x < cw; ++x) {
                    const uint32_t t = font->texel(sx + x, sy + y);
                    const float r = (t & 255) / 255.0f, g = (t >> 8 & 255) / 255.0f;
                    fill[(y + pad) * w + x + pad] = g * (1 - r);
                    edge[(y + pad) * w + x + pad] = g * r;
                }
            if (style == kLabelFont) {
                // Menu labels are ready-made pictures in the game: the same letters, a little bolder with a black outline
                fill = grow_mask(fill, w, h, 1.0f);
                edge = grow_mask(fill, w, h, 3.0f);
            }
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const float f = fill[y * w + x], e = edge[y * w + x];
                    if (style == kLabelFont) put(pen_x + x, pen_y + y, f, f, f, e);
                    else put(pen_x + x, pen_y + y, f * 0.969f + e * 0.267f, f * 0.949f + e * 0.149f, f * 0.851f + e * 0.012f, f + e);
                }
            g_glyphs[style][c] = { pen_x / float(kAtlasW), pen_y / float(kAtlasH), (pen_x + w) / float(kAtlasW), (pen_y + h) / float(kAtlasH),
                                   static_cast<float>(cw), static_cast<float>(ch) };
            pen_x += w + 1;
            row_h = std::max(row_h, static_cast<uint32_t>(h));
        }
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
//   Right settings pane: row strips x = 457..1211.5, y = 123 + 48i; our lists use the same rows, with the sub-tab bar above
//   Bottom native description band: y = 556..620
//   Bottom native Back prompt: x = 1010..1175, y = 650..685
constexpr float kLeftCardX0     = 118.0f;
constexpr float kLeftCardX1     = 444.0f;
constexpr float kLeftTabHitX0   = 126.0f;
constexpr float kLeftTabHitX1   = 442.0f;
constexpr float kLeftIconCx     = 167.0f;
constexpr float kLeftTextX      = 202.0f;
constexpr float kLeftTabY0      = 115.0f; // Native mouse table 0xe9c49c: tab i spans 115+55i .. 170+55i
constexpr float kLeftTabPitch   = 55.0f;
constexpr float kScarbTabCy     = 494.0f;
constexpr float kScarbTabY0     = 465.0f;
constexpr float kScarbTabY1     = 524.0f;

constexpr float kRightX0        = 457.0f;
constexpr float kRightX1        = 1200.0f; // the scrollbar starts here
constexpr float kRightW         = kRightX1 - kRightX0;
constexpr float kSubTabH        = 38.0f;
constexpr float kSubTabY0       = 74.0f;
constexpr float kListY0         = 122.955f; // Native Graphics rows
constexpr float kRowH           = 48.01f;
constexpr float kRowStripH      = 38.0f;
// Label scale per font sheet texel and the glyph cells' top below the strip's top, measured from the native rows
constexpr float kLabelSx = 0.4376f, kLabelSy = 0.4957f, kValueSx = 0.4248f, kValueSy = 0.481f, kLabelDy = -1.0f;
constexpr float kStripOpacity   = 0.63f;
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

// Matches where the game's 2D UI ends up on the active framebuffer (sub_00c56816 and mods_ui_squeeze)
UiViewport compute_ui_viewport(float w, float h) {
    UiViewport vp{};
    if (w <= 0.0f || h <= 0.0f) return vp;
    float target_aspect = 16.0f / 9.0f;
    if (!g_game_preserve_aspect) { // what the game is actually using, not the pending setting
        target_aspect = std::min(w / h, target_aspect);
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

void hook_player_damage(CpuCtx* __restrict ctx) {
    if (!g_settings.god_mode) { g_orig_player_damage(ctx); return; }
    ctx->esp += 12u; // ret 8. Zero damage would still cost a hit in Alfheim, so skip the whole thing
}

// Both values, otherwise the bar drains back to the old health and that counts as damage taken in the verse results
void set_player_hp(uint8_t* mem, uint32_t pl, int32_t hp) {
    wr32(mem, pl + PL_HP, static_cast<uint32_t>(hp));
    wr32(mem, pl + PL_HP_LEFT, static_cast<uint32_t>(hp));
}

void hook_gradient_blend(CpuCtx* __restrict ctx) {
    const uint32_t self = ctx->ecx; // this
    g_orig_gradient_blend(ctx);
    if (g_settings.disable_gradient) wr32(ctx->mem, self + 0x70u, 0u); // 0.0f
}

void hook_bloom_draw(CpuCtx* __restrict ctx) {
    wr32(ctx->mem, VA_HDR_FLAG, 1u); // also for saves that have HDR off
    const uint32_t strength_va = ctx->ecx + 0x4cu;
    const float strength = rdf32(ctx->mem, strength_va);
    wrf32(ctx->mem, strength_va, strength * static_cast<float>(g_settings.bloom_pct) / 100.0f);
    g_orig_bloom_draw(ctx);
    wrf32(ctx->mem, strength_va, strength);
}

// One row less, and Vsync in the place of HDR
void hook_gfx_build_rows(CpuCtx* __restrict ctx) {
    wr32(ctx->mem, ctx->esp + 4u, GFX_OPTION_VSYNC);
    g_orig_gfx_build_rows(ctx);
}

void hook_gfx_row_init(CpuCtx* __restrict ctx) {
    if (rd32(ctx->mem, ctx->esp + 4u) == GFX_OPTION_HDR) wr32(ctx->mem, ctx->esp + 4u, GFX_OPTION_VSYNC);
    g_orig_gfx_row_init(ctx);
}

// Finds the clicked arrows from (option - first visible row), which is one too many for Vsync now
void hook_gfx_edit_state(CpuCtx* __restrict ctx) {
    uint8_t* mem = ctx->mem;
    const uint32_t first_visible_va = rd32(mem, ctx->ecx + 0x80u) + 0xb0u;
    const uint32_t first_visible = rd32(mem, first_visible_va);
    const bool vsync = rd32(mem, rd32(mem, ctx->ecx + 0x84u) + 0x118u) == GFX_OPTION_VSYNC;
    if (vsync) wr32(mem, first_visible_va, first_visible + 1u);
    g_orig_gfx_edit_state(ctx);
    if (vsync) wr32(mem, first_visible_va, first_visible);
}

void hook_fps_apply(CpuCtx* __restrict ctx) {
    if (!g_settings.cutscenes_60fps) { g_orig_fps_apply(ctx); return; }
    wr32(ctx->mem, VA_FPS_PENDING, 0u);
    wr32(ctx->mem, VA_FLAG_SYSTEM, rd32(ctx->mem, VA_FLAG_SYSTEM) & ~FLAG_SYSTEM_30FPS);
    ctx->esp += 4u; // ret
}

// The end of the Chapter I flashback turns Bayonetta 1 degree back and forth on every frame of its animation (issues #85 and
// #160). At 30 fps only every second frame is drawn so it never shows, at 60 fps she shakes. So when a rotation is the same
// two frames away but not one frame away, use the middle.
void hook_motion_rot(CpuCtx* __restrict ctx) {
    uint8_t* mem = ctx->mem;
    const bool cutscene = rd32(mem, ctx->esp) == VA_CUTSCENE_ROT_RET;
    uint32_t args[4];
    for (uint32_t i = 0; i < 4; ++i) args[i] = rd32(mem, ctx->esp + 4u + i * 4u);
    g_orig_motion_rot(ctx);
    if (!cutscene || !g_settings.cutscenes_60fps) return;
    const uint32_t out = args[0];
    const float frame = std::bit_cast<float>(args[2]);
    const float step = frame < 2.0f ? 1.0f : -1.0f; // the first two frames have nothing to look back at
    float rot[3][3]; // this frame, one away, two away
    for (uint32_t n = 0; n < 3; ++n) {
        if (n != 0) {
            args[2] = std::bit_cast<uint32_t>(frame + step * static_cast<float>(n));
            guest_call_cdecl(ctx, VA_MOTION_ROT_FN, args, 4);
        }
        for (uint32_t i = 0; i < 3; ++i) rot[n][i] = rdf32(mem, out + i * 4u);
    }
    for (uint32_t i = 0; i < 3; ++i) {
        const float d = rot[1][i] - rot[0][i];
        const bool shakes = std::fabs(rot[2][i] - rot[0][i]) < 1e-4f && std::fabs(d) < 0.05f;
        wrf32(mem, out + i * 4u, shakes ? rot[0][i] + d * 0.5f : rot[0][i]);
    }
}

// At 30 fps the game ends a scene 2 frames before its length, at 60 fps 1 frame before. Rodin's greeting has a command on
// that extra frame that starts the scene where he opens the shop, so it played on every visit (issue #173). Skip a command
// like that when the frame before was already the last one at 30 fps.
void hook_scene_change(CpuCtx* __restrict ctx) {
    uint8_t* mem = ctx->mem;
    const uint32_t player = ctx->ecx;
    if (g_settings.cutscenes_60fps && rd32(mem, ctx->esp) == RET_SCRIPT_CHANGE) {
        const uint32_t cut = rd32(mem, player + 0x18u); // the current one
        if (rd32(mem, player + 0x20u) == cut &&
            rdf32(mem, player + 0x24u) >= rdf32(mem, player + 0x48u + cut * 0x10u) - 2.0f &&
            call_thiscall(ctx, VA_IS_LAST_CUT_FN, player, { cut })) {
            // a scene made for 60 fps gets to its last frame in the original too (same check as at 0x00536120)
            const uint32_t data = rd32(mem, rd32(mem, player) + 0x47d4u);
            const uint32_t header = call_thiscall(ctx, rd32(mem, rd32(mem, data)), data);
            if (header ? rd32(mem, header) == 30u : rd32(mem, player + 0x8u) == 0u) {
                ctx->esp += 16u; // ret 0xc
                return;
            }
        }
    }
    g_orig_scene_change(ctx);
}

void hook_screen_quad_init(CpuCtx* __restrict ctx) {
    // The pass copies a texture of the target's size with point sampling, so any offset inside the texel reads the
    // same texel. 1/16 of a 720p texel stays inside it up to 16 times 720p.
    constexpr float o = 1.0f / 16.0f;
    static const struct { uint32_t va; float was, now; } k[] = {
        { 0x00da5864u, 1279.0f,            1280.0f },                 // quad right; sub_00b1af10 reads it too, so restore
        { 0x00da5860u, 719.0f,             720.0f },                  // quad bottom
        { 0x00da585cu, -0.5f / 1280.0f,    (-1.0f + o) / 1280.0f },   // u at x = -1
        { 0x00da5858u, -0.5f / 720.0f,     (-1.0f + o) / 720.0f },    // v at y = -1
        { 0x00da5854u, 1279.5f / 1280.0f,  (1280.0f + o) / 1280.0f }, // u at quad right
        { 0x00da5850u, 719.5f / 720.0f,    (720.0f + o) / 720.0f },   // v at quad bottom
        { 0x00da5844u, 2559.5f / 1280.0f,  (2559.0f + o) / 1280.0f }, // u at x = 2559 (triangle, position kept)
        { 0x00da5840u, 1439.5f / 720.0f,   (1439.0f + o) / 720.0f },  // v at y = 1439
    };
    uint8_t* mem = ctx->mem;
    bool known = true; // only the build these were read from
    for (const auto& c : k) known = known && std::fabs(rdf32(mem, c.va) - c.was) < 1e-6f;
    if (known) for (const auto& c : k) wrf32(mem, c.va, c.now);
    g_orig_screen_quad_init(ctx);
    if (known) for (const auto& c : k) wrf32(mem, c.va, c.was);
}

// "Camera Field of View (FOV)": the game writes its own FOV on every camera update, so ours goes in right before the
// matrices are built from it. The game's value is put back before the next update, as its zooms start from it, unless
// something else (a cutscene) has set a new one by then.
float g_fov_ours = 0.0f; // 0 = not in place
float g_fov_game = 0.0f;

void restore_game_fov(uint8_t* mem) {
    if (g_fov_ours > 0.0f && rdf32(mem, VA_CAM_GAME + 0x94u) == g_fov_ours) wrf32(mem, VA_CAM_GAME + 0x94u, g_fov_game);
    g_fov_ours = 0.0f;
}

void hook_cam_build(CpuCtx* __restrict ctx) {
    uint8_t* mem = ctx->mem;
    if (ctx->ecx == VA_CAM_GAME) {
        restore_game_fov(mem); // still in place when the gameplay update didn't run
        if (g_settings.fov_deg > 0 && rd32(mem, VA_CAM_GAME + 0x778u) == 1u) {
            g_fov_game = rdf32(mem, VA_CAM_GAME + 0x94u);
            g_fov_ours = static_cast<float>(g_settings.fov_deg) * (3.14159265f / 180.0f);
            wrf32(mem, VA_CAM_GAME + 0x94u, g_fov_ours);
        }
    }
    g_orig_cam_build(ctx);
}

// "Disable Camera Roll": keep the world's up vector through the missile flight's camera update, so the horizon stays
// level. The update eases the working up vector [cam+0x1d0] towards the wanted one, and the game leans the working one
// towards the missile again between updates, so both are put back: one before the update, one after.
void hook_cam_gameplay(CpuCtx* __restrict ctx) {
    uint8_t* mem = ctx->mem;
    const uint32_t cam  = ctx->ecx;
    if (cam == VA_CAM_GAME) restore_game_fov(mem);
    const uint32_t type = is_valid_guest_ptr(cam) ? rd32(mem, cam + 0xcf0u) : 0u;
    const bool level = g_settings.no_camera_roll && (type == 6u || type == 0x3eu || type == 0x3fu);
    const auto world_up = [mem](uint32_t va) { wrf32(mem, va, 0.0f); wrf32(mem, va + 4u, 1.0f); wrf32(mem, va + 8u, 0.0f); };
    if (level) world_up(cam + 0x1d0u);
    g_orig_cam_gameplay(ctx);
    if (level) world_up(cam + 0xbb0u);
}

void hook_gauge_draw(CpuCtx* __restrict ctx) {
    if (g_settings.easier_mashing && rd32(ctx->mem, ctx->esp) == VA_MASH_GAUGE_RET) {
        const uint32_t mash = ctx->esi; // the caller's mash prompt slot
        wrf32(ctx->mem, mash + 0x30u, 1.5f);
        wrf32(ctx->mem, ctx->esp + 4u, rdf32(ctx->mem, mash + 0x28u) / 1.5f + rdf32(ctx->mem, mash + 0x2cu));
    }
    g_orig_gauge_draw(ctx);
}

// Run a prompt update with the pad's new presses changed to `pressed`
static void prompt_update(CpuCtx* __restrict ctx, GuestFunc orig, uint32_t pressed) {
    const uint32_t real = rd32(ctx->mem, VA_PAD_STATE + 4u);
    wr32(ctx->mem, VA_PAD_STATE + 4u, pressed);
    orig(ctx);
    wr32(ctx->mem, VA_PAD_STATE + 4u, real);
}

// "Quick Time Events: Easier": a press while the timing prompt is still coming up is kept and sent when the prompt
// starts to take it, so it passes where the game counts a miss. "Automatic" sends that press without one.
void hook_timing_update(CpuCtx* __restrict ctx) {
    static bool early = false;
    uint8_t* mem = ctx->mem;
    const uint32_t prompt = ctx->ecx + 0x34u;
    uint32_t pressed = rd32(mem, VA_PAD_STATE + 4u);
    if (g_settings.qte_mode != 0 && ctx->ecx == VA_PROMPT_MGR && rd32(mem, prompt) != 0u) {
        const uint32_t state = rd32(mem, prompt + 0x4u), button = rd32(mem, prompt + 0x30u);
        if (state <= 1u) {
            early = early || (pressed & button) != 0u || g_settings.qte_mode == 2;
            pressed &= ~button;
        } else if (state <= 3u && early) {
            pressed |= button;
            early = false;
        }
    } else {
        early = false;
    }
    prompt_update(ctx, g_orig_timing_update, pressed);
}

// "Quick Time Events: Automatic": press each running mash gauge's button once per frame and mark the timed prompts pressed
void hook_mash_update(CpuCtx* __restrict ctx) {
    uint8_t* mem = ctx->mem;
    const uint32_t mgr = ctx->ecx;
    uint32_t pressed = rd32(mem, VA_PAD_STATE + 4u);
    if (g_settings.qte_mode == 2 && mgr == VA_PROMPT_MGR) {
        for (uint32_t slot = mgr + 0x6cu; slot < mgr + 0x6cu + 2u * 0x70u; slot += 0x70u)
            if (rd32(mem, slot) != 0u && rd32(mem, slot + 0x4u) <= 1u) pressed |= rd32(mem, slot + 0x40u);
        for (uint32_t slot = mgr + 0x14cu; slot < mgr + 0x14cu + 2u * 0x18u; slot += 0x18u)
            if (rd32(mem, slot) != 0u && rd32(mem, slot + 0x4u) <= 1u) wr32(mem, slot + 0xcu, 1u);
    }
    prompt_update(ctx, g_orig_mash_update, pressed);
}

// "Quick Time Events: Automatic": a torture attack's gauge gets its button, or its stick move, every frame
void hook_player_gauge(CpuCtx* __restrict ctx) {
    uint8_t* mem = ctx->mem;
    const uint32_t player = ctx->ecx, in = player + 0x94b48u, real = rd32(mem, in);
    if (g_settings.qte_mode == 2)
        wr32(mem, in, real | (rd32(mem, player + 0x93a1cu) == 1u ? 0xf0000u : rd32(mem, ctx->esp + 4u)));
    g_orig_player_gauge(ctx);
    wr32(mem, in, real);
}

// "Jeanne Witch Time Like Bayonetta": the dodge updates only read the character for Jeanne's stricter Witch Time, so
// they get to see Bayonetta while they run
static void dodge_update(CpuCtx* __restrict ctx, GuestFunc orig) {
    const bool swap = g_settings.jeanne_witch_time && rd32(ctx->mem, VA_CHARACTER) == 1u;
    if (swap) wr32(ctx->mem, VA_CHARACTER, 0u);
    orig(ctx);
    if (swap) wr32(ctx->mem, VA_CHARACTER, 1u);
}
void hook_dodge_update(CpuCtx* __restrict ctx) { dodge_update(ctx, g_orig_dodge_update); }
void hook_dodge_update_2(CpuCtx* __restrict ctx) { dodge_update(ctx, g_orig_dodge_update_2); }

// One sound update at a time (issue #71). While the game pauses or quits the game update is short, so both jobs can get
// here together; each then deletes the same finished sound and the second one reads the cleared block (0x00c58208).
void hook_sound_update(CpuCtx* __restrict ctx) {
    static std::mutex mtx;
    std::lock_guard<std::mutex> lock(mtx);
    g_orig_sound_update(ctx);
}

// The audio job runs beside the game update, so it can read a camera that was just made and isn't placed yet. At the end of
// a verse that put the listener near the world's origin for one frame, which is inside the plaza's music zone in Chapter 1,
// and the zone doesn't stop its track when you leave it (issue #168). The call after the game update copies it anyway.
void hook_listener_update(CpuCtx* __restrict ctx) {
    if (rd32(ctx->mem, ctx->esp + 4u) == RET_AUDIO_JOB_SOUND && !(rd32(ctx->mem, VA_FLAG_SYSTEM) & FLAG_SYSTEM_NO_UPDATE)) {
        ctx->esp += 4u;
        return;
    }
    g_orig_listener_update(ctx);
}

// Keep the frame rate exact however long the game has been open (issue #147). A float this big only holds steps of 0.125 ms
// after 17 minutes and 0.25 ms after 35, so 60 fps became 60.15 and then 59.7. Cutscenes drifted off their sound, and every
// 25 to 30 seconds the frame pacer (0x0049e0d0) made up 100 ms at once. So carry what the rounding lost to the next frame.
void limit_frame(CpuCtx* ctx, GuestFunc orig, uint32_t frame_ms_va, double want_ms = 0.0) {
    static float  last = 0.0f;
    static double lost = 0.0;
    const float before = rdf32(ctx->mem, VA_FRAME_DEADLINE), frame_ms = rdf32(ctx->mem, frame_ms_va);
    orig(ctx);
    if (before != last) lost = 0.0; // the pacer moved it
    last = rdf32(ctx->mem, VA_FRAME_DEADLINE);
    if (last != before + frame_ms) { lost = 0.0; return; } // running late, so the limiter started over from now
    const double exact = static_cast<double>(before) + (want_ms > 0.0 ? want_ms : frame_ms) + lost;
    last = static_cast<float>(exact);
    lost = exact - last;
    wrf32(ctx->mem, VA_FRAME_DEADLINE, last);
}
// The game runs at 59.94 fps, so a 60 Hz screen has to show one frame twice about every 17 seconds (issue #118). Follow the
// screen when it's that close, but not while a cutscene has an audio track, as the picture would drift off the sound.
void hook_limit_60(CpuCtx* __restrict ctx) {
    const bool track = rd32(ctx->mem, VA_CUTSCENE_TRACK) != 0xffffffffu;
    limit_frame(ctx, g_orig_limit_60, VA_FRAME_MS_60, track ? 0.0 : g_display_frame_ms.load(std::memory_order_relaxed));
}
void hook_limit_30(CpuCtx* __restrict ctx) { limit_frame(ctx, g_orig_limit_30, VA_FRAME_MS_30); }

// Prepare every streamed cutscene track (issue #118). One that is not prepared needs about 0.1 s before its first sample,
// and the frame pacer (0x0049e0d0) then holds a single frame that long so the picture waits for the sound.
void hook_track_prepare(CpuCtx* __restrict ctx) {
    uint8_t* mem = ctx->mem;
    const uint32_t bank = rd32(mem, ctx->ecx + 0x18u), id = rd32(mem, ctx->esp + 4u);
    g_orig_track_prepare(ctx);
    if (ctx->eax != 0u || std::memcmp(mem + bank + 0x8u, "ev", 2) != 0 || id >= rd32(mem, bank + 0x18u)) return;
    const uint32_t entry = rd16(mem, bank + rd32(mem, bank + 0x1cu) + id * 2u);
    if (entry != 0xffffu) ctx->eax = (rd32(mem, bank + rd32(mem, bank + 0x20u) + entry * 0x50u) >> 4) & 1u;
}

// The frame waits here when a door shuts and the game frees the sounds of the area behind it (issue #118). Stopping only
// takes a few quick passes, so nearly all of that time was the 10 ms sleeps. Same loop with 1 ms.
void hook_stream_wait(CpuCtx* __restrict ctx) {
    const uint32_t stream = rd32(ctx->mem, ctx->esp + 4u);
    if (stream == 0u) { g_orig_stream_wait(ctx); return; } // logs an error
    while (call_cdecl(ctx, VA_STREAM_BUSY_FN, { stream, 1u }) != 0u) {
        call_cdecl(ctx, VA_SOUND_STEP_1_FN);
        call_cdecl(ctx, VA_SOUND_STEP_2_FN);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ctx->esp += 4u; // ret
}

// New saves and "Default" in the Options menu start with the camera not inverted
void hook_default_no_invert(CpuCtx* __restrict ctx) {
    ctx->eax = 1u;
    ctx->esp += 4u; // ret
}

void hook_blur_src_draw(CpuCtx* __restrict ctx) {
    if (rd32(ctx->mem, VA_DEPTH_PASS_FLAG) != 0) {
        uint8_t* mem = ctx->mem;
        const uint32_t item = ctx->ecx;
        const uint32_t vtbl = is_valid_guest_ptr(item) ? rd32(mem, item) : 0u;
        const uint32_t depth_fn = is_valid_guest_ptr(vtbl) ? rd32(mem, vtbl + 0xcu) : 0u;
        const uint32_t mdl_ptr_ptr = is_valid_guest_ptr(item) ? rd32(mem, item + 0x4u) : 0u;
        const uint32_t mdl = is_valid_guest_ptr(mdl_ptr_ptr) ? rd32(mem, mdl_ptr_ptr) : 0u;
        if (is_valid_guest_ptr(mdl) && depth_fn) {
            wr32(mem, item + 0x8u, 0u);
            wr32(mem, item + 0xcu, rd32(mem, mdl + 0x98u));
            wr32(mem, item + 0x10u, rd32(mem, mdl + 0x9cu));
            dispatch_tail(ctx, depth_fn);
            return;
        }
    }
    g_orig_blur_src_draw(ctx);
}

static void run_override_shader_draw(CpuCtx* __restrict ctx, GuestFunc orig) {
    uint8_t* mem = ctx->mem;
    const uint32_t self = ctx->ecx;
    uint32_t normal_sh = 0;
    uint32_t saved_min = 0, saved_num = 0, saved_base = 0;
    if (is_valid_guest_ptr(self) && rd32(mem, self + 0x38u) != 0) {
        const uint32_t ov_sh = rd32(mem, self + 0x34u);
        const uint32_t mdl   = rd32(mem, self + 0x8u);
        if (is_valid_guest_ptr(ov_sh) && is_valid_guest_ptr(mdl)) {
            const uint32_t batches = rd32(mem, mdl + 0x9cu);
            if (is_valid_guest_ptr(batches)) {
                const uint32_t batch_idx = rd32(mem, ctx->esp + 4u);
                const uint32_t batch = batches + batch_idx * 0x60u;
                wr32(mem, ov_sh + 0x10u, rd32(mem, batch + 0x2cu));
                wr32(mem, ov_sh + 0x14u, rd32(mem, batch + 0x30u));
                wr32(mem, ov_sh + 0x18u, rd32(mem, batch + 0x34u));
                const uint32_t sh_idx = rd32(mem, self + 0xe64u);
                const uint32_t cand = self + sh_idx * 0x2d4u + 0x3cu;
                if (cand != ov_sh && is_valid_guest_ptr(cand)) {
                    normal_sh  = cand;
                    saved_min  = rd32(mem, normal_sh + 0x10u);
                    saved_num  = rd32(mem, normal_sh + 0x14u);
                    saved_base = rd32(mem, normal_sh + 0x18u);
                }
            }
        }
    }
    orig(ctx);
    if (normal_sh) {
        wr32(mem, normal_sh + 0x10u, saved_min);
        wr32(mem, normal_sh + 0x14u, saved_num);
        wr32(mem, normal_sh + 0x18u, saved_base);
    }
}

void hook_stage_override_draw(CpuCtx* __restrict ctx) {
    run_override_shader_draw(ctx, g_orig_stage_override_draw);
}

void hook_skin_override_draw(CpuCtx* __restrict ctx) {
    run_override_shader_draw(ctx, g_orig_skin_override_draw);
}

void hook_ui_sprite_draw(CpuCtx* __restrict ctx) {
    g_drawing_ui_sprite = true;
    g_orig_ui_sprite_draw(ctx);
    g_drawing_ui_sprite = false;
}

void hook_world_to_ui(CpuCtx* __restrict ctx) {
    const uint32_t ret = rd32(ctx->mem, ctx->esp);
    const uint32_t out = rd32(ctx->mem, ctx->esp + 4u);
    g_orig_world_to_ui(ctx);
    if (std::find(std::begin(VA_WORLD_TO_UI_RETS), std::end(VA_WORLD_TO_UI_RETS), ret) != std::end(VA_WORLD_TO_UI_RETS))
        wrf32(ctx->mem, out, 640.0f + (rdf32(ctx->mem, out) - 640.0f) / mods_ui_squeeze());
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
        "Renders at your display's native aspect ratio (16:10, 21:9, 32:9). Takes effect after a restart.",
        []() -> std::string {
            return (g_settings.aspect_mode == AspectMode::AutoNative) ? "Auto (Native)" : "16:9";
        },
        [](int d) {
            (void)d;
            g_settings.aspect_mode = (g_settings.aspect_mode == AspectMode::AutoNative)
                                         ? AspectMode::Standard16_9 : AspectMode::AutoNative;
            save_settings();
            show_toast("Restart to Apply Aspect Ratio");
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
        "Disable Camera Roll",
        "Keeps the horizon level in Chapter 14's missile flight instead of rolling with the missile. For motion sickness.",
        []() -> std::string { return yes_no(g_settings.no_camera_roll); },
        [](int) { g_settings.no_camera_roll = !g_settings.no_camera_roll; save_settings(); },
        false
    },
    {
        "Vulkan Present / V-Sync",
        "Mailbox gives tear-free lowest latency. FIFO enforces classic V-Sync. Immediate disables sync. Game Graphics V-Sync Off also forces Immediate.",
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
        "Hide Gameplay HUD",
        "Hides the in-game health bar, magic gauge, and combo HUD for clean screenshots or immersive play.",
        []() -> std::string { return yes_no(g_settings.hide_hud); },
        [](int) { g_settings.hide_hud = !g_settings.hide_hud; save_settings(); },
        false
    },
    {
        "Skip Intro Movies",
        "Skips the SEGA and PlatinumGames logos and the opening movie, so launch goes straight to the title screen. Takes effect at the next launch.",
        []() -> std::string { return yes_no(g_settings.skip_intro_movies); },
        [](int) { g_settings.skip_intro_movies = !g_settings.skip_intro_movies; save_settings(); },
        false
    },
    {
        "Disable Gradient",
        "Removes the colour gradient the game draws over the 3D scene, like BayoHook's Disable Gradient.",
        []() -> std::string { return yes_no(g_settings.disable_gradient); },
        [](int) { g_settings.disable_gradient = !g_settings.disable_gradient; save_settings(); },
        false
    },
    {
        "Colour Filter",
        "How strong the tint over the 3D scene is, like the yellow of Vigrid. 0% turns it off, coloured lights stay.",
        []() -> std::string { return std::to_string(g_settings.colour_filter_pct) + "%"; },
        [](int d) {
            g_settings.colour_filter_pct = (g_settings.colour_filter_pct / 10 + (d == 0 ? 1 : d) + 11) % 11 * 10; // 0..100, wraps
            save_settings();
        },
        false
    },
    {
        "Bloom Strength",
        "How strong the bloom is, the glow around bright surfaces. 0% turns it off.",
        []() -> std::string { return std::to_string(g_settings.bloom_pct) + "%"; },
        [](int d) {
            g_settings.bloom_pct = (g_settings.bloom_pct / 10 + (d == 0 ? 1 : d) + 11) % 11 * 10; // 0..100, wraps
            save_settings();
        },
        false
    },
    {
        "Colour Depth",
        "16-bit keeps finer steps in fog, glows and dark skies. Costs GPU time, most of all at 4K with anti-aliasing. Takes effect after a restart.",
        []() -> std::string { return g_settings.color_16bit ? "16-bit" : "8-bit (Original)"; },
        [](int) {
            g_settings.color_16bit = !g_settings.color_16bit;
            save_settings();
            show_toast("Restart to Apply Colour Depth");
        },
        false
    },
    {
        "60 FPS Cutscenes",
        "Plays cutscenes at 60 fps instead of 30, like BayoHook's 60 FPS Cutscenes. Applies from the next cutscene.",
        []() -> std::string { return yes_no(g_settings.cutscenes_60fps); },
        [](int) { g_settings.cutscenes_60fps = !g_settings.cutscenes_60fps; save_settings(); },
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
        "Game Speed (Turbo / Slow-Mo)",
        "Adjusts the native engine simulation speed (Turbo Mode at 1.20x-1.50x, or Slow-Mo for combo study).",
        []() -> std::string { return kGameSpeedLabels[std::clamp(g_settings.game_speed_idx, 0, kNumGameSpeeds - 1)]; },
        [](int d) {
            int cur = g_settings.game_speed_idx;
            // Confirm/click wraps so a mouse-only user can get back from 2.00x
            cur = (d == 0) ? (cur + 1) % kNumGameSpeeds : std::clamp(cur + d, 0, kNumGameSpeeds - 1);
            g_settings.game_speed_idx = cur;
            save_settings();
        },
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
        "Easier Mashing",
        "Button mash prompts need far fewer presses, like BayoHook's Easier Mashing.",
        []() -> std::string { return yes_no(g_settings.easier_mashing); },
        [](int) { g_settings.easier_mashing = !g_settings.easier_mashing; save_settings(); },
        false
    },
    {
        "Jeanne Witch Time Like Bayonetta",
        "Jeanne gets Witch Time from a normal dodge, with the same timing as Bayonetta, instead of needing Moth Within.",
        []() -> std::string { return yes_no(g_settings.jeanne_witch_time); },
        [](int) { g_settings.jeanne_witch_time = !g_settings.jeanne_witch_time; save_settings(); },
        false
    },
    {
        "Quick Time Events",
        "Easier: pressing a cutscene button prompt early still counts. Automatic: prompts, mashing and stick spinning are done for you.",
        []() -> std::string {
            static constexpr const char* kModes[] = { "Original", "Easier", "Automatic" };
            return kModes[std::clamp(g_settings.qte_mode, 0, 2)];
        },
        [](int d) {
            // Confirm/click wraps, as Game Speed does
            g_settings.qte_mode = (d == 0) ? (g_settings.qte_mode + 1) % 3 : std::clamp(g_settings.qte_mode + d, 0, 2);
            save_settings();
        },
        false
    },
};

static const MenuItemDef kTab2Items[] = {
    {
        "3rd Accessory Slot",
        "Equips a third accessory in Bayonetta's hidden 3rd accessory slot. Easy modes use this slot for Immortal Marionette.",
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
        "D-Pad Weapon Sets",
        "In gameplay, hold a D-Pad direction to store the weapons you are holding on it. Tap it to load them into your other weapon set, then press the weapon swap button. Replaces the D-Pad item shortcuts.",
        []() -> std::string { return yes_no(g_settings.dpad_weapons); },
        [](int) { g_settings.dpad_weapons = !g_settings.dpad_weapons; save_settings(); },
        false
    },
    {
        "Difficulty Override",
        "Changes the active difficulty when picked. Enemy sets update at the next chapter load.",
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
        "Refill HP & Magic Now",
        "Immediately restores Bayonetta's health and Umbran Magic gauge to maximum.",
        []() -> std::string { return "Refill"; },
        [](int d) {
            if (d == 0) {
                g_refill_req = true;
                show_toast("HP & Magic Restored");
            }
        },
        true
    },
    {
        "Add 100,000 Halos",
        "Grants 100,000 Halos for Rodin's Gates of Hell shop.",
        []() -> std::string { return "Add"; },
        [](int d) {
            if (d == 0) {
                g_add_halos_req += 100000;
                show_toast("100,000 Halos Added");
            }
        },
        true
    },
    {
        "Max Halos (99,999,999)",
        "Sets Halos to the maximum cap of 99,999,999.",
        []() -> std::string { return "Set Max"; },
        [](int d) {
            if (d == 0) {
                g_max_halos_req = true;
                show_toast("Halos Set to 99,999,999");
            }
        },
        true
    },
    {
        "Reset All Settings to Defaults",
        "Restores all Scarborough graphics fixes and BayoHook toggles to recommended defaults.",
        []() -> std::string { return "Reset"; },
        [](int d) {
            if (d == 0) {
                g_settings = ScarboroughSettings{};
                g_dof_dirty.store(true, std::memory_order_relaxed);
                g_vsync_dirty.store(true, std::memory_order_relaxed);
                save_settings();
                show_toast("Settings Reset to Defaults");
            }
        },
        true
    },
};

// One Button Mapping row per physical input: Left/Right/Confirm cycles what the game sees when it is pressed
template <int I> std::string pad_row_value() {
    int8_t to = g_settings.pad_map[I];
    return (to < 0) ? "Nothing" : kPadValues[to];
}
template <int I> void pad_row_adjust(int d) {
    int v = g_settings.pad_map[I] + 1; // 0 = Nothing, 1..kPadInputCount = PadA..PadBack
    v = (v + (d == 0 ? 1 : d) + kPadInputCount + 1) % (kPadInputCount + 1);
    g_settings.pad_map[I] = static_cast<int8_t>(v - 1);
    save_settings();
}
#define PAD_ROW(I) { kPadRows[I], \
    "Pick which button the game sees when you press this one, or Nothing. If no button is left on A or B, the A or B button keeps doing it.", \
    &pad_row_value<I>, &pad_row_adjust<I>, false }

static const MenuItemDef kTab3Items[] = {
    {
        "Layout",
        "Bayonetta 2 moves Lock On to LT and Change Weapons to RB. Taunt stays on LB, see Taunt on D-Pad Down. Edit the rows below for your own layout.",
        []() -> std::string {
            if (std::memcmp(g_settings.pad_map, ScarboroughSettings{}.pad_map, sizeof(PadMap)) == 0) return "Default";
            if (std::memcmp(g_settings.pad_map, kPadLayoutBayo2, sizeof(PadMap)) == 0) return "Bayonetta 2";
            return "Custom";
        },
        [](int) {
            // Two presets, so any press flips between them (Custom goes to Default)
            bool is_default = std::memcmp(g_settings.pad_map, ScarboroughSettings{}.pad_map, sizeof(PadMap)) == 0;
            std::memcpy(g_settings.pad_map, is_default ? kPadLayoutBayo2 : ScarboroughSettings{}.pad_map, sizeof(PadMap));
            save_settings();
        },
        false
    },
    {
        "Use in Menus",
        "No keeps the game's default buttons in menus (pause, items, chapter select, shop) and uses your layout only in gameplay.",
        []() -> std::string { return yes_no(g_settings.pad_map_in_menus); },
        [](int) { g_settings.pad_map_in_menus = !g_settings.pad_map_in_menus; save_settings(); },
        false
    },
    {
        "Taunt on D-Pad Down",
        "In gameplay, D-Pad Down taunts, as in Bayonetta 2. It replaces what D-Pad Down did there, the taunt button keeps working and menus keep D-Pad Down.",
        []() -> std::string { return yes_no(g_settings.dpad_down_taunt); },
        [](int) { g_settings.dpad_down_taunt = !g_settings.dpad_down_taunt; save_settings(); },
        false
    },
    {
        "Rumble Intensity",
        "How strong the controller rumbles, as a share of what the game asks for.",
        []() -> std::string { return std::to_string(g_settings.rumble_pct) + "%"; },
        [](int d) {
            g_settings.rumble_pct = (g_settings.rumble_pct / 10 - 1 + (d == 0 ? 1 : d) + 10) % 10 * 10 + 10; // 10..100, wraps
            save_settings();
        },
        false
    },
    PAD_ROW(PadA), PAD_ROW(PadB), PAD_ROW(PadX), PAD_ROW(PadY), PAD_ROW(PadLB), PAD_ROW(PadRB),
    PAD_ROW(PadLT), PAD_ROW(PadRT), PAD_ROW(PadL3), PAD_ROW(PadR3), PAD_ROW(PadBack),
    {
        "Reset Button Mapping",
        "Puts every button back to the game's default layout.",
        []() -> std::string { return "Reset"; },
        [](int d) {
            if (d == 0) {
                std::memcpy(g_settings.pad_map, ScarboroughSettings{}.pad_map, sizeof(g_settings.pad_map));
                save_settings();
                show_toast("Button Mapping Reset");
            }
        },
        true
    },
};
#undef PAD_ROW

struct TabDef {
    const char*        title;
    const MenuItemDef* items;
    int                count;
};

static const TabDef kTabs[4] = {
    { "Graphics & Fixes", kTab0Items, static_cast<int>(sizeof(kTab0Items) / sizeof(kTab0Items[0])) },
    { "Combat & Cheats",  kTab1Items, static_cast<int>(sizeof(kTab1Items) / sizeof(kTab1Items[0])) },
    { "Player & Tools",   kTab2Items, static_cast<int>(sizeof(kTab2Items) / sizeof(kTab2Items[0])) },
    { "Button Mapping",   kTab3Items, static_cast<int>(sizeof(kTab3Items) / sizeof(kTab3Items[0])) },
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
            // The overlay is laid out in backbuffer space and the backbuffer is stretched to the window,
            // so map the cursor into backbuffer space first.
            float fb_w = g_fb_w ? static_cast<float>(g_fb_w) : static_cast<float>(win_w);
            float fb_h = g_fb_h ? static_cast<float>(g_fb_h) : static_cast<float>(win_h);
            float fx = raw_x * fb_w / static_cast<float>(win_w);
            float fy = raw_y * fb_h / static_cast<float>(win_h);
            UiViewport vp = compute_ui_viewport(fb_w, fb_h);
            if (vp.sx > 0.0f && vp.sy > 0.0f) {
                s.mx = (fx - vp.ox) / vp.sx;
                s.my = (fy - vp.oy) / vp.sy;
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

// Native tabs whose right pane has a second sub-tab drawn by us (g_host_subtab == 1)
inline bool is_host_tab(uint32_t tab) {
    return tab == kControllerTabIndex || tab == kGraphicsTabIndex;
}

// Helper: map current left-column tab + subtab to kTabs index
// (0=Graphics & Fixes, 1=Combat & Cheats, 2=Player & Tools, 3=Button Mapping)
int get_active_custom_tab_index(uint32_t left_cursor) {
    if (left_cursor == kGraphicsTabIndex) return 0;   // Scarborough Fixes inside native Graphics tab
    if (left_cursor == kControllerTabIndex) return 3; // Button Mapping inside native Controller tab
    return (g_scarb_subtab == 0) ? 1 : 2;             // Combat & Cheats / Player & Tools inside Scarborough tab
}

void select_options_tab(CpuCtx* ctx, uint32_t opt_this, uint32_t new_tab) {
    uint8_t* mem = ctx->mem;
    uint32_t prev = rd32(mem, opt_this + 0x60u);
    wr32(mem, opt_this + 0x64u, prev);
    wr32(mem, opt_this + 0x60u, new_tab);
    g_opt_cursor = new_tab;
    if (new_tab != prev) {
        g_host_subtab = 0;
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
    } else if (is_host_tab(new_tab) && g_host_subtab == 1) {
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
    } else if (is_host_tab(cur)) {
        if (g_host_subtab == 1) {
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

// Switch between the native panel (0) and our list (1) inside a host tab: Controller (0) / Button Mapping (1)
// or Game Graphics (0) / Scarborough Fixes (1)
void set_host_subtab(CpuCtx* ctx, uint32_t opt_this, int new_subtab, bool in_state2) {
    if (g_host_subtab == new_subtab) return;
    g_host_subtab = new_subtab;
    call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CURSOR });
    if (new_subtab == 1) {
        // Switch to our list: destroy the native panel & clear its description
        call_cdecl(ctx, VA_OPT_DESTROY_OBJ, { opt_this + 0x8cu });
        call_thiscall(ctx, VA_OPT_HIDE_DESC, VA_OPT_DESC_MGR);
        wr32(ctx->mem, VA_MOUSE_TABLE, 0u);
        wr32(ctx->mem, VA_MOUSE_OWNER, 0u);
        clamp_scroll_for_tab(get_active_custom_tab_index(rd32(ctx->mem, opt_this + 0x60u)));
        g_opt_in_custom_pane = in_state2;
    } else {
        // Switch back to Bayonetta's native panel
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
    g_host_subtab         = 0;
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

    if (!is_host_tab(cur)) {
        g_host_subtab = 0;
    }

    const OptionsInputSnapshot& in = poll_options_input(mem);

    // Case A: Native Controller (0) or Graphics (5) tab while previewing our sub-tab (g_host_subtab == 1)
    if (is_host_tab(cur) && g_host_subtab == 1) {
        const int list_tab = get_active_custom_tab_index(cur);
        wr32(mem, VA_MOUSE_TABLE, 0u);
        wr32(mem, VA_MOUSE_OWNER, 0u);
        wr32(mem, opt_this + 0x64u, cur);

        if (g_frame_counter == g_state_change_frame) {
            ctx->esp += 4u;
            return;
        }

        bool click_back = in.lclick && pt_in_rect(in.mx, in.my, kBackBtnX0, kBackBtnY0, kBackBtnX1, kBackBtnY1);
        if (ready != 0 && input_en && (in.cancel || in.rclick || click_back)) {
            g_host_subtab = 0;
            call_thiscall(ctx, VA_OPT_PLAY_SFX, opt_this, { SFX_CANCEL });
            call_thiscall(ctx, VA_OPT_SET_STATE, opt_this, { 3u, 0u, 0u, 0u });
            g_opt_state          = 3u;
            g_state_change_frame = g_frame_counter;
            ctx->esp += 4u;
            return;
        }

        if (input_en) {
            if (in.up && cur > 0u) {
                select_options_tab(ctx, opt_this, cur - 1u);
                g_state_change_frame = g_frame_counter;
                ctx->esp += 4u;
                return;
            }
            if (in.down) {
                select_options_tab(ctx, opt_this, cur + 1u); // Graphics + 1 = embedded Scarborough tab
                g_state_change_frame = g_frame_counter;
                ctx->esp += 4u;
                return;
            }
            if (in.cat_l || in.cat_r) {
                set_host_subtab(ctx, opt_this, 0, false);
                ctx->esp += 4u;
                return;
            }
            if (in.confirm || in.right) {
                enter_custom_panel(ctx, opt_this);
                ctx->esp += 4u;
                return;
            }
            // Mouse hover/click on the other left tabs (0..5) or 6
            for (uint32_t i = 0; i < kNativeTabCount; ++i) {
                if (i == cur) continue;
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
                // Click the native sub-tab -> switch back to the native panel
                if (pt_in_rect(in.mx, in.my, kRightX0, kSubTabY0, kRightX0 + half_w, kSubTabY0 + kSubTabH)) {
                    set_host_subtab(ctx, opt_this, 0, false);
                    ctx->esp += 4u;
                    return;
                }
                // Click our sub-tab or this tab in the left column -> enter State 2
                float host_y0 = kLeftTabY0 + static_cast<float>(cur) * kLeftTabPitch;
                if (pt_in_rect(in.mx, in.my, kRightX0 + half_w, kSubTabY0, kRightX1, kSubTabY0 + kSubTabH) ||
                    pt_in_rect(in.mx, in.my, kLeftTabHitX0, host_y0, kLeftTabHitX1, host_y0 + kLeftTabPitch)) {
                    enter_custom_panel(ctx, opt_this);
                    ctx->esp += 4u;
                    return;
                }
                // Click directly on a previewed setting row -> focus it in State 2
                const TabDef& tab = kTabs[list_tab];
                int vis = std::min(kVisibleRows, tab.count - g_scroll[list_tab]);
                for (int i = 0; i < vis; ++i) {
                    float ry0 = kListY0 + i * kRowH;
                    if (pt_in_rect(in.mx, in.my, kRightX0, ry0, kRightX1, ry0 + kRowH)) {
                        g_cursor[list_tab] = g_scroll[list_tab] + i;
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
            // Inside a host tab (Controller / Graphics) State 1: Q/E/LB/RB or clicking our sub-tab switches sub-tab
            if (is_host_tab(cur)) {
                if (in.cat_l || in.cat_r) {
                    set_host_subtab(ctx, opt_this, 1, false);
                    ctx->esp += 4u;
                    return;
                }
                float half_w = kRightW * 0.5f;
                if (in.lclick && pt_in_rect(in.mx, in.my, kRightX0 + half_w, kSubTabY0, kRightX1, kSubTabY0 + kSubTabH)) {
                    g_host_subtab = 1;
                    clamp_scroll_for_tab(get_active_custom_tab_index(cur));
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
                if (pt_in_rect(in.mx, in.my, sx0, kSubTabY0, sx0 + half_w, kSubTabY0 + kSubTabH)) {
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
                float ry0 = kListY0 + i * kRowH;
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

    // Native Tabs 1..4 always run Bayonetta's original sub-panel untouched
    if (cur < kScarboroughTabIndex && !is_host_tab(cur)) {
        g_opt_in_custom_pane = false;
        call_thiscall(ctx, VA_OPTIONS_SUBPANEL_FN, opt_this);
        ctx->esp += 4u;
        return;
    }

    // Native Controller Tab (0) on its native sub-tab: run Bayonetta's Controller panel untouched (its Controls
    // viewer and Default Setting prompt own LB/RB and Confirm). Button Mapping is reached from the left column.
    if (cur == kControllerTabIndex && g_host_subtab == 0) {
        g_opt_in_custom_pane = false;
        call_thiscall(ctx, VA_OPTIONS_SUBPANEL_FN, opt_this);
        ctx->esp += 4u;
        return;
    }

    // Native Graphics Tab (5) on Game Graphics sub-tab (0): run Bayonetta's native Graphics panel,
    // and allow Q/E/LB/RB or clicking "Scarborough Fixes" when not in a confirmation modal!
    if (cur == kGraphicsTabIndex && g_host_subtab == 0) {
        g_opt_in_custom_pane = false;
        if (g_frame_counter > g_state_change_frame) {
            uint32_t sub = rd32(mem, opt_this + 0x8cu);
            // Panel state 2 / substate 1 = browsing rows (substate 3 is the "Apply changes?" dialog)
            bool gfx_browsing = is_valid_guest_ptr(sub) && rd32(mem, sub + 0x20u) == 2u && rd32(mem, sub + 0x24u) == 1u;
            if (gfx_browsing) {
                float half_w = kRightW * 0.5f;
                bool click_fixes = in.lclick &&
                                   pt_in_rect(in.mx, in.my, kRightX0 + half_w, kSubTabY0, kRightX1, kSubTabY0 + kSubTabH);
                // 0x408140 = "any row edited but not applied"; switching would destroy the panel and drop those
                // edits, so make the user back out natively (which shows the Apply prompt) first.
                if ((in.cat_l || in.cat_r || click_fixes) &&
                    call_thiscall(ctx, 0x00408140u, rd32(mem, sub + 0x80u)) == 0) {
                    set_host_subtab(ctx, opt_this, 1, true);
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
    //   - cur == 0 (Controller) with g_host_subtab == 1 -> kTabs[3] (Button Mapping)
    //   - cur == 5 (Graphics) with g_host_subtab == 1   -> kTabs[0] (Graphics & Fixes)
    //   - cur == 6 (Scarborough)                       -> kTabs[1..2] (Combat & Cheats / Player & Tools)
    const bool in_host      = is_host_tab(cur);
    g_opt_in_custom_pane    = true;
    wr32(mem, VA_MOUSE_TABLE, 0u);
    wr32(mem, VA_MOUSE_OWNER, 0u);

    // Honor native forced-close requests (e.g. closing Pause menu via Start)
    if (call_thiscall(ctx, VA_OPT_CHECK_CLOSE, VA_OPT_CLOSE_MGR) != 0) {
        g_host_subtab = 0;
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
        if (in_host) g_host_subtab = 0;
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
                g_host_subtab = 0;
                exit_custom_panel_to_left(ctx, opt_this, false);
                select_options_tab(ctx, opt_this, i);
                ctx->esp += 4u;
                return;
            }
        }
        if (cur != kScarboroughTabIndex &&
            pt_in_rect(in.mx, in.my, kLeftTabHitX0, kScarbTabY0, kLeftTabHitX1, kScarbTabY1)) {
            g_host_subtab = 0;
            exit_custom_panel_to_left(ctx, opt_this, false);
            select_options_tab(ctx, opt_this, kScarboroughTabIndex);
            ctx->esp += 4u;
            return;
        }
    }

    // Sub-tab switching (Q / E / Tab / LB / RB or clicking the 2-tab bar)
    const float half_w = kRightW * 0.5f;
    if (in_host) {
        bool click_native = in.lclick && pt_in_rect(in.mx, in.my, kRightX0, kSubTabY0, kRightX0 + half_w, kSubTabY0 + kSubTabH);
        if (in.cat_l || in.cat_r || click_native) {
            set_host_subtab(ctx, opt_this, 0, true);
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
                if (pt_in_rect(in.mx, in.my, sx0, kSubTabY0, sx0 + half_w, kSubTabY0 + kSubTabH)) {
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
        float ry0 = kListY0 + i * kRowH;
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
            g_host_subtab  = 0;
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
    g_host_subtab         = 0;
    g_opt_alpha          = 0.0f;
    call_thiscall(ctx, VA_OPTIONS_DONE_FN, ctx->ecx);
    ctx->esp += 4u;
}

// ============================================================================
// Apply Live PC Fixes & Native BayoHook Engine Patches Each Frame
// ============================================================================

// D-Pad Weapon Sets: hold a direction to store the active set's hand + leg weapons on it, tap to write the
// stored pair into the other set. The game's own swap button then brings that set out. Pairs only ever come
// from sets the player equipped in the game's menu, so nothing unowned or slot-invalid is written.
void update_dpad_weapons(CpuCtx* ctx) {
    constexpr int kHoldFrames = 30;
    static constexpr const char* kDirs[4] = { "UP", "DOWN", "LEFT", "RIGHT" };
    static int hold[4] = {};
    uint8_t* mem = ctx->mem;

    const bool gameplay = is_valid_guest_ptr(rd32(mem, VA_PLAYER_PTR)) && !(rd32(mem, VA_FLAG_SYSTEM) & FLAG_SYSTEM_PAUSED) &&
                          (rd32(mem, VA_SCENE_ROOM) >> 8) != STAGE_FRONT_END;
    g_in_gameplay.store(gameplay, std::memory_order_relaxed);
    const bool live = g_settings.dpad_weapons && gameplay;
    g_dpad_captured.store(live, std::memory_order_relaxed);
    if (!live) {
        std::fill(std::begin(hold), std::end(hold), 0);
        return;
    }

    const uint32_t pad    = g_dpad_bits.load(std::memory_order_relaxed);
    const uint32_t active = rd32(mem, VA_WEAPON_SET_ACTIVE);
    // Mid-swap (ACTIVE != PICKED) or with the models still loading, the "other" set may be the one in her hands
    const bool settled = active < 2u && active == rd32(mem, VA_WEAPON_SET_PICKED) &&
                         rd32(mem, VA_WEAPON_LOADER_STATE) == 0;
    for (int i = 0; i < 4; ++i) {
        if (pad & (1u << i)) {
            if (++hold[i] == kHoldFrames && active < 2u) {
                uint32_t hand = rd32(mem, VA_WEAPON_SETS + active * 0x10u);
                uint32_t leg  = rd32(mem, VA_WEAPON_SETS + active * 0x10u + 0x4u);
                if (hand <= 18u && leg <= 18u) {
                    g_settings.dpad_pairs[i] = static_cast<int>(hand * 100u + leg);
                    save_settings();
                    show_toast(std::string("WEAPONS STORED ON D-PAD ") + kDirs[i]);
                }
            }
            continue;
        }
        const bool tapped = hold[i] > 0 && hold[i] < kHoldFrames;
        hold[i] = 0;
        if (!tapped || !settled) continue;
        const int pair = g_settings.dpad_pairs[i];
        if (pair < 0) {
            show_toast(std::string("D-PAD ") + kDirs[i] + " IS EMPTY: HOLD TO STORE");
            continue;
        }
        const uint32_t other = active ^ 1u;
        call_cdecl(ctx, VA_WEAPON_SET_FN, { other, 0u, static_cast<uint32_t>(pair / 100) });
        call_cdecl(ctx, VA_WEAPON_SET_FN, { other, 1u, static_cast<uint32_t>(pair % 100) });
        call_cdecl(ctx, VA_WEAPON_RELOAD_FN, { 1u });
        show_toast(std::string("D-PAD ") + kDirs[i] + " LOADED TO SET " + (other ? "B" : "A"));
        break; // one reload request per frame
    }
}

void apply_engine_mods(CpuCtx* ctx) {
    if (!ctx || !ctx->mem) return;
    uint8_t* mem = ctx->mem;

    // Aspect ratio is not applied here: the game reads it once at boot from the PreserveAspect registry
    // value, which gdi32_imm_shell.cpp answers from g_settings.aspect_mode.

    // 1. Camera FOV: see hook_cam_build, a value written here is gone before the next frame is drawn.

    // 2. Hide HUD (0x051ade54 bit 0x4 = GRAPHIC_NO_DISP_HUD). Leave the bit set on release if the game had set it.
    static bool hud_was_set = false;
    const bool frozen = g_frozen.load(std::memory_order_relaxed);
    if (g_settings.hide_hud || frozen) {
        uint32_t f = rd32(mem, VA_FLAG_GRAPHIC);
        if (!g_hud_flag_forced) { hud_was_set = (f & FLAG_GRAPHIC_NO_HUD) != 0; g_hud_flag_forced = true; }
        wr32(mem, VA_FLAG_GRAPHIC, f | FLAG_GRAPHIC_NO_HUD);
    } else if (g_hud_flag_forced) {
        if (!hud_was_set) wr32(mem, VA_FLAG_GRAPHIC, rd32(mem, VA_FLAG_GRAPHIC) & ~FLAG_GRAPHIC_NO_HUD);
        g_hud_flag_forced = false;
    }

    // 3. Game Speed / Turbo Multiplier (0xef6588, written once by the game at boot)
    float speed = kGameSpeeds[std::clamp(g_settings.game_speed_idx, 0, kNumGameSpeeds - 1)];
    wrf32(mem, VA_GAME_SPEED, speed);

    // 3b. Freeze Frame (F9, F10 = run one frame): hold the game's own pause flag without opening the pause menu,
    //     which stops gameplay and cutscenes alike. Only a flag we set is cleared again.
    static bool pause_forced = false;
    const bool held = frozen && g_step_frames.exchange(0, std::memory_order_relaxed) == 0;
    g_frame_held.store(held, std::memory_order_relaxed);
    if (held) {
        uint32_t f = rd32(mem, VA_FLAG_SYSTEM);
        if (!(f & FLAG_SYSTEM_PAUSED)) { wr32(mem, VA_FLAG_SYSTEM, f | FLAG_SYSTEM_PAUSED); pause_forced = true; }
    } else if (pause_forced) {
        wr32(mem, VA_FLAG_SYSTEM, rd32(mem, VA_FLAG_SYSTEM) & ~FLAG_SYSTEM_PAUSED);
        pause_forced = false;
    }

    // 4. Difficulty Override (0x5a985a0). Written only when the setting changes so the game's own
    //    chapter-select choice wins afterwards; "Game Default" puts back the value we replaced.
    static int      diff_last    = -1;
    static uint32_t diff_saved   = 2;
    static uint32_t diff_written = 0;
    if (g_settings.difficulty_ovr != diff_last) {
        if (diff_last < 0) diff_saved = rd32(mem, VA_DIFFICULTY);
        if (g_settings.difficulty_ovr >= 0) {
            diff_written = static_cast<uint32_t>(g_settings.difficulty_ovr);
            wr32(mem, VA_DIFFICULTY, diff_written);
        } else if (rd32(mem, VA_DIFFICULTY) == diff_written) {
            wr32(mem, VA_DIFFICULTY, diff_saved); // only if the game hasn't picked a difficulty since
        }
        diff_last = g_settings.difficulty_ovr;
    } else if (diff_last >= 0 && rd32(mem, VA_DIFFICULTY) != diff_written) {
        // The game changed difficulty itself (chapter select, save load): drop the stale override
        g_settings.difficulty_ovr = diff_last = -1;
    }

    // 5. 3rd Accessory Slot (0x5aa7468). On release, put back what the game's own rule (0x5028f0) puts
    //    there: Immortal Marionette (12) on Very Easy / Easy, otherwise empty.
    static bool acc_forced = false;
    if (g_settings.third_accessory > 0) {
        wr32(mem, VA_ACC_SLOT_3, static_cast<uint32_t>(g_settings.third_accessory));
        acc_forced = true;
    } else if (acc_forced) {
        wr32(mem, VA_ACC_SLOT_3, rd32(mem, VA_DIFFICULTY) <= 1u ? 12u : 0u);
        acc_forced = false;
    }

    // 6. Halos Actions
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

    // 7. Magic Gauge (0x5aa74ac). Max = orbs * 50, with 16 orbs on Very Easy / Easy (mirrors 0x5023c0).
    uint32_t orbs = (rd32(mem, VA_DIFFICULTY) <= 1u) ? 16u : rd32(mem, VA_MAX_MAGIC_ORBS);
    float max_magic = static_cast<float>(orbs) * 50.0f;
    if (g_settings.inf_magic || g_refill_req) {
        wrf32(mem, VA_MAGIC_GAUGE, max_magic);
    }

    // 8. Player Object Cheats (cPl0000* at 0xef5a60: +0x6bc = max_hp)
    uint32_t pl = rd32(mem, VA_PLAYER_PTR);
    if (is_valid_guest_ptr(pl)) {
        if (pl != g_prev_player_ptr) {
            g_prev_player_ptr = pl;
            g_tracked_max_hp = static_cast<int32_t>(rd32(mem, pl + 0x6bcu));
        }
        int32_t cur_hp = static_cast<int32_t>(rd32(mem, pl + PL_HP));
        int32_t hp_left = static_cast<int32_t>(rd32(mem, pl + PL_HP_LEFT));
        int32_t native_max_hp = static_cast<int32_t>(rd32(mem, pl + 0x6bcu));
        if (native_max_hp >= 100 && native_max_hp < 100000) {
            g_tracked_max_hp = native_max_hp;
        } else if (cur_hp > g_tracked_max_hp && cur_hp < 100000) {
            g_tracked_max_hp = cur_hp;
        }
        int32_t full_hp = (g_tracked_max_hp >= 100) ? g_tracked_max_hp : 1000;

        if (g_refill_req && cur_hp > 0) {
            set_player_hp(mem, pl, full_hp);
        }
        // hook_player_damage stops God Mode damage; this covers HP changes that bypass it.
        if (g_settings.god_mode && cur_hp > 0) {
            if (cur_hp < full_hp || hp_left < full_hp) set_player_hp(mem, pl, full_hp);
        } else if (g_settings.one_hp_mode && cur_hp > 0 && (cur_hp > 1 || hp_left > 1)) {
            set_player_hp(mem, pl, 1);
        }
    } else {
        g_prev_player_ptr = 0;
        g_tracked_max_hp = 0;
    }
    g_refill_req = false;

    // 9. system_data has two cGameData copies that both save to the same file: every options tab edits
    //    the first, except the Graphics tab, which edits +0x150..+0x188 of the second. Keep them in sync
    //    so whichever saves last doesn't revert the other's settings (volumes, bindings, graphics).
    if (rd32(mem, VA_GAMEDATA) == SYSTEM_DATA_MAGIC && rd32(mem, VA_GAMEDATA_2) == SYSTEM_DATA_MAGIC &&
        rd32(mem, VA_SAVE_BUSY) == 0) {
        // One-time repairs of system_data written by older builds:
        //  - the whole options block zeroed by a Graphics-tab save (SE/BGM muted, camera speed 0)
        //  - camera speed above the native 0..1 slider range, left by the removed Camera Rotation Speed cheat
        static bool options_checked = false;
        if (!options_checked) {
            options_checked = true;
            bool all_zero = true;
            for (uint32_t off = 0xf0u; off < 0x150u; off += 4u) all_zero = all_zero && rd32(mem, VA_GAMEDATA + off) == 0;
            if (all_zero) {
                wrf32(mem, VA_GAMEDATA + 0xf0u, 5.0f / 17.0f); // native camera speed default (0x5026b0)
                wrf32(mem, VA_GAMEDATA + 0x11cu, 1.0f);        // SE volume
                wrf32(mem, VA_GAMEDATA + 0x120u, 1.0f);        // BGM volume
                std::fprintf(stderr, "[scarborough mods] Restored zeroed sound/camera options in system_data\n");
            }
            float cam = rdf32(mem, VA_GAMEDATA + 0xf0u);
            if (!(cam >= 0.0f && cam <= 1.0f)) wrf32(mem, VA_GAMEDATA + 0xf0u, 1.0f); // native setter 0x501970 clamps to 1
        }
        std::memcpy(mem + VA_GAMEDATA_2 + 0x4u, mem + VA_GAMEDATA + 0x4u, 0x150 - 0x4);
        std::memcpy(mem + VA_GAMEDATA + 0x150u, mem + VA_GAMEDATA_2 + 0x150u, 0x188 - 0x150);
        std::memcpy(mem + VA_GAMEDATA_2 + 0x188u, mem + VA_GAMEDATA + 0x188u, 0x690 - 0x188);
    }

    update_dpad_weapons(ctx);

    // 10. Room Jump (SCARBOROUGH_ROOM_JUMP), fired once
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
                  uint32_t flags) {
        c_tl = scale_alpha(c_tl, alpha);
        c_tr = scale_alpha(c_tr, alpha);
        c_bl = scale_alpha(c_bl, alpha);
        c_br = scale_alpha(c_br, alpha);
        NativeUiVertex tl{ nx0, ny0, u0, v0, c_tl, flags };
        NativeUiVertex tr{ nx1, ny0, u1, v0, c_tr, flags };
        NativeUiVertex bl{ nx0, ny1, u0, v1, c_bl, flags };
        NativeUiVertex br{ nx1, ny1, u1, v1, c_br, flags };
        verts.push_back(tl); verts.push_back(tr); verts.push_back(br);
        verts.push_back(tl); verts.push_back(br); verts.push_back(bl);
    }

    void rect_grad_h(float x, float y, float w, float h, uint32_t col_l, uint32_t col_r) {
        quad_raw(to_ndc_x(x), to_ndc_y(y), to_ndc_x(x + w), to_ndc_y(y + h),
                 0, 0, 0, 0, col_l, col_r, col_l, col_r, 0);
    }

    void rect_grad_v(float x, float y, float w, float h, uint32_t col_t, uint32_t col_b) {
        quad_raw(to_ndc_x(x), to_ndc_y(y), to_ndc_x(x + w), to_ndc_y(y + h),
                 0, 0, 0, 0, col_t, col_t, col_b, col_b, 0);
    }

    // The dark bar behind each native row: solid in the middle, faded over the outer quarter on every side
    void row_strip(float x, float y, float w, float h, float opacity) {
        const float xs[4] = { x, x + w * 0.25f, x + w * 0.75f, x + w }, ys[4] = { y, y + h * 0.25f, y + h * 0.75f, y + h };
        auto col = [&](int i, int j) {
            const bool inner = (i == 1 || i == 2) && (j == 1 || j == 2);
            return pack_rgba(10, 8, 0, inner ? static_cast<uint8_t>(opacity * 255.0f) : 0);
        };
        for (int j = 0; j < 3; ++j)
            for (int i = 0; i < 3; ++i)
                quad_raw(to_ndc_x(xs[i]), to_ndc_y(ys[j]), to_ndc_x(xs[i + 1]), to_ndc_y(ys[j + 1]), 0, 0, 0, 0,
                         col(i, j), col(i + 1, j), col(i, j + 1), col(i + 1, j + 1), 0);
    }

    // The gilt plate over the current On / Off word: brightest in the corners, clear in the middle
    void gilt_plate(float x, float y, float w, float h) {
        const uint32_t corner = pack_rgba(118, 98, 56, 255), side = pack_rgba(100, 68, 38, 255), edge = pack_rgba(40, 30, 16, 255);
        for (int i = 0; i < 4; ++i) {
            const float x1 = (i & 1) ? x + w : x, y1 = (i & 2) ? y + h : y;
            quad_raw(to_ndc_x(x1), to_ndc_y(y1), to_ndc_x(x + w / 2), to_ndc_y(y + h / 2), 0, 0, 0, 0,
                     corner, edge, side, pack_rgba(0, 0, 0, 255), kUiAdditive);
        }
    }

    void atlas_quad(float x, float y, float w, float h, uint32_t ax, uint32_t ay, uint32_t aw, uint32_t ah) {
        quad_raw(to_ndc_x(x), to_ndc_y(y), to_ndc_x(x + w), to_ndc_y(y + h), ax / float(kAtlasW), ay / float(kAtlasH),
                 (ax + aw) / float(kAtlasW), (ay + ah) / float(kAtlasH), 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, kUiTextured);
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

    // Lays text out from the left edge x and the top y of the glyph cells; returns its width. No vertices when !draw.
    float text(FontStyle font, const char* s, float x, float y, float sx, float sy, float gap, float space, uint32_t col,
               uint32_t flags, bool draw = true) {
        float pen = x;
        for (const char* p = s; *p; ++p) {
            const GlyphMetric& g = g_glyphs[font][*p & 127];
            if (g.w == 0) { pen += space; continue; }
            if (draw)
                quad_raw(to_ndc_x(pen - kGlyphPad * sx), to_ndc_y(y - kGlyphPad * sy), to_ndc_x(pen + (g.w + kGlyphPad) * sx),
                         to_ndc_y(y + (g.h + kGlyphPad) * sy), g.u0, g.v0, g.u1, g.v1, col, col, col, col, flags);
            pen += g.w * sx + gap;
        }
        return pen - x;
    }

    // Menu lettering. align: 0 = x is the left edge, 0.5 = centre, 1 = right edge
    void label(const char* s, float x, float y, float sx, float sy, uint32_t col, float align = 0.0f, bool lit = false) {
        const float space = 14.0f * sx;
        x -= text(kLabelFont, s, x, y, sx, sy, 0.0f, space, 0, 0, false) * align;
        // All outlines first, so no letter's outline covers its neighbour, then the fill added on top of the black
        text(kLabelFont, s, x, y, sx, sy, 0.0f, space, col & 0xFF000000u, kUiTextured);
        text(kLabelFont, s, x, y, sx, sy, 0.0f, space, col, kUiTextured | kUiAdditive);
        if (lit) text(kLabelFont, s, x, y, sx, sy, 0.0f, space, pack_rgba(255, 205, 155, 200), kUiTextured | kUiAdditive);
    }

    // The help text under the panel: lines start at the same x and the block is centred, as the game does it
    void description(const char* s) {
        constexpr float kScale = 0.5f, kGap = 1.0f, kSpace = 11.5f, kMaxW = 1000.0f, kPitch = 34.5f;
        std::istringstream iss(s);
        std::vector<std::string> lines;
        std::string word;
        auto width = [&](const std::string& l) { return text(kDescFont, l.c_str(), 0, 0, kScale, kScale, kGap, kSpace, 0, 0, false); };
        while (iss >> word) {
            if (lines.empty() || width(lines.back() + " " + word) > kMaxW) lines.push_back(word);
            else lines.back() += " " + word;
        }
        float block_w = 0.0f;
        for (const std::string& l : lines) block_w = std::max(block_w, width(l));
        float y = 571.25f - kPitch * 0.5f * (static_cast<float>(lines.size()) - 1.0f);
        for (const std::string& l : lines) {
            text(kDescFont, l.c_str(), 620.0f - block_w * 0.5f, y, kScale, kScale, kGap, kSpace, 0xFFFFFFFFu, kUiTextured);
            y += kPitch;
        }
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
    build_menu_atlas();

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
        g_orig_player_damage = register_guest_hook(VA_PLAYER_DAMAGE_FN, &hook_player_damage);
        if (!g_orig_player_damage) register_guest_hook(VA_PLAYER_DAMAGE_FN, nullptr);
        g_orig_gradient_blend = register_guest_hook(VA_GRADIENT_BLEND_FN, &hook_gradient_blend);
        if (!g_orig_gradient_blend) {
            register_guest_hook(VA_GRADIENT_BLEND_FN, nullptr); // not lifted: leave the slot as it was
        }
        g_orig_bloom_draw = register_guest_hook(VA_BLOOM_DRAW_FN, &hook_bloom_draw);
        if (!g_orig_bloom_draw) register_guest_hook(VA_BLOOM_DRAW_FN, nullptr);
        g_orig_gfx_build_rows = register_guest_hook(VA_GFX_BUILD_ROWS_FN, &hook_gfx_build_rows);
        if (!g_orig_gfx_build_rows) register_guest_hook(VA_GFX_BUILD_ROWS_FN, nullptr);
        g_orig_gfx_row_init = register_guest_hook(VA_GFX_ROW_INIT_FN, &hook_gfx_row_init);
        if (!g_orig_gfx_row_init) register_guest_hook(VA_GFX_ROW_INIT_FN, nullptr);
        g_orig_gfx_edit_state = register_guest_hook(VA_GFX_EDIT_STATE_FN, &hook_gfx_edit_state);
        if (!g_orig_gfx_edit_state) register_guest_hook(VA_GFX_EDIT_STATE_FN, nullptr);
        g_orig_fps_apply = register_guest_hook(VA_FPS_APPLY_FN, &hook_fps_apply);
        if (!g_orig_fps_apply) register_guest_hook(VA_FPS_APPLY_FN, nullptr);
        g_orig_cam_gameplay = register_guest_hook(VA_CAM_GAMEPLAY_FN, &hook_cam_gameplay);
        if (!g_orig_cam_gameplay) register_guest_hook(VA_CAM_GAMEPLAY_FN, nullptr);
        g_orig_cam_build = register_guest_hook(VA_CAM_BUILD_FN, &hook_cam_build);
        if (!g_orig_cam_build) register_guest_hook(VA_CAM_BUILD_FN, nullptr);
        g_orig_gauge_draw = register_guest_hook(VA_GAUGE_DRAW_FN, &hook_gauge_draw);
        if (!g_orig_gauge_draw) register_guest_hook(VA_GAUGE_DRAW_FN, nullptr);
        g_orig_timing_update = register_guest_hook(VA_TIMING_UPDATE_FN, &hook_timing_update);
        if (!g_orig_timing_update) register_guest_hook(VA_TIMING_UPDATE_FN, nullptr);
        g_orig_mash_update = register_guest_hook(VA_MASH_UPDATE_FN, &hook_mash_update);
        if (!g_orig_mash_update) register_guest_hook(VA_MASH_UPDATE_FN, nullptr);
        g_orig_player_gauge = register_guest_hook(VA_PLAYER_GAUGE_FN, &hook_player_gauge);
        if (!g_orig_player_gauge) register_guest_hook(VA_PLAYER_GAUGE_FN, nullptr);
        g_orig_dodge_update = register_guest_hook(VA_DODGE_UPDATE_FN, &hook_dodge_update);
        if (!g_orig_dodge_update) register_guest_hook(VA_DODGE_UPDATE_FN, nullptr);
        g_orig_dodge_update_2 = register_guest_hook(VA_DODGE_UPDATE_2_FN, &hook_dodge_update_2);
        if (!g_orig_dodge_update_2) register_guest_hook(VA_DODGE_UPDATE_2_FN, nullptr);
        g_orig_sound_update = register_guest_hook(VA_SOUND_UPDATE_FN, &hook_sound_update);
        if (!g_orig_sound_update) register_guest_hook(VA_SOUND_UPDATE_FN, nullptr);
        g_orig_listener_update = register_guest_hook(VA_LISTENER_UPDATE_FN, &hook_listener_update);
        if (!g_orig_listener_update) register_guest_hook(VA_LISTENER_UPDATE_FN, nullptr);
        g_orig_limit_60 = register_guest_hook(VA_LIMIT_60_FN, &hook_limit_60);
        if (!g_orig_limit_60) register_guest_hook(VA_LIMIT_60_FN, nullptr);
        g_orig_limit_30 = register_guest_hook(VA_LIMIT_30_FN, &hook_limit_30);
        if (!g_orig_limit_30) register_guest_hook(VA_LIMIT_30_FN, nullptr);
        g_orig_track_prepare = register_guest_hook(VA_TRACK_PREPARE_FN, &hook_track_prepare);
        if (!g_orig_track_prepare) register_guest_hook(VA_TRACK_PREPARE_FN, nullptr);
        g_orig_stream_wait = register_guest_hook(VA_STREAM_WAIT_FN, &hook_stream_wait);
        if (!g_orig_stream_wait) register_guest_hook(VA_STREAM_WAIT_FN, nullptr);
        g_orig_motion_rot = register_guest_hook(VA_MOTION_ROT_FN, &hook_motion_rot);
        if (!g_orig_motion_rot) register_guest_hook(VA_MOTION_ROT_FN, nullptr);
        g_orig_scene_change = register_guest_hook(VA_SCENE_CHANGE_FN, &hook_scene_change);
        if (!g_orig_scene_change) register_guest_hook(VA_SCENE_CHANGE_FN, nullptr);
        // This one replaces the whole function, so an exe where it is not lifted keeps its own
        if (!register_guest_hook(VA_DEFAULT_NO_INVERT_FN, &hook_default_no_invert)) register_guest_hook(VA_DEFAULT_NO_INVERT_FN, nullptr);
        g_orig_screen_quad_init = register_guest_hook(VA_SCREEN_QUAD_INIT_FN, &hook_screen_quad_init);
        if (!g_orig_screen_quad_init) register_guest_hook(VA_SCREEN_QUAD_INIT_FN, nullptr);
        g_orig_blur_src_draw = register_guest_hook(VA_BLUR_SRC_DRAW_FN, &hook_blur_src_draw);
        if (!g_orig_blur_src_draw) register_guest_hook(VA_BLUR_SRC_DRAW_FN, nullptr);
        g_orig_stage_override_draw = register_guest_hook(VA_STAGE_OVERRIDE_DRAW_FN, &hook_stage_override_draw);
        if (!g_orig_stage_override_draw) register_guest_hook(VA_STAGE_OVERRIDE_DRAW_FN, nullptr);
        g_orig_skin_override_draw = register_guest_hook(VA_SKIN_OVERRIDE_DRAW_FN, &hook_skin_override_draw);
        if (!g_orig_skin_override_draw) register_guest_hook(VA_SKIN_OVERRIDE_DRAW_FN, nullptr);
        g_orig_ui_sprite_draw = register_guest_hook(VA_UI_SPRITE_DRAW_FN, &hook_ui_sprite_draw);
        if (!g_orig_ui_sprite_draw) register_guest_hook(VA_UI_SPRITE_DRAW_FN, nullptr);
        g_orig_world_to_ui = register_guest_hook(VA_WORLD_TO_UI_FN, &hook_world_to_ui);
        if (!g_orig_world_to_ui) register_guest_hook(VA_WORLD_TO_UI_FN, nullptr);
    }
    std::fprintf(stderr, "[scarborough mods] Initialized (DoF=%d, Aspect=%d, FOV=%d, VSync=%d)\n",
                 static_cast<int>(g_settings.dof_mode),
                 static_cast<int>(g_settings.aspect_mode),
                 g_settings.fov_deg,
                 static_cast<int>(g_settings.vsync_mode));
}

void mods_on_frame(CpuCtx* ctx, uint32_t fb_w, uint32_t fb_h) {
    ++g_frame_counter;
    g_fb_w = fb_w;
    g_fb_h = fb_h;
    apply_engine_mods(ctx);
}

void mods_on_mouse_wheel(float delta_y) {
    if (delta_y > 0.1f)       g_mouse_wheel_steps.fetch_add(1, std::memory_order_relaxed);
    else if (delta_y < -0.1f) g_mouse_wheel_steps.fetch_sub(1, std::memory_order_relaxed);
}

bool mods_is_frozen() { return g_frozen.load(std::memory_order_relaxed); }

void mods_toggle_freeze() { g_frozen.store(!g_frozen.load(std::memory_order_relaxed), std::memory_order_relaxed); }

bool mods_is_frame_held() { return g_frame_held.load(std::memory_order_relaxed); }

void mods_step_frame() {
    if (g_frozen.load(std::memory_order_relaxed)) g_step_frames.store(1, std::memory_order_relaxed);
}

const ScarboroughSettings& mods_get_settings() { return g_settings; }

void mods_note_game_aspect(bool preserve) { g_game_preserve_aspect = preserve; }

float mods_ui_squeeze() {
    if (g_game_preserve_aspect || g_fb_w == 0 || g_fb_h == 0) return 1.0f;
    return std::min(1.0f, (16.0f / 9.0f) * static_cast<float>(g_fb_h) / static_cast<float>(g_fb_w));
}

bool mods_is_drawing_ui_sprite() { return g_drawing_ui_sprite; }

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

uint16_t mods_filter_pad_buttons(uint16_t btns) {
    // Runs after the Button Mapping, so D-pad Down becomes the game's own taunt input whatever LB is mapped to
    btns = dpad_down_as_taunt(g_settings.dpad_down_taunt && g_in_gameplay.load(std::memory_order_relaxed), btns);
    g_dpad_bits.store(btns & 0x000fu, std::memory_order_relaxed);
    return g_dpad_captured.load(std::memory_order_relaxed) ? static_cast<uint16_t>(btns & ~0x000fu) : btns;
}

void mods_remap_pad(uint16_t& btns, uint8_t& lt, uint8_t& rt) {
    // The Options menu keeps the default layout so its A / B prompts stay true while you edit the map.
    // Only switch while nothing remappable is held, or a held button would turn into a fresh press of another.
    static bool remap_on = true;
    const bool want = !mods_is_options_menu_active() &&
                      (g_settings.pad_map_in_menus || g_in_gameplay.load(std::memory_order_relaxed));
    if (want != remap_on && (btns & kPadRemappableBits) == 0 && lt <= kPadTriggerThreshold && rt <= kPadTriggerThreshold)
        remap_on = want;
    if (remap_on) remap_pad(g_settings.pad_map, btns, lt, rt);
}

bool mods_hide_game_file(const std::string& host_path) {
    if (!g_settings.skip_intro_movies) return false;
    // The movies played before the title screen. Deleting these is the usual way to skip them, and the game copes.
    static constexpr const char* kIntroMovies[] = { "B_US_0000.sfd", "PlatinumGames.sfd", "syukyaku_A.sfd" };
    const std::string name = std::filesystem::path(host_path).filename().string();
    for (const char* movie : kIntroMovies)
        if (SDL_strcasecmp(name.c_str(), movie) == 0) return true;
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

void mods_set_display_refresh(double hz) {
    // 120 Hz and up show each of the game's frames a whole number of times, so they can be off by the same bit
    const double per_frame = std::max(1.0, std::round(hz / 59.94)), ms = hz > 0.0 ? 1000.0 * per_frame / hz : 0.0;
    const bool close = std::fabs(ms - 16.683) < 0.05;
    if (close) std::fprintf(stderr, "[scarborough] Matching the frame rate to the %.3f Hz screen\n", hz);
    g_display_frame_ms.store(close ? ms : 0.0, std::memory_order_relaxed);
}

void mods_mark_vsync_dirty() {
    g_vsync_dirty.store(true, std::memory_order_relaxed);
}

NativeFontAtlas mods_get_font_atlas() {
    build_menu_atlas();
    return NativeFontAtlas{ kAtlasW, kAtlasH, g_atlas_pixels.data() };
}

void mods_build_ui_vertices(uint32_t fb_w, uint32_t fb_h, std::vector<NativeUiVertex>& out_verts) {
    out_verts.clear();
    if (fb_w == 0 || fb_h == 0) return;

    if (!mods_is_options_menu_active() || !g_opt_visible || g_opt_alpha <= 0.01f) {
        return;
    }

    UiBuilder ui(out_verts, fb_w, fb_h, g_opt_alpha);

    // The native menu's own tints, read from its draw calls
    const uint32_t col_normal = pack_rgba(190, 150, 110, 245);
    const uint32_t col_lit    = pack_rgba(255, 235, 175, 255);

    const bool gfx_selected   = (g_opt_cursor == kGraphicsTabIndex);
    const bool ctrl_selected  = (g_opt_cursor == kControllerTabIndex);
    const bool scarb_selected = (g_opt_cursor == kScarboroughTabIndex);
    const bool in_state2      = (g_opt_state == 2u);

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

    const uint32_t tab_col = scarb_selected ? col_lit : col_normal;
    ui.draw_scarborough_icon(kLeftIconCx, kScarbTabCy, tab_col);
    ui.label("Scarborough", kLeftTextX, kScarbTabCy - 26.5f, 0.5755f, 0.619f, tab_col);

    // ------------------------------------------------------------------------
    // 2. The sub-tab bar above the list
    // ------------------------------------------------------------------------
    auto draw_subtabs = [&](const char* label0, const char* label1, int active, bool focused, bool can_switch) {
        const char* labels[2] = { label0, label1 };
        for (int t = 0; t < 2; ++t) {
            ui.row_strip(kRightX0 + t * kRightW * 0.5f, kSubTabY0, kRightW * 0.5f, kSubTabH, kStripOpacity);
            ui.label(labels[t], t ? 1000.0f : 657.0f, kSubTabY0 + kLabelDy, kLabelSx, kLabelSy, t == active ? col_lit : col_normal,
                     0.5f, focused && t == active);
        }
        if (can_switch) {
            ui.label("Q / LB", kRightX0 + 8.0f, kSubTabY0 + 4.0f, 0.3f, 0.34f, col_normal);
            ui.label("E / RB", kRightX1 - 8.0f, kSubTabY0 + 4.0f, 0.3f, 0.34f, col_normal, 1.0f);
        }
    };

    // ------------------------------------------------------------------------
    // 3. A settings list: rows, scrollbar, toast and help text
    // ------------------------------------------------------------------------
    auto draw_list = [&](int tab_idx, bool focused, const char* tab_desc) {
        const TabDef& tab = kTabs[tab_idx];
        const int cur = std::clamp(g_cursor[tab_idx], 0, tab.count - 1);
        const int scr = std::clamp(g_scroll[tab_idx], 0, std::max(0, tab.count - kVisibleRows));
        const int vis = std::min(kVisibleRows, tab.count - scr);

        for (int i = 0; i < vis; ++i) {
            const MenuItemDef& item = tab.items[scr + i];
            const bool  sel = focused && scr + i == cur;
            const float y   = kListY0 + i * kRowH;
            ui.row_strip(kRightX0, y, 754.5f, kRowStripH, kStripOpacity);
            ui.label(item.label, 475.0f, y + kLabelDy, kLabelSx, kLabelSy, col_normal, 0.0f, sel);

            const std::string val = item.get_value();
            if (val == "On" || val == "Off") {
                ui.label("On",  926.2f,  y + kLabelDy, kValueSx, kValueSy, col_normal, 0.5f);
                ui.label("Off", 1008.7f, y + kLabelDy, kValueSx, kValueSy, col_normal, 0.5f);
                if (val == "On") ui.gilt_plate(901.5f, y + 4.2f, 48.0f, 28.0f);
                else             ui.gilt_plate(982.0f, y + 4.2f, 52.0f, 28.0f);
            } else {
                ui.label(val.c_str(), 962.35f, y + kLabelDy, kValueSx, kValueSy, col_normal, 0.5f);
            }
        }

        if (tab.count > kVisibleRows && g_scrollbar_art) {
            const float at = static_cast<float>(scr) / static_cast<float>(tab.count - kVisibleRows);
            ui.atlas_quad(1206.53f, 71.99f, 32.94f, 53.3f, kCapAtlasX, kCapAtlasY, kCapW, kCapH);
            ui.atlas_quad(1206.53f, 505.56f, 32.94f, -53.3f, kCapAtlasX, kCapAtlasY, kCapW, kCapH);
            ui.atlas_quad(1204.55f, 82.42f, 36.9f, 412.56f, 0, 0, kTrackW, kTrackH);
            ui.atlas_quad(1208.42f, 84.4f + 338.845f * at, 29.16f, 67.5f, 0, kThumbAtlasY, kThumbW, kThumbH);
        }

        if (g_toast_frames > 0 && !g_toast_text.empty()) {
            const float fade = std::min(1.0f, static_cast<float>(g_toast_frames) / 25.0f);
            ui.row_strip(kRightX0, 463.0f, 754.5f, kRowStripH, kStripOpacity * fade);
            ui.label(g_toast_text.c_str(), 834.0f, 463.0f + kLabelDy, kLabelSx, kLabelSy, scale_alpha(col_lit, fade), 0.5f);
        }

        ui.description(focused ? tab.items[cur].desc : tab_desc);
    };

    const bool editing = in_state2 && g_opt_in_custom_pane;
    if (ctrl_selected) {
        // The native Controller panel keeps LB/RB in State 2, so the switch is only offered in the left column there
        draw_subtabs("Controller", "Button Mapping", g_host_subtab, editing, !in_state2 || editing);
        if (g_host_subtab == 1)
            draw_list(3, editing, "Choose what each controller button does. The Options menu always uses the default layout.");
    } else if (gfx_selected) {
        draw_subtabs("Game Graphics", "Scarborough Fixes", g_host_subtab, editing, true);
        if (g_host_subtab == 1)
            draw_list(0, editing, "Adjust the aspect ratio, camera, V-Sync, HUD and cutscene options.");
    } else if (scarb_selected) {
        draw_subtabs("Combat & Cheats", "Player & Tools", g_scarb_subtab, editing, true);
        draw_list(get_active_custom_tab_index(kScarboroughTabIndex), editing,
                  "Adjust cheats, practice tools, game speed, accessories and Halos.");
    }
}

} // namespace scarborough

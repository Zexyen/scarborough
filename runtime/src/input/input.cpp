#include "scarborough/runtime.h"
#include "scarborough/dispatch.h"
#include "scarborough/memory.h"
#include "scarborough/com.h"
#include "scarborough/mods.h"

#include <SDL3/SDL.h>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace scarborough {

namespace {

enum class DiDevKind { Keyboard, Mouse, Joystick };

struct DiDevice {
    DiDevKind kind = DiDevKind::Keyboard;
    uint32_t  refcount = 1;
    float     frac_dx = 0.0f; // sub-pixel mouse motion carried to the next poll
    float     frac_dy = 0.0f;
};

uint32_t g_vt_dinput8 = 0;
uint32_t g_vt_didevice8 = 0;
std::atomic<int32_t> g_di_wheel{ 0 }; // DIMOUSESTATE lZ, in WHEEL_DELTA (120) units

} // namespace

// Map SDL_Scancode -> DirectInput DIK_* keycode (0..255). Also used by user32 GetKeyNameText.
uint8_t sdl_to_dik(SDL_Scancode sc) {
    switch (sc) {
        case SDL_SCANCODE_ESCAPE: return 0x01;
        case SDL_SCANCODE_1: return 0x02; case SDL_SCANCODE_2: return 0x03;
        case SDL_SCANCODE_3: return 0x04; case SDL_SCANCODE_4: return 0x05;
        case SDL_SCANCODE_5: return 0x06; case SDL_SCANCODE_6: return 0x07;
        case SDL_SCANCODE_7: return 0x08; case SDL_SCANCODE_8: return 0x09;
        case SDL_SCANCODE_9: return 0x0A; case SDL_SCANCODE_0: return 0x0B;
        case SDL_SCANCODE_BACKSPACE: return 0x0E; case SDL_SCANCODE_TAB: return 0x0F;
        case SDL_SCANCODE_Q: return 0x10; case SDL_SCANCODE_W: return 0x11;
        case SDL_SCANCODE_E: return 0x12; case SDL_SCANCODE_R: return 0x13;
        case SDL_SCANCODE_T: return 0x14; case SDL_SCANCODE_Y: return 0x15;
        case SDL_SCANCODE_U: return 0x16; case SDL_SCANCODE_I: return 0x17;
        case SDL_SCANCODE_O: return 0x18; case SDL_SCANCODE_P: return 0x19;
        case SDL_SCANCODE_RETURN: return 0x1C; case SDL_SCANCODE_LCTRL: return 0x1D;
        case SDL_SCANCODE_A: return 0x1E; case SDL_SCANCODE_S: return 0x1F;
        case SDL_SCANCODE_D: return 0x20; case SDL_SCANCODE_F: return 0x21;
        case SDL_SCANCODE_G: return 0x22; case SDL_SCANCODE_H: return 0x23;
        case SDL_SCANCODE_J: return 0x24; case SDL_SCANCODE_K: return 0x25;
        case SDL_SCANCODE_L: return 0x26;
        case SDL_SCANCODE_LSHIFT: return 0x2A;
        case SDL_SCANCODE_Z: return 0x2C; case SDL_SCANCODE_X: return 0x2D;
        case SDL_SCANCODE_C: return 0x2E; case SDL_SCANCODE_V: return 0x2F;
        case SDL_SCANCODE_B: return 0x30; case SDL_SCANCODE_N: return 0x31;
        case SDL_SCANCODE_M: return 0x32;
        case SDL_SCANCODE_RSHIFT: return 0x36; case SDL_SCANCODE_LALT: return 0x38;
        case SDL_SCANCODE_SPACE: return 0x39;
        case SDL_SCANCODE_F1: return 0x3B; case SDL_SCANCODE_F2: return 0x3C;
        case SDL_SCANCODE_F3: return 0x3D; case SDL_SCANCODE_F4: return 0x3E;
        case SDL_SCANCODE_F5: return 0x3F; case SDL_SCANCODE_F6: return 0x40;
        case SDL_SCANCODE_F7: return 0x41; case SDL_SCANCODE_F8: return 0x42;
        case SDL_SCANCODE_F9: return 0x43; case SDL_SCANCODE_F10: return 0x44;
        case SDL_SCANCODE_F11: return 0x57; case SDL_SCANCODE_F12: return 0x58;
        case SDL_SCANCODE_MINUS: return 0x0C; case SDL_SCANCODE_EQUALS: return 0x0D;
        case SDL_SCANCODE_LEFTBRACKET: return 0x1A; case SDL_SCANCODE_RIGHTBRACKET: return 0x1B;
        case SDL_SCANCODE_SEMICOLON: return 0x27; case SDL_SCANCODE_APOSTROPHE: return 0x28;
        case SDL_SCANCODE_GRAVE: return 0x29; case SDL_SCANCODE_BACKSLASH: return 0x2B;
        case SDL_SCANCODE_COMMA: return 0x33; case SDL_SCANCODE_PERIOD: return 0x34;
        case SDL_SCANCODE_SLASH: return 0x35; case SDL_SCANCODE_RCTRL: return 0x9D;
        case SDL_SCANCODE_RALT: return 0xB8; case SDL_SCANCODE_KP_ENTER: return 0x9C;
        case SDL_SCANCODE_HOME: return 0xC7; case SDL_SCANCODE_PAGEUP: return 0xC9;
        case SDL_SCANCODE_END: return 0xCF; case SDL_SCANCODE_PAGEDOWN: return 0xD1;
        case SDL_SCANCODE_INSERT: return 0xD2; case SDL_SCANCODE_DELETE: return 0xD3;
        case SDL_SCANCODE_UP: return 0xC8; case SDL_SCANCODE_LEFT: return 0xCB;
        case SDL_SCANCODE_RIGHT: return 0xCD; case SDL_SCANCODE_DOWN: return 0xD0;
        case SDL_SCANCODE_KP_7: return 0x47; case SDL_SCANCODE_KP_8: return 0x48;
        case SDL_SCANCODE_KP_9: return 0x49; case SDL_SCANCODE_KP_MINUS: return 0x4A;
        case SDL_SCANCODE_KP_4: return 0x4B; case SDL_SCANCODE_KP_5: return 0x4C;
        case SDL_SCANCODE_KP_6: return 0x4D; case SDL_SCANCODE_KP_PLUS: return 0x4E;
        case SDL_SCANCODE_KP_1: return 0x4F; case SDL_SCANCODE_KP_2: return 0x50;
        case SDL_SCANCODE_KP_3: return 0x51; case SDL_SCANCODE_KP_0: return 0x52;
        case SDL_SCANCODE_KP_PERIOD: return 0x53; case SDL_SCANCODE_KP_MULTIPLY: return 0x37;
        case SDL_SCANCODE_KP_DIVIDE: return 0xB5; case SDL_SCANCODE_KP_EQUALS: return 0x8D;
        case SDL_SCANCODE_CAPSLOCK: return 0x3A; case SDL_SCANCODE_NUMLOCKCLEAR: return 0x45;
        case SDL_SCANCODE_SCROLLLOCK: return 0x46; case SDL_SCANCODE_NONUSBACKSLASH: return 0x56;
        case SDL_SCANCODE_PRINTSCREEN: return 0xB7; case SDL_SCANCODE_PAUSE: return 0xC5;
        case SDL_SCANCODE_LGUI: return 0xDB; case SDL_SCANCODE_RGUI: return 0xDC;
        case SDL_SCANCODE_APPLICATION: return 0xDD; case SDL_SCANCODE_INTERNATIONAL3: return 0x7D;
        default: return 0;
    }
}

void input_on_mouse_wheel(float delta_y) {
    g_di_wheel.fetch_add(static_cast<int32_t>(delta_y * 120.0f), std::memory_order_relaxed);
}

namespace {

template <uint32_t ArgBytes, uint32_t RetVal = 0>
void com_ok(CpuCtx* ctx) { ret_stdcall(ctx, ArgBytes, RetVal); }

// IDirectInputDevice8A::GetDeviceState(this, cbData, lpvData)
void did_GetDeviceState(CpuCtx* ctx) {
    auto* dev = com_get<DiDevice>(ctx, arg32(ctx, 0));
    uint32_t sz = arg32(ctx, 1);
    uint32_t dst_va = arg32(ctx, 2);
    if (!dev || !dst_va) { ret_stdcall(ctx, 12, 0x80070057u); return; }

    std::memset(ctx->mem + dst_va, 0, sz);
    // Drain mouse motion and wheel even when input is suppressed, so it doesn't leak in afterwards
    int32_t wheel = 0, dx = 0, dy = 0;
    uint32_t btns = 0;
    if (dev->kind == DiDevKind::Mouse) {
        wheel = g_di_wheel.exchange(0, std::memory_order_relaxed);
        float rx = 0.0f, ry = 0.0f;
        btns = SDL_GetRelativeMouseState(&rx, &ry);
        rx += dev->frac_dx; ry += dev->frac_dy;
        dx = static_cast<int32_t>(rx); dy = static_cast<int32_t>(ry);
        dev->frac_dx = rx - static_cast<float>(dx); dev->frac_dy = ry - static_cast<float>(dy);
    }
    // Freeze Frame: no keyboard or mouse reaches the game, or a screenshot key (or a nudged mouse) would make it
    // switch to keyboard & mouse and draw its cursor into the frozen frame
    if (mods_is_menu_open() || mods_is_frozen()) {
        ret_stdcall(ctx, 12, 0);
        return;
    }
    if (dev->kind == DiDevKind::Keyboard && sz >= 256) {
        int numkeys = 0;
        const bool* ks = SDL_GetKeyboardState(&numkeys);
        if (ks) {
            for (int sc = 0; sc < numkeys && sc < SDL_SCANCODE_COUNT; ++sc) {
                // Freeze Frame hotkeys stay ours: a key press makes the game switch to keyboard & mouse and draw its cursor
                if (sc == SDL_SCANCODE_F9 || sc == SDL_SCANCODE_F10) continue;
                if (ks[sc]) {
                    uint8_t dik = sdl_to_dik(static_cast<SDL_Scancode>(sc));
                    if (dik) ctx->mem[dst_va + dik] = 0x80u;
                }
            }
        }
    } else if (dev->kind == DiDevKind::Mouse && sz >= 16) {
        // Relative deltas like DirectInput (the cursor is captured while the game hides it, see u32_ShowCursor)
        wr32(ctx->mem, dst_va + 0, static_cast<uint32_t>(dx));
        wr32(ctx->mem, dst_va + 4, static_cast<uint32_t>(dy));
        wr32(ctx->mem, dst_va + 8, static_cast<uint32_t>(wheel));
        ctx->mem[dst_va + 12] = (btns & SDL_BUTTON_LMASK) ? 0x80u : 0u;
        ctx->mem[dst_va + 13] = (btns & SDL_BUTTON_RMASK) ? 0x80u : 0u;
        ctx->mem[dst_va + 14] = (btns & SDL_BUTTON_MMASK) ? 0x80u : 0u;
        ctx->mem[dst_va + 15] = (btns & SDL_BUTTON_X1MASK) ? 0x80u : 0u;
        if (sz >= 20) ctx->mem[dst_va + 16] = (btns & SDL_BUTTON_X2MASK) ? 0x80u : 0u;
    }
    ret_stdcall(ctx, 12, 0);
}

void did_GetDeviceData(CpuCtx* ctx) {
    uint32_t count_ptr = arg32(ctx, 3);
    if (count_ptr) wr32(ctx->mem, count_ptr, 0);
    ret_stdcall(ctx, 20, 0);
}

// IDirectInput8A::CreateDevice(this, rguid, lplpDirectInputDevice, pUnkOuter)
void di8_CreateDevice(CpuCtx* ctx) {
    uint32_t guid_va = arg32(ctx, 1);
    uint32_t out_va  = arg32(ctx, 2);
    uint32_t d1 = guid_va ? rd32(ctx->mem, guid_va) : 0;
    auto* dev = new DiDevice();
    // GUID_SysKeyboard = 6F1D2B61, GUID_SysMouse = 6F1D2B60
    if (d1 == 0x6F1D2B60u) dev->kind = DiDevKind::Mouse;
    else if (d1 == 0x6F1D2B61u) dev->kind = DiDevKind::Keyboard;
    else dev->kind = DiDevKind::Joystick;
    uint32_t obj = com_create_object(g_vt_didevice8, dev);
    if (out_va) wr32(ctx->mem, out_va, obj);
    ret_stdcall(ctx, 16, 0);
}

void init_dinput_vtables() {
    if (g_vt_dinput8) return;
    // IDirectInputDevice8A (32 COM methods)
    std::vector<ComMethodDef> dev_m(32, { "Stub", &com_ok<4, 0> });
    dev_m[0]  = { "QueryInterface", &com_ok<12, 0x80004002u> };
    dev_m[1]  = { "AddRef",  &com_ok<4, 2> };
    dev_m[2]  = { "Release", &com_ok<4, 1> };
    dev_m[3]  = { "GetCapabilities", &com_ok<8, 0> };
    dev_m[4]  = { "EnumObjects", &com_ok<16, 0> };
    dev_m[5]  = { "GetProperty", &com_ok<12, 0> };
    dev_m[6]  = { "SetProperty", &com_ok<12, 0> };
    dev_m[7]  = { "Acquire", &com_ok<4, 0> };
    dev_m[8]  = { "Unacquire", &com_ok<4, 0> };
    dev_m[9]  = { "GetDeviceState", &did_GetDeviceState };
    dev_m[10] = { "GetDeviceData",  &did_GetDeviceData };
    dev_m[11] = { "SetDataFormat",  &com_ok<8, 0> };
    dev_m[12] = { "SetEventNotification", &com_ok<8, 0> };
    dev_m[13] = { "SetCooperativeLevel", &com_ok<12, 0> };
    dev_m[14] = { "GetObjectInfo", &com_ok<16, 0> };
    dev_m[15] = { "GetDeviceInfo", &com_ok<8, 0> };
    dev_m[25] = { "Poll", &com_ok<4, 0> };
    g_vt_didevice8 = com_create_vtable("IDirectInputDevice8A", dev_m);

    // IDirectInput8A (11 COM methods)
    g_vt_dinput8 = com_create_vtable("IDirectInput8A", {
        { "QueryInterface", &com_ok<12, 0x80004002u> },
        { "AddRef",         &com_ok<4, 2> },
        { "Release",        &com_ok<4, 1> },
        { "CreateDevice",   &di8_CreateDevice },
        { "EnumDevices",    &com_ok<20, 0> },
        { "GetDeviceStatus",&com_ok<8, 0> },
        { "RunControlPanel",&com_ok<12, 0> },
        { "Initialize",     &com_ok<12, 0> },
        { "FindDevice",     &com_ok<16, 0> },
        { "EnumDevicesBySemantics", &com_ok<20, 0> },
        { "ConfigureDevices", &com_ok<20, 0> },
    });
}

void dinput8_Create(CpuCtx* ctx) {
    init_dinput_vtables();
    uint32_t out_va = arg32(ctx, 3);
    uint32_t obj = com_create_object(g_vt_dinput8, nullptr);
    if (out_va) wr32(ctx->mem, out_va, obj);
    ret_stdcall(ctx, 20, 0);
}

// ---------------- XInput 1.3 via SDL3 Gamepad ----------------
SDL_Gamepad* g_pad = nullptr;
uint32_t g_xinput_pkt = 1;

void ensure_sdl_gamepad() {
    if (g_pad && SDL_GamepadConnected(g_pad)) return;
    if (g_pad) { SDL_CloseGamepad(g_pad); g_pad = nullptr; }
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    if (ids && count > 0) {
        g_pad = SDL_OpenGamepad(ids[0]);
    }
    if (ids) SDL_free(ids);
}

// XInput1_3 Ord(2) = XInputGetState(dwUserIndex, pState)
void xinput_GetState(CpuCtx* ctx) {
    uint32_t idx = arg32(ctx, 0);
    uint32_t st_va = arg32(ctx, 1);
    if (idx != 0 || !st_va) {
        ret_stdcall(ctx, 8, 1167u); // ERROR_DEVICE_NOT_CONNECTED
        return;
    }
    ensure_sdl_gamepad();
    if (!g_pad) {
        ret_stdcall(ctx, 8, 1167u);
        return;
    }
    if (mods_is_menu_open()) {
        // Keep controller reported as connected while suppressing inputs to the game
        wr32(ctx->mem, st_va + 0, g_xinput_pkt++);
        std::memset(ctx->mem + st_va + 4, 0, 12);
        ret_stdcall(ctx, 8, 0);
        return;
    }
    uint16_t btns = 0;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_DPAD_UP))        btns |= 0x0001;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN))      btns |= 0x0002;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT))      btns |= 0x0004;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT))     btns |= 0x0008;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_START))          btns |= 0x0010;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_BACK))           btns |= 0x0020;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_LEFT_STICK))     btns |= 0x0040;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_RIGHT_STICK))    btns |= 0x0080;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))  btns |= 0x0100;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) btns |= 0x0200;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_SOUTH))          btns |= 0x1000;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_EAST))           btns |= 0x2000;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_WEST))           btns |= 0x4000;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_NORTH))          btns |= 0x8000;

    int16_t lx = SDL_GetGamepadAxis(g_pad, SDL_GAMEPAD_AXIS_LEFTX);
    // XInput Y is up-positive; ~v (= -v-1) flips without -(-32768) wrapping back to -32768
    int16_t ly = static_cast<int16_t>(~SDL_GetGamepadAxis(g_pad, SDL_GAMEPAD_AXIS_LEFTY));
    int16_t rx = SDL_GetGamepadAxis(g_pad, SDL_GAMEPAD_AXIS_RIGHTX);
    int16_t ry = static_cast<int16_t>(~SDL_GetGamepadAxis(g_pad, SDL_GAMEPAD_AXIS_RIGHTY));
    uint8_t lt = static_cast<uint8_t>(std::max<int>(0, SDL_GetGamepadAxis(g_pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER)) >> 7);
    uint8_t rt = static_cast<uint8_t>(std::max<int>(0, SDL_GetGamepadAxis(g_pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) >> 7);

    mods_remap_pad(btns, lt, rt);
    wr32(ctx->mem, st_va + 0, g_xinput_pkt++);
    wr16(ctx->mem, st_va + 4, mods_filter_pad_buttons(btns));
    wr8(ctx->mem,  st_va + 6, lt);
    wr8(ctx->mem,  st_va + 7, rt);
    wr16(ctx->mem, st_va + 8,  static_cast<uint16_t>(lx));
    wr16(ctx->mem, st_va + 10, static_cast<uint16_t>(ly));
    wr16(ctx->mem, st_va + 12, static_cast<uint16_t>(rx));
    wr16(ctx->mem, st_va + 14, static_cast<uint16_t>(ry));
    ret_stdcall(ctx, 8, 0);
}

// XInput1_3 Ord(3) = XInputSetState(dwUserIndex, pVibration)
void xinput_SetState(CpuCtx* ctx) {
    uint32_t idx = arg32(ctx, 0);
    uint32_t vib_va = arg32(ctx, 1);
    if (idx == 0 && g_pad && vib_va) {
        uint16_t lo = rd16(ctx->mem, vib_va + 0);
        uint16_t hi = rd16(ctx->mem, vib_va + 2);
        // XInput rumble is level-triggered; the game sends (0,0) itself when an effect ends
        const uint32_t pct = static_cast<uint32_t>(mods_get_settings().rumble_pct); // "Rumble Intensity"
        SDL_RumbleGamepad(g_pad, static_cast<uint16_t>(lo * pct / 100u), static_cast<uint16_t>(hi * pct / 100u), 0xFFFF);
        ret_stdcall(ctx, 8, 0);
        return;
    }
    ret_stdcall(ctx, 8, 1167u);
}

} // namespace

void register_input_shims() {
    register_dll_export("dinput8.dll", "DirectInput8Create", &dinput8_Create);
    register_dll_ordinal("xinput1_3.dll", 2, &xinput_GetState);
    register_dll_ordinal("xinput1_3.dll", 3, &xinput_SetState);
    register_dll_export("xinput1_3.dll", "XInputGetState", &xinput_GetState);
    register_dll_export("xinput1_3.dll", "XInputSetState", &xinput_SetState);
}

} // namespace scarborough

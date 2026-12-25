#include "scarborough/runtime.h"
#include "scarborough/dispatch.h"
#include "scarborough/memory.h"
#include "scarborough/mods.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>

namespace scarborough {

// Shared SDL3 window handle for graphics backend
SDL_Window* g_main_sdl_window = nullptr;

// From input/input.cpp
uint8_t sdl_to_dik(SDL_Scancode sc);
void input_on_mouse_wheel(float delta_y);

namespace {

constexpr uint32_t MAIN_HWND    = 0x00010010u;
constexpr uint32_t DESKTOP_HWND = 0x00010001u;

struct WinMsg {
    uint32_t hwnd;
    uint32_t msg;
    uint32_t wparam;
    uint32_t lparam;
};

struct WndClassRec {
    uint32_t wndproc_va = 0;
};

std::unordered_map<std::string, WndClassRec> g_wndclasses;
uint32_t g_main_wndproc = 0;
std::deque<WinMsg> g_msg_queue;
int  g_win_w = 1280;
int  g_win_h = 720;
bool g_has_focus = true;

uint32_t sdl_scancode_to_vk(SDL_Scancode sc) {
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return 'A' + (sc - SDL_SCANCODE_A);
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return '1' + (sc - SDL_SCANCODE_1);
    if (sc == SDL_SCANCODE_0) return '0';
    switch (sc) {
        case SDL_SCANCODE_RETURN: return 0x0D;
        case SDL_SCANCODE_ESCAPE: return 0x1B;
        case SDL_SCANCODE_BACKSPACE: return 0x08;
        case SDL_SCANCODE_TAB: return 0x09;
        case SDL_SCANCODE_SPACE: return 0x20;
        case SDL_SCANCODE_LEFT: return 0x25;
        case SDL_SCANCODE_UP: return 0x26;
        case SDL_SCANCODE_RIGHT: return 0x27;
        case SDL_SCANCODE_DOWN: return 0x28;
        case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return 0x10;
        case SDL_SCANCODE_LCTRL:  case SDL_SCANCODE_RCTRL:  return 0x11;
        case SDL_SCANCODE_LALT:   case SDL_SCANCODE_RALT:   return 0x12;
        default: return 0;
    }
}

void pump_sdl_events() {
    if (!g_main_sdl_window) return;
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
            case SDL_EVENT_QUIT:
                g_msg_queue.push_back({ MAIN_HWND, 0x0010u /*WM_CLOSE*/, 0, 0 });
                g_msg_queue.push_back({ MAIN_HWND, 0x0012u /*WM_QUIT*/, 0, 0 });
                break;
            case SDL_EVENT_WINDOW_RESIZED:
                g_win_w = ev.window.data1;
                g_win_h = ev.window.data2;
                g_msg_queue.push_back({ MAIN_HWND, 0x0005u /*WM_SIZE*/, 0,
                    static_cast<uint32_t>((g_win_h << 16) | (g_win_w & 0xFFFF)) });
                break;
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
                g_has_focus = true;
                g_msg_queue.push_back({ MAIN_HWND, 0x0007u /*WM_SETFOCUS*/, 0, 0 });
                g_msg_queue.push_back({ MAIN_HWND, 0x0006u /*WM_ACTIVATE*/, 1, 0 });
                g_msg_queue.push_back({ MAIN_HWND, 0x001Cu /*WM_ACTIVATEAPP*/, 1, 0 });
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                g_has_focus = false;
                g_msg_queue.push_back({ MAIN_HWND, 0x0008u /*WM_KILLFOCUS*/, 0, 0 });
                g_msg_queue.push_back({ MAIN_HWND, 0x0006u /*WM_ACTIVATE*/, 0, 0 });
                g_msg_queue.push_back({ MAIN_HWND, 0x001Cu /*WM_ACTIVATEAPP*/, 0, 0 });
                break;
            case SDL_EVENT_KEY_DOWN: {
                if (ev.key.scancode == SDL_SCANCODE_F9 && !ev.key.repeat) mods_toggle_freeze();
                else if (ev.key.scancode == SDL_SCANCODE_F10) mods_step_frame(); // key repeat steps on
                uint32_t vk = sdl_scancode_to_vk(ev.key.scancode);
                if (vk) g_msg_queue.push_back({ MAIN_HWND, 0x0100u /*WM_KEYDOWN*/, vk, 1 });
                break;
            }
            case SDL_EVENT_KEY_UP: {
                uint32_t vk = sdl_scancode_to_vk(ev.key.scancode);
                if (vk) g_msg_queue.push_back({ MAIN_HWND, 0x0101u /*WM_KEYUP*/, vk, 0xC0000001u });
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_DOWN: {
                uint32_t msg = (ev.button.button == SDL_BUTTON_LEFT) ? 0x0201u : (ev.button.button == SDL_BUTTON_RIGHT ? 0x0204u : 0x0207u);
                uint32_t lp = (static_cast<uint32_t>(ev.button.y) << 16) | (static_cast<uint32_t>(ev.button.x) & 0xFFFFu);
                g_msg_queue.push_back({ MAIN_HWND, msg, 1, lp });
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_UP: {
                uint32_t msg = (ev.button.button == SDL_BUTTON_LEFT) ? 0x0202u : (ev.button.button == SDL_BUTTON_RIGHT ? 0x0205u : 0x0208u);
                uint32_t lp = (static_cast<uint32_t>(ev.button.y) << 16) | (static_cast<uint32_t>(ev.button.x) & 0xFFFFu);
                g_msg_queue.push_back({ MAIN_HWND, msg, 0, lp });
                break;
            }
            case SDL_EVENT_MOUSE_MOTION: {
                uint32_t lp = (static_cast<uint32_t>(ev.motion.y) << 16) | (static_cast<uint32_t>(ev.motion.x) & 0xFFFFu);
                g_msg_queue.push_back({ MAIN_HWND, 0x0200u /*WM_MOUSEMOVE*/, 0, lp });
                break;
            }
            case SDL_EVENT_MOUSE_WHEEL: {
                mods_on_mouse_wheel(ev.wheel.y);
                input_on_mouse_wheel(ev.wheel.y);
                break;
            }
            default:
                break;
        }
    }
}

void u32_RegisterClassExA(CpuCtx* ctx) {
    uint32_t wc_va = arg32(ctx, 0);
    if (wc_va) {
        uint32_t wndproc = rd32(ctx->mem, wc_va + 8);
        uint32_t name_va = rd32(ctx->mem, wc_va + 40);
        const char* cname = name_va ? reinterpret_cast<const char*>(ctx->mem + name_va) : "Bayonetta";
        g_wndclasses[cname] = WndClassRec{ wndproc };
        if (wndproc) g_main_wndproc = wndproc;
        std::fprintf(stderr, "[scarborough] RegisterClassExA('%s', WndProc=0x%08x)\n", cname, wndproc);
    }
    ret_stdcall(ctx, 4, 0xC001u);
}

void u32_UnregisterClassA(CpuCtx* ctx) { ret_stdcall(ctx, 8, 1); }

void u32_CreateWindowExA(CpuCtx* ctx) {
    const char* cname = arg_cstr(ctx, 1);
    const char* title = arg_cstr(ctx, 2);
    int w = argi32(ctx, 6);
    int h = argi32(ctx, 7);
    if (w <= 0 || w == static_cast<int>(0x80000000u)) w = get_config().width;
    if (h <= 0 || h == static_cast<int>(0x80000000u)) h = get_config().height;
    g_win_w = w;
    g_win_h = h;

    if (cname && g_wndclasses.count(cname)) {
        g_main_wndproc = g_wndclasses[cname].wndproc_va;
    }

    if (!get_config().headless && !g_main_sdl_window) {
        g_main_sdl_window = SDL_CreateWindow(
            title && title[0] ? title : "Scarborough — Bayonetta",
            w, h,
            SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
        if (!g_main_sdl_window) {
            std::fprintf(stderr, "[scarborough] SDL_CreateWindow failed: %s\n", SDL_GetError());
        } else {
            std::fprintf(stderr, "[scarborough] Created native SDL3 Vulkan window %dx%d ('%s')\n", w, h, title ? title : "");
        }
    }

    if (g_main_wndproc) {
        uint32_t create_args[4] = { MAIN_HWND, 0x0001u /*WM_CREATE*/, 0, 0 };
        guest_call_stdcall(ctx, g_main_wndproc, create_args, 4);
    }

    ret_stdcall(ctx, 48, MAIN_HWND);
}

void u32_DestroyWindow(CpuCtx* ctx) {
    uint32_t hwnd = arg32(ctx, 0);
    std::fprintf(stderr, "[scarborough] DestroyWindow(hwnd=0x%08x)\n", hwnd);
    if (hwnd == MAIN_HWND && g_main_sdl_window) {
        SDL_DestroyWindow(g_main_sdl_window);
        g_main_sdl_window = nullptr;
    }
    ret_stdcall(ctx, 4, hwnd != 0 ? 1u : 0u);
}

void u32_ShowWindow(CpuCtx* ctx)      { if (g_main_sdl_window) SDL_ShowWindow(g_main_sdl_window); ret_stdcall(ctx, 8, 1); }
void u32_UpdateWindow(CpuCtx* ctx)    { ret_stdcall(ctx, 4, 1); }
void u32_SetForegroundWindow(CpuCtx* ctx) { ret_stdcall(ctx, 4, 1); }
void u32_SetFocus(CpuCtx* ctx)        { ret_stdcall(ctx, 4, MAIN_HWND); }
void u32_GetFocus(CpuCtx* ctx)        { ret_stdcall(ctx, 0, g_has_focus ? MAIN_HWND : 0u); }
void u32_IsIconic(CpuCtx* ctx)        { ret_stdcall(ctx, 4, 0); }
void get_primary_desktop_dims(int& out_w, int& out_h) {
    out_w = g_win_w;
    out_h = g_win_h;
    if (SDL_DisplayID disp = SDL_GetPrimaryDisplay()) {
        if (const SDL_DisplayMode* dm = SDL_GetDesktopDisplayMode(disp); dm && dm->w > 0 && dm->h > 0) {
            out_w = dm->w;
            out_h = dm->h;
        }
    }
}

void u32_GetDesktopWindow(CpuCtx* ctx){ ret_stdcall(ctx, 0, DESKTOP_HWND); }
void u32_FindWindowA(CpuCtx* ctx)     { ret_stdcall(ctx, 8, 0); }

void u32_SetWindowTextA(CpuCtx* ctx) {
    const char* s = arg_cstr(ctx, 1);
    if (g_main_sdl_window && s) SDL_SetWindowTitle(g_main_sdl_window, s);
    ret_stdcall(ctx, 8, 1);
}
void u32_GetWindowTextA(CpuCtx* ctx) {
    char* dst = arg_cstr(ctx, 1);
    uint32_t n = arg32(ctx, 2);
    if (dst && n > 0) std::strncpy(dst, "Bayonetta", n - 1);
    ret_stdcall(ctx, 12, 9);
}

void u32_GetClientRect(CpuCtx* ctx) {
    uint32_t hwnd = arg32(ctx, 0);
    uint32_t r = arg32(ctx, 1);
    if (r) {
        int w = g_win_w, h = g_win_h;
        if (hwnd == DESKTOP_HWND) get_primary_desktop_dims(w, h);
        wr32(ctx->mem, r + 0, 0);
        wr32(ctx->mem, r + 4, 0);
        wr32(ctx->mem, r + 8, static_cast<uint32_t>(w));
        wr32(ctx->mem, r + 12, static_cast<uint32_t>(h));
    }
    ret_stdcall(ctx, 8, 1);
}
void u32_GetWindowRect(CpuCtx* ctx) { u32_GetClientRect(ctx); }
void u32_AdjustWindowRect(CpuCtx* ctx) { ret_stdcall(ctx, 12, 1); }
void u32_SetWindowPos(CpuCtx* ctx) {
    int w = argi32(ctx, 4), h = argi32(ctx, 5);
    uint32_t flags = arg32(ctx, 6);
    if (!(flags & 1u) && w > 0 && h > 0) {
        g_win_w = w; g_win_h = h;
        if (g_main_sdl_window) SDL_SetWindowSize(g_main_sdl_window, w, h);
    }
    ret_stdcall(ctx, 28, 1);
}
void u32_SetWindowLongA(CpuCtx* ctx) {
    // The game switches screen mode by restyling its window: WS_POPUP (no WS_CAPTION)
    // for borderless/fullscreen, WS_CAPTION for windowed. Desktop fullscreen rather than
    // an undecorated desktop-sized window, since Wayland ignores window positioning.
    if (arg32(ctx, 0) == MAIN_HWND && argi32(ctx, 1) == -16 /*GWL_STYLE*/ && g_main_sdl_window) {
        const bool borderless = (arg32(ctx, 2) & 0x00C00000u /*WS_CAPTION*/) == 0;
        if (!SDL_SetWindowFullscreen(g_main_sdl_window, borderless))
            std::fprintf(stderr, "[scarborough] SDL_SetWindowFullscreen failed: %s\n", SDL_GetError());
    }
    ret_stdcall(ctx, 12, 0);
}
void u32_SetClassLongA(CpuCtx* ctx)  { ret_stdcall(ctx, 12, 0); }

void u32_GetSystemMetrics(CpuCtx* ctx) {
    int idx = argi32(ctx, 0);
    int dw = 0, dh = 0;
    get_primary_desktop_dims(dw, dh);
    int v = 0;
    if (idx == 0) v = dw;           // SM_CXSCREEN
    else if (idx == 1) v = dh;      // SM_CYSCREEN
    else if (idx == 16) v = dw;     // SM_CXFULLSCREEN
    else if (idx == 17) v = dh;     // SM_CYFULLSCREEN
    else if (idx == 78) v = dw;     // SM_CXVIRTUALSCREEN
    else if (idx == 79) v = dh;     // SM_CYVIRTUALSCREEN
    else if (idx == 80) v = 1;      // SM_CMONITORS
    ret_stdcall(ctx, 4, static_cast<uint32_t>(v));
}

void u32_PeekMessageA(CpuCtx* ctx) {
    pump_sdl_events();
    uint32_t msg_va = arg32(ctx, 0);
    uint32_t remove = arg32(ctx, 4);
    if (g_msg_queue.empty()) {
        ret_stdcall(ctx, 20, 0);
        return;
    }
    WinMsg m = g_msg_queue.front();
    if (remove & 1u) g_msg_queue.pop_front();
    if (msg_va) {
        std::memset(ctx->mem + msg_va, 0, 28);
        wr32(ctx->mem, msg_va + 0, m.hwnd);
        wr32(ctx->mem, msg_va + 4, m.msg);
        wr32(ctx->mem, msg_va + 8, m.wparam);
        wr32(ctx->mem, msg_va + 12, m.lparam);
    }
    ret_stdcall(ctx, 20, 1);
}
void u32_TranslateMessage(CpuCtx* ctx) { ret_stdcall(ctx, 4, 0); }
void u32_DispatchMessageA(CpuCtx* ctx) {
    uint32_t msg_va = arg32(ctx, 0);
    uint32_t res = 0;
    if (msg_va && g_main_wndproc) {
        uint32_t args[4] = {
            rd32(ctx->mem, msg_va + 0),
            rd32(ctx->mem, msg_va + 4),
            rd32(ctx->mem, msg_va + 8),
            rd32(ctx->mem, msg_va + 12)
        };
        res = guest_call_stdcall(ctx, g_main_wndproc, args, 4);
    }
    ret_stdcall(ctx, 4, res);
}
void u32_DefWindowProcA(CpuCtx* ctx) {
    uint32_t msg = arg32(ctx, 1);
    if (msg == 0x0010u /*WM_CLOSE*/) {
        g_msg_queue.push_back({ MAIN_HWND, 0x0012u, 0, 0 });
    }
    ret_stdcall(ctx, 16, 0);
}
void u32_PostQuitMessage(CpuCtx* ctx) {
    g_msg_queue.push_back({ MAIN_HWND, 0x0012u, arg32(ctx, 0), 0 });
    ret_stdcall(ctx, 4, 0);
}
void u32_SendMessageA(CpuCtx* ctx) {
    uint32_t res = 0;
    if (g_main_wndproc) {
        uint32_t args[4] = { arg32(ctx, 0), arg32(ctx, 1), arg32(ctx, 2), arg32(ctx, 3) };
        res = guest_call_stdcall(ctx, g_main_wndproc, args, 4);
    }
    ret_stdcall(ctx, 16, res);
}

void u32_BeginPaint(CpuCtx* ctx) { ret_stdcall(ctx, 8, 0x00020001u); }
void u32_EndPaint(CpuCtx* ctx)   { ret_stdcall(ctx, 8, 1); }
void u32_GetDC(CpuCtx* ctx)      { ret_stdcall(ctx, 4, 0x00020001u); }

void u32_GetCursorPos(CpuCtx* ctx) {
    uint32_t pt = arg32(ctx, 0);
    float x = 0, y = 0;
    if (g_main_sdl_window) SDL_GetMouseState(&x, &y);
    // Only the game's 2D menus read this position, scaled to 1280x720, so undo the squeeze they are drawn with
    const float cx = static_cast<float>(g_win_w) * 0.5f;
    x = std::clamp(cx + (x - cx) / mods_ui_squeeze(), 0.0f, cx * 2.0f);
    if (pt) {
        wr32(ctx->mem, pt + 0, static_cast<uint32_t>(static_cast<int32_t>(x)));
        wr32(ctx->mem, pt + 4, static_cast<uint32_t>(static_cast<int32_t>(y)));
    }
    ret_stdcall(ctx, 4, 1);
}
void u32_SetCursorPos(CpuCtx* ctx) { ret_stdcall(ctx, 8, 1); }
void u32_ScreenToClient(CpuCtx* ctx) { ret_stdcall(ctx, 8, 1); }
void u32_ClientToScreen(CpuCtx* ctx) { ret_stdcall(ctx, 8, 1); }
// The game clips the cursor to its client area only while active and confined (0xc56e21), and
// ClipCursor(NULL) otherwise. Use that as the signal for relative mode, which gives DirectInput-style
// mouse deltas that don't stop at the screen edge.
void u32_ClipCursor(CpuCtx* ctx) {
    if (g_main_sdl_window) SDL_SetWindowRelativeMouseMode(g_main_sdl_window, arg32(ctx, 0) != 0);
    ret_stdcall(ctx, 4, 1);
}
void u32_SetCursor(CpuCtx* ctx)      { ret_stdcall(ctx, 4, 0); }
int g_cursor_disp_cnt = 0;
void u32_ShowCursor(CpuCtx* ctx) {
    bool show = (arg32(ctx, 0) != 0);
    if (show) ++g_cursor_disp_cnt; else --g_cursor_disp_cnt;
    if (g_main_sdl_window) {
        if (g_cursor_disp_cnt >= 0) SDL_ShowCursor();
        else SDL_HideCursor();
    }
    ret_stdcall(ctx, 4, static_cast<uint32_t>(g_cursor_disp_cnt));
}
void u32_LoadIconA(CpuCtx* ctx)      { ret_stdcall(ctx, 8, 0x00030001u); }
void u32_LoadCursorA(CpuCtx* ctx)    { ret_stdcall(ctx, 8, 0x00030002u); }
void u32_LoadCursorFromFileA(CpuCtx* ctx) { ret_stdcall(ctx, 4, 0x00030003u); }

void u32_MessageBoxW(CpuCtx* ctx) {
    const uint16_t* text = arg_wstr(ctx, 1);
    const uint16_t* cap  = arg_wstr(ctx, 2);
    auto to_ascii = [](const uint16_t* w) {
        std::string s;
        if (w) for (size_t i = 0; w[i]; ++i) s.push_back(static_cast<char>(w[i] & 0x7F));
        return s;
    };
    std::fprintf(stderr, "[scarborough MessageBoxW] [%s] %s\n", to_ascii(cap).c_str(), to_ascii(text).c_str());
    ret_stdcall(ctx, 16, 1); // IDOK
}

void u32_EnumDisplayDevicesA(CpuCtx* ctx) {
    uint32_t dev_num = arg32(ctx, 1);
    uint32_t dd_va   = arg32(ctx, 2);
    if (dev_num > 0 || !dd_va) { ret_stdcall(ctx, 16, 0); return; }
    std::strncpy(reinterpret_cast<char*>(ctx->mem + dd_va + 4), "\\\\.\\DISPLAY1", 31);
    std::strncpy(reinterpret_cast<char*>(ctx->mem + dd_va + 36), "Scarborough Native Linux Display", 127);
    wr32(ctx->mem, dd_va + 164, 5); // DISPLAY_DEVICE_ACTIVE | PRIMARY_DEVICE
    ret_stdcall(ctx, 16, 1);
}
void u32_GetMonitorInfoA(CpuCtx* ctx) {
    uint32_t mi_va = arg32(ctx, 1);
    int dw = 0, dh = 0;
    get_primary_desktop_dims(dw, dh);
    if (mi_va) {
        wr32(ctx->mem, mi_va + 4, 0);  wr32(ctx->mem, mi_va + 8, 0);
        wr32(ctx->mem, mi_va + 12, static_cast<uint32_t>(dw)); wr32(ctx->mem, mi_va + 16, static_cast<uint32_t>(dh));
        wr32(ctx->mem, mi_va + 20, 0); wr32(ctx->mem, mi_va + 24, 0);
        wr32(ctx->mem, mi_va + 28, static_cast<uint32_t>(dw)); wr32(ctx->mem, mi_va + 32, static_cast<uint32_t>(dh));
        wr32(ctx->mem, mi_va + 36, 1); // MONITORINFOF_PRIMARY
    }
    ret_stdcall(ctx, 8, 1);
}

void u32_GetKeyboardLayout(CpuCtx* ctx) { ret_stdcall(ctx, 4, 0x04090409u); }
void u32_MapVirtualKeyExA(CpuCtx* ctx) {
    uint32_t code = arg32(ctx, 0);
    if (arg32(ctx, 1) == 0) { // MAPVK_VK_TO_VSC for the OEM keys the rebind labels go through (0xc75a10)
        switch (code) {
            case 0xBA: code = 0x27; break; case 0xBB: code = 0x0D; break; case 0xBC: code = 0x33; break;
            case 0xBD: code = 0x0C; break; case 0xBE: code = 0x34; break; case 0xBF: code = 0x35; break;
            case 0xC0: code = 0x29; break; case 0xDB: code = 0x1A; break; case 0xDC: code = 0x2B; break;
            case 0xDD: code = 0x1B; break; case 0xDE: code = 0x28; break; case 0xE2: code = 0x56; break;
            case 0x92: code = 0x8D; break;
            default: break;
        }
    }
    ret_stdcall(ctx, 12, code);
}
// GetKeyNameText(lParam, buf, size): lParam bits 16..23 = scan code (the game passes DIK << 16), bit 24 = extended
const char* key_name_for_lparam(uint32_t lparam) {
    uint8_t dik = static_cast<uint8_t>((lparam >> 16) & 0xFFu);
    if (lparam & (1u << 24)) dik |= 0x80u;
    if (!dik) return "";
    for (int sc = 0; sc < SDL_SCANCODE_COUNT; ++sc) {
        if (sdl_to_dik(static_cast<SDL_Scancode>(sc)) != dik) continue;
        const char* name = SDL_GetKeyName(SDL_GetKeyFromScancode(static_cast<SDL_Scancode>(sc), SDL_KMOD_NONE, false));
        return (name && *name) ? name : SDL_GetScancodeName(static_cast<SDL_Scancode>(sc));
    }
    return "";
}
void u32_GetKeyNameTextA(CpuCtx* ctx) {
    const char* name = key_name_for_lparam(arg32(ctx, 0));
    char* dst = arg_cstr(ctx, 1); uint32_t sz = arg32(ctx, 2);
    uint32_t n = 0;
    if (dst && sz > 0) {
        for (; name[n] && n + 1 < sz; ++n) dst[n] = name[n];
        dst[n] = 0;
    }
    ret_stdcall(ctx, 12, n);
}
void u32_GetKeyNameTextW(CpuCtx* ctx) {
    const char* name = key_name_for_lparam(arg32(ctx, 0));
    uint16_t* dst = arg_wstr(ctx, 1); uint32_t sz = arg32(ctx, 2);
    uint32_t n = 0;
    if (dst && sz > 0) {
        size_t left = std::strlen(name);
        while (left && n + 1 < sz) {
            Uint32 cp = SDL_StepUTF8(&name, &left);
            dst[n++] = static_cast<uint16_t>(cp <= 0xFFFFu ? cp : '?');
        }
        dst[n] = 0;
    }
    ret_stdcall(ctx, 12, n);
}

void u32_DialogBoxParamA(CpuCtx* ctx)    { ret_stdcall(ctx, 20, 1); }
void u32_EndDialog(CpuCtx* ctx)          { ret_stdcall(ctx, 8, 1); }
void u32_GetDlgItem(CpuCtx* ctx)         { ret_stdcall(ctx, 8, 0); }
void u32_SendDlgItemMessageA(CpuCtx* ctx){ ret_stdcall(ctx, 20, 0); }

} // namespace

void register_user32_shims() {
#define U32(name) register_dll_export("user32.dll", #name, &u32_##name)
    U32(SetWindowTextA); U32(GetDlgItem); U32(GetWindowTextA); U32(EndDialog); U32(DialogBoxParamA);
    U32(MessageBoxW); U32(IsIconic); U32(GetKeyNameTextA); U32(GetKeyNameTextW); U32(MapVirtualKeyExA);
    U32(GetKeyboardLayout); U32(EndPaint); U32(SendDlgItemMessageA); U32(GetDC); U32(LoadIconA);
    U32(LoadCursorA); U32(EnumDisplayDevicesA); U32(GetMonitorInfoA); U32(GetDesktopWindow);
    U32(LoadCursorFromFileA); U32(SendMessageA); U32(FindWindowA); U32(UnregisterClassA);
    U32(BeginPaint); U32(SetFocus); U32(ShowWindow); U32(CreateWindowExA); U32(AdjustWindowRect);
    U32(GetSystemMetrics); U32(SetForegroundWindow); U32(UpdateWindow); U32(SetWindowPos);
    U32(SetWindowLongA); U32(GetWindowRect); U32(SetCursorPos); U32(ClientToScreen); U32(GetClientRect);
    U32(DispatchMessageA); U32(TranslateMessage); U32(PeekMessageA); U32(DefWindowProcA);
    U32(PostQuitMessage); U32(ClipCursor); U32(DestroyWindow); U32(GetCursorPos); U32(ScreenToClient);
    U32(RegisterClassExA); U32(SetCursor); U32(ShowCursor); U32(GetFocus); U32(SetClassLongA);
#undef U32
}

} // namespace scarborough

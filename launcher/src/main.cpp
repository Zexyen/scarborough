// ============================================================================
// Scarborough — Patch-Only Native Launcher (Linux & Windows)
// Matches docs/design/launcher-mockups.html (Smoke-crimson fog, rising embers,
// Umbran seal progress ring, crimson pennant cursor, zero game settings).
// All graphics, fixes, and BayoHook settings live natively inside the game.
// ============================================================================

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <SDL3/SDL.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <png.h>

#include "scarborough/system_fonts.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

constexpr int WIN_W = 1280;
constexpr int WIN_H = 800;

FILE* open_file_path(const fs::path& path, const char* mode) {
#ifdef _WIN32
    std::wstring wmode;
    for (const char* p = mode; *p; ++p) wmode.push_back(static_cast<wchar_t>(*p));
    return _wfopen(path.c_str(), wmode.c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}

// ============================================================================
// PNG Loader (libpng -> SDL_Texture / SDL_Surface)
// ============================================================================

struct RgbaImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels; // RGBA8888
};

bool load_png_rgba(const fs::path& path, RgbaImage& out) {
    FILE* fp = open_file_path(path, "rb");
    if (!fp) return false;

    uint8_t sig[8]{};
    if (std::fread(sig, 1, 8, fp) != 8 || png_sig_cmp(sig, 0, 8) != 0) {
        std::fclose(fp);
        return false;
    }

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;
    if (!png || !info) {
        if (png) png_destroy_read_struct(&png, info ? &info : nullptr, nullptr);
        std::fclose(fp);
        return false;
    }

    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        std::fclose(fp);
        return false;
    }

    png_init_io(png, fp);
    png_set_sig_bytes(png, 8);
    png_read_info(png, info);

    int w = static_cast<int>(png_get_image_width(png, info));
    int h = static_cast<int>(png_get_image_height(png, info));
    png_byte color_type = png_get_color_type(png, info);
    png_byte bit_depth  = png_get_bit_depth(png, info);

    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_PALETTE)
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);

    png_read_update_info(png, info);

    out.width = w;
    out.height = h;
    out.pixels.resize(static_cast<size_t>(w) * h * 4);
    std::vector<png_bytep> rows(h);
    for (int y = 0; y < h; ++y) rows[y] = out.pixels.data() + static_cast<size_t>(y) * w * 4;
    png_read_image(png, rows.data());

    png_destroy_read_struct(&png, &info, nullptr);
    std::fclose(fp);
    return true;
}

bool save_png_rgba(const fs::path& path, int w, int h, const uint8_t* rgba, int pitch) {
    FILE* fp = open_file_path(path, "wb");
    if (!fp) return false;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;
    if (!png || !info) {
        if (png) png_destroy_write_struct(&png, info ? &info : nullptr);
        std::fclose(fp);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        std::fclose(fp);
        return false;
    }
    png_init_io(png, fp);
    png_set_IHDR(png, info, w, h, 8, PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    std::vector<png_bytep> rows(h);
    for (int y = 0; y < h; ++y) rows[y] = const_cast<png_bytep>(rgba + static_cast<size_t>(y) * pitch);
    png_write_image(png, rows.data());
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    std::fclose(fp);
    return true;
}

SDL_Texture* create_tex_from_rgba(SDL_Renderer* ren, const RgbaImage& img) {
    if (img.width <= 0 || img.height <= 0 || img.pixels.empty()) return nullptr;
    SDL_Texture* tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, img.width, img.height);
    if (!tex) return nullptr;
    SDL_UpdateTexture(tex, nullptr, img.pixels.data(), img.width * 4);
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR);
    return tex;
}

// ============================================================================
// The title's logo drawing itself, once per start
// ============================================================================

// logo-intro.png, top to bottom: the letters, the sprig, when the sprig reaches each pixel (0-250 over INTRO_MAP_S)
// and the butterfly's wings and body (200 px squares). It ends on the same picture as logo.png.
constexpr float INTRO_MAP_S = 5.0f;
constexpr float INTRO_END_S = 5.5f;
constexpr float INTRO_SPEED = 1.35f;

struct LogoIntro {
    RgbaImage parts;
    SDL_Texture* atlas = nullptr;
    SDL_Texture* sprig = nullptr;
    int w = 0, h = 0;
};

// The butterfly's flight in logo.png pixels: just ahead of the growing stem, then up above the last letter.
// tools/logo/logo.py writes logo-intro.png and prints this table.
struct FlightKey { float t, x, y, deg, scale; };
constexpr FlightKey FLIGHT[] = {
    {0.40f, 59, 344, 58, 0.68f}, {0.56f, 63, 353, 62, 0.68f}, {0.71f, 80, 363, 65, 0.68f}, {0.87f, 110, 370, 65, 0.68f},
    {1.02f, 146, 372, 63, 0.68f}, {1.18f, 197, 375, 59, 0.68f}, {1.33f, 267, 378, 55, 0.68f}, {1.49f, 340, 380, 52, 0.68f},
    {1.64f, 418, 381, 51, 0.68f}, {1.80f, 509, 373, 53, 0.68f}, {1.95f, 602, 361, 57, 0.68f}, {2.11f, 687, 353, 61, 0.68f},
    {2.26f, 781, 358, 64, 0.68f}, {2.42f, 891, 371, 65, 0.68f}, {2.57f, 987, 386, 64, 0.68f}, {2.73f, 1093, 393, 60, 0.68f},
    {2.89f, 1187, 387, 56, 0.68f}, {3.04f, 1269, 373, 53, 0.68f}, {3.20f, 1360, 358, 51, 0.68f}, {3.35f, 1435, 338, 52, 0.68f},
    {3.51f, 1486, 302, 55, 0.68f}, {3.66f, 1514, 253, 59, 0.69f}, {3.82f, 1507, 200, 59, 0.72f}, {3.97f, 1483, 162, 53, 0.77f},
    {4.13f, 1471, 151, 43, 0.83f}, {4.28f, 1476, 138, 32, 0.89f}, {4.44f, 1480, 121, 22, 0.95f}, {4.59f, 1482, 107, 16, 0.99f},
    {4.75f, 1484, 101, 14, 1.00f}
};

bool load_logo_intro(SDL_Renderer* ren, const fs::path& path, const RgbaImage& logo, LogoIntro& in) {
    if (!load_png_rgba(path, in.parts) || in.parts.width != logo.width || in.parts.height != logo.height * 3 + 200)
        return false;
    in.w = logo.width;
    in.h = logo.height;
    in.atlas = create_tex_from_rgba(ren, in.parts);
    in.sprig = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, in.w, in.h);
    if (!in.atlas || !in.sprig) return false;
    SDL_SetTextureBlendMode(in.sprig, SDL_BLENDMODE_BLEND);
    SDL_SetTextureScaleMode(in.sprig, SDL_SCALEMODE_LINEAR);
    return true;
}

void draw_logo_intro(SDL_Renderer* ren, LogoIntro& in, const SDL_FRect& dst, float t) {
    const SDL_FRect letters{ 0, 0, static_cast<float>(in.w), static_cast<float>(in.h) };
    SDL_RenderTexture(ren, in.atlas, &letters, &dst);

    void* locked = nullptr;
    int pitch = 0;
    if (SDL_LockTexture(in.sprig, nullptr, &locked, &pitch)) {
        const size_t part = static_cast<size_t>(in.w) * in.h * 4;
        for (int y = 0; y < in.h; ++y) {
            const uint8_t* src = in.parts.pixels.data() + part + static_cast<size_t>(y) * in.w * 4;
            uint8_t* out = static_cast<uint8_t*>(locked) + static_cast<size_t>(y) * pitch;
            std::memcpy(out, src, static_cast<size_t>(in.w) * 4);
            for (int x = 0; x < in.w; ++x) {
                if (!src[x * 4 + 3]) continue;
                const float when = src[part + x * 4] * (INTRO_MAP_S / 250.0f);
                out[x * 4 + 3] = static_cast<uint8_t>(src[x * 4 + 3] * std::clamp((t - when) / 0.04f, 0.0f, 1.0f));
            }
        }
        SDL_UnlockTexture(in.sprig);
        SDL_RenderTexture(ren, in.sprig, nullptr, &dst);
    }

    if (t < FLIGHT[0].t) return;
    size_t i = 1;
    while (i + 1 < std::size(FLIGHT) && FLIGHT[i].t < t) ++i;
    const FlightKey &a = FLIGHT[i - 1], &b = FLIGHT[i];
    const float k = std::clamp((t - a.t) / (b.t - a.t), 0.0f, 1.0f);
    // quick wingbeats in the air, one slow one after landing
    const bool landed = t >= FLIGHT[std::size(FLIGHT) - 1].t;
    const float beat = landed ? std::clamp((t - 4.9f) / 0.5f, 0.0f, 1.0f) : t / 0.2f;
    const float shut = 0.5f - 0.5f * std::cos(beat * 6.2831853f);
    const float px = dst.w / static_cast<float>(in.w);
    const float size = 200.0f * px * (a.scale + (b.scale - a.scale) * k);
    const float cx = dst.x + (a.x + (b.x - a.x) * k) * px, cy = dst.y + (a.y + (b.y - a.y) * k) * px;
    const double deg = a.deg + (b.deg - a.deg) * k;
    for (int part = 0; part < 2; ++part) { // wings, then body
        const float w = part ? size : size * (1.0f - 0.55f * shut);
        const SDL_FRect from{ part * 200.0f, in.h * 3.0f, 200, 200 }, to{ cx - w * 0.5f, cy - size * 0.5f, w, size };
        SDL_SetTextureAlphaModFloat(in.atlas, std::clamp((t - FLIGHT[0].t) / 0.25f, 0.0f, 1.0f));
        SDL_RenderTextureRotated(ren, in.atlas, &from, &to, deg, nullptr, SDL_FLIP_NONE);
    }
    SDL_SetTextureAlphaModFloat(in.atlas, 1.0f);
}

// ============================================================================
// FreeType Font Atlas (SDL3 Texture-backed, supports gradient text!)
// ============================================================================

struct Glyph {
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
    float w = 0, h = 0, bx = 0, by = 0, adv = 0;
    bool valid = false;
};

struct FontAtlas {
    SDL_Texture* tex = nullptr;
    int atlas_w = 1024;
    int atlas_h = 512;
    int px_size = 48;
    float ascent = 36.0f;
    Glyph glyphs[128]{};

    bool build(SDL_Renderer* ren, FT_Library ft, const std::vector<std::string>& paths, int size_px) {
        px_size = size_px;
        FT_Face face = nullptr;
        for (const std::string& p : paths) {
            if (FT_New_Face(ft, p.c_str(), 0, &face) == 0) break;
        }
        if (!face) return false;

        FT_Set_Pixel_Sizes(face, 0, size_px);
        ascent = static_cast<float>(face->size->metrics.ascender >> 6);

        std::vector<uint8_t> rgba(static_cast<size_t>(atlas_w) * atlas_h * 4, 0);
        int pen_x = 4, pen_y = 4, row_h = 0;

        for (int ch = 32; ch < 127; ++ch) {
            if (FT_Load_Char(face, static_cast<FT_ULong>(ch), FT_LOAD_RENDER) != 0) continue;
            FT_GlyphSlot g = face->glyph;
            int bw = static_cast<int>(g->bitmap.width);
            int bh = static_cast<int>(g->bitmap.rows);
            if (pen_x + bw + 4 >= atlas_w) { pen_x = 4; pen_y += row_h + 4; row_h = 0; }
            if (pen_y + bh + 4 >= atlas_h) break;

            for (int y = 0; y < bh; ++y) {
                const uint8_t* src = g->bitmap.buffer + y * g->bitmap.pitch;
                uint8_t* dst = rgba.data() + ((pen_y + y) * atlas_w + pen_x) * 4;
                for (int x = 0; x < bw; ++x) {
                    dst[x * 4 + 0] = 255;
                    dst[x * 4 + 1] = 255;
                    dst[x * 4 + 2] = 255;
                    dst[x * 4 + 3] = src[x];
                }
            }

            Glyph& m = glyphs[ch];
            m.u0 = static_cast<float>(pen_x) / static_cast<float>(atlas_w);
            m.v0 = static_cast<float>(pen_y) / static_cast<float>(atlas_h);
            m.u1 = static_cast<float>(pen_x + bw) / static_cast<float>(atlas_w);
            m.v1 = static_cast<float>(pen_y + bh) / static_cast<float>(atlas_h);
            m.w  = static_cast<float>(bw);
            m.h  = static_cast<float>(bh);
            m.bx = static_cast<float>(g->bitmap_left);
            m.by = static_cast<float>(g->bitmap_top);
            m.adv = static_cast<float>(g->advance.x >> 6);
            m.valid = true;

            pen_x += bw + 4;
            if (bh > row_h) row_h = bh;
        }
        FT_Done_Face(face);

        tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, atlas_w, atlas_h);
        if (!tex) return false;
        SDL_UpdateTexture(tex, nullptr, rgba.data(), atlas_w * 4);
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR);
        return true;
    }

    float measure(const std::string& s, float size, float tracking = 0.0f) const {
        float sc = size / static_cast<float>(px_size);
        float w = 0.0f;
        for (size_t i = 0; i < s.size(); ++i) {
            uint8_t c = static_cast<unsigned char>(s[i]) < 128 ? static_cast<uint8_t>(s[i]) : '?';
            if (glyphs[c].valid) {
                w += glyphs[c].adv * sc;
                if (i + 1 < s.size()) w += tracking;
            }
        }
        return w;
    }

    void draw_raw(SDL_Renderer* ren, const std::string& s, float x, float y, float size,
                  SDL_FColor top_col, SDL_FColor bot_col, float tracking = 0.0f) const {
        if (!tex || s.empty()) return;
        float sc = size / static_cast<float>(px_size);
        float pen_x = x;
        float base_y = y + ascent * sc;
        std::vector<SDL_Vertex> verts;
        std::vector<int> indices;
        verts.reserve(s.size() * 4);
        indices.reserve(s.size() * 6);

        for (size_t i = 0; i < s.size(); ++i) {
            uint8_t c = static_cast<unsigned char>(s[i]) < 128 ? static_cast<uint8_t>(s[i]) : '?';
            const Glyph& g = glyphs[c];
            if (!g.valid) continue;
            if (g.w > 0 && g.h > 0) {
                float gx0 = pen_x + g.bx * sc;
                float gy0 = base_y - g.by * sc;
                float gx1 = gx0 + g.w * sc;
                float gy1 = gy0 + g.h * sc;
                int base = static_cast<int>(verts.size());
                verts.push_back({ { gx0, gy0 }, top_col, { g.u0, g.v0 } });
                verts.push_back({ { gx1, gy0 }, top_col, { g.u1, g.v0 } });
                verts.push_back({ { gx1, gy1 }, bot_col, { g.u1, g.v1 } });
                verts.push_back({ { gx0, gy1 }, bot_col, { g.u0, g.v1 } });
                indices.push_back(base + 0); indices.push_back(base + 1); indices.push_back(base + 2);
                indices.push_back(base + 0); indices.push_back(base + 2); indices.push_back(base + 3);
            }
            pen_x += g.adv * sc + tracking;
        }
        if (!verts.empty()) {
            SDL_RenderGeometry(ren, tex, verts.data(), static_cast<int>(verts.size()),
                               indices.data(), static_cast<int>(indices.size()));
        }
    }

    void draw(SDL_Renderer* ren, const std::string& s, float x, float y, float size,
              SDL_FColor col, float tracking = 0.0f, bool shadow = true) const {
        if (shadow) {
            SDL_FColor sh{ 0.0f, 0.0f, 0.0f, col.a * 0.85f };
            draw_raw(ren, s, x + 1.5f, y + 1.8f, size, sh, sh, tracking);
        }
        draw_raw(ren, s, x, y, size, col, col, tracking);
    }

    void draw_grad(SDL_Renderer* ren, const std::string& s, float x, float y, float size,
                   SDL_FColor top_col, SDL_FColor bot_col, float tracking = 0.0f) const {
        SDL_FColor sh{ 0.0f, 0.0f, 0.0f, 0.85f };
        draw_raw(ren, s, x + 2.0f, y + 2.5f, size, sh, sh, tracking);
        draw_raw(ren, s, x, y, size, top_col, bot_col, tracking);
    }
};

// ============================================================================
// 2D Drawing Primitives (Smoke Fog, Gradients, Pennant Cursor, Progress Arc)
// ============================================================================

inline SDL_FColor rgba_f(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    return { r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f };
}

void draw_rect_vgrad(SDL_Renderer* ren, float x, float y, float w, float h, SDL_FColor top, SDL_FColor bot) {
    SDL_Vertex v[4] = {
        { { x,     y     }, top, { 0, 0 } },
        { { x + w, y     }, top, { 0, 0 } },
        { { x + w, y + h }, bot, { 0, 0 } },
        { { x,     y + h }, bot, { 0, 0 } },
    };
    int idx[6] = { 0, 1, 2, 0, 2, 3 };
    SDL_RenderGeometry(ren, nullptr, v, 4, idx, 6);
}

void draw_rect_solid(SDL_Renderer* ren, float x, float y, float w, float h, SDL_FColor c) {
    draw_rect_vgrad(ren, x, y, w, h, c, c);
}

void draw_border(SDL_Renderer* ren, float x, float y, float w, float h, float t, SDL_FColor c) {
    draw_rect_solid(ren, x, y, w, t, c);
    draw_rect_solid(ren, x, y + h - t, w, t, c);
    draw_rect_solid(ren, x, y + t, t, h - 2 * t, c);
    draw_rect_solid(ren, x + w - t, y + t, t, h - 2 * t, c);
}

void draw_diamond(SDL_Renderer* ren, float cx, float cy, float r, SDL_FColor c) {
    SDL_Vertex v[4] = {
        { { cx,     cy - r }, c, { 0, 0 } },
        { { cx + r, cy     }, c, { 0, 0 } },
        { { cx,     cy + r }, c, { 0, 0 } },
        { { cx - r, cy     }, c, { 0, 0 } },
    };
    int idx[6] = { 0, 1, 2, 0, 2, 3 };
    SDL_RenderGeometry(ren, nullptr, v, 4, idx, 6);
}

void draw_circle_filled(SDL_Renderer* ren, float cx, float cy, float r, SDL_FColor center_c, SDL_FColor edge_c, int segs = 48) {
    std::vector<SDL_Vertex> v(segs + 2);
    std::vector<int> idx;
    idx.reserve(segs * 3);
    v[0] = { { cx, cy }, center_c, { 0, 0 } };
    for (int i = 0; i <= segs; ++i) {
        float a = static_cast<float>(i) * (2.0f * 3.14159265f / static_cast<float>(segs));
        v[i + 1] = { { cx + std::cos(a) * r, cy + std::sin(a) * r }, edge_c, { 0, 0 } };
        if (i < segs) {
            idx.push_back(0);
            idx.push_back(i + 1);
            idx.push_back(i + 2);
        }
    }
    SDL_RenderGeometry(ren, nullptr, v.data(), static_cast<int>(v.size()), idx.data(), static_cast<int>(idx.size()));
}

void draw_arc_ring(SDL_Renderer* ren, float cx, float cy, float r_inner, float r_outer,
                   float frac, SDL_FColor c_start, SDL_FColor c_end, int total_segs = 96) {
    int segs = std::clamp(static_cast<int>(std::round(frac * total_segs)), 0, total_segs);
    if (segs <= 0) return;
    std::vector<SDL_Vertex> v;
    std::vector<int> idx;
    v.reserve((segs + 1) * 2);
    idx.reserve(segs * 6);
    for (int i = 0; i <= segs; ++i) {
        float t = static_cast<float>(i) / static_cast<float>(total_segs);
        float a = -3.14159265f * 0.5f + t * 2.0f * 3.14159265f;
        float ct = std::cos(a), st = std::sin(a);
        SDL_FColor c{
            c_start.r + (c_end.r - c_start.r) * t,
            c_start.g + (c_end.g - c_start.g) * t,
            c_start.b + (c_end.b - c_start.b) * t,
            c_start.a + (c_end.a - c_start.a) * t,
        };
        v.push_back({ { cx + ct * r_inner, cy + st * r_inner }, c, { 0, 0 } });
        v.push_back({ { cx + ct * r_outer, cy + st * r_outer }, c, { 0, 0 } });
        if (i < segs) {
            int b = i * 2;
            idx.push_back(b + 0); idx.push_back(b + 1); idx.push_back(b + 3);
            idx.push_back(b + 0); idx.push_back(b + 3); idx.push_back(b + 2);
        }
    }
    SDL_RenderGeometry(ren, nullptr, v.data(), static_cast<int>(v.size()), idx.data(), static_cast<int>(idx.size()));
}

// Crimson pennant cursor from launcher-mockups.html (#cur)
void draw_pennant_cursor(SDL_Renderer* ren, float x, float y, float scale = 1.0f) {
    auto pt = [&](float px, float py) -> SDL_FPoint {
        return { x + px * scale, y + py * scale };
    };
    // Drop shadow
    SDL_FColor sh = rgba_f(0, 0, 0, 140);
    SDL_Vertex sv[4] = {
        { pt(5, 7), sh, {0,0} }, { pt(45, 25), sh, {0,0} },
        { pt(28, 29), sh, {0,0} }, { pt(22, 46), sh, {0,0} },
    };
    int idx[6] = { 0, 1, 2, 0, 2, 3 };
    SDL_RenderGeometry(ren, nullptr, sv, 4, idx, 6);

    // Parchment rim
    SDL_FColor rim = rgba_f(243, 227, 192, 255);
    SDL_Vertex rv[4] = {
        { pt(3, 4), rim, {0,0} }, { pt(43, 22), rim, {0,0} },
        { pt(26, 26), rim, {0,0} }, { pt(20, 43), rim, {0,0} },
    };
    SDL_RenderGeometry(ren, nullptr, rv, 4, idx, 6);

    // Crimson body
    SDL_FColor c1 = rgba_f(226, 48, 76, 255);
    SDL_FColor c2 = rgba_f(106, 10, 24, 255);
    SDL_Vertex bv[4] = {
        { pt(8, 9), c1, {0,0} }, { pt(36, 22), c1, {0,0} },
        { pt(23, 24.5f), c2, {0,0} }, { pt(19, 37), c2, {0,0} },
    };
    SDL_RenderGeometry(ren, nullptr, bv, 4, idx, 6);

    // Specular facet
    SDL_FColor hi = rgba_f(255, 107, 128, 130);
    SDL_Vertex hv[3] = {
        { pt(8, 9), hi, {0,0} }, { pt(36, 22), hi, {0,0} }, { pt(22, 17), hi, {0,0} }
    };
    int idx3[3] = { 0, 1, 2 };
    SDL_RenderGeometry(ren, nullptr, hv, 3, idx3, 3);
}

// ============================================================================
// Atmospheric Smoke-Crimson Background + Rising Embers
// ============================================================================

struct Ember {
    float x, y, speed, drift, phase, size;
};

std::vector<Ember> make_embers() {
    std::vector<Ember> out;
    uint32_t s = 11;
    auto rnd = [&]() { s = (s * 16807u) % 2147483647u; return static_cast<float>(s) / 2147483647.0f; };
    for (int i = 0; i < 36; ++i) {
        out.push_back({
            rnd() * WIN_W,
            340.0f + rnd() * 480.0f,
            26.0f + rnd() * 34.0f,
            4.0f + rnd() * 9.0f,
            rnd() * 14.0f,
            1.6f + rnd() * 2.2f,
        });
    }
    return out;
}

void draw_smoke_and_embers(SDL_Renderer* ren, const std::vector<Ember>& embers, float t_sec) {
    // Base linear smoke-crimson gradient (#3b1119 -> #1a0709 -> #0b0304)
    draw_rect_vgrad(ren, 0, 0, WIN_W, WIN_H * 0.56f, rgba_f(59, 17, 25, 255), rgba_f(26, 7, 9, 255));
    draw_rect_vgrad(ren, 0, WIN_H * 0.56f, WIN_W, WIN_H * 0.44f, rgba_f(26, 7, 9, 255), rgba_f(11, 3, 4, 255));

    // Radial crimson smoke blooms matching launcher-mockups.html .fog
    draw_circle_filled(ren, WIN_W * 0.30f, WIN_H * 0.18f, 480.0f, rgba_f(105, 28, 46, 115), rgba_f(91, 26, 42, 0), 48);
    draw_circle_filled(ren, WIN_W * 0.78f, WIN_H * 0.30f, 440.0f, rgba_f(88, 22, 36, 95),  rgba_f(74, 18, 32, 0), 48);
    draw_circle_filled(ren, WIN_W * 0.50f, WIN_H * 1.08f, 520.0f, rgba_f(0, 0, 0, 175),     rgba_f(0, 0, 0, 0),    48);

    // Rising embers
    for (const auto& e : embers) {
        float life = std::fmod(t_sec + e.phase, 11.0f) / 11.0f; // 0..1
        float ex = e.x + life * e.drift * 5.0f;
        float ey = e.y - life * e.speed * 11.0f;
        float alpha = (life < 0.15f) ? (life / 0.15f) : (1.0f - (life - 0.15f) / 0.85f);
        uint8_t a8 = static_cast<uint8_t>(std::clamp(alpha, 0.0f, 1.0f) * 230.0f);
        if (a8 < 5 || ey < -10) continue;
        draw_circle_filled(ren, ex, ey, e.size * 3.0f, rgba_f(255, 106, 42, a8 / 3), rgba_f(255, 106, 42, 0), 12);
        draw_circle_filled(ren, ex, ey, e.size,        rgba_f(255, 175, 92, a8),     rgba_f(255, 120, 48, a8 / 2), 10);
    }
}

// ============================================================================
// Steam Detection, PE32 Validation & Persistence
// ============================================================================

struct ValidationResult {
    bool exe_ok = false;
    std::string exe_msg = "Bayonetta.exe not found";
    bool data_ok = false;
    std::string data_msg = "data/ archives not found";
    bool space_ok = false;
    std::string space_msg = "Checking free disk space...";
    bool tools_ok = false;
    std::string tools_msg = "Checking build toolchain...";
    bool steam_ok = false;
    std::string steam_msg = "Steam client not detected (offline fallback ready)";
    bool can_build() const { return exe_ok && data_ok && tools_ok; }
};

#ifdef _WIN32
std::string win_reg_string(HKEY root, const char* subkey, const char* value_name) {
    char buf[1024]{};
    DWORD sz = sizeof(buf);
    DWORD type = 0;
    if (RegGetValueA(root, subkey, value_name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                     &type, buf, &sz) == ERROR_SUCCESS && sz > 1) {
        return std::string(buf);
    }
    return {};
}
#endif

fs::path get_launcher_config_path() {
    fs::path dir;
#ifdef _WIN32
    if (const char* appdata = std::getenv("APPDATA"); appdata && appdata[0]) {
        dir = fs::path(appdata) / "scarborough";
    } else if (const char* up = std::getenv("USERPROFILE"); up && up[0]) {
        dir = fs::path(up) / "AppData" / "Roaming" / "scarborough";
    } else {
        dir = fs::current_path() / "scarborough_config";
    }
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && xdg[0]) {
        dir = fs::path(xdg) / "scarborough";
    } else {
        const char* home = std::getenv("HOME");
        dir = fs::path(home ? home : "/tmp") / ".config" / "scarborough";
    }
#endif
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir / "launcher.ini";
}

std::string load_config(const std::string& key) {
    std::ifstream f(get_launcher_config_path());
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.rfind(key + "=", 0) == 0) return line.substr(key.size() + 1);
    }
    return {};
}

void save_config(const std::string& key, const std::string& value) {
    std::string kept, line; // the other keys
    {
        std::ifstream f(get_launcher_config_path());
        while (std::getline(f, line)) {
            if (line.rfind(key + "=", 0) != 0) kept += line + "\n";
        }
    }
    std::ofstream f(get_launcher_config_path());
    if (f) f << kept << key << "=" << value << "\n";
}

std::string detect_steam_bayonetta_dir() {
    std::error_code ec;
    std::string saved = load_config("game_dir");
    if (!saved.empty() && fs::exists(fs::path(saved) / "Bayonetta.exe", ec)) return saved;

    std::vector<fs::path> steam_roots;
    std::vector<fs::path> candidates;

#ifdef _WIN32
    auto add_steam_root = [&](const std::string& p) {
        if (!p.empty()) {
            fs::path root(p);
            steam_roots.push_back(root);
            candidates.push_back(root / "steamapps" / "common" / "Bayonetta");
        }
    };
    add_steam_root(win_reg_string(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath"));
    add_steam_root(win_reg_string(HKEY_LOCAL_MACHINE, "SOFTWARE\\WOW6432Node\\Valve\\Steam", "InstallPath"));
    add_steam_root(win_reg_string(HKEY_LOCAL_MACHINE, "SOFTWARE\\Valve\\Steam", "InstallPath"));
    add_steam_root("C:\\Program Files (x86)\\Steam");
    add_steam_root("C:\\Program Files\\Steam");
#else
    const char* home = std::getenv("HOME");
    std::string h = home ? home : "";
    steam_roots = {
        fs::path(h) / ".local/share/Steam",
        fs::path(h) / ".steam/steam",
        fs::path(h) / ".var/app/com.valvesoftware.Steam/.local/share/Steam",
    };
    for (const auto& sr : steam_roots) {
        candidates.push_back(sr / "steamapps/common/Bayonetta");
    }
#endif

    // Also parse Steam libraryfolders.vdf for secondary Steam library drives
    for (const fs::path& sr : steam_roots) {
        std::ifstream f(sr / "steamapps" / "libraryfolders.vdf");
        std::string line;
        while (std::getline(f, line)) {
            auto p = line.find("\"path\"");
            if (p == std::string::npos) continue;
            auto q1 = line.find('"', p + 6);
            auto q2 = (q1 != std::string::npos) ? line.find('"', q1 + 1) : std::string::npos;
            if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1) {
                std::string raw = line.substr(q1 + 1, q2 - q1 - 1);
                std::string unescaped;
                unescaped.reserve(raw.size());
                for (size_t i = 0; i < raw.size(); ++i) {
                    if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '\\') {
                        unescaped.push_back('\\');
                        ++i;
                    } else {
                        unescaped.push_back(raw[i]);
                    }
                }
                candidates.push_back(fs::path(unescaped) / "steamapps" / "common" / "Bayonetta");
            }
        }
    }

    for (const auto& c : candidates) {
        if (fs::exists(c / "Bayonetta.exe", ec)) return c.string();
    }
    return candidates.empty() ? "" : candidates[0].string();
}

bool cmd_exists(const char* name) {
#ifdef _WIN32
    // not std::system: the launcher has no console, so each call would flash one up
    return SearchPathA(nullptr, name, ".exe", 0, nullptr, nullptr) != 0;
#else
    std::string cmd = std::string("command -v ") + name + " >/dev/null 2>&1";
    return std::system(cmd.c_str()) == 0;
#endif
}

// A release folder ships the lifter and a clang (deps/llvm), so the player installs no build tools: its prebuilt
// build/scarborough loads the build/game.so (Windows: game.dll) that `scarborough-recomp compile` makes from the lifted
// code.
#ifdef _WIN32
const char* const kRecompName = "scarborough-recomp.exe";
const char* const kBundledClang = "clang.exe";
const char* const kGameLib = "game.dll";
#else
const char* const kRecompName = "scarborough-recomp";
const char* const kBundledClang = "clang++";
const char* const kGameLib = "game.so";
#endif

bool has_bundled_tools(const fs::path& root) {
    std::error_code ec;
    return fs::exists(root / "build" / kRecompName, ec) && fs::exists(root / "deps" / "llvm" / "bin" / kBundledClang, ec);
}

// The Scarborough version that built a release folder's game library (build/game.version), empty if none recorded:
// a folder built before v0.7.0, or a newer release extracted over an older one.
const char* const kGameVersionFile = "game.version";

std::string built_game_version(const fs::path& root) {
    std::ifstream f(root / "build" / kGameVersionFile);
    std::string v;
    std::getline(f, v);
    while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
    return v;
}

// A game library another version built is out of date: it was lifted by that version's lifter and compiled against
// that version's runtime, so it has to be built again before it can be played.
bool game_lib_outdated(const fs::path& root) {
    std::error_code ec;
    return has_bundled_tools(root) && fs::exists(root / "build" / kGameLib, ec) &&
           built_game_version(root) != SCARBOROUGH_VERSION;
}

bool game_is_playable(const fs::path& root, const fs::path& game_bin) {
    std::error_code ec;
    return fs::exists(game_bin, ec) && !game_lib_outdated(root);
}

fs::path find_game_binary(const fs::path& root) {
    std::error_code ec;
    // the prebuilt runtime alone is not a built game: report the missing game library
    if (has_bundled_tools(root) && !fs::exists(root / "build" / kGameLib, ec)) return root / "build" / kGameLib;
#ifdef _WIN32
    std::vector<fs::path> locs = {
        root / "build" / "Release" / "scarborough.exe",
        root / "build" / "scarborough.exe",
        root / "build" / "RelWithDebInfo" / "scarborough.exe",
        root / "scarborough.exe",
    };
#else
    std::vector<fs::path> locs = {
        root / "build" / "scarborough",
        root / "scarborough",
    };
#endif
    for (const auto& p : locs) {
        if (fs::exists(p, ec)) return p;
    }
    return locs[0];
}

// vcpkg's CMake toolchain file, which the Windows build takes SDL3, FreeType and libpng from; empty if vcpkg is not found.
[[maybe_unused]] fs::path find_vcpkg_toolchain(const fs::path& root) {
    std::error_code ec;
    std::vector<fs::path> dirs;
    if (const char* vr = std::getenv("VCPKG_ROOT"); vr && vr[0]) dirs.push_back(vr);
    dirs.push_back("C:\\vcpkg");
    dirs.push_back(root / "vcpkg");
    for (const auto& d : dirs) {
        fs::path tc = d / "scripts" / "buildsystems" / "vcpkg.cmake";
        if (fs::exists(tc, ec)) return tc;
    }
    return {};
}

ValidationResult validate_setup(const std::string& game_dir, const fs::path& project_root) {
    ValidationResult r{};
    std::error_code ec;

    // 1. Bayonetta.exe PE32 verification
    fs::path exe = fs::path(game_dir) / "Bayonetta.exe";
    if (fs::exists(exe, ec)) {
        std::ifstream f(exe, std::ios::binary);
        uint8_t hdr[0x200]{};
        f.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
        if (f.gcount() >= 0x100 && hdr[0] == 'M' && hdr[1] == 'Z') {
            uint32_t pe_off = *reinterpret_cast<uint32_t*>(hdr + 0x3c);
            if (pe_off + 0x30 < static_cast<uint32_t>(f.gcount()) &&
                std::memcmp(hdr + pe_off, "PE\0\0", 4) == 0) {
                uint16_t machine = *reinterpret_cast<uint16_t*>(hdr + pe_off + 4);
                uint32_t ep_rva  = *reinterpret_cast<uint32_t*>(hdr + pe_off + 24 + 16);
                if (machine == 0x014c) {
                    r.exe_ok = true;
                    char buf[128];
                    std::snprintf(buf, sizeof(buf), "Bayonetta.exe verified (x86-32 PE, Steam release, EP 0x%08x)", 0x00400000u + ep_rva);
                    r.exe_msg = buf;
                } else {
                    r.exe_msg = "Bayonetta.exe found, but unexpected architecture";
                }
            }
        }
        if (!r.exe_ok && r.exe_msg == "Bayonetta.exe not found") {
            r.exe_msg = "Bayonetta.exe found, but PE header could not be validated";
        }
    }

    // 2. Data CPK archives check
    fs::path data_dir = fs::path(game_dir) / "data";
    int cpk_count = 0;
    if (fs::is_directory(data_dir, ec)) {
        for (const auto& ent : fs::directory_iterator(data_dir, ec)) {
            if (ent.path().extension() == ".cpk") ++cpk_count;
        }
    }
    if (cpk_count >= 4) {
        r.data_ok = true;
        r.data_msg = "All " + std::to_string(cpk_count) + " game data archives (.cpk) found";
    } else if (cpk_count > 0) {
        r.data_msg = "Only " + std::to_string(cpk_count) + " .cpk archive(s) found in data/";
    } else {
        r.data_msg = "Missing data/*.cpk archives in selected folder";
    }

    // 3. Free disk space check on project root
    auto sp = fs::space(project_root, ec);
    if (!ec) {
        double gb = static_cast<double>(sp.available) / (1024.0 * 1024.0 * 1024.0);
        r.space_ok = (gb >= 4.0);
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%.1f GB free for build output (needs ~3 GB)", gb);
        r.space_msg = buf;
    } else {
        r.space_ok = true;
        r.space_msg = "Disk space check skipped";
    }

    // 4. Toolchain + Steamworks check
    bool has_cargo = cmd_exists("cargo");
    bool has_cmake = cmd_exists("cmake");
#ifdef _WIN32
    bool has_vs = fs::exists("C:\\Program Files (x86)\\Microsoft Visual Studio\\Installer\\vswhere.exe", ec) ||
                  fs::exists("C:\\Program Files\\Microsoft Visual Studio\\2022", ec) ||
                  fs::exists("C:\\Program Files\\Microsoft Visual Studio\\18", ec) ||
                  fs::exists("C:\\Program Files (x86)\\Microsoft Visual Studio\\2022", ec);
    bool has_cxx = has_vs || cmd_exists("cl") || cmd_exists("clang-cl") || cmd_exists("clang++") || cmd_exists("g++");
    // the build's CMake configure fails without these two (issue 13)
    bool has_vcpkg = !find_vcpkg_toolchain(project_root).empty();
    const char* vk_sdk = std::getenv("VULKAN_SDK");
    bool has_vulkan = vk_sdk && vk_sdk[0] && fs::exists(vk_sdk, ec);
    const bool bundled = has_bundled_tools(project_root);
    r.tools_ok = bundled || (has_cargo && has_cmake && has_cxx && has_vcpkg && has_vulkan);
    if (bundled) {
        r.tools_msg = "Bundled build tools ready (lifter, clang)";
    } else if (r.tools_ok) {
        r.tools_msg = "Build toolchain ready (cargo, cmake, MSVC / C++20, vcpkg, Vulkan SDK)";
    } else if (has_cargo && has_cmake && has_cxx && !has_vcpkg) {
        r.tools_msg = "vcpkg not found (put it in C:\\vcpkg or set VCPKG_ROOT)";
    } else if (has_cargo && has_cmake && has_cxx) {
        r.tools_msg = "Vulkan SDK not found (install the LunarG Vulkan SDK, then restart)";
    } else {
        r.tools_msg = "Missing build tools (need cargo, cmake, Visual Studio C++ or Clang)";
    }

    bool steam_found = false;
    std::string active_dll = win_reg_string(HKEY_CURRENT_USER, "Software\\Valve\\Steam\\ActiveProcess", "SteamClientDll64");
    if (!active_dll.empty() && fs::exists(active_dll, ec)) steam_found = true;
    std::string steam_path = win_reg_string(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath");
    if (!steam_found && !steam_path.empty() && fs::exists(fs::path(steam_path) / "steamclient64.dll", ec)) steam_found = true;
    if (!steam_found && fs::exists("C:\\Program Files (x86)\\Steam\\steamclient64.dll", ec)) steam_found = true;
    if (steam_found) {
        r.steam_ok = true;
        r.steam_msg = "Native 64-bit Steamworks client detected (achievements & cloud ready)";
    } else {
        r.steam_ok = false;
        r.steam_msg = "steamclient64.dll not found (offline save fallback ready)";
    }
#else
    bool has_cxx = cmd_exists("clang++") || cmd_exists("g++");
    r.tools_ok = has_bundled_tools(project_root) || (has_cargo && has_cmake && has_cxx);
    if (has_bundled_tools(project_root)) {
        r.tools_msg = "Bundled build tools ready (lifter, clang)";
    } else if (r.tools_ok) {
        r.tools_msg = "Build toolchain ready (cargo, cmake, C++20 compiler)";
    } else {
        r.tools_msg = "Missing build tools (need cargo, cmake, clang++ or g++)";
    }

    const char* home = std::getenv("HOME");
    std::string h = home ? home : "";
    if (fs::exists(fs::path(h) / ".steam/sdk64/steamclient.so", ec) ||
        fs::exists(fs::path(h) / ".local/share/Steam/linux64/steamclient.so", ec)) {
        r.steam_ok = true;
        r.steam_msg = "Native 64-bit Steamworks client detected (achievements & cloud ready)";
    } else {
        r.steam_ok = false;
        r.steam_msg = "Steamworks SDK library not found (offline save fallback ready)";
    }
#endif

    return r;
}

fs::path find_project_root(const char* argv0) {
    std::error_code ec;
    fs::path p;
#ifdef _WIN32
    char mod_path[MAX_PATH]{};
    if (GetModuleFileNameA(nullptr, mod_path, MAX_PATH) > 0) {
        p = fs::path(mod_path).parent_path();
    } else {
        p = fs::weakly_canonical(fs::path(argv0 ? argv0 : "."), ec).parent_path();
    }
#else
    p = fs::weakly_canonical(fs::path(argv0 ? argv0 : "."), ec).parent_path();
#endif
    for (int i = 0; i < 6; ++i) {
        if ((fs::exists(p / "CMakeLists.txt", ec) && fs::exists(p / "tools/recomp/Cargo.toml", ec)) || has_bundled_tools(p)) {
            return p;
        }
        fs::path next = p.parent_path();
        if (next == p) break;
        p = next;
    }
    if (fs::exists(fs::current_path() / "CMakeLists.txt", ec)) return fs::current_path();
    return fs::current_path();
}

// ============================================================================
// Asynchronous 4-Stage Patch / Build Pipeline
// ============================================================================

struct BuildState {
    std::mutex mtx;
    bool running = false;
    bool finished = false;
    bool succeeded = false;
    int stage = 0;       // 0..3 active, 4 = all done
    float progress = 0.0f; // 0..1
    std::string stage_label = "PREPARING";
    std::string stage_subs[4] = { "PE32 & archives", "Rust lifter", "128 C++20 shards", "Vulkan 1.3 binary" };
    std::deque<std::string> log_lines;
    std::ofstream log_file; // every line of the build, not only the last 14 the screen shows
    std::atomic<bool> cancel_req{ false };
    bool updating = false;       // the screen shows an update of Scarborough, not a build of the game
    bool restart = false;        // the update is in: start the new launcher
    fs::path download;           // the file being downloaded, as the bar follows its size
    long long download_size = 0;

    void push_log(const std::string& line) {
        std::lock_guard<std::mutex> lk(mtx);
        if (line.empty()) return;
        if (log_file.is_open()) log_file << line << std::endl;
        log_lines.push_back(line);
        while (log_lines.size() > 14) log_lines.pop_front();
    }
};

bool run_shell_command_streamed(const std::string& cmd, BuildState& st,
                                std::function<void(const std::string&)> on_line) {
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        if (st.log_file.is_open()) st.log_file << "$ " << cmd << std::endl;
    }
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return false;
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hWrite;
    si.hStdError  = hWrite;
    si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION pi{};
    std::string full_cmd = "cmd.exe /c \"" + cmd + "\"";
    std::vector<char> cmd_buf(full_cmd.begin(), full_cmd.end());
    cmd_buf.push_back('\0');

    BOOL ok = CreateProcessA(nullptr, cmd_buf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(hWrite);
    if (!ok) {
        CloseHandle(hRead);
        return false;
    }

    std::string pending;
    char chunk[1024];
    DWORD got = 0;
    while (ReadFile(hRead, chunk, sizeof(chunk), &got, nullptr) && got > 0) {
        pending.append(chunk, got);
        size_t nl = 0;
        while ((nl = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            while (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) {
                st.push_log(line);
                if (on_line) on_line(line);
            }
        }
        if (st.cancel_req.load()) {
            TerminateProcess(pi.hProcess, 1);
            break;
        }
    }
    if (!pending.empty()) {
        while (!pending.empty() && (pending.back() == '\r' || pending.back() == '\n')) pending.pop_back();
        if (!pending.empty()) {
            st.push_log(pending);
            if (on_line) on_line(pending);
        }
    }
    CloseHandle(hRead);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exit_code == 0 && !st.cancel_req.load();
#else
    int pipefd[2]{};
    if (pipe(pipefd) != 0) return false;
    pid_t pid = fork();
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        execl("/bin/bash", "bash", "-c", cmd.c_str(), nullptr);
        _exit(127);
    }
    close(pipefd[1]);

    FILE* fp = fdopen(pipefd[0], "r");
    char buf[1024];
    while (fp && std::fgets(buf, sizeof(buf), fp)) {
        std::string line(buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        if (!line.empty()) {
            st.push_log(line);
            if (on_line) on_line(line);
        }
        if (st.cancel_req.load()) {
            kill(pid, SIGTERM);
            break;
        }
    }
    if (fp) std::fclose(fp);
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 && !st.cancel_req.load();
#endif
}

void run_patch_pipeline(const fs::path& root, const std::string& game_dir, BuildState& st) {
    const fs::path log_path = root / "scarborough-build.log";
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        st.log_file.close();
        st.log_file.clear();
        st.log_file.open(log_path, std::ios::trunc);
        if (st.log_file.is_open()) st.log_file << "Scarborough " SCARBOROUGH_VERSION " build log" << std::endl;
        st.updating = false;
        st.running = true;
        st.finished = false;
        st.succeeded = false;
        st.stage = 0;
        st.progress = 0.04f;
        st.stage_label = "VERIFYING";
        st.log_lines.clear();
        st.cancel_req.store(false);
    }

    auto set_stage = [&](int idx, float prog, const std::string& lbl, const std::string& sub = "") {
        std::lock_guard<std::mutex> lk(st.mtx);
        st.stage = idx;
        st.progress = std::clamp(prog, 0.0f, 1.0f);
        st.stage_label = lbl;
        if (!sub.empty() && idx >= 0 && idx < 4) st.stage_subs[idx] = sub;
    };
    auto fail = [&](const std::string& msg) {
        st.push_log("[error] " + msg);
        st.push_log("[error] Full log: " + log_path.string());
        std::lock_guard<std::mutex> lk(st.mtx);
        st.log_file.close(); // so it can be opened and attached while the launcher is still up
        st.running = false; st.finished = true; st.succeeded = false; st.stage_label = "FAILED";
    };

    // Stage I: Verify Steam copy
    st.push_log("[check] Verifying Bayonetta Steam installation...");
    auto val = validate_setup(game_dir, root);
    if (!val.can_build()) {
        fail("Validation failed: " + (!val.exe_ok ? val.exe_msg : !val.data_ok ? val.data_msg : val.tools_msg));
        return;
    }
    save_config("game_dir", game_dir);
    st.push_log("[check] " + val.exe_msg);
    st.push_log("[check] " + val.data_msg);
    if (game_lib_outdated(root)) {
        std::string old = built_game_version(root);
        st.push_log("[update] The game was built by " + (old.empty() ? std::string("an earlier version") : "Scarborough " + old) +
                    ", building it again for Scarborough " SCARBOROUGH_VERSION);
    }
    set_stage(1, 0.12f, "BUILDING LIFTER", "cargo --release");

    // Stage II: Build Rust static recompiler
#ifdef _WIN32
    std::string cmd_recomp = "cd /d \"" + (root / "tools" / "recomp").string() + "\" && cargo build --release";
#else
    std::string cmd_recomp = "cd '" + (root / "tools/recomp").string() + "' && cargo build --release";
#endif
    const bool bundled = has_bundled_tools(root);
    if (!bundled && !run_shell_command_streamed(cmd_recomp, st, [&](const std::string&) {
        std::lock_guard<std::mutex> lk(st.mtx);
        st.progress = std::min(0.24f, st.progress + 0.006f);
    })) {
        fail("Recompiler build failed.");
        return;
    }
    set_stage(2, 0.28f, "LIFTING EXE", "Bayonetta.exe");

    // Stage III: Lift Bayonetta.exe -> generated/ (128 C++20 shards)
    fs::path exe_path = fs::path(game_dir) / "Bayonetta.exe";
    fs::path gen_dir = root / "generated";
#ifdef _WIN32
    fs::path recomp_bin = bundled ? root / "build" / kRecompName : root / "tools" / "recomp" / "target" / "release" / kRecompName;
    std::string cmd_lift = "\"" + recomp_bin.string() + "\" lift \"" + exe_path.string() + "\" \"" + gen_dir.string() + "\" 128";
#else
    fs::path recomp_bin = bundled ? root / "build/scarborough-recomp" : root / "tools/recomp/target/release/scarborough-recomp";
    std::string cmd_lift = "'" + recomp_bin.string() + "' lift '" + exe_path.string() + "' '" + gen_dir.string() + "' 128";
#endif
    if (!run_shell_command_streamed(cmd_lift, st, [&](const std::string& line) {
        std::lock_guard<std::mutex> lk(st.mtx);
        if (line.find("functions") != std::string::npos) st.stage_subs[2] = "46,764 functions";
        st.progress = std::min(0.52f, st.progress + 0.015f);
    })) {
        fail("Static lifting failed.");
        return;
    }
    set_stage(3, 0.54f, "COMPILING", "configuring...");

    // Stage IV: CMake configure & compile native binary
#ifdef _WIN32
    std::string toolchain_flag;
    if (fs::path tc = find_vcpkg_toolchain(root); !tc.empty()) {
        toolchain_flag = "-DCMAKE_TOOLCHAIN_FILE=\"" + tc.string() + "\" ";
    }

    bool use_ninja = cmd_exists("ninja") && (cmd_exists("cl") || cmd_exists("clang-cl"));
    std::string gen_flag = use_ninja ? "-G Ninja -DCMAKE_BUILD_TYPE=Release " : "";
    std::string cmd_build = "cd /d \"" + root.string() + "\" && cmake -B build " + gen_flag + toolchain_flag +
                            "&& cmake --build build --config Release --target scarborough --parallel";
    // root / ".": at a drive root "D:\" would end in \" and reach the lifter as a literal quote
    if (bundled) cmd_build = "\"" + recomp_bin.string() + "\" compile \"" + (root / ".").string() + "\"";
    int msbuild_shards = 0;
#else
    std::string gen_flag = cmd_exists("ninja") ? "-G Ninja " : "";
    std::string cxx_flag = cmd_exists("clang++") ? "-DCMAKE_CXX_COMPILER=clang++ " : "";
    std::string cmd_build = "cd '" + root.string() + "' && cmake -B build " + gen_flag + cxx_flag +
                            "&& cmake --build build --target scarborough -j$(nproc)";
    if (bundled) cmd_build = "'" + recomp_bin.string() + "' compile '" + root.string() + "'";
#endif
    if (!run_shell_command_streamed(cmd_build, st, [&](const std::string& line) {
        // Parse Ninja "[41/145] ..." progress lines
        int cur = 0, tot = 0;
        if (std::sscanf(line.c_str(), "[%d/%d]", &cur, &tot) == 2 && tot > 0) {
            std::lock_guard<std::mutex> lk(st.mtx);
            float frac = static_cast<float>(cur) / static_cast<float>(tot);
            st.progress = 0.54f + frac * 0.45f;
            st.stage_subs[3] = std::to_string(cur) + " of " + std::to_string(tot) + " modules";
        }
#ifdef _WIN32
        else if (line.find("recomp_") != std::string::npos && line.find(".cpp") != std::string::npos) {
            ++msbuild_shards;
            std::lock_guard<std::mutex> lk(st.mtx);
            float frac = std::min(1.0f, static_cast<float>(msbuild_shards) / 145.0f);
            st.progress = 0.54f + frac * 0.45f;
            st.stage_subs[3] = std::to_string(msbuild_shards) + " of 145 modules";
        }
#endif
    })) {
        fail("Native C++20 compilation failed.");
        return;
    }

    fs::path built_bin = find_game_binary(root);
    if (bundled) {
        // only now, so a failed or cancelled update leaves the old game library marked out of date
        std::ofstream vf(root / "build" / kGameVersionFile, std::ios::trunc);
        vf << SCARBOROUGH_VERSION << "\n";
        vf.close();
        if (!vf) st.push_log("[warn] Could not write build/" + std::string(kGameVersionFile) +
                             ": the launcher will build the game again next time");
    }
    st.push_log("[done] Native binary built: " + built_bin.filename().string());
    st.push_log("[done] Ready to play! Scarborough settings are in the game's Options menu.");
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        st.stage = 4;
        st.progress = 1.0f;
        st.stage_label = "READY";
        st.stage_subs[3] = built_bin.filename().string();
        st.running = false;
        st.finished = true;
        st.succeeded = true;
        st.log_file.close();
    }
}

// ============================================================================
// Self-Update from the latest GitHub release (same approach as Affogato's launcher/src/update.cpp)
// ============================================================================

#define SCARBOROUGH_REPO "Zexyen/scarborough"
#ifdef _WIN32
const char* const kUpdateAsset = "-windows-x86_64.zip";
#elif defined(__aarch64__)
const char* const kUpdateAsset = "-linux-aarch64.tar.gz";
#else
const char* const kUpdateAsset = "-linux-x86_64.tar.gz";
#endif

struct Release {
    std::string version; // as SCARBOROUGH_VERSION, without the v
    std::string sha256;
    long long size = 0;
    std::string asset() const { return "Scarborough-v" + version + kUpdateAsset; }
};

struct UpdateCheck {
    std::atomic<bool> found{ false }; // release is only read once this is set
    Release release;
};

// "1.2.3" as numbers to compare, false for a dev build
bool parse_version(const std::string& v, std::array<int, 3>& out) {
    char end;
    return std::sscanf(v.c_str(), "%d.%d.%d%c", &out[0], &out[1], &out[2], &end) == 3;
}

// The release in GitHub's answer if it's newer than `mine` and has this system's archive with a checksum. Its text ends
// up in shell commands, so only numbers and hex digits are taken from it.
bool newer_release(const std::string& json, const std::string& mine, Release& out) {
    std::array<int, 3> have{}, latest{};
    const std::string tag_key = "\"tag_name\"";
    size_t at = json.find(tag_key);
    if (!parse_version(mine, have) || at == std::string::npos) return false;
    at = json.find('"', at + tag_key.size());
    if (at == std::string::npos ||
        std::sscanf(json.c_str() + at, "\"v%d.%d.%d\"", &latest[0], &latest[1], &latest[2]) != 3 || latest <= have) {
        return false;
    }
    out.version = std::to_string(latest[0]) + "." + std::to_string(latest[1]) + "." + std::to_string(latest[2]);

    // GitHub lists an asset's name, size and digest ahead of its download URL
    size_t a = json.find("\"" + out.asset() + "\"");
    if (a == std::string::npos) return false;
    const std::string asset = json.substr(a, json.find("\"browser_download_url\"", a) - a);
    const std::string size_key = "\"size\":", sha_key = "\"sha256:";
    if (size_t s = asset.find(size_key); s != std::string::npos) out.size = std::atoll(asset.c_str() + s + size_key.size());
    size_t d = asset.find(sha_key);
    if (d == std::string::npos) return false;
    out.sha256 = asset.substr(d + sha_key.size(), 64);
    return out.sha256.size() == 64 && out.sha256.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::string shell_path(const fs::path& p) {
#ifdef _WIN32
    return "\"" + p.string() + "\"";
#else
    return "'" + p.string() + "'";
#endif
}

// Windows 10 and 11 ship curl and a tar that reads zips. By full path, as Git's tar can come first and doesn't.
#ifdef _WIN32
const std::string kCurl = "%SystemRoot%\\System32\\curl.exe";
const std::string kTar = "%SystemRoot%\\System32\\tar.exe";
#else
const std::string kCurl = "curl";
const std::string kTar = "tar";
#endif

// False for a source checkout, a dev build, and players who turned the updater off.
bool wants_updates(const fs::path& root) {
    std::array<int, 3> mine{};
    if (!has_bundled_tools(root) || !parse_version(SCARBOROUGH_VERSION, mine) || load_config("check_updates") == "off") return false;
    // RecompLauncher installs new releases itself, and two updaters on one folder would fight
    const char* rl = std::getenv("RECOMPLAUNCHER");
    return !rl || std::strcmp(rl, "1") != 0;
}

// Asks GitHub for the latest release. Quiet when it fails: no network just means no offer.
bool find_update(int max_seconds, Release& out) {
    BuildState quiet;
    std::string json;
    return run_shell_command_streamed(kCurl + " -sSfL --proto =https --max-time " + std::to_string(max_seconds) +
                                      " https://api.github.com/repos/" SCARBOROUGH_REPO "/releases/latest", quiet,
                                      [&](const std::string& line) { json += line; }) &&
           newer_release(json, SCARBOROUGH_VERSION, out);
}

std::shared_ptr<UpdateCheck> check_for_update(const fs::path& root) {
    auto check = std::make_shared<UpdateCheck>();
    if (!has_bundled_tools(root)) return check; // a source checkout
    std::error_code ec;
    fs::remove_all(root / "build" / "update", ec); // the files the last update replaced
    if (!wants_updates(root)) return check;
    std::thread([check] {
        if (find_update(20, check->release)) check->found.store(true);
    }).detach();
    return check;
}

// Moves the unpacked release's files over the installed ones, which go to `old`: a running program can be moved, on
// Windows too, but not overwritten. When a file won't move, everything goes back so the old release still works.
// shortcut: files the new release no longer has stay in the folder, remove them here if one ever matters
std::string install_files(const fs::path& from, const fs::path& to, const fs::path& old) {
    std::error_code ec;
    std::vector<fs::path> files; // listed first, as the moves change the folders being walked
    for (fs::recursive_directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_symlink() || !it->is_directory()) files.push_back(it->path().lexically_relative(from));
    }
    if (ec) return "Cannot read the new files: " + ec.message();
    if (files.empty()) return "The download is empty";

    std::vector<std::pair<fs::path, fs::path>> moved;
    auto move = [&](const fs::path& a, const fs::path& b) {
        fs::create_directories(b.parent_path(), ec);
        if (!ec) fs::rename(a, b, ec);
        if (!ec) moved.emplace_back(a, b);
        return !ec;
    };
    for (const fs::path& rel : files) {
        std::error_code missing;
        const bool replaces = fs::exists(fs::symlink_status(to / rel, missing));
        if ((replaces && !move(to / rel, old / rel)) || !move(from / rel, to / rel)) {
            const std::string why = "Cannot replace " + rel.generic_string() + ": " + ec.message();
            for (auto m = moved.rbegin(); m != moved.rend(); ++m) fs::rename(m->second, m->first, ec);
            return why;
        }
    }
    return {};
}

void begin_update(BuildState& st) {
    std::lock_guard<std::mutex> lk(st.mtx);
    st.updating = true;
    st.running = true;
    st.finished = st.succeeded = false;
    st.stage = 0;
    st.progress = 0.0f;
    st.stage_label = "DOWNLOADING";
    for (auto& sub : st.stage_subs) sub.clear();
    st.log_lines.clear();
    st.download_size = 0;
}

// Checks, unpacks and installs a downloaded release archive over this folder.
bool install_archive(const fs::path& root, const fs::path& archive, const std::string& sha256, BuildState& st) {
    auto set_stage = [&](int idx, float prog, const char* lbl) {
        std::lock_guard<std::mutex> lk(st.mtx);
        st.stage = idx; st.progress = prog; st.stage_label = lbl; st.download_size = 0;
    };
    auto fail = [&](const std::string& msg) {
        st.push_log("[error] " + msg);
        st.push_log("[error] Nothing was changed, you can try again");
        std::lock_guard<std::mutex> lk(st.mtx);
        st.running = false; st.finished = true; st.stage_label = "FAILED";
        return false;
    };

    set_stage(1, 0.85f, "CHECKING");
    bool matches = false;
#ifdef _WIN32
    const std::string cmd_sum = "certutil -hashfile " + shell_path(archive) + " SHA256";
#else
    const std::string cmd_sum = "sha256sum " + shell_path(archive);
#endif
    if (!run_shell_command_streamed(cmd_sum, st, [&](const std::string& line) {
        matches = matches || line.find(sha256) != std::string::npos;
    })) return fail("Cannot check the download");
    if (!matches) return fail("The download is damaged (its checksum is wrong)");

    set_stage(2, 0.9f, "UNPACKING");
    const fs::path fresh = root / "build" / "update" / "new", old = root / "build" / "update" / "old";
    std::error_code ec;
    fs::remove_all(fresh, ec);
    fs::remove_all(old, ec);
    fs::create_directories(fresh, ec);
    // without the archive's top folder, as Windows paths get too long easily
    if (!run_shell_command_streamed(kTar + " -xf " + shell_path(archive) + " -C " + shell_path(fresh) + " --strip-components=1", st, nullptr))
        return fail("Cannot unpack the download");

    set_stage(3, 0.97f, "INSTALLING");
    if (const std::string err = install_files(fresh, root, old); !err.empty()) return fail(err);
    std::lock_guard<std::mutex> lk(st.mtx);
    st.stage = 4; st.progress = 1.0f; st.stage_label = "RESTARTING";
    st.running = false;
    st.restart = true;
    return true;
}

void run_update(const fs::path& root, const Release& rel, BuildState& st) {
    const fs::path archive = root / "build" / "update" / rel.asset();
    std::error_code ec;
    fs::remove_all(archive.parent_path(), ec);
    fs::create_directories(archive.parent_path(), ec);
    st.push_log("[update] Downloading Scarborough " + rel.version + "...");
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        st.download = archive;
        st.download_size = rel.size;
    }
    if (!run_shell_command_streamed(kCurl + " -sSfL --proto =https --connect-timeout 20 --speed-limit 1000 --speed-time 60 -o " +
                                    shell_path(archive) + " https://github.com/" SCARBOROUGH_REPO "/releases/download/v" +
                                    rel.version + "/" + rel.asset(), st, nullptr)) {
        st.push_log("[error] The download failed, you can try again");
        std::lock_guard<std::mutex> lk(st.mtx);
        st.running = false; st.finished = true; st.stage_label = "FAILED";
        return;
    }
    if (install_archive(root, archive, rel.sha256, st)) fs::remove(archive, ec);
}

// Starts the launcher the update installed, which then builds the game again (game_lib_outdated).
void restart_launcher(const fs::path& root) {
#ifdef _WIN32
    std::string cmd = "\"" + (root / "scarborough-launcher.exe").string() + "\"";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
#else
    const std::string bin = (root / "build" / "scarborough-launcher").string();
    execl(bin.c_str(), bin.c_str(), nullptr);
#endif
}

void launch_game_detached(const fs::path& game_bin, const std::string& game_dir) {
#ifdef _WIN32
    std::string cmd = "\"" + game_bin.string() + "\" --game-dir \"" + game_dir + "\"";
    std::vector<char> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back('\0');
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessA(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE,
                       DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
#else
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        // no output inherited from the launcher: the game writes its own scarborough.log (runtime/src/main.cpp)
        if (int null_fd = open("/dev/null", O_WRONLY); null_fd >= 0) {
            dup2(null_fd, 1);
            dup2(null_fd, 2);
            close(null_fd);
        }
        std::string bin_s = game_bin.string();
        execl(bin_s.c_str(), bin_s.c_str(), "--game-dir", game_dir.c_str(), nullptr);
        _exit(127);
    }
#endif
}

// ============================================================================
// Folder Picker Callback (SDL3 native OS dialog)
// ============================================================================

struct FolderPickResult {
    std::mutex mtx;
    bool pending = false;
    std::string chosen;
};

void SDLCALL on_folder_picked(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* res = static_cast<FolderPickResult*>(userdata);
    if (!res || !filelist || !filelist[0]) return;
    std::lock_guard<std::mutex> lk(res->mtx);
    res->chosen = filelist[0];
    res->pending = true;
}

// ============================================================================
// UI Rect Hit Test Helper
// ============================================================================

struct Rect { float x, y, w, h; };
inline bool hit(const Rect& r, float mx, float my) {
    return mx >= r.x && mx <= r.x + r.w && my >= r.y && my <= r.y + r.h;
}

enum class Screen { Title, Setup, Build };

// The key a controller event stands for, so the screens only have to handle keys. Unknown means none.
SDL_Scancode pad_key(const SDL_Event& ev, int& stick_dir) {
    if (ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        switch (ev.gbutton.button) {
            case SDL_GAMEPAD_BUTTON_DPAD_UP:   return SDL_SCANCODE_UP;
            case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return SDL_SCANCODE_DOWN;
            case SDL_GAMEPAD_BUTTON_SOUTH:
            case SDL_GAMEPAD_BUTTON_START:     return SDL_SCANCODE_RETURN;
            case SDL_GAMEPAD_BUTTON_EAST:      return SDL_SCANCODE_ESCAPE;
            default:                           return SDL_SCANCODE_UNKNOWN;
        }
    }
    if (ev.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && ev.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
        // one step per push: it has to come back near the centre first, otherwise a shaky stick steps twice
        const int v = ev.gaxis.value;
        if (std::abs(v) < 8000) stick_dir = 0;
        const int dir = v > 20000 ? 1 : v < -20000 ? -1 : 0;
        if (dir && dir != stick_dir) {
            stick_dir = dir;
            return dir > 0 ? SDL_SCANCODE_DOWN : SDL_SCANCODE_UP;
        }
    }
    return SDL_SCANCODE_UNKNOWN;
}

} // namespace

int main(int argc, char** argv) {
    // Optional automated screenshot mode: --screenshot <title|setup|build> <out.png>
    // With SCARBOROUGH_INTRO=<seconds>, the title's logo is captured at that moment of drawing itself.
    std::string shot_screen;
    std::string shot_out;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--screenshot") == 0 && i + 2 < argc) {
            shot_screen = argv[++i];
            shot_out = argv[++i];
        }
    }

    fs::path root = find_project_root(argc > 0 ? argv[0] : ".");

    // --install-archive <file> <sha256>: installs a release archive over this folder with no window. The release
    // workflow updates its own folder with it, so the updater is tried on Linux and Windows before every release.
    if (argc == 4 && std::strcmp(argv[1], "--install-archive") == 0) {
        BuildState st;
        begin_update(st);
        const bool ok = has_bundled_tools(root) && install_archive(root, argv[2], argv[3], st);
        for (const auto& line : st.log_lines) std::printf("%s\n", line.c_str());
        return ok ? 0 : 1;
    }

    // --check-update: the game asks this when it's started without the launcher (runtime/src/main.cpp). The game waits for
    // the answer, so a slow network only gets 5 seconds. 10 means there is an update, as a crash can also exit with 1 or 3.
    if (argc == 2 && std::strcmp(argv[1], "--check-update") == 0) {
        Release rel;
        return wants_updates(root) && find_update(5, rel) ? 10 : 0;
    }

    fs::path game_bin = find_game_binary(root);

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "[scarborough-launcher] SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    // the launcher still works with a mouse and keyboard, so this one isn't fatal
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        std::fprintf(stderr, "[scarborough-launcher] No controller support: %s\n", SDL_GetError());
    }

    SDL_WindowFlags wflags = SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (!shot_screen.empty()) wflags |= SDL_WINDOW_HIDDEN;
    SDL_Window* win = SDL_CreateWindow("Scarborough", WIN_W, WIN_H, wflags);
    if (!win) {
        std::fprintf(stderr, "[scarborough-launcher] SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    SDL_Renderer* ren = SDL_CreateRenderer(win, nullptr);
    if (!ren) {
        std::fprintf(stderr, "[scarborough-launcher] SDL_CreateRenderer failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }
    SDL_SetRenderVSync(ren, 1);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderLogicalPresentation(ren, WIN_W, WIN_H, SDL_LOGICAL_PRESENTATION_LETTERBOX);

    // Load the Scarborough wordmark
    RgbaImage logo_img{};
    load_png_rgba(root / "launcher/ui/img/logo.png", logo_img);
    SDL_Texture* logo_tex = create_tex_from_rgba(ren, logo_img);
    LogoIntro intro{};
    bool intro_on = load_logo_intro(ren, root / "launcher/ui/img/logo-intro.png", logo_img, intro);
    uint64_t intro_t0_ns = 0; // when the title was first shown
    const char* intro_shot = shot_screen.empty() ? nullptr : std::getenv("SCARBOROUGH_INTRO");
    if (!shot_screen.empty() && !intro_shot) intro_on = false;

    // The icon chosen on the title screen: the window's, and the one drawn on the screens
    bool icon_ornate = load_config("icon") == "ornate";
    SDL_Texture* icon_tex = nullptr;
    auto use_icon = [&]() {
        const std::string name = icon_ornate ? "icon-ornate" : "icon";
        // The screens draw it at 58 px, where shrinking the 512 px one leaves jagged lines.
        RgbaImage small_img{}, img{};
        load_png_rgba(root / ("launcher/ui/img/" + name + "-128.png"), small_img);
        if (icon_tex) SDL_DestroyTexture(icon_tex);
        icon_tex = create_tex_from_rgba(ren, small_img);
        if (!load_png_rgba(root / ("launcher/ui/img/" + name + ".png"), img)) return;
        SDL_Surface* isurf = SDL_CreateSurfaceFrom(img.width, img.height, SDL_PIXELFORMAT_RGBA32,
                                                   img.pixels.data(), img.width * 4);
        if (isurf) {
            SDL_SetWindowIcon(win, isurf);
            SDL_DestroySurface(isurf);
        }
    };
    use_icon();
    auto switch_icon = [&]() {
        icon_ornate = !icon_ornate;
        save_config("icon", icon_ornate ? "ornate" : "wing");
        use_icon();
    };

    // Build crisp FreeType font atlases (Serif Bold, Serif Regular, Sans, Mono)
    FT_Library ft = nullptr;
    FT_Init_FreeType(&ft);
    FontAtlas f_serif_bold{}, f_serif{}, f_sans{}, f_mono{};
    if (ft) {
        // Windows has fixed font paths; on Linux the folder differs per distro, so search by file name.
        auto fonts = [](std::vector<std::string> win_paths, std::initializer_list<const char*> names) {
#ifdef _WIN32
            (void)names;
            return win_paths;
#else
            (void)win_paths;
            return scarborough::find_system_fonts(names);
#endif
        };
        bool ok = f_serif_bold.build(ren, ft, fonts({
            "C:\\Windows\\Fonts\\georgiab.ttf",
            "C:\\Windows\\Fonts\\timesbd.ttf",
            "C:\\Windows\\Fonts\\palab.ttf",
            "C:\\Windows\\Fonts\\georgia.ttf",
        }, {
            "LiberationSerif-Bold.ttf", "DejaVuSerif-Bold.ttf", "NotoSerif-Bold.ttf", "FreeSerifBold.ttf",
            "LiberationSerif-Regular.ttf", "DejaVuSerif.ttf", "NotoSerif-Regular.ttf", "NotoSerif[wght].ttf",
            "LiberationSans-Bold.ttf", "DejaVuSans-Bold.ttf", "NotoSans-Bold.ttf", "NotoSans[wght].ttf",
        }), 56);
        ok &= f_serif.build(ren, ft, fonts({
            "C:\\Windows\\Fonts\\georgia.ttf",
            "C:\\Windows\\Fonts\\times.ttf",
            "C:\\Windows\\Fonts\\pala.ttf",
            "C:\\Windows\\Fonts\\georgiab.ttf",
        }, {
            "LiberationSerif-Regular.ttf", "DejaVuSerif.ttf", "NotoSerif-Regular.ttf", "NotoSerif[wght].ttf",
            "FreeSerif.ttf", "LiberationSerif-Bold.ttf", "DejaVuSerif-Bold.ttf",
            "LiberationSans-Regular.ttf", "DejaVuSans.ttf", "NotoSans-Regular.ttf", "NotoSans[wght].ttf",
        }), 42);
        ok &= f_sans.build(ren, ft, fonts({
            "C:\\Windows\\Fonts\\segoeui.ttf",
            "C:\\Windows\\Fonts\\arial.ttf",
            "C:\\Windows\\Fonts\\calibri.ttf",
        }, {
            "LiberationSans-Regular.ttf", "DejaVuSans.ttf", "NotoSans-Regular.ttf", "NotoSans[wght].ttf",
            "FreeSans.ttf", "LiberationSerif-Regular.ttf", "DejaVuSerif.ttf",
        }), 28);
        ok &= f_mono.build(ren, ft, fonts({
            "C:\\Windows\\Fonts\\consola.ttf",
            "C:\\Windows\\Fonts\\lucon.ttf",
            "C:\\Windows\\Fonts\\cour.ttf",
        }, {
            "LiberationMono-Regular.ttf", "DejaVuSansMono.ttf", "NotoSansMono-Regular.ttf",
            "NotoSansMono[wght].ttf", "FreeMono.ttf", "LiberationSans-Regular.ttf", "DejaVuSans.ttf",
        }), 24);
        if (!ok) {
            std::fprintf(stderr, "[scarborough-launcher] Warning: a UI font was not found, some text will be "
                                 "blank. Install the Liberation or DejaVu fonts.\n");
        }
    }

    // State initialization
    std::string game_dir = detect_steam_bayonetta_dir();
    ValidationResult val = validate_setup(game_dir, root);
    bool game_is_built = game_is_playable(root, game_bin);

    Screen screen = (game_is_built && val.exe_ok && val.data_ok) ? Screen::Title : Screen::Setup;
    int title_idx = 0;
    BuildState build_st{};
    std::thread build_thread;
    FolderPickResult folder_pick{};
    auto embers = make_embers();

    // Screenshot mode overrides for visual inspection
    if (!shot_screen.empty()) {
        if (shot_screen == "title") screen = Screen::Title;
        else if (shot_screen == "setup") screen = Screen::Setup;
        else if (shot_screen == "build") {
            screen = Screen::Build;
            build_st.stage = 3;
            build_st.progress = 0.64f;
            build_st.stage_label = "COMPILING";
            build_st.stage_subs[0] = "16 archives";
            build_st.stage_subs[1] = "release ready";
            build_st.stage_subs[2] = "46,764 functions";
            build_st.stage_subs[3] = "82 of 128 modules";
            build_st.log_lines = {
                "[check] Bayonetta.exe verified (x86-32 PE, Steam release, EP 0x00d78239)",
                "[check] All 16 game data archives (.cpk) found",
                "[lift]  46,764 functions, 4,587 jump tables, 0 unhandled mnemonics",
                "[80/128] Building CXX object scarborough_game/recomp_079.cpp.o",
                "[81/128] Building CXX object scarborough_game/recomp_080.cpp.o",
                "[82/128] Building CXX object scarborough_game/recomp_081.cpp.o",
                "[info]  Native Vulkan 1.3 + Steamworks + In-Game Submenu enabled",
            };
        }
    }

    auto start_build = [&]() {
        if (build_thread.joinable()) build_thread.join();
        screen = Screen::Build;
        build_thread = std::thread(run_patch_pipeline, root, game_dir, std::ref(build_st));
    };

    // after an update (a newer release over this folder) the game is built again for it straight away
    if (shot_screen.empty() && game_lib_outdated(root) && val.can_build()) start_build();

    std::shared_ptr<UpdateCheck> update_check;
    if (shot_screen.empty()) update_check = check_for_update(root);

    enum class TitleAct { Play, Update, Patch, Quit };
    struct TitleItem { TitleAct act; std::string label, desc; };
    std::vector<TitleItem> title_items = {
        { TitleAct::Play, "PLAY", "Start Bayonetta natively on Vulkan 1.3 with Steamworks. All settings live in-game." },
#ifdef _WIN32
        { TitleAct::Patch, "PATCH / REBUILD", "Locate your Steam Bayonetta copy and lift or rebuild the native Windows binary." },
#else
        { TitleAct::Patch, "PATCH / REBUILD", "Locate your Steam Bayonetta copy and lift or rebuild the native Linux binary." },
#endif
        { TitleAct::Quit, "QUIT", "Close the launcher." },
    };
    bool update_offered = false;
    auto title_row = [&](int i) { // four rows sit closer, so the last one stays clear of the description
        const float step = title_items.size() > 3 ? 68.0f : 76.0f;
        return Rect{ 340.0f, 344.0f + i * step, 600.0f, 62.0f };
    };

    // Layout rects
    const Rect r_icon     = { 40,   20,  212, 66 };
    const Rect r_browse   = { 1036, 186, 124, 46 };
    const Rect r_build    = { 640,  496, 250, 48 };
    const Rect r_back     = { 906,  496, 128, 48 };
    const Rect r_launch   = { 640,  648, 256, 46 };
    const Rect r_to_title = { 912,  648, 178, 46 };

    // Colors from docs/design/launcher-mockups.html
    const SDL_FColor col_parchment = rgba_f(236, 220, 184, 255);
    const SDL_FColor col_bright    = rgba_f(248, 236, 206, 255);
    const SDL_FColor col_sepia     = rgba_f(168, 145, 106, 255);
    const SDL_FColor col_dim       = rgba_f(125, 106, 76,  255);
    const SDL_FColor col_gold      = rgba_f(201, 164, 90,  255);
    const SDL_FColor col_gold_line = rgba_f(176, 143, 88,  150);
    const SDL_FColor col_crimson   = rgba_f(196, 29,  58,  255);
    const SDL_FColor col_ember_top = rgba_f(255, 227, 154, 255);
    const SDL_FColor col_ember_bot = rgba_f(226, 50,  26,  255);
    const SDL_FColor col_unfoc     = rgba_f(140, 42,  23,  195);

    uint64_t t0_ns = SDL_GetTicksNS();
    bool running = true;
    float mx = -1, my = -1;
    int frame_no = 0;
    int stick_dir = 0;

    auto title_activate = [&]() {
        switch (title_items[title_idx].act) {
            case TitleAct::Play:
                if (!game_is_built) break;
                launch_game_detached(game_bin, game_dir);
                running = false;
                break;
            case TitleAct::Update:
                if (build_thread.joinable()) build_thread.join();
                begin_update(build_st);
                screen = Screen::Build;
                build_thread = std::thread(run_update, root, update_check->release, std::ref(build_st));
                break;
            case TitleAct::Patch:
                val = validate_setup(game_dir, root);
                screen = Screen::Setup;
                break;
            case TitleAct::Quit:
                running = false;
                break;
        }
    };

    bool restart = false;
    while (running) {
        if (!update_offered && update_check && update_check->found.load()) {
            update_offered = true;
            title_items.insert(title_items.begin() + 1, { TitleAct::Update, "UPDATE",
                "Download Scarborough " + update_check->release.version + " and build the game again with it." });
            if (title_idx > 0) ++title_idx; // the selected entry moved down
        }
        {
            std::lock_guard<std::mutex> lk(build_st.mtx);
            restart = build_st.restart;
        }
        if (restart) break;

        // Consume native folder picker result
        {
            std::lock_guard<std::mutex> lk(folder_pick.mtx);
            if (folder_pick.pending) {
                game_dir = folder_pick.chosen;
                folder_pick.pending = false;
                val = validate_setup(game_dir, root);
            }
        }

        SDL_Event ev;
        // stops at the event that quits, otherwise A and Start pressed together would start the game twice
        while (running && SDL_PollEvent(&ev)) {
            const SDL_Scancode sc = ev.type == SDL_EVENT_KEY_DOWN ? ev.key.scancode : pad_key(ev, stick_dir);
            if (ev.type == SDL_EVENT_QUIT) {
                running = false;
            } else if (ev.type == SDL_EVENT_GAMEPAD_ADDED) {
                SDL_OpenGamepad(ev.gdevice.which); // SDL only sends input from opened controllers
            } else if (ev.type == SDL_EVENT_MOUSE_MOTION) {
                SDL_RenderCoordinatesFromWindow(ren, ev.motion.x, ev.motion.y, &mx, &my);
                if (screen == Screen::Title) {
                    for (int i = 0; i < static_cast<int>(title_items.size()); ++i) {
                        if (hit(title_row(i), mx, my)) title_idx = i;
                    }
                }
            } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev.button.button == SDL_BUTTON_LEFT) {
                SDL_RenderCoordinatesFromWindow(ren, ev.button.x, ev.button.y, &mx, &my);
                if (screen == Screen::Title) {
                    if (hit(r_icon, mx, my)) switch_icon();
                    for (int i = 0; i < static_cast<int>(title_items.size()); ++i) {
                        if (hit(title_row(i), mx, my)) {
                            title_idx = i;
                            title_activate();
                            break;
                        }
                    }
                } else if (screen == Screen::Setup) {
                    if (hit(r_browse, mx, my)) {
                        SDL_ShowOpenFolderDialog(on_folder_picked, &folder_pick, win,
                                                 game_dir.empty() ? nullptr : game_dir.c_str(), false);
                    } else if (hit(r_build, mx, my) && val.can_build()) {
                        start_build();
                    } else if (hit(r_back, mx, my)) {
                        if (game_is_built) screen = Screen::Title;
                        else running = false;
                    }
                } else if (screen == Screen::Build) {
                    bool fin = false, ok = false;
                    {
                        std::lock_guard<std::mutex> lk(build_st.mtx);
                        fin = build_st.finished; ok = build_st.succeeded;
                    }
                    if (fin && ok && hit(r_launch, mx, my)) {
                        game_bin = find_game_binary(root);
                        launch_game_detached(game_bin, game_dir);
                        running = false;
                    } else if (fin && hit(r_to_title, mx, my)) {
                        game_bin = find_game_binary(root);
                        game_is_built = game_is_playable(root, game_bin);
                        screen = game_is_built ? Screen::Title : Screen::Setup;
                    }
                }
            } else if (sc != SDL_SCANCODE_UNKNOWN) {
                if (screen == Screen::Title) {
                    const int n = static_cast<int>(title_items.size());
                    if (sc == SDL_SCANCODE_DOWN || sc == SDL_SCANCODE_S) title_idx = (title_idx + 1) % n;
                    else if (sc == SDL_SCANCODE_UP || sc == SDL_SCANCODE_W) title_idx = (title_idx + n - 1) % n;
                    else if (sc == SDL_SCANCODE_I && !ev.key.repeat) switch_icon();
                    else if (sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_SPACE) {
                        title_activate();
                    } else if (sc == SDL_SCANCODE_ESCAPE) {
                        running = false;
                    }
                } else if (screen == Screen::Setup) {
                    if (sc == SDL_SCANCODE_ESCAPE) {
                        if (game_is_built) screen = Screen::Title;
                        else running = false;
                    } else if (sc == SDL_SCANCODE_RETURN && val.can_build()) {
                        start_build();
                    }
                } else if (screen == Screen::Build) {
                    bool fin = false, ok = false;
                    {
                        std::lock_guard<std::mutex> lk(build_st.mtx);
                        fin = build_st.finished; ok = build_st.succeeded;
                    }
                    if (sc == SDL_SCANCODE_RETURN && fin && ok) {
                        game_bin = find_game_binary(root);
                        launch_game_detached(game_bin, game_dir);
                        running = false;
                    } else if (sc == SDL_SCANCODE_ESCAPE && fin) {
                        game_bin = find_game_binary(root);
                        game_is_built = game_is_playable(root, game_bin);
                        screen = game_is_built ? Screen::Title : Screen::Setup;
                    }
                }
            }
        }

        float t_sec = shot_screen.empty()
                          ? static_cast<float>(SDL_GetTicksNS() - t0_ns) * 1e-9f
                          : 3.4f;

        SDL_SetRenderDrawColor(ren, 14, 4, 5, 255);
        SDL_RenderClear(ren);

        draw_smoke_and_embers(ren, embers, t_sec);

        // ====================================================================
        // SCREEN 1: TITLE (Patch-Only: Play / Patch & Rebuild / Quit)
        // ====================================================================
        if (screen == Screen::Title) {
            std::string v1 = "Scarborough " SCARBOROUGH_VERSION;
            std::string v2 = "Built from your Steam copy";
            f_sans.draw(ren, v1, WIN_W - 48.0f - f_sans.measure(v1, 15.0f), 28.0f, 15.0f, col_sepia);
            f_sans.draw(ren, v2, WIN_W - 48.0f - f_sans.measure(v2, 15.0f), 49.0f, 15.0f, col_sepia);

            // The launcher's icon: click it or press I for the other one
            if (icon_tex) {
                SDL_FRect dst{ 44, 24, 58, 58 };
                SDL_RenderTexture(ren, icon_tex, nullptr, &dst);
            }
            f_sans.draw(ren, "Launcher icon", 112.0f, 35.0f, 15.0f, col_sepia);
            f_sans.draw(ren, icon_ornate ? "Ornate dial" : "Moon on the wing", 112.0f, 56.0f, 15.0f,
                        hit(r_icon, mx, my) ? col_bright : col_parchment);

            if (logo_tex && logo_img.width > 0) {
                float lw = 760.0f;
                float lh = lw * (static_cast<float>(logo_img.height) / static_cast<float>(logo_img.width));
                SDL_FRect dst{ (WIN_W - lw) * 0.5f, 52.0f, lw, lh };
                if (intro_on) {
                    if (!intro_t0_ns) intro_t0_ns = SDL_GetTicksNS();
                    float it = intro_shot ? static_cast<float>(std::atof(intro_shot))
                                          : static_cast<float>(SDL_GetTicksNS() - intro_t0_ns) * 1e-9f;
                    it *= INTRO_SPEED;
                    if (it < INTRO_END_S) draw_logo_intro(ren, intro, dst, it);
                    else intro_on = false;
                }
                if (!intro_on) SDL_RenderTexture(ren, logo_tex, nullptr, &dst);

                std::string tag = "RECOMPILED FOR PC";
                float gw = f_serif_bold.measure(tag, 18.0f, 6.0f);
                f_serif_bold.draw(ren, tag, (WIN_W - gw) * 0.5f, 52.0f + lh + 16.0f, 18.0f, col_gold, 6.0f);
            }

            // Fiery centered menu list
            for (int i = 0; i < static_cast<int>(title_items.size()); ++i) {
                const std::string& label = title_items[i].label;
                float fsz = 50.0f;
                float trk = 3.2f;
                float tw = f_serif_bold.measure(label, fsz, trk);
                float tx = (WIN_W - tw) * 0.5f;
                float ty = title_row(i).y + 4.0f;

                if (i == title_idx) {
                    // Warm ember halo behind focused item
                    draw_circle_filled(ren, WIN_W * 0.5f, ty + 28.0f, tw * 0.58f,
                                       rgba_f(255, 74, 26, 52), rgba_f(255, 74, 26, 0), 32);
                    f_serif_bold.draw_grad(ren, label, tx, ty, fsz, col_ember_top, col_ember_bot, trk);
                    draw_pennant_cursor(ren, tx + tw + 16.0f, ty + 16.0f, 0.96f);
                } else {
                    f_serif_bold.draw(ren, label, tx, ty, fsz, col_unfoc, trk, false);
                }
            }

            // Bottom description line (parchment serif)
            const std::string& desc = title_items[title_idx].desc;
            float dw = f_serif.measure(desc, 26.0f, 0.5f);
            f_serif.draw(ren, desc, (WIN_W - dw) * 0.5f, 628.0f, 26.0f, col_bright, 0.5f);

            // Subtle reminder pill: all settings live natively in-game
            std::string hint = "All graphics fixes & BayoHook options are configured natively in-game (Options menu)";
            float hw = f_sans.measure(hint, 15.0f);
            f_sans.draw(ren, hint, (WIN_W - hw) * 0.5f, 672.0f, 15.0f, col_sepia);
        }

        // ====================================================================
        // SCREEN 2: FIRST RUN / PATCH SETUP
        // ====================================================================
        else if (screen == Screen::Setup) {
            // Ornate parchment-gold outer frame (56, 48, 1168, 660)
            draw_rect_solid(ren, 66, 58, 1148, 640, rgba_f(10, 3, 4, 155));
            draw_border(ren, 66, 58, 1148, 640, 1.5f, col_gold_line);
            draw_border(ren, 76, 68, 1128, 620, 1.0f, rgba_f(176, 143, 88, 65));

            // Corner crimson jewels & top/bottom gold diamonds
            draw_circle_filled(ren, 96,   88,  5.5f, col_crimson, rgba_f(120, 12, 24, 255), 16);
            draw_circle_filled(ren, 1184, 88,  5.5f, col_crimson, rgba_f(120, 12, 24, 255), 16);
            draw_circle_filled(ren, 96,   668, 5.5f, col_crimson, rgba_f(120, 12, 24, 255), 16);
            draw_circle_filled(ren, 1184, 668, 5.5f, col_crimson, rgba_f(120, 12, 24, 255), 16);
            draw_diamond(ren, 640, 58,  10.0f, col_gold);
            draw_diamond(ren, 640, 698, 10.0f, col_gold);

            // Small icon beside the left heading
            if (icon_tex) {
                SDL_FRect dst{ 120, 96, 58, 58 };
                SDL_RenderTexture(ren, icon_tex, nullptr, &dst);
            }
            f_serif_bold.draw(ren, "SCARBOROUGH PATCHER", 192, 110, 22.0f, col_gold, 2.5f);

            // Left column copy
            f_serif.draw(ren, "Point the launcher", 120, 178, 38.0f, col_bright);
            f_serif.draw(ren, "at your game",       120, 224, 38.0f, col_bright);

            const char* p1[] = {
                "Choose the folder where Steam installed Bayonetta.",
                "Scarborough reads Bayonetta.exe and the data/",
                "archives from it and changes nothing there.",
                "",
#ifdef _WIN32
                "It turns your copy into a native Windows Vulkan 1.3",
#else
                "It turns your copy into a native Linux Vulkan 1.3",
#endif
                "binary once, preserving 1:1 Steamworks support.",
                "",
                "All graphics fixes and BayoHook features live",
                "natively in-game, in the Options menu."
            };
            float py = 292.0f;
            for (const char* line : p1) {
                if (line[0]) f_sans.draw(ren, line, 120, py, 18.0f, rgba_f(203, 183, 144, 255));
                py += (line[0] ? 27.0f : 14.0f);
            }

            // Right column: Game Folder field + Browse
            f_sans.draw(ren, "GAME FOLDER", 640, 158, 13.5f, col_sepia, 2.0f);
            draw_rect_solid(ren, 640, 186, 386, 46, rgba_f(10, 3, 4, 215));
            draw_border(ren, 640, 186, 386, 46, 1.2f, rgba_f(138, 111, 74, 130));
            std::string shown_path = game_dir.empty() ? "(select Bayonetta Steam folder)" : game_dir;
            if (shown_path.size() > 44) shown_path = "..." + shown_path.substr(shown_path.size() - 41);
            f_sans.draw(ren, shown_path, 654, 199, 15.5f, col_parchment);

            // Browse button
            bool hov_browse = hit(r_browse, mx, my);
            draw_rect_vgrad(ren, r_browse.x, r_browse.y, r_browse.w, r_browse.h,
                            hov_browse ? rgba_f(64, 24, 28, 255) : rgba_f(42, 16, 18, 255),
                            rgba_f(23, 7, 8, 255));
            draw_border(ren, r_browse.x, r_browse.y, r_browse.w, r_browse.h, 1.2f,
                        hov_browse ? col_parchment : rgba_f(138, 111, 74, 160));
            float bw = f_serif.measure("Browse", 22.0f);
            f_serif.draw(ren, "Browse", r_browse.x + (r_browse.w - bw) * 0.5f, r_browse.y + 10.0f, 22.0f, col_bright);

            // Validation checklist
            struct CheckRow { bool ok; std::string text; };
            CheckRow rows[5] = {
                { val.exe_ok,   val.exe_msg },
                { val.data_ok,  val.data_msg },
                { val.space_ok, val.space_msg },
                { val.tools_ok, val.tools_msg },
                { val.steam_ok, val.steam_msg },
            };
            float cy = 268.0f;
            for (const auto& cr : rows) {
                draw_diamond(ren, 648.0f, cy + 10.0f, 5.5f, cr.ok ? col_gold : col_crimson);
                f_sans.draw(ren, cr.text, 668.0f, cy, 16.5f, cr.ok ? rgba_f(224, 207, 168, 255) : rgba_f(235, 160, 155, 255));
                cy += 38.0f;
            }

            // Primary "Build the game" button
            bool can_b = val.can_build();
            bool hov_b = hit(r_build, mx, my) && can_b;
            if (can_b) {
                draw_circle_filled(ren, r_build.x + r_build.w * 0.5f, r_build.y + r_build.h * 0.5f, 145.0f,
                                   rgba_f(196, 29, 58, hov_b ? 80 : 48), rgba_f(196, 29, 58, 0), 28);
                draw_rect_vgrad(ren, r_build.x, r_build.y, r_build.w, r_build.h,
                                hov_b ? rgba_f(152, 26, 44, 255) : rgba_f(122, 20, 32, 255),
                                rgba_f(58, 10, 16, 255));
                draw_border(ren, r_build.x, r_build.y, r_build.w, r_build.h, 1.5f, col_crimson);
            } else {
                draw_rect_solid(ren, r_build.x, r_build.y, r_build.w, r_build.h, rgba_f(32, 16, 18, 200));
                draw_border(ren, r_build.x, r_build.y, r_build.w, r_build.h, 1.2f, rgba_f(110, 86, 62, 120));
            }
            const char* btxt = game_is_built ? "Rebuild the game" : "Build the game";
            float btw = f_serif.measure(btxt, 22.0f);
            f_serif.draw(ren, btxt, r_build.x + (r_build.w - btw) * 0.5f, r_build.y + 11.0f, 22.0f,
                         can_b ? rgba_f(255, 255, 255, 255) : col_dim);

            // Back / Quit button
            bool hov_back = hit(r_back, mx, my);
            draw_rect_vgrad(ren, r_back.x, r_back.y, r_back.w, r_back.h,
                            hov_back ? rgba_f(60, 24, 28, 255) : rgba_f(42, 16, 18, 255),
                            rgba_f(23, 7, 8, 255));
            draw_border(ren, r_back.x, r_back.y, r_back.w, r_back.h, 1.2f,
                        hov_back ? col_parchment : rgba_f(138, 111, 74, 160));
            const char* bktxt = game_is_built ? "Back" : "Quit";
            float bkw = f_serif.measure(bktxt, 22.0f);
            f_serif.draw(ren, bktxt, r_back.x + (r_back.w - bkw) * 0.5f, r_back.y + 11.0f, 22.0f, col_parchment);
        }

        // ====================================================================
        // SCREEN 3: LIVE PATCH / BUILD PROGRESS
        // ====================================================================
        else if (screen == Screen::Build) {
            int cur_stage = 0;
            float prog = 0.0f;
            std::string slbl;
            std::string subs[4];
            std::vector<std::string> logs;
            bool fin = false, ok = false, updating = false;
            {
                std::lock_guard<std::mutex> lk(build_st.mtx);
                updating = build_st.updating;
                if (build_st.download_size > 0) {
                    std::error_code ec;
                    const auto got = fs::file_size(build_st.download, ec);
                    if (!ec) {
                        build_st.progress = std::min(0.8f, 0.8f * static_cast<float>(got) / static_cast<float>(build_st.download_size));
                        build_st.stage_subs[0] = std::to_string(got / 1000000) + " of " +
                                                 std::to_string(build_st.download_size / 1000000) + " MB";
                    }
                }
                cur_stage = build_st.stage;
                prog = build_st.progress;
                slbl = build_st.stage_label;
                for (int i = 0; i < 4; ++i) subs[i] = build_st.stage_subs[i];
                logs.assign(build_st.log_lines.begin(), build_st.log_lines.end());
                fin = build_st.finished;
                ok = build_st.succeeded;
            }

            // Left: progress ring (centered at 330, 340, R=165)
            const float scx = 330.0f, scy = 340.0f;
            draw_circle_filled(ren, scx, scy, 160.0f, rgba_f(14, 4, 5, 240), rgba_f(14, 4, 5, 232), 72);
            draw_arc_ring(ren, scx, scy, 153.0f, 165.0f, 1.0f, rgba_f(58, 26, 18, 230), rgba_f(58, 26, 18, 230), 96);
            draw_arc_ring(ren, scx, scy, 151.0f, 167.0f, prog,
                          rgba_f(255, 227, 154, 90), rgba_f(226, 50, 26, 90), 96);
            draw_arc_ring(ren, scx, scy, 153.0f, 165.0f, prog, col_ember_top, col_ember_bot, 96);

            int pct_i = static_cast<int>(std::round(prog * 100.0f));
            std::string pct_s = std::to_string(pct_i) + "%";
            float pw = f_serif.measure(pct_s, 72.0f);
            f_serif.draw(ren, pct_s, scx - pw * 0.5f, scy - 50.0f, 72.0f, col_bright);
            float lw = f_sans.measure(slbl, 16.0f, 2.5f);
            f_sans.draw(ren, slbl, scx - lw * 0.5f, scy + 32.0f, 16.0f, col_sepia, 2.5f);

            // Right: 4 Roman-numeral build stages
            const char* roman[4] = { "I", "II", "III", "IV" };
            const char* build_names[4] = {
                "Verify Steam copy",
                "Build static recompiler",
                "Lift Bayonetta.exe",
                "Compile native binary"
            };
            const char* update_names[4] = {
                "Download the update",
                "Check the download",
                "Unpack the new files",
                "Install and restart"
            };
            const char* const* names = updating ? update_names : build_names;
            for (int i = 0; i < 4; ++i) {
                float sy = 132.0f + i * 62.0f;
                bool is_done = (i < cur_stage);
                bool is_now  = (i == cur_stage && !fin);
                SDL_FColor c_main = is_now ? rgba_f(255, 255, 255, 255) :
                                    is_done ? rgba_f(203, 183, 144, 255) : col_dim;
                float nw = f_serif_bold.measure(roman[i], 20.0f);
                f_serif_bold.draw(ren, roman[i], 676.0f - nw, sy + 6.0f, 20.0f, is_done ? col_gold : c_main);
                f_serif.draw(ren, names[i], 698.0f, sy, 29.0f, c_main);
                float subw = f_sans.measure(subs[i], 15.5f);
                f_sans.draw(ren, subs[i], 1180.0f - subw, sy + 9.0f, 15.5f, is_now ? col_parchment : col_sepia);
            }

            // Live monospace log panel
            draw_rect_solid(ren, 640, 404, 540, 224, rgba_f(10, 3, 4, 222));
            draw_border(ren, 640, 404, 540, 224, 1.0f, rgba_f(138, 111, 74, 100));
            float ly = 416.0f;
            int max_lines = 9;
            int start_l = std::max(0, static_cast<int>(logs.size()) - max_lines);
            for (int i = start_l; i < static_cast<int>(logs.size()); ++i) {
                std::string ln = logs[i];
                if (ln.size() > 62) ln = ln.substr(0, 59) + "...";
                SDL_FColor lc = (ln.find("error") != std::string::npos || ln.find("FAILED") != std::string::npos)
                                    ? rgba_f(255, 118, 96, 255)
                                    : (ln.find("[done]") != std::string::npos)
                                          ? col_ember_top
                                          : rgba_f(191, 169, 132, 240);
                f_mono.draw(ren, ln, 654.0f, ly, 13.5f, lc, 0.0f, false);
                ly += 22.0f;
            }

            // Post-build action buttons
            if (fin) {
                if (ok) {
                    bool hl = hit(r_launch, mx, my);
                    draw_rect_vgrad(ren, r_launch.x, r_launch.y, r_launch.w, r_launch.h,
                                    hl ? rgba_f(152, 26, 44, 255) : rgba_f(122, 20, 32, 255),
                                    rgba_f(58, 10, 16, 255));
                    draw_border(ren, r_launch.x, r_launch.y, r_launch.w, r_launch.h, 1.5f, col_crimson);
                    float tw = f_serif.measure("Launch Bayonetta", 22.0f);
                    f_serif.draw(ren, "Launch Bayonetta", r_launch.x + (r_launch.w - tw) * 0.5f, r_launch.y + 10.0f, 22.0f, rgba_f(255, 255, 255, 255));
                }
                bool ht = hit(r_to_title, mx, my);
                draw_rect_vgrad(ren, r_to_title.x, r_to_title.y, r_to_title.w, r_to_title.h,
                                ht ? rgba_f(60, 24, 28, 255) : rgba_f(42, 16, 18, 255),
                                rgba_f(23, 7, 8, 255));
                draw_border(ren, r_to_title.x, r_to_title.y, r_to_title.w, r_to_title.h, 1.2f,
                            ht ? col_parchment : rgba_f(138, 111, 74, 160));
                const char* tlbl = ok || updating ? "Title Screen" : "Back to Setup";
                float tw = f_serif.measure(tlbl, 21.0f);
                f_serif.draw(ren, tlbl, r_to_title.x + (r_to_title.w - tw) * 0.5f, r_to_title.y + 11.0f, 21.0f, col_parchment);
            }
        }

        // ====================================================================
        // BOTTOM FOOTER BAR (All screens)
        // ====================================================================
        draw_rect_vgrad(ren, 0, WIN_H - 64, WIN_W, 64, rgba_f(0, 0, 0, 0), rgba_f(0, 0, 0, 150));
        f_sans.draw(ren, "Scarborough " SCARBOROUGH_VERSION "  |  Bayonetta (Steam)  |  Vulkan 1.3  |  Native Steamworks",
                    48.0f, WIN_H - 40.0f, 15.0f, col_sepia);

        // Keycap legend [Enter] Ok  [Esc] Back
        auto draw_keycap = [&](float x, const char* key, const char* action) -> float {
            float kw = f_sans.measure(key, 14.5f) + 20.0f;
            draw_rect_vgrad(ren, x, WIN_H - 46.0f, kw, 28.0f, rgba_f(106, 103, 96, 255), rgba_f(60, 58, 54, 255));
            draw_border(ren, x, WIN_H - 46.0f, kw, 28.0f, 1.0f, rgba_f(138, 134, 124, 255));
            f_sans.draw(ren, key, x + 10.0f, WIN_H - 40.0f, 14.5f, rgba_f(232, 228, 220, 255), 0.0f, false);
            f_serif.draw(ren, action, x + kw + 10.0f, WIN_H - 46.0f, 23.0f, col_parchment);
            return x + kw + 10.0f + f_serif.measure(action, 23.0f) + 28.0f;
        };
        float kx = WIN_W - 290.0f;
        if (screen == Screen::Title) draw_keycap(kx - 110.0f, "I", "Icon");
        kx = draw_keycap(kx, "Enter", "Ok");
        draw_keycap(kx, "Esc", screen == Screen::Title ? "Quit" : "Back");

        SDL_RenderPresent(ren);
        ++frame_no;

        if (!shot_screen.empty() && frame_no >= 2) {
            SDL_Surface* surf = SDL_RenderReadPixels(ren, nullptr);
            if (surf) {
                SDL_Surface* conv = SDL_ConvertSurface(surf, SDL_PIXELFORMAT_RGBA32);
                if (conv) {
                    uint8_t* px = static_cast<uint8_t*>(conv->pixels);
                    for (int y = 0; y < conv->h; ++y) {
                        uint8_t* row = px + static_cast<size_t>(y) * conv->pitch;
                        for (int x = 0; x < conv->w; ++x) row[x * 4 + 3] = 255;
                    }
                    save_png_rgba(shot_out, conv->w, conv->h, px, conv->pitch);
                    SDL_DestroySurface(conv);
                }
                SDL_DestroySurface(surf);
            }
            running = false;
        }
    }

    build_st.cancel_req.store(true);
    {
        // don't keep the player waiting for a download they closed the window on. The lock keeps the update from
        // reaching the install step, which has to finish once it has started.
        std::lock_guard<std::mutex> lk(build_st.mtx);
        if (build_st.updating && build_st.running && build_st.stage < 3) std::_Exit(0);
    }
    if (build_thread.joinable()) build_thread.join();

    if (logo_tex) SDL_DestroyTexture(logo_tex);
    if (intro.atlas) SDL_DestroyTexture(intro.atlas);
    if (intro.sprig) SDL_DestroyTexture(intro.sprig);
    if (icon_tex) SDL_DestroyTexture(icon_tex);
    if (f_serif_bold.tex) SDL_DestroyTexture(f_serif_bold.tex);
    if (f_serif.tex) SDL_DestroyTexture(f_serif.tex);
    if (f_sans.tex) SDL_DestroyTexture(f_sans.tex);
    if (f_mono.tex) SDL_DestroyTexture(f_mono.tex);
    if (ft) FT_Done_FreeType(ft);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    if (restart) restart_launcher(root);
    return 0;
}

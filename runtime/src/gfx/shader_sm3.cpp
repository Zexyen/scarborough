#include "shader_sm3.h"
#include "scarborough/platform.h"

#include <shaderc/shaderc.hpp>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>

namespace scarborough {

namespace {

uint32_t reg_type_from_param(uint32_t p) {
    return ((p >> 28) & 0x7u) | ((p >> 8) & 0x18u);
}

uint32_t reg_num_from_param(uint32_t p) {
    return p & 0x7FFu;
}

int canonical_varying_slot(uint8_t usage, uint8_t idx) {
    switch (usage) {
        case 5:  // D3DDECLUSAGE_TEXCOORD
            return (idx < 10) ? static_cast<int>(idx) : 15;
        case 10: // D3DDECLUSAGE_COLOR
            return (idx < 2) ? (10 + static_cast<int>(idx)) : 15;
        case 3:  // D3DDECLUSAGE_NORMAL
            return 12;
        case 6:  // D3DDECLUSAGE_TANGENT
            return 13;
        case 11: // D3DDECLUSAGE_FOG
            return 14;
        default:
            return 15;
    }
}

std::string write_mask_str(uint32_t dst) {
    uint32_t m = (dst >> 16) & 0xFu;
    if (m == 0xF || m == 0) return "";
    std::string s = ".";
    if (m & 1) s += 'x';
    if (m & 2) s += 'y';
    if (m & 4) s += 'z';
    if (m & 8) s += 'w';
    return s;
}

int mask_count(uint32_t dst) {
    uint32_t m = (dst >> 16) & 0xFu;
    if (m == 0) return 4;
    return std::popcount(m);
}

std::string swizzle_str(uint32_t src, uint32_t dst_mask = 0xFu) {
    static const char ch[4] = { 'x', 'y', 'z', 'w' };
    uint32_t sw = (src >> 16) & 0xFFu;
    uint32_t c0 = (sw >> 0) & 3;
    uint32_t c1 = (sw >> 2) & 3;
    uint32_t c2 = (sw >> 4) & 3;
    uint32_t c3 = (sw >> 6) & 3;
    std::string s = ".";
    if (dst_mask == 0 || dst_mask == 0xF) {
        s += ch[c0]; s += ch[c1]; s += ch[c2]; s += ch[c3];
    } else {
        if (dst_mask & 1) s += ch[c0];
        if (dst_mask & 2) s += ch[c1];
        if (dst_mask & 4) s += ch[c2];
        if (dst_mask & 8) s += ch[c3];
    }
    return s;
}

// One statement per element, '#' standing for the index. A GLSL loop over a register array leaves a variable
// index in the SPIR-V, and then the array stays in memory for every pixel unless the driver unrolls the loop
// itself. Constant indices let the optimiser turn each register into a plain value.
std::string unrolled(int n, const std::string& stmt) {
    std::string out;
    for (int k = 0; k < n; ++k) {
        out += ' ';
        for (char ch : stmt) {
            if (ch == '#') out += std::to_string(k);
            else out += ch;
        }
    }
    return out;
}

std::string rel_offset_expr(uint32_t rel_tok) {
    if (rel_tok == 0) return "a0.x";
    uint32_t rt = reg_type_from_param(rel_tok);
    if (rt == 15) return "aL"; // D3DSPR_LOOP
    static const char ch[4] = { 'x', 'y', 'z', 'w' };
    uint32_t c0 = (rel_tok >> 16) & 3u;
    return std::string("a0.") + ch[c0];
}

std::string reg_name(bool is_ps, uint32_t rtype, uint32_t rnum, bool rel_addr, uint32_t rel_tok) {
    switch (rtype) {
        case 0:  // TEMP
        case 16: // TEMPFLOAT16
            return "r[" + std::to_string(rnum & 31) + "]";
        case 1:  // INPUT
            if (is_ps) {
                if (rel_addr) return "v_in[clamp(" + std::to_string(rnum) + " + " + rel_offset_expr(rel_tok) + ", 0, 15)]";
                return "v_in[" + std::to_string(rnum & 15) + "]";
            }
            return "a_in_" + std::to_string(rnum & 15);
        case 2:  // CONST
            // Relative reads go through c_rel(): the constant buffer with the shader's DEF constants on top, as in
            // D3D9. Through the local copy, a variable index keeps all 256 constants copied for every vertex.
            if (rel_addr) return "c_rel(" + std::to_string(rnum) + " + " + rel_offset_expr(rel_tok) + ")";
            return "c[" + std::to_string(rnum & 255) + "]";
        case 3:  // ADDR (VS) / TEXTURE (PS)
            return is_ps ? ("v_tex[" + std::to_string(rnum & 15) + "]") : "a0";
        case 4:  // RASTOUT (VS): 0=oPos, 1=oFog, 2=oPts
            if (rnum == 0) return "oPos";
            if (rnum == 1) return "oFog";
            return "oPts";
        case 5:  // ATTROUT (VS): oD0/oD1
            return "oD[" + std::to_string(rnum & 1) + "]";
        case 6:  // TEXCRDOUT / OUTPUT (SM3 o0..o11)
            return is_ps ? ("oC[" + std::to_string(rnum & 3) + "]") : ("oOut[" + std::to_string(rnum & 15) + "]");
        case 7:  // CONSTINT
            return "ci[" + std::to_string(rnum & 15) + "]";
        case 8:  // COLOROUT (PS oC0..oC3)
            return "oC[" + std::to_string(rnum & 3) + "]";
        case 9:  // DEPTHOUT
            return "oDepth";
        case 10: // SAMPLER
            return "s" + std::to_string(rnum & 15);
        case 14: // CONSTBOOL
            return "cb[" + std::to_string(rnum & 15) + "]";
        case 15: // LOOP
            return "ivec4(aL)";
        case 17: // MISCTYPE (vPos=0, vFace=1)
            return (rnum == 0) ? "vec4(gl_FragCoord.xy - vec2(0.5), 0.0, 0.0)"
                               : "vec4(gl_FrontFacing ? 1.0 : -1.0)";
        case 19: // PREDICATE
            return "p0";
        default:
            return "r[0]";
    }
}

std::string format_src(bool is_ps, uint32_t tok, bool rel, uint32_t rel_tok, uint32_t mask_hint = 0xFu) {
    uint32_t rt = reg_type_from_param(tok);
    uint32_t rn = reg_num_from_param(tok);
    uint32_t mod = (tok >> 24) & 0xFu;
    std::string base = reg_name(is_ps, rt, rn, rel, rel_tok);
    std::string sw = swizzle_str(tok, mask_hint);
    std::string expr = base + sw;
    switch (mod) {
        case 1:  expr = "(-" + expr + ")"; break;
        case 2:  expr = "(" + expr + " - 0.5)"; break;
        case 3:  expr = "(-(" + expr + " - 0.5))"; break;
        case 4:  expr = "(" + expr + " * 2.0 - 1.0)"; break;
        case 5:  expr = "(-(" + expr + " * 2.0 - 1.0))"; break;
        case 6:  expr = "(1.0 - " + expr + ")"; break;
        case 7:  expr = "(" + expr + " * 2.0)"; break;
        case 8:  expr = "(-(" + expr + " * 2.0))"; break;
        case 11: expr = "abs(" + expr + ")"; break;
        case 12: expr = "(-abs(" + expr + "))"; break;
        default: break;
    }
    return expr;
}

std::string wrap_sat(uint32_t dst_tok, const std::string& expr) {
    uint32_t mod = (dst_tok >> 20) & 0xFu;
    if (mod & 1u) {
        return "clamp(" + expr + ", 0.0, 1.0)";
    }
    return expr;
}

std::string fmt_float(float v) {
    if (!std::isfinite(v)) return "0.0";
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.9g", static_cast<double>(v));
    std::string s(buf);
    if (s.find('.') == std::string::npos && s.find('e') == std::string::npos && s.find('E') == std::string::npos) {
        s += ".0";
    }
    return s;
}

uint64_t fnv1a_64(const void* data, size_t len, uint64_t seed = 14695981039346656037ull) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

std::filesystem::path get_spirv_cache_dir() {
    static std::filesystem::path dir = []() {
        std::filesystem::path d = platform_cache_dir() / "spirv";
        std::error_code ec;
        std::filesystem::create_directories(d, ec);
        return d;
    }();
    return dir;
}

std::vector<uint32_t> compile_glsl_to_spirv_cached(const std::string& glsl, bool is_ps) {
    // Version salt in hash so translator updates cleanly invalidate old cache entries
    static const char kSalt[] = "scarborough-vk-spv-v1:";
    uint64_t h = fnv1a_64(kSalt, sizeof(kSalt) - 1);
    uint8_t stage_b = is_ps ? 1 : 0;
    h = fnv1a_64(&stage_b, 1, h);
    h = fnv1a_64(glsl.data(), glsl.size(), h);

    char fname[48];
    std::snprintf(fname, sizeof(fname), "%c_%016llx.spv", is_ps ? 'f' : 'v', static_cast<unsigned long long>(h));
    auto cache_path = get_spirv_cache_dir() / fname;

    // Fast path: load cached SPIR-V from disk
    {
        std::ifstream ifs(cache_path, std::ios::binary | std::ios::ate);
        if (ifs) {
            auto sz = ifs.tellg();
            if (sz > 16 && (sz % 4) == 0) {
                std::vector<uint32_t> words(static_cast<size_t>(sz) / 4);
                ifs.seekg(0);
                if (ifs.read(reinterpret_cast<char*>(words.data()), sz) && words[0] == 0x07230203u) {
                    return words;
                }
            }
        }
    }

    static std::mutex s_comp_mtx;
    static shaderc::Compiler s_compiler;
    shaderc::CompileOptions opts;
    opts.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    opts.SetOptimizationLevel(shaderc_optimization_level_performance);

    std::vector<uint32_t> spirv;
    {
        std::lock_guard<std::mutex> lk(s_comp_mtx);
        auto res = s_compiler.CompileGlslToSpv(
            glsl,
            is_ps ? shaderc_glsl_fragment_shader : shaderc_glsl_vertex_shader,
            is_ps ? "sm3_ps.frag" : "sm3_vs.vert",
            opts);
        if (res.GetCompilationStatus() != shaderc_compilation_status_success) {
            static int err_cnt = 0;
            if (++err_cnt <= 12) {
                std::fprintf(stderr, "[scarborough SPIR-V] %s compile err: %s\n",
                             is_ps ? "PS" : "VS", res.GetErrorMessage().c_str());
            }
            return {};
        }
        spirv.assign(res.cbegin(), res.cend());
    }

    // Persist to disk atomically (tmp + rename)
    if (!spirv.empty()) {
        auto tmp_path = cache_path;
        tmp_path += ".tmp";
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (ofs) {
            ofs.write(reinterpret_cast<const char*>(spirv.data()), static_cast<std::streamsize>(spirv.size() * 4));
            ofs.close();
            std::error_code ec;
            std::filesystem::rename(tmp_path, cache_path, ec);
        }
    }
    return spirv;
}

} // namespace

// The game's shadow receiver shaders test five shadow map texels in a cross and blend them with weights built
// for another map size, which leaves hard, stepped shadow edges at any resolution. The console versions have
// soft edges. Such a shader is recognised by its shape (five shadow map samples on sampler 14, then a branch
// that leaves the shadow amount in r1.z) and that amount is replaced with kShadowSoftGlsl below. The shader
// goes on to discard below 0.5 and to scale by (amount - 0.5), so the soft amount is mapped onto 0.5..1.
static bool soften_shadow_receiver(std::string& body) {
    size_t taps = 0;
    for (size_t p = body.find("texture(u_tex_14"); p != std::string::npos; p = body.find("texture(u_tex_14", p + 1)) ++taps;
    const size_t els = body.find("  } else {\n");
    if (taps != 5 || els == std::string::npos || body.find("  } else {\n", els + 1) != std::string::npos) return false;
    const size_t prev = body.rfind('\n', els - 2);
    const size_t end = body.find("\n  }\n", els);
    if (prev == std::string::npos || end == std::string::npos || body.compare(prev + 1, 11, "  r[1].z = ") != 0) return false;
    // The game's filter discards a pixel with no shadow on it, and this draw writes depth: without the discard
    // it hides what is drawn later inside the shadow map's square (the glowing ground of the Jubileus arena).
    body.insert(end + 5, "  r[1].z = sc_soft_shadow(v_in[1], c[43].y);\n  if (r[1].z <= 0.0) discard;\n  r[1].z = 0.5 + 0.5 * r[1].z;\n");
    return true;
}

// A box filter over the shadow map with bilinear edges, so the amount changes smoothly as the point moves.
// n * n gathers cover 2n * 2n texels for a box 2n - 1 texels wide, about 1.5 texels of a 1024 map: wider than
// that and the thin lines in the butterfly wings of the player's shadow fade away.
// shortcut: at most 4 x 4 gathers, so a map larger than 4096 gets a narrower edge; raise the cap if one shows up.
// The blur passes step their taps by N / c194, and above 720p the runtime reports a 720p-equivalent c194 so
// the blur keeps its width (see d3d9.cpp). The taps are then several pixels apart on a full resolution
// picture, and sharp edges come back as faint copies (lines on faces at 4K). On those draws ps_alpha_test.w
// is the render height / 720, and each tap reads an average two 720p pixels wide instead. One 720p pixel was
// not enough: the lower rim of Bayonetta's glasses still came back as thin lines on her cheeks.
static const char* kBlurTapGlsl = R"(vec4 sc_tap(sampler2D s, vec2 uv) {
  if (ps_alpha_test.w <= 1.0) return texture(s, uv);
  vec2 d = (2.0 / 3.0) / ps_c[194].xy;
  vec4 a = vec4(0.0);
  for (int i = -1; i <= 1; ++i) for (int j = -1; j <= 1; ++j) a += textureLod(s, uv + vec2(i, j) * d, 0.0);
  return a / 9.0;
}
)";

// The tone map pass looks each colour channel up in a 256 entry curve with point sampling, which throws a 16-bit
// picture (Colour Depth) back to 256 steps, and then brightens the result, so the steps spread into visible bands.
// Interpolate between the entries instead. An exact 8-bit colour still lands on its own entry.
static const char* kToneCurveGlsl = R"(vec4 sc_curve(sampler2D s, vec2 uv) {
  int last = textureSize(s, 0).x - 1;
  float x = clamp(uv.x, 0.0, 1.0) * float(last);
  int i = int(x);
  return mix(texelFetch(s, ivec2(i, 0), 0), texelFetch(s, ivec2(min(i + 1, last), 0), 0), x - float(i));
}
)";

// MSAA only smooths the edges of triangles, and leaves and grass are pictures cut out of large triangles by their
// alpha, so their edges stay hard and flicker as the camera moves. Turn the distance to the cut, in pixels, into
// the share of samples the pixel keeps, so Anti-Aliasing covers these edges too.
static const char* kCutoutGlsl = R"(void sc_cutout(float a) {
  float n = ps_cutout_aa.x;
  float keep = floor(clamp(a / max(fwidth(a), 1e-5) + 0.5, 0.0, 1.0) * n + 0.5);
  if (n > 0.0 ? keep < 1.0 : a < 0.0) discard;
  if (n > 0.0) gl_SampleMask[0] &= (1 << int(keep)) - 1;
}
)";

// All nine DoF pixel shaders (filter08_0..4, filtershadow_1..4) add +0.5 / c194 to their point-sampled
// depth reads (u_tex_1), even though u_tex_0 and u_tex_1 share the same pixel grid. Combined with the
// quad's +0.5/W UV offset and 720p-equivalent c194, that shifts the DoF mask 1 px left/up at 720p and
// 3 px at 4K. Cancel +0.5 / c194 here after removing the quad's +0.5/W bias from v_in[0].xy.
static const char* kDofDepthGlsl = R"(vec4 sc_dof_depth(sampler2D s, vec2 uv) {
  return texture(s, uv - 0.5 / max(ps_c[194].xy, vec2(1.0)));
}
)";

// filter08_1..4 sample the centre colour pixel at v_in[0].xy - 0.5 / c194 to undo the quad's +0.5/W bias.
// Once v_in[0].xy is centred on the texel, drop that subtraction so the centre tap stays at (0, 0) instead
// of shifting right/down by 0.5 / c194 (1.5 px at 4K).
static void fix_dof_center_tap(std::string& body) {
    const std::string needle = ".xy = ((-r[";
    for (size_t p = body.find(needle); p != std::string::npos; p = body.find(needle, p + 1)) {
        size_t d = p + needle.size();
        size_t d_end = d;
        while (d_end < body.size() && body[d_end] >= '0' && body[d_end] <= '9') ++d_end;
        const std::string tail = "].xy) + v_in[0].xy);\n";
        if (d_end > d && body.compare(d_end, tail.size(), tail) == 0) {
            const size_t expr_start = p + 6; // start of "((-r["
            const size_t expr_len = (d_end + tail.size() - 2) - expr_start; // up to before ";\n"
            body.replace(expr_start, expr_len, "v_in[0].xy");
        }
    }
}

static void replace_all(std::string& str, const std::string& from, const std::string& to) {
    for (size_t p = str.find(from); p != std::string::npos; p = str.find(from, p + to.size())) str.replace(p, from.size(), to);
}

static const char* kShadowSoftGlsl = R"(float sc_soft_shadow(vec4 sp, float bias) {
  vec2 size = vec2(textureSize(u_tex_14, 0));
  float recv = 1.0 - sp.z / sp.w + bias;
  int n = clamp(int(size.x / 1024.0 + 0.5), 1, 4);
  vec2 t = (sp.xy / sp.w * vec2(0.5, -0.5) + 0.5) * size - 0.5;
  vec2 f = fract(t);
  vec2 base = floor(t) - float(n - 1);
  float sum = 0.0;
  for (int j = 0; j < n; ++j) {
    for (int i = 0; i < n; ++i) {
      vec4 d = textureGather(u_tex_14, (base + vec2(2 * i + 1, 2 * j + 1)) / size, 0);
      vec4 s = vec4(greaterThan(d, vec4(recv)));
      float wl = (i == 0) ? 1.0 - f.x : 1.0, wr = (i == n - 1) ? f.x : 1.0;
      float wt = (j == 0) ? 1.0 - f.y : 1.0, wb = (j == n - 1) ? f.y : 1.0;
      sum += s.w * wl * wt + s.z * wr * wt + s.x * wl * wb + s.y * wr * wb;
    }
  }
  float w = float(2 * n - 1);
  return sum / (w * w);
}
)";

TranslatedShader translate_d3d9_shader_to_spirv(const uint32_t* tokens) {
    TranslatedShader out;
    if (!tokens) return out;

    uint32_t ver = tokens[0];
    uint32_t type_magic = (ver >> 16) & 0xFFFFu;
    uint32_t major = (ver >> 8) & 0xFFu;
    out.is_pixel = (type_magic == 0xFFFFu);
    bool is_ps = out.is_pixel;

    std::ostringstream body;
    std::ostringstream defs;
    std::ostringstream rel_defs; // the same DEF constants, as the early returns of c_rel()
    std::set<uint32_t> used_samplers;
    int pos_out_idx = -1;
    bool writes_depth = false;
    bool alpha_cutout = false;
    uint32_t color_out_mask = 0;

    size_t i = 1;
    while (i < 65536) {
        uint32_t op_tok = tokens[i++];
        uint32_t op = op_tok & 0xFFFFu;
        if (op == 0xFFFFu) break; // D3DSIO_END

        if (op == 0xFFFEu) { // COMMENT
            uint32_t dwords = (op_tok >> 16) & 0x7FFFu;
            i += dwords;
            continue;
        }
        if (op == 0xFFFDu) continue; // PHASE

        uint32_t len = (op_tok >> 24) & 0xFu;
        size_t next_i = (len > 0) ? (i + len) : i;

        if (op == 0) { // NOP
            i = next_i; continue;
        }
        if (op == 31) { // DCL
            if (len >= 2) {
                uint32_t usage_tok = tokens[i];
                uint32_t dst_tok   = tokens[i + 1];
                uint32_t rt = reg_type_from_param(dst_tok);
                uint32_t rn = reg_num_from_param(dst_tok);
                uint8_t usage = static_cast<uint8_t>(usage_tok & 0x1Fu);
                uint8_t uidx  = static_cast<uint8_t>((usage_tok >> 16) & 0xFu);
                if (rt == 1) { // INPUT (VS vN or PS vN)
                    out.inputs.push_back({ static_cast<uint8_t>(rn & 15), usage, uidx });
                    if (!is_ps) out.input_mask |= (1u << (rn & 15));
                } else if (rt == 3 && is_ps) { // SM2 PS texture coord tN
                    out.inputs.push_back({ static_cast<uint8_t>(rn & 15), 5 /*TEXCOORD*/, static_cast<uint8_t>(rn & 15) });
                } else if (rt == 6 && !is_ps) { // SM3 VS output oN
                    out.outputs.push_back({ static_cast<uint8_t>(rn & 15), usage, uidx });
                    if (usage == 0 && uidx == 0) pos_out_idx = static_cast<int>(rn & 15);
                } else if (rt == 10) { // SAMPLER sN
                    uint32_t sidx = rn & 15;
                    used_samplers.insert(sidx);
                    out.sampler_mask |= (1u << sidx);
                    uint32_t stype = (usage_tok >> 27) & 0xFu;
                    if (stype == 3)      out.sampler_dim[sidx] = SamplerDim::Cube;
                    else if (stype == 4) out.sampler_dim[sidx] = SamplerDim::Tex3D;
                    else                 out.sampler_dim[sidx] = SamplerDim::Tex2D;
                }
            }
            i = next_i; continue;
        }
        if (op == 81) { // DEF cN, f0, f1, f2, f3
            if (len >= 5) {
                uint32_t rn = reg_num_from_param(tokens[i]) & 255;
                float f[4];
                std::memcpy(f, &tokens[i + 1], 16);
                defs << "  c[" << rn << "] = vec4(" << fmt_float(f[0]) << ", " << fmt_float(f[1])
                     << ", " << fmt_float(f[2]) << ", " << fmt_float(f[3]) << ");\n";
                rel_defs << "  if (i == " << rn << ") return vec4(" << fmt_float(f[0]) << ", " << fmt_float(f[1])
                         << ", " << fmt_float(f[2]) << ", " << fmt_float(f[3]) << ");\n";
            }
            i = next_i; continue;
        }
        if (op == 48) { // DEFI iN, x, y, z, w
            if (len >= 5) {
                uint32_t rn = reg_num_from_param(tokens[i]) & 15;
                int32_t iv[4];
                std::memcpy(iv, &tokens[i + 1], 16);
                defs << "  ci[" << rn << "] = ivec4(" << iv[0] << ", " << iv[1] << ", " << iv[2] << ", " << iv[3] << ");\n";
            }
            i = next_i; continue;
        }
        if (op == 47) { // DEFB bN, val
            if (len >= 2) {
                uint32_t rn = reg_num_from_param(tokens[i]) & 15;
                defs << "  cb[" << rn << "] = " << (tokens[i + 1] ? 1 : 0) << ";\n";
            }
            i = next_i; continue;
        }

        // Parse destination, optional predicate, and sources (including relative address tokens)
        uint32_t dst_tok = 0, dst_rel_tok = 0;
        bool dst_rel = false;
        uint32_t srcs[4] = {};
        uint32_t src_rel_tok[4] = {};
        bool src_rel[4] = {};
        int nsrc = 0;

        bool has_dst = !(op == 25 /*CALL*/ || op == 26 /*CALLNZ*/ || op == 27 /*LOOP*/
                      || op == 28 /*RET*/  || op == 29 /*ENDLOOP*/ || op == 30 /*LABEL*/
                      || op == 38 /*REP*/  || op == 39 /*ENDREP*/
                      || op == 40 /*IF*/   || op == 41 /*IFC*/ || op == 42 /*ELSE*/ || op == 43 /*ENDIF*/
                      || op == 44 /*BREAK*/|| op == 45 /*BREAKC*/ || op == 65 /*TEXKILL*/ || op == 96 /*BREAKP*/);
        bool predicated = (op_tok & (1u << 28)) != 0;

        size_t p = i;
        if (has_dst && p < next_i) {
            dst_tok = tokens[p++];
            if ((dst_tok & (1u << 13)) && p < next_i) { dst_rel = true; dst_rel_tok = tokens[p++]; }
        }
        if (predicated && p < next_i) {
            ++p; // skip predicate token for now (rarely used in SM3)
        }
        while (p < next_i && nsrc < 4) {
            uint32_t st = tokens[p++];
            bool rel = false;
            uint32_t rtok = 0;
            if ((st & (1u << 13)) && p < next_i) { rel = true; rtok = tokens[p++]; }
            srcs[nsrc] = st;
            src_rel[nsrc] = rel;
            src_rel_tok[nsrc] = rtok;
            if (!is_ps && reg_type_from_param(st) == 1) {
                out.input_mask |= (1u << (reg_num_from_param(st) & 15));
            }
            ++nsrc;
        }

        uint32_t dmask = (dst_tok >> 16) & 0xFu;
        if (dmask == 0) dmask = 0xFu;
        int dcnt = mask_count(dst_tok);
        uint32_t drt = reg_type_from_param(dst_tok);
        uint32_t drn = reg_num_from_param(dst_tok);
        if (has_dst && drt == 9) writes_depth = true;
        if (has_dst && is_ps && (drt == 8 || drt == 6)) color_out_mask |= (1u << (drn & 3));

        std::string dst_r = reg_name(is_ps, drt, drn, dst_rel, dst_rel_tok);
        std::string dst_m = write_mask_str(dst_tok);
        std::string dst_lhs = dst_r + dst_m;

        auto s = [&](int idx, uint32_t mask = 0xFu) -> std::string {
            return format_src(is_ps, srcs[idx], src_rel[idx], src_rel_tok[idx], mask);
        };
        auto vec_cast = [&](const std::string& scalar_expr) -> std::string {
            if (dcnt == 1) return scalar_expr;
            return "vec" + std::to_string(dcnt) + "(" + scalar_expr + ")";
        };

        switch (op) {
            case 1: // MOV
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, s(0, dmask)) << ";\n";
                break;
            case 2: // ADD
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "(" + s(0, dmask) + " + " + s(1, dmask) + ")") << ";\n";
                break;
            case 3: // SUB
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "(" + s(0, dmask) + " - " + s(1, dmask) + ")") << ";\n";
                break;
            case 4: // MAD
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "(" + s(0, dmask) + " * " + s(1, dmask) + " + " + s(2, dmask) + ")") << ";\n";
                break;
            case 5: // MUL
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "(" + s(0, dmask) + " * " + s(1, dmask) + ")") << ";\n";
                break;
            case 6: // RCP
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, vec_cast("(1.0 / (" + s(0, 1) + " == 0.0 ? 1e-20 : " + s(0, 1) + "))")) << ";\n";
                break;
            case 7: // RSQ
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, vec_cast("inversesqrt(max(abs(" + s(0, 1) + "), 1e-20))")) << ";\n";
                break;
            case 8: // DP3
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, vec_cast("dot(" + s(0, 7) + ", " + s(1, 7) + ")")) << ";\n";
                break;
            case 9: // DP4
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, vec_cast("dot(" + s(0, 0xF) + ", " + s(1, 0xF) + ")")) << ";\n";
                break;
            case 10: // MIN
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "min(" + s(0, dmask) + ", " + s(1, dmask) + ")") << ";\n";
                break;
            case 11: // MAX
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "max(" + s(0, dmask) + ", " + s(1, dmask) + ")") << ";\n";
                break;
            case 12: // SLT
                body << "  " << dst_lhs << " = " << (dcnt == 1 ? "((" + s(0, dmask) + " < " + s(1, dmask) + ") ? 1.0 : 0.0)"
                                                               : "vec" + std::to_string(dcnt) + "(lessThan(" + s(0, dmask) + ", " + s(1, dmask) + "))") << ";\n";
                break;
            case 13: // SGE
                body << "  " << dst_lhs << " = " << (dcnt == 1 ? "((" + s(0, dmask) + " >= " + s(1, dmask) + ") ? 1.0 : 0.0)"
                                                               : "vec" + std::to_string(dcnt) + "(greaterThanEqual(" + s(0, dmask) + ", " + s(1, dmask) + "))") << ";\n";
                break;
            case 14: // EXP
            case 78: // EXPP
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, vec_cast("exp2(" + s(0, 1) + ")")) << ";\n";
                break;
            case 15: // LOG
            case 79: // LOGP
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, vec_cast("log2(max(abs(" + s(0, 1) + "), 1e-20))")) << ";\n";
                break;
            case 16: // LIT
                body << "  { vec4 _l = " << s(0, 0xF) << "; float _sp = (_l.x > 0.0 && _l.y > 0.0) ? pow(_l.y, clamp(_l.w, -128.0, 128.0)) : 0.0; "
                     << dst_lhs << " = vec4(1.0, max(_l.x, 0.0), _sp, 1.0)" << dst_m << "; }\n";
                break;
            case 17: // DST
                body << "  { vec4 _d0 = " << s(0, 0xF) << "; vec4 _d1 = " << s(1, 0xF) << "; "
                     << dst_lhs << " = vec4(1.0, _d0.y * _d1.y, _d0.z, _d1.w)" << dst_m << "; }\n";
                break;
            case 18: // LRP
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "mix(" + s(2, dmask) + ", " + s(1, dmask) + ", " + s(0, dmask) + ")") << ";\n";
                break;
            case 19: // FRC
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "fract(" + s(0, dmask) + ")") << ";\n";
                break;
            case 20: // M4x4
            {
                uint32_t rt1 = reg_type_from_param(srcs[1]);
                uint32_t rn  = reg_num_from_param(srcs[1]);
                body << "  { vec4 _m0 = " << s(0, 0xF) << ";";
                if (dmask & 1) body << " " << dst_r << ".x = dot(_m0, " << reg_name(is_ps, rt1, rn + 0, src_rel[1], src_rel_tok[1]) << ");";
                if (dmask & 2) body << " " << dst_r << ".y = dot(_m0, " << reg_name(is_ps, rt1, rn + 1, src_rel[1], src_rel_tok[1]) << ");";
                if (dmask & 4) body << " " << dst_r << ".z = dot(_m0, " << reg_name(is_ps, rt1, rn + 2, src_rel[1], src_rel_tok[1]) << ");";
                if (dmask & 8) body << " " << dst_r << ".w = dot(_m0, " << reg_name(is_ps, rt1, rn + 3, src_rel[1], src_rel_tok[1]) << ");";
                body << " }\n";
                break;
            }
            case 21: // M4x3
            {
                uint32_t rt1 = reg_type_from_param(srcs[1]);
                uint32_t rn  = reg_num_from_param(srcs[1]);
                body << "  { vec4 _m0 = " << s(0, 0xF) << ";";
                if (dmask & 1) body << " " << dst_r << ".x = dot(_m0, " << reg_name(is_ps, rt1, rn + 0, src_rel[1], src_rel_tok[1]) << ");";
                if (dmask & 2) body << " " << dst_r << ".y = dot(_m0, " << reg_name(is_ps, rt1, rn + 1, src_rel[1], src_rel_tok[1]) << ");";
                if (dmask & 4) body << " " << dst_r << ".z = dot(_m0, " << reg_name(is_ps, rt1, rn + 2, src_rel[1], src_rel_tok[1]) << ");";
                body << " }\n";
                break;
            }
            case 22: // M3x4
            {
                uint32_t rt1 = reg_type_from_param(srcs[1]);
                uint32_t rn  = reg_num_from_param(srcs[1]);
                body << "  { vec3 _m0 = " << s(0, 7) << ";";
                if (dmask & 1) body << " " << dst_r << ".x = dot(_m0, " << reg_name(is_ps, rt1, rn + 0, src_rel[1], src_rel_tok[1]) << ".xyz);";
                if (dmask & 2) body << " " << dst_r << ".y = dot(_m0, " << reg_name(is_ps, rt1, rn + 1, src_rel[1], src_rel_tok[1]) << ".xyz);";
                if (dmask & 4) body << " " << dst_r << ".z = dot(_m0, " << reg_name(is_ps, rt1, rn + 2, src_rel[1], src_rel_tok[1]) << ".xyz);";
                if (dmask & 8) body << " " << dst_r << ".w = dot(_m0, " << reg_name(is_ps, rt1, rn + 3, src_rel[1], src_rel_tok[1]) << ".xyz);";
                body << " }\n";
                break;
            }
            case 23: // M3x3
            {
                uint32_t rt1 = reg_type_from_param(srcs[1]);
                uint32_t rn  = reg_num_from_param(srcs[1]);
                body << "  { vec3 _m0 = " << s(0, 7) << ";";
                if (dmask & 1) body << " " << dst_r << ".x = dot(_m0, " << reg_name(is_ps, rt1, rn + 0, src_rel[1], src_rel_tok[1]) << ".xyz);";
                if (dmask & 2) body << " " << dst_r << ".y = dot(_m0, " << reg_name(is_ps, rt1, rn + 1, src_rel[1], src_rel_tok[1]) << ".xyz);";
                if (dmask & 4) body << " " << dst_r << ".z = dot(_m0, " << reg_name(is_ps, rt1, rn + 2, src_rel[1], src_rel_tok[1]) << ".xyz);";
                body << " }\n";
                break;
            }
            case 24: // M3x2
            {
                uint32_t rt1 = reg_type_from_param(srcs[1]);
                uint32_t rn  = reg_num_from_param(srcs[1]);
                body << "  { vec3 _m0 = " << s(0, 7) << ";";
                if (dmask & 1) body << " " << dst_r << ".x = dot(_m0, " << reg_name(is_ps, rt1, rn + 0, src_rel[1], src_rel_tok[1]) << ".xyz);";
                if (dmask & 2) body << " " << dst_r << ".y = dot(_m0, " << reg_name(is_ps, rt1, rn + 1, src_rel[1], src_rel_tok[1]) << ".xyz);";
                body << " }\n";
                break;
            }
            case 27: // LOOP aL, iN
            {
                uint32_t inum = reg_num_from_param(srcs[1]) & 15;
                body << "  for (int _li = 0; _li < ci[" << inum << "].x; ++_li) { aL = ci[" << inum << "].y + _li * ci[" << inum << "].z;\n";
                break;
            }
            case 29: // ENDLOOP
                body << "  }\n";
                break;
            case 32: // POW
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, vec_cast("pow(max(abs(" + s(0, 1) + "), 1e-20), " + s(1, 1) + ")")) << ";\n";
                break;
            case 33: // CRS
                body << "  " << dst_r << ".xyz = " << wrap_sat(dst_tok, "cross(" + s(0, 7) + ", " + s(1, 7) + ")") << ";\n";
                break;
            case 34: // SGN
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "sign(" + s(0, dmask) + ")") << ";\n";
                break;
            case 35: // ABS
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "abs(" + s(0, dmask) + ")") << ";\n";
                break;
            case 36: // NRM
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "(vec4(normalize(" + s(0, 7) + " + vec3(1e-20)), 0.0)" + dst_m + ")") << ";\n";
                break;
            case 37: // SINCOS
                body << "  { float _ang = " << s(0, 1) << ";";
                if (dmask & 1) body << " " << dst_r << ".x = cos(_ang);";
                if (dmask & 2) body << " " << dst_r << ".y = sin(_ang);";
                body << " }\n";
                break;
            case 38: // REP
                body << "  for (int _rep = 0; _rep < ci[" << (reg_num_from_param(srcs[0]) & 15) << "].x; ++_rep) {\n";
                break;
            case 39: // ENDREP
                body << "  }\n";
                break;
            case 40: // IF
                body << "  if (cb[" << (reg_num_from_param(srcs[0]) & 15) << "] != 0) {\n";
                break;
            case 41: // IFC
            {
                static const char* cmpops[8] = { "==", ">", "==", ">=", "<", "!=", "<=", "==" };
                uint32_t cc = (op_tok >> 16) & 7u;
                body << "  if (" << s(0, 1) << " " << cmpops[cc] << " " << s(1, 1) << ") {\n";
                break;
            }
            case 42: body << "  } else {\n"; break;
            case 43: body << "  }\n"; break;
            case 44: body << "  break;\n"; break;
            case 45: // BREAKC
            {
                static const char* cmpops[8] = { "==", ">", "==", ">=", "<", "!=", "<=", "==" };
                uint32_t cc = (op_tok >> 16) & 7u;
                body << "  if (" << s(0, 1) << " " << cmpops[cc] << " " << s(1, 1) << ") break;\n";
                break;
            }
            case 46: // MOVA
                if (dcnt == 1) body << "  a0" << dst_m << " = int(round(" << s(0, dmask) << "));\n";
                else body << "  a0" << dst_m << " = ivec" << dcnt << "(round(" << s(0, dmask) << "));\n";
                break;
            case 65: // TEXKILL (src0 is a dst-formatted reg token; always tests unswizzled .xyz < 0)
            {
                std::string kreg = reg_name(is_ps, reg_type_from_param(srcs[0]), reg_num_from_param(srcs[0]), src_rel[0], src_rel_tok[0]);
                // Leaves, grass and fences test "texture alpha - 0.5" here
                const std::string sofar = body.str();
                const size_t def = sofar.rfind("  " + kreg + " = ");
                const size_t alpha = def == std::string::npos ? def : sofar.find(".wwww + c[", def);
                if (alpha != std::string::npos && alpha < sofar.find('\n', def)) {
                    alpha_cutout = true;
                    body << "  sc_cutout(" << kreg << ".x);\n";
                } else {
                    body << "  if (any(lessThan(" << kreg << ".xyz, vec3(0.0)))) discard;\n";
                }
                break;
            }
            case 66: // TEXLD / TEXLDP / TEXLDB
            case 93: // TEXLDD
            case 95: // TEXLDL
            {
                uint32_t sidx = reg_num_from_param(srcs[1]) & 15;
                used_samplers.insert(sidx);
                out.sampler_mask |= (1u << sidx);
                SamplerDim dim = out.sampler_dim[sidx];
                std::string sname = "u_tex_" + std::to_string(sidx);
                uint32_t tex_ctrl = (op_tok >> 16) & 3u;
                std::string call;
                if (op == 95) { // TEXLDL
                    std::string coord = (dim == SamplerDim::Tex2D) ? s(0, 3) : s(0, 7);
                    call = "textureLod(" + sname + ", " + coord + ", " + s(0, 8) + ")";
                } else if (op == 93) { // TEXLDD
                    std::string coord = (dim == SamplerDim::Tex2D) ? s(0, 3) : s(0, 7);
                    std::string ddx = (dim == SamplerDim::Tex2D) ? s(2, 3) : s(2, 7);
                    std::string ddy = (dim == SamplerDim::Tex2D) ? s(3, 3) : s(3, 7);
                    call = "textureGrad(" + sname + ", " + coord + ", " + ddx + ", " + ddy + ")";
                } else if (tex_ctrl == 1) { // D3DSI_TEXLD_PROJECT
                    if (dim == SamplerDim::Tex2D)
                        call = "texture(" + sname + ", (" + s(0, 3) + ") / (" + s(0, 8) + "))";
                    else
                        call = "texture(" + sname + ", (" + s(0, 7) + ") / (" + s(0, 8) + "))";
                } else if (tex_ctrl == 2 && is_ps) { // D3DSI_TEXLD_BIAS
                    std::string coord = (dim == SamplerDim::Tex2D) ? s(0, 3) : s(0, 7);
                    call = "texture(" + sname + ", " + coord + ", " + s(0, 8) + ")";
                } else {
                    std::string coord = (dim == SamplerDim::Tex2D) ? s(0, 3) : s(0, 7);
                    // SC_TAP is resolved once the whole pixel shader is known, see kBlurTapGlsl.
                    call = ((is_ps && dim == SamplerDim::Tex2D && sidx == 0) ? "SC_TAP(" : "texture(") + sname + ", " + coord + ")";
                }
                std::string tex_sw = swizzle_str(srcs[1], dmask);
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "(" + call + tex_sw + ")") << ";\n";
                break;
            }
            case 80: // CND (src0 > 0.5 ? src1 : src2)
                if (dcnt == 1) {
                    body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "((" + s(0, dmask) + " > 0.5) ? " + s(1, dmask) + " : " + s(2, dmask) + ")") << ";\n";
                } else {
                    body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "mix(" + s(2, dmask) + ", " + s(1, dmask) + ", vec" + std::to_string(dcnt) + "(greaterThan(" + s(0, dmask) + ", vec" + std::to_string(dcnt) + "(0.5))))") << ";\n";
                }
                break;
            case 88: // CMP (src0 >= 0 ? src1 : src2)
                if (dcnt == 1) {
                    body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "((" + s(0, dmask) + " >= 0.0) ? " + s(1, dmask) + " : " + s(2, dmask) + ")") << ";\n";
                } else {
                    body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "mix(" + s(2, dmask) + ", " + s(1, dmask) + ", vec" + std::to_string(dcnt) + "(greaterThanEqual(" + s(0, dmask) + ", vec" + std::to_string(dcnt) + "(0.0))))") << ";\n";
                }
                break;
            case 90: // DP2ADD
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, vec_cast("(dot(" + s(0, 3) + ", " + s(1, 3) + ") + " + s(2, 1) + ")")) << ";\n";
                break;
            case 91: // DSX
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "dFdx(" + s(0, dmask) + ")") << ";\n";
                break;
            case 92: // DSY
                body << "  " << dst_lhs << " = " << wrap_sat(dst_tok, "dFdy(" + s(0, dmask) + ")") << ";\n";
                break;
            case 94: // SETP
            {
                static const char* vcmp[8] = { "equal", "greaterThan", "equal", "greaterThanEqual", "lessThan", "notEqual", "lessThanEqual", "equal" };
                static const char* scmp[8] = { "==", ">", "==", ">=", "<", "!=", "<=", "==" };
                uint32_t cc = (op_tok >> 16) & 7u;
                if (dcnt == 1) body << "  p0" << dst_m << " = (" << s(0, dmask) << " " << scmp[cc] << " " << s(1, dmask) << ");\n";
                else body << "  p0" << dst_m << " = " << vcmp[cc] << "(" << s(0, dmask) << ", " << s(1, dmask) << ");\n";
                break;
            }
            case 96: // BREAKP
                body << "  if (p0.x) break;\n";
                break;
            default:
                body << "  // unhandled sm3 op " << op << "\n";
                {
                    static std::set<uint32_t> warned;
                    if (warned.insert(op).second) {
                        std::fprintf(stderr, "[scarborough SM3] UNHANDLED opcode %u (0x%x, is_ps=%d, len=%u)\n", op, op, is_ps ? 1 : 0, len);
                    }
                }
                break;
        }

        i = next_i;
    }

    auto emit_samplers = [&](std::ostringstream& g) {
        for (uint32_t sidx : used_samplers) {
            const char* stype = "sampler2D";
            if (out.sampler_dim[sidx] == SamplerDim::Cube) stype = "samplerCube";
            else if (out.sampler_dim[sidx] == SamplerDim::Tex3D) stype = "sampler3D";
            // vertex samplers s0..s3 (D3DVERTEXTEXTURESAMPLER0..3) have their own bindings 18..21
            uint32_t binding = is_ps ? (2u + sidx) : (18u + (sidx & 3u));
            g << "layout(set = 0, binding = " << binding << ") uniform " << stype << " u_tex_" << sidx << ";\n";
        }
    };

    std::ostringstream glsl;
    glsl << "#version 450 core\n";
    if (!is_ps) {
        glsl << "layout(std140, set = 0, binding = 0) uniform VSConsts {\n";
        glsl << "  vec4 vs_c[256];\n";
        glsl << "  ivec4 vs_ci[16];\n";
        glsl << "  int vs_cb[16];\n";
        glsl << "  vec4 vs_half_pixel;\n"; // xy = (+1/vp_w, -1/vp_h) for D3D9 half-pixel center offset, z = point size scale
        glsl << "  vec4 vs_clip_plane;\n"; // D3D9 user clip plane 0 in clip space, all zero when disabled
        glsl << "};\n";
    } else {
        glsl << "layout(std140, set = 0, binding = 1) uniform PSConsts {\n";
        glsl << "  vec4 ps_c[256];\n";
        glsl << "  ivec4 ps_ci[16];\n";
        glsl << "  int ps_cb[16];\n";
        glsl << "  vec4 ps_alpha_test;\n"; // x=enabled, y=ref, z=func(1..8), w=blur tap scale (kBlurTapGlsl)
        glsl << "  vec4 ps_cutout_aa;\n";  // x=samples to spread cut-out edges over, 0 = hard edge (kCutoutGlsl)
        glsl << "};\n";
    }

    emit_samplers(glsl);

    if (!is_ps) {
        for (uint32_t k = 0; k < 16; ++k) {
            if (out.input_mask & (1u << k)) {
                glsl << "layout(location = " << k << ") in vec4 a_in_" << k << ";\n";
            }
        }
        glsl << "layout(location = 0) out vec4 v_sem[16];\n";
        glsl << "vec4 c_rel(int i) {\n  i = clamp(i, 0, 255);\n" << rel_defs.str() << "  return vs_c[i];\n}\n";
        glsl << "void main() {\n";
        glsl << "  vec4 c[256] = vs_c;\n";
        glsl << "  ivec4 ci[16] = vs_ci;\n";
        glsl << "  int cb[16] = vs_cb;\n";
        glsl << "  vec4 r[32];" << unrolled(32, "r[#] = vec4(0.0);") << "\n";
        glsl << "  ivec4 a0 = ivec4(0); int aL = 0; bvec4 p0 = bvec4(false);\n";
        glsl << "  vec4 oPos = vec4(0.0, 0.0, 0.0, 1.0), oFog = vec4(0.0), oPts = vec4(1.0);\n";
        glsl << "  vec4 oD[2]; oD[0] = vec4(1.0); oD[1] = vec4(0.0);\n";
        glsl << "  vec4 oOut[16];" << unrolled(16, "oOut[#] = vec4(0.0);") << "\n";
        glsl << defs.str();
        glsl << body.str();
        glsl << " " << unrolled(16, "v_sem[#] = vec4(0.0);") << "\n";
        glsl << "  gl_PointSize = oPts.x;\n";
        if (major >= 3) {
            int pos_reg = (pos_out_idx >= 0) ? pos_out_idx : 0;
            glsl << "  gl_Position = oOut[" << pos_reg << "];\n";
            for (const auto& od : out.outputs) {
                if (od.usage == 0 && od.usage_index == 0) continue; // POSITION
                if (od.usage == 4) { // PSIZE
                    glsl << "  gl_PointSize = oOut[" << static_cast<int>(od.reg) << "].x;\n";
                    continue;
                }
                int slot = canonical_varying_slot(od.usage, od.usage_index);
                glsl << "  v_sem[" << slot << "] = oOut[" << static_cast<int>(od.reg) << "];\n";
            }
        } else {
            glsl << "  gl_Position = oPos;\n";
            glsl << "  v_sem[10] = oD[0]; v_sem[11] = oD[1];\n";
            glsl << " " << unrolled(8, "v_sem[#] = oOut[#];") << "\n";
            glsl << "  v_sem[14] = oFog;\n";
        }
        // D3D9 user clip plane 0 (SetClipPlane + D3DRS_CLIPPLANEENABLE): with a vertex shader the plane is in
        // clip space and tested against the shader's output position. The game's mirrors rely on it to cut
        // away what lies behind the mirror. A zero plane gives distance 0, which clips nothing.
        // shortcut: assumes the shaderClipDistance device feature, add a no-clip variant if a GPU lacks it
        glsl << "  gl_ClipDistance[0] = dot(gl_Position, vs_clip_plane);\n";
        // D3D9 pixel centers are at integer coordinates (0..W-1, 0..H-1) while Vulkan's are at
        // (0.5..W-0.5, 0.5..H-0.5). Shift clip-space XY by (+1/vp_w, -1/vp_h) * w before clipping
        // (matching DXVK) so fullscreen quads cover the last row/column (e.g. 32x32 cubemap faces).
        glsl << "  gl_Position.xy += vs_half_pixel.xy * gl_Position.w;\n";
        // The game sizes point sprites in 720p pixels (slow motion rain droplets: at most 64), so above 720p
        // they shrink on screen. Scale them with the viewport.
        glsl << "  gl_PointSize *= vs_half_pixel.z;\n";
        // Vulkan negative viewport height (VK_KHR_maintenance1) matches D3D9 NDC natively!
        glsl << "}\n";
    } else {
        // Vulkan gl_FragCoord.y is already 0.5 at top of image (matches D3D9 vPos)!
        if (color_out_mask == 0) color_out_mask = 1u;
        glsl << "layout(location = 0) in vec4 v_sem[16];\n";
        // Set per pipeline for point lists drawn with D3DRS_POINTSPRITEENABLE. The game's slow motion rain
        // droplets (espshadermultiparticlewater) write a constant TEXCOORD0 and need the sprite coordinate.
        glsl << "layout(constant_id = 0) const bool ps_point_sprite = false;\n";
        for (uint32_t k = 0; k < 4; ++k) {
            if (color_out_mask & (1u << k)) {
                glsl << "layout(location = " << k << ") out vec4 frag_color" << k << ";\n";
            }
        }
        std::string ps_body = body.str();
        if (soften_shadow_receiver(ps_body)) glsl << kShadowSoftGlsl;
        if (alpha_cutout) glsl << kCutoutGlsl;
        // A blur pass reads c194 and takes several taps of sampler 0 around the pixel. The tap on the pixel
        // itself stays as it is: other full screen passes (SSAO) copy the picture through it.
        replace_all(ps_body, "SC_TAP(u_tex_0, v_in[0].xy)", "texture(u_tex_0, v_in[0].xy)");
        auto count_sub = [](const std::string& s, const char* sub) {
            size_t n = 0;
            for (size_t p = s.find(sub); p != std::string::npos; p = s.find(sub, p + 1)) ++n;
            return n;
        };
        const bool reads_c194 = ps_body.find("c[194]") != std::string::npos;
        const size_t taps = count_sub(ps_body, "SC_TAP(");
        const bool blur_taps = taps >= 4 && reads_c194;
        // The 9 DoF shaders (filter08_0..4, filtershadow_1..4) are the only c194 multi-tap s0 blurs that also
        // sample only s1 (ZTexture).
        const bool dof_shader = blur_taps && out.sampler_mask == 0x3u;
        // SSAO (filtershaderssao) also steps its 33 taps on s1 and s2 by 1/c194, but it takes single point
        // samples: spread to the 720p spacing they land three pixels apart at 4K and the High setting draws
        // each one as a faint copy of nearby edges (glasses on a face). It keeps native c194, like the
        // alignment-only passes (filtershadow_0, modelshaderblur*, refraction shaders).
        out.c194_is_blur = blur_taps;
        replace_all(ps_body, "SC_TAP(", blur_taps ? "sc_tap(" : "texture(");
        if (blur_taps) glsl << kBlurTapGlsl;
        if (dof_shader) {
            fix_dof_center_tap(ps_body);
            replace_all(ps_body, "texture(u_tex_1, ", "sc_dof_depth(u_tex_1, ");
            glsl << kDofDepthGlsl;
        }
        // Only the tone map reads sampler 1 three times at a colour and weighs the results into a luminance
        if (count_sub(ps_body, "texture(u_tex_1, r[") == 3 && out.sampler_mask == 0x3u && defs.str().find("0.586610973") != std::string::npos) {
            replace_all(ps_body, "texture(u_tex_1, ", "sc_curve(u_tex_1, ");
            glsl << kToneCurveGlsl;
            out.is_tone_map = true;
        }
        glsl << "vec4 c_rel(int i) {\n  i = clamp(i, 0, 255);\n" << rel_defs.str() << "  return ps_c[i];\n}\n";
        glsl << "void main() {\n";
        glsl << "  vec4 c[256] = ps_c;\n";
        glsl << "  ivec4 ci[16] = ps_ci;\n";
        glsl << "  int cb[16] = ps_cb;\n";
        glsl << "  vec4 r[32];" << unrolled(32, "r[#] = vec4(0.0);") << "\n";
        glsl << "  ivec4 a0 = ivec4(0); int aL = 0; bvec4 p0 = bvec4(false);\n";
        glsl << "  vec4 v_in[16]; vec4 v_tex[16];\n";
        glsl << " " << unrolled(16, "v_in[#] = vec4(0.0); v_tex[#] = v_sem[#];") << "\n";
        if (major >= 3 && !out.inputs.empty()) {
            for (const auto& id : out.inputs) {
                int slot = canonical_varying_slot(id.usage, id.usage_index);
                glsl << "  v_in[" << static_cast<int>(id.reg) << "] = v_sem[" << slot << "];\n";
                // Only TEXCOORD0: the droplet shader reads its screen position and strength from TEXCOORD1,
                // and replacing TEXCOORD0 alone matches the console look.
                if (id.usage == 5 && id.usage_index == 0) {
                    glsl << "  if (ps_point_sprite) v_in[" << static_cast<int>(id.reg) << "] = vec4(gl_PointCoord, 0.0, 1.0);\n";
                    if (dof_shader)
                        glsl << "  v_in[" << static_cast<int>(id.reg) << "].xy -= 0.5 / vec2(textureSize(u_tex_0, 0));\n";
                }
            }
        } else {
            // SM2 defaults: v0/v1 = COLOR0/1, t0..t7 = TEXCOORD0..7
            glsl << "  v_in[0] = v_sem[10]; v_in[1] = v_sem[11];\n";
            glsl << "  if (ps_point_sprite) v_tex[0] = vec4(gl_PointCoord, 0.0, 1.0);\n";
        }
        glsl << "  vec4 oC[4];" << unrolled(4, "oC[#] = vec4(0.0);") << "\n";
        glsl << "  vec4 oDepth = vec4(gl_FragCoord.z);\n";
        if (alpha_cutout) glsl << "  gl_SampleMask[0] = -1;\n";
        glsl << defs.str();
        glsl << ps_body;
        glsl << "  if (ps_alpha_test.x > 0.5) {\n";
        glsl << "    float _a = oC[0].a; float _ref = ps_alpha_test.y; int _fn = int(ps_alpha_test.z + 0.5);\n";
        glsl << "    bool _pass = true;\n";
        glsl << "    if (_fn == 1) _pass = false;\n";
        glsl << "    else if (_fn == 2) _pass = (_a < _ref);\n";
        glsl << "    else if (_fn == 3) _pass = (abs(_a - _ref) < (0.5 / 255.0));\n";
        glsl << "    else if (_fn == 4) _pass = (_a <= _ref);\n";
        glsl << "    else if (_fn == 5) _pass = (_a > _ref);\n";
        glsl << "    else if (_fn == 6) _pass = (abs(_a - _ref) >= (0.5 / 255.0));\n";
        glsl << "    else if (_fn == 7) _pass = (_a >= _ref);\n";
        glsl << "    if (!_pass) discard;\n";
        glsl << "  }\n";
        if (writes_depth) {
            glsl << "  gl_FragDepth = oDepth.x;\n";
        }
        for (uint32_t k = 0; k < 4; ++k) {
            if (color_out_mask & (1u << k)) {
                glsl << "  frag_color" << k << " = oC[" << k << "];\n";
            }
        }
        glsl << "}\n";
    }

    out.glsl = glsl.str();
    out.spirv = compile_glsl_to_spirv_cached(out.glsl, is_ps);
    return out;
}

} // namespace scarborough

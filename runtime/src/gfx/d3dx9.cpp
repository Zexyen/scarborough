#include "scarborough/runtime.h"
#include "scarborough/dispatch.h"
#include "scarborough/memory.h"
#include "scarborough/com.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace scarborough {

// Helpers exported by d3d9.cpp to create textures/cubes & set constants natively
uint32_t d3d9_helper_create_texture(CpuCtx* ctx, uint32_t dev_va, uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool);
uint32_t d3d9_helper_create_cube_texture(CpuCtx* ctx, uint32_t dev_va, uint32_t edge, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool);
void d3d9_helper_upload_dds_2d(CpuCtx* ctx, uint32_t tex_va, const uint8_t* dds, size_t dds_size);
void d3d9_helper_upload_dds_cube(CpuCtx* ctx, uint32_t tex_va, const uint8_t* dds, size_t dds_size);
void d3d9_helper_upload_raw_2d(CpuCtx* ctx, uint32_t tex_va, const uint8_t* pixels, size_t size);
void d3d9_helper_set_const_f(CpuCtx* ctx, uint32_t dev_va, bool is_ps, uint32_t start_reg, const float* data, uint32_t vec4_cnt);

namespace {

struct Mat4 { float m[16]; };
struct Vec3 { float x, y, z; };
struct Quat { float x, y, z, w; };

Mat4 rd_mat4(const uint8_t* mem, uint32_t va) {
    Mat4 r{};
    std::memcpy(r.m, mem + va, 64);
    return r;
}
void wr_mat4(uint8_t* mem, uint32_t va, const Mat4& v) {
    std::memcpy(mem + va, v.m, 64);
}
Vec3 rd_vec3(const uint8_t* mem, uint32_t va) {
    Vec3 v{};
    std::memcpy(&v, mem + va, 12);
    return v;
}
void wr_vec3(uint8_t* mem, uint32_t va, const Vec3& v) {
    std::memcpy(mem + va, &v, 12);
}
Quat rd_quat(const uint8_t* mem, uint32_t va) {
    Quat q{};
    std::memcpy(&q, mem + va, 16);
    return q;
}
void wr_quat(uint8_t* mem, uint32_t va, const Quat& q) {
    std::memcpy(mem + va, &q, 16);
}

Mat4 mat_identity() {
    Mat4 r{};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
    return r;
}

Mat4 mat_mul(const Mat4& a, const Mat4& b) {
    Mat4 r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) s += a.m[i * 4 + k] * b.m[k * 4 + j];
            r.m[i * 4 + j] = s;
        }
    return r;
}

bool mat_invert(const Mat4& in, Mat4& out, float* out_det) {
    float inv[16];
    const float* m = in.m;
    inv[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2]  =  m[1]*m[6]*m[15]  - m[1]*m[7]*m[14]  - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7]  - m[13]*m[3]*m[6];
    inv[6]  = -m[0]*m[6]*m[15]  + m[0]*m[7]*m[14]  + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7]  + m[12]*m[3]*m[6];
    inv[10] =  m[0]*m[5]*m[15]  - m[0]*m[7]*m[13]  - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7]  - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14]  + m[0]*m[6]*m[13]  + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6]  + m[12]*m[2]*m[5];
    inv[3]  = -m[1]*m[6]*m[11]  + m[1]*m[7]*m[10]  + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7]   + m[9]*m[3]*m[6];
    inv[7]  =  m[0]*m[6]*m[11]  - m[0]*m[7]*m[10]  - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7]   - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11]  + m[0]*m[7]*m[9]   + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7]   + m[8]*m[3]*m[5];
    inv[15] =  m[0]*m[5]*m[10]  - m[0]*m[6]*m[9]   - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6]   - m[8]*m[2]*m[5];
    float det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (out_det) *out_det = det;
    if (std::fabs(det) < 1e-20f) return false;
    float id = 1.0f / det;
    for (int i = 0; i < 16; ++i) out.m[i] = inv[i] * id;
    return true;
}

uint16_t float32_to_f16(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u;
    int32_t  exp  = static_cast<int32_t>((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

// ---------------- Math Exports ----------------
void d3dx_MatrixMultiply(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0), a = arg32(ctx, 1), b = arg32(ctx, 2);
    wr_mat4(ctx->mem, out, mat_mul(rd_mat4(ctx->mem, a), rd_mat4(ctx->mem, b)));
    ret_stdcall(ctx, 12, out);
}
void d3dx_MatrixTranspose(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0), a = arg32(ctx, 1);
    Mat4 src = rd_mat4(ctx->mem, a), dst{};
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) dst.m[i*4+j] = src.m[j*4+i];
    wr_mat4(ctx->mem, out, dst);
    ret_stdcall(ctx, 8, out);
}
void d3dx_MatrixInverse(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0), det_va = arg32(ctx, 1), a = arg32(ctx, 2);
    Mat4 inv{};
    float det = 0.0f;
    bool ok = mat_invert(rd_mat4(ctx->mem, a), inv, &det);
    if (det_va) wrf32(ctx->mem, det_va, det);
    if (ok) { wr_mat4(ctx->mem, out, inv); ret_stdcall(ctx, 12, out); }
    else ret_stdcall(ctx, 12, 0);
}
void d3dx_MatrixTranslation(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Mat4 r = mat_identity();
    r.m[12] = argf32(ctx, 1); r.m[13] = argf32(ctx, 2); r.m[14] = argf32(ctx, 3);
    wr_mat4(ctx->mem, out, r);
    ret_stdcall(ctx, 16, out);
}
void d3dx_MatrixScaling(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Mat4 r = mat_identity();
    r.m[0] = argf32(ctx, 1); r.m[5] = argf32(ctx, 2); r.m[10] = argf32(ctx, 3);
    wr_mat4(ctx->mem, out, r);
    ret_stdcall(ctx, 16, out);
}
void d3dx_MatrixRotationX(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    float a = argf32(ctx, 1), c = cosf(a), s = sinf(a);
    Mat4 r = mat_identity();
    r.m[5] = c; r.m[6] = s; r.m[9] = -s; r.m[10] = c;
    wr_mat4(ctx->mem, out, r);
    ret_stdcall(ctx, 8, out);
}
void d3dx_MatrixRotationY(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    float a = argf32(ctx, 1), c = cosf(a), s = sinf(a);
    Mat4 r = mat_identity();
    r.m[0] = c; r.m[2] = -s; r.m[8] = s; r.m[10] = c;
    wr_mat4(ctx->mem, out, r);
    ret_stdcall(ctx, 8, out);
}
void d3dx_MatrixRotationZ(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    float a = argf32(ctx, 1), c = cosf(a), s = sinf(a);
    Mat4 r = mat_identity();
    r.m[0] = c; r.m[1] = s; r.m[4] = -s; r.m[5] = c;
    wr_mat4(ctx->mem, out, r);
    ret_stdcall(ctx, 8, out);
}
void d3dx_MatrixRotationAxis(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Vec3 v = rd_vec3(ctx->mem, arg32(ctx, 1));
    float a = argf32(ctx, 2);
    float len = sqrtf(v.x*v.x + v.y*v.y + v.z*v.z);
    if (len > 1e-8f) { v.x /= len; v.y /= len; v.z /= len; }
    float c = cosf(a), s = sinf(a), t = 1.0f - c;
    Mat4 r = mat_identity();
    r.m[0] = t*v.x*v.x + c;     r.m[1] = t*v.x*v.y + s*v.z; r.m[2]  = t*v.x*v.z - s*v.y;
    r.m[4] = t*v.x*v.y - s*v.z; r.m[5] = t*v.y*v.y + c;     r.m[6]  = t*v.y*v.z + s*v.x;
    r.m[8] = t*v.x*v.z + s*v.y; r.m[9] = t*v.y*v.z - s*v.x; r.m[10] = t*v.z*v.z + c;
    wr_mat4(ctx->mem, out, r);
    ret_stdcall(ctx, 12, out);
}
void d3dx_MatrixRotationQuaternion(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Quat q = rd_quat(ctx->mem, arg32(ctx, 1));
    Mat4 r = mat_identity();
    r.m[0] = 1.0f - 2.0f*(q.y*q.y + q.z*q.z); r.m[1] = 2.0f*(q.x*q.y + q.z*q.w);       r.m[2]  = 2.0f*(q.x*q.z - q.y*q.w);
    r.m[4] = 2.0f*(q.x*q.y - q.z*q.w);       r.m[5] = 1.0f - 2.0f*(q.x*q.x + q.z*q.z); r.m[6]  = 2.0f*(q.y*q.z + q.x*q.w);
    r.m[8] = 2.0f*(q.x*q.z + q.y*q.w);       r.m[9] = 2.0f*(q.y*q.z - q.x*q.w);       r.m[10] = 1.0f - 2.0f*(q.x*q.x + q.y*q.y);
    wr_mat4(ctx->mem, out, r);
    ret_stdcall(ctx, 8, out);
}
void d3dx_QuaternionMultiply(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Quat a = rd_quat(ctx->mem, arg32(ctx, 1)), b = rd_quat(ctx->mem, arg32(ctx, 2));
    Quat r;
    r.x = b.w*a.x + b.x*a.w + b.y*a.z - b.z*a.y;
    r.y = b.w*a.y - b.x*a.z + b.y*a.w + b.z*a.x;
    r.z = b.w*a.z + b.x*a.y - b.y*a.x + b.z*a.w;
    r.w = b.w*a.w - b.x*a.x - b.y*a.y - b.z*a.z;
    wr_quat(ctx->mem, out, r);
    ret_stdcall(ctx, 12, out);
}
void d3dx_QuaternionNormalize(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Quat q = rd_quat(ctx->mem, arg32(ctx, 1));
    float len = sqrtf(q.x*q.x + q.y*q.y + q.z*q.z + q.w*q.w);
    if (len > 1e-8f) { q.x /= len; q.y /= len; q.z /= len; q.w /= len; }
    wr_quat(ctx->mem, out, q);
    ret_stdcall(ctx, 8, out);
}
void d3dx_QuaternionRotationAxis(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Vec3 v = rd_vec3(ctx->mem, arg32(ctx, 1));
    float a = argf32(ctx, 2) * 0.5f;
    float len = sqrtf(v.x*v.x + v.y*v.y + v.z*v.z);
    if (len > 1e-8f) { v.x /= len; v.y /= len; v.z /= len; }
    float s = sinf(a);
    Quat q{ v.x * s, v.y * s, v.z * s, cosf(a) };
    wr_quat(ctx->mem, out, q);
    ret_stdcall(ctx, 12, out);
}
void d3dx_QuaternionSlerp(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Quat a = rd_quat(ctx->mem, arg32(ctx, 1)), b = rd_quat(ctx->mem, arg32(ctx, 2));
    float t = argf32(ctx, 3);
    float dot = a.x*b.x + a.y*b.y + a.z*b.z + a.w*b.w;
    if (dot < 0.0f) { dot = -dot; b.x = -b.x; b.y = -b.y; b.z = -b.z; b.w = -b.w; }
    float s0, s1;
    if (dot > 0.9995f) { s0 = 1.0f - t; s1 = t; }
    else {
        float theta = acosf(std::min(1.0f, dot));
        float st = sinf(theta);
        s0 = sinf((1.0f - t) * theta) / st;
        s1 = sinf(t * theta) / st;
    }
    Quat r{ a.x*s0 + b.x*s1, a.y*s0 + b.y*s1, a.z*s0 + b.z*s1, a.w*s0 + b.w*s1 };
    wr_quat(ctx->mem, out, r);
    ret_stdcall(ctx, 16, out);
}
void d3dx_Vec3Normalize(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Vec3 v = rd_vec3(ctx->mem, arg32(ctx, 1));
    float len = sqrtf(v.x*v.x + v.y*v.y + v.z*v.z);
    if (len > 1e-8f) { v.x /= len; v.y /= len; v.z /= len; }
    wr_vec3(ctx->mem, out, v);
    ret_stdcall(ctx, 8, out);
}
void d3dx_Vec3TransformCoord(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Vec3 v = rd_vec3(ctx->mem, arg32(ctx, 1));
    Mat4 m = rd_mat4(ctx->mem, arg32(ctx, 2));
    float x = v.x*m.m[0] + v.y*m.m[4] + v.z*m.m[8]  + m.m[12];
    float y = v.x*m.m[1] + v.y*m.m[5] + v.z*m.m[9]  + m.m[13];
    float z = v.x*m.m[2] + v.y*m.m[6] + v.z*m.m[10] + m.m[14];
    float w = v.x*m.m[3] + v.y*m.m[7] + v.z*m.m[11] + m.m[15];
    if (std::fabs(w) > 1e-8f) { x /= w; y /= w; z /= w; }
    wr_vec3(ctx->mem, out, { x, y, z });
    ret_stdcall(ctx, 12, out);
}
void d3dx_Vec3TransformNormal(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Vec3 v = rd_vec3(ctx->mem, arg32(ctx, 1));
    Mat4 m = rd_mat4(ctx->mem, arg32(ctx, 2));
    Vec3 r{
        v.x*m.m[0] + v.y*m.m[4] + v.z*m.m[8],
        v.x*m.m[1] + v.y*m.m[5] + v.z*m.m[9],
        v.x*m.m[2] + v.y*m.m[6] + v.z*m.m[10]
    };
    wr_vec3(ctx->mem, out, r);
    ret_stdcall(ctx, 12, out);
}
void d3dx_PlaneTransform(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Quat p = rd_quat(ctx->mem, arg32(ctx, 1));
    Mat4 m = rd_mat4(ctx->mem, arg32(ctx, 2));
    Quat r{
        p.x*m.m[0] + p.y*m.m[4] + p.z*m.m[8]  + p.w*m.m[12],
        p.x*m.m[1] + p.y*m.m[5] + p.z*m.m[9]  + p.w*m.m[13],
        p.x*m.m[2] + p.y*m.m[6] + p.z*m.m[10] + p.w*m.m[14],
        p.x*m.m[3] + p.y*m.m[7] + p.z*m.m[11] + p.w*m.m[15]
    };
    wr_quat(ctx->mem, out, r);
    ret_stdcall(ctx, 12, out);
}
void d3dx_Vec3Project(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    Vec3 v = rd_vec3(ctx->mem, arg32(ctx, 1));
    uint32_t vp = arg32(ctx, 2);
    uint32_t proj = arg32(ctx, 3), view = arg32(ctx, 4), world = arg32(ctx, 5);
    Mat4 m = mat_identity();
    if (world) m = mat_mul(m, rd_mat4(ctx->mem, world));
    if (view)  m = mat_mul(m, rd_mat4(ctx->mem, view));
    if (proj)  m = mat_mul(m, rd_mat4(ctx->mem, proj));
    float x = v.x*m.m[0] + v.y*m.m[4] + v.z*m.m[8]  + m.m[12];
    float y = v.x*m.m[1] + v.y*m.m[5] + v.z*m.m[9]  + m.m[13];
    float z = v.x*m.m[2] + v.y*m.m[6] + v.z*m.m[10] + m.m[14];
    float w = v.x*m.m[3] + v.y*m.m[7] + v.z*m.m[11] + m.m[15];
    if (std::fabs(w) > 1e-8f) { x /= w; y /= w; z /= w; }
    if (vp) {
        float vx = static_cast<float>(rd32(ctx->mem, vp + 0));
        float vy = static_cast<float>(rd32(ctx->mem, vp + 4));
        float vw = static_cast<float>(rd32(ctx->mem, vp + 8));
        float vh = static_cast<float>(rd32(ctx->mem, vp + 12));
        float minz = rdf32(ctx->mem, vp + 16);
        float maxz = rdf32(ctx->mem, vp + 20);
        x = vx + (1.0f + x) * vw * 0.5f;
        y = vy + (1.0f - y) * vh * 0.5f;
        z = minz + z * (maxz - minz);
    }
    wr_vec3(ctx->mem, out, { x, y, z });
    ret_stdcall(ctx, 24, out);
}
void d3dx_Float32To16Array(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0), in = arg32(ctx, 1), n = arg32(ctx, 2);
    for (uint32_t i = 0; i < n; ++i) {
        wr16(ctx->mem, out + i * 2, float32_to_f16(rdf32(ctx->mem, in + i * 4)));
    }
    ret_stdcall(ctx, 12, out);
}

// ---------------- ID3DXConstantTable (CTAB parser) ----------------
struct ConstDesc {
    std::string name;
    uint32_t name_va = 0;
    uint16_t reg_set = 0; // 0=bool, 1=int4, 2=float4, 3=sampler
    uint16_t reg_idx = 0;
    uint16_t reg_cnt = 1;
    uint16_t klass = 0;
    uint16_t type = 0;
    uint16_t rows = 1;
    uint16_t cols = 4;
    uint16_t elems = 1;
};

struct ConstTableObj {
    std::vector<ConstDesc> consts;
    bool is_ps = false;
    bool synthetic = false;
    uint32_t refcount = 1;
};

uint32_t g_vt_ctab = 0;

void ctab_GetDesc(CpuCtx* ctx) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    uint32_t desc_va = arg32(ctx, 1);
    if (desc_va) {
        wr32(ctx->mem, desc_va + 0, 0); // Creator
        wr32(ctx->mem, desc_va + 4, (ct && ct->is_ps) ? 0xFFFF0300u : 0xFFFE0300u); // Version
        wr32(ctx->mem, desc_va + 8, ct ? static_cast<uint32_t>(ct->consts.size()) : 0u);
    }
    ret_stdcall(ctx, 8, 0);
}
struct ResolvedConst {
    const ConstDesc* desc = nullptr;
    uint32_t reg_offset = 0;
};

ResolvedConst ctab_resolve(CpuCtx* ctx, ConstTableObj* ct, uint32_t handle) {
    if (!ct || handle == 0) return {};
    // Packed handle: low 16 bits = 1-based const index, high 16 bits = element index
    if (handle < 0x10000u || ((handle & 0xFFFFu) <= ct->consts.size() && (handle >> 16) < 256)) {
        uint32_t cidx = handle & 0xFFFFu;
        uint32_t elem = handle >> 16;
        if (cidx >= 1 && cidx <= ct->consts.size()) {
            const auto& c = ct->consts[cidx - 1];
            uint32_t stride = (c.elems > 1 && c.reg_cnt >= c.elems) ? (c.reg_cnt / c.elems) : 1u;
            return { &c, elem * stride };
        }
    }
    // In D3DX9, D3DXHANDLE is typedef LPCSTR — callers may pass a constant name string directly!
    if (handle >= 0x10000u && handle < 0x80000000u) {
        const char* raw = reinterpret_cast<const char*>(ctx->mem + handle);
        if (raw[0] == '$') ++raw;
        std::string s(raw);
        uint32_t elem = 0;
        size_t lb = s.find('[');
        if (lb != std::string::npos) {
            elem = static_cast<uint32_t>(std::strtoul(s.c_str() + lb + 1, nullptr, 10));
            s.resize(lb);
        }
        for (const auto& c : ct->consts) {
            if (c.name == s) {
                uint32_t stride = (c.elems > 1 && c.reg_cnt >= c.elems) ? (c.reg_cnt / c.elems) : 1u;
                return { &c, elem * stride };
            }
        }
    }
    return {};
}

void ctab_GetConstantDesc(CpuCtx* ctx) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    uint32_t handle = arg32(ctx, 1);
    uint32_t out_va = arg32(ctx, 2);
    uint32_t cnt_va = arg32(ctx, 3);
    auto rc = ctab_resolve(ctx, ct, handle);
    if (!rc.desc) { ret_stdcall(ctx, 16, 0x80070057u); return; }
    const auto& c = *rc.desc;
    if (out_va) {
        // D3DXCONSTANT_DESC (48 bytes)
        std::memset(ctx->mem + out_va, 0, 48);
        wr32(ctx->mem, out_va + 0,  c.name_va);
        wr32(ctx->mem, out_va + 4,  c.reg_set);
        wr32(ctx->mem, out_va + 8,  c.reg_idx + rc.reg_offset);
        wr32(ctx->mem, out_va + 12, c.reg_cnt);
        wr32(ctx->mem, out_va + 16, c.klass);
        wr32(ctx->mem, out_va + 20, c.type);
        wr32(ctx->mem, out_va + 24, c.rows);
        wr32(ctx->mem, out_va + 28, c.cols);
        wr32(ctx->mem, out_va + 32, c.elems);
        wr32(ctx->mem, out_va + 40, c.reg_cnt * 16); // Bytes (DefaultValue at +44 stays 0)
    }
    if (cnt_va) wr32(ctx->mem, cnt_va, 1);
    ret_stdcall(ctx, 16, 0);
}
void ctab_GetSamplerIndex(CpuCtx* ctx) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    uint32_t handle = arg32(ctx, 1);
    auto rc = ctab_resolve(ctx, ct, handle);
    uint32_t res = 0xFFFFFFFFu;
    if (rc.desc && rc.desc->reg_set == 3) {
        // the register number for vertex shaders too: callers add D3DVERTEXTEXTURESAMPLER0 themselves (issue 30)
        res = static_cast<uint32_t>(rc.desc->reg_idx) + rc.reg_offset;
    }
    if (std::getenv("SCARBOROUGH_TRACE_CTAB") && res == 0xFFFFFFFFu) {
        static int n = 0;
        if (++n <= 40) {
            const char* nm = (handle >= 0x10000u && handle < 0x80000000u) ? reinterpret_cast<const char*>(ctx->mem + handle) : "<id>";
            std::fprintf(stderr, "[CTAB GetSamplerIndex MISS handle=0x%x('%s') is_ps=%d consts=", handle, nm, ct ? ct->is_ps : -1);
            if (ct) for (const auto& c : ct->consts) if (c.reg_set == 3) std::fprintf(stderr, "%s(ri=%u,el=%u) ", c.name.c_str(), c.reg_idx, c.elems);
            std::fprintf(stderr, "]\n");
        }
    }
    ret_stdcall(ctx, 8, res);
}
void ctab_GetConstant(CpuCtx* ctx) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    uint32_t idx = arg32(ctx, 2);
    if (!ct || idx >= ct->consts.size()) { ret_stdcall(ctx, 12, 0); return; }
    ret_stdcall(ctx, 12, idx + 1);
}
void ctab_GetConstantByName(CpuCtx* ctx) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    const char* name = arg_cstr(ctx, 2);
    uint32_t found = 0;
    if (ct && name) {
        const char* raw = (name[0] == '$') ? (name + 1) : name;
        std::string s(raw);
        uint32_t elem = 0;
        size_t lb = s.find('[');
        if (lb != std::string::npos) {
            elem = static_cast<uint32_t>(std::strtoul(s.c_str() + lb + 1, nullptr, 10));
            s.resize(lb);
        }
        for (size_t i = 0; i < ct->consts.size(); ++i) {
            if (ct->consts[i].name == s) {
                found = (elem << 16) | static_cast<uint32_t>(i + 1);
                break;
            }
        }
        if (!found && ct->synthetic) {
            ConstDesc cd;
            cd.name = s;
            cd.name_va = get_memory().alloc_cstr(s);
            cd.reg_set = 2; // float4
            cd.reg_idx = static_cast<uint16_t>(ct->consts.size() * 4);
            cd.reg_cnt = 4;
            ct->consts.push_back(std::move(cd));
            found = static_cast<uint32_t>(ct->consts.size());
        }
    }
    ret_stdcall(ctx, 12, found);
}

void ctab_SetFloat(CpuCtx* ctx) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    uint32_t dev = arg32(ctx, 1), handle = arg32(ctx, 2);
    float f = argf32(ctx, 3);
    if (auto rc = ctab_resolve(ctx, ct, handle); rc.desc) {
        float v[4] = { f, 0.0f, 0.0f, 0.0f };
        d3d9_helper_set_const_f(ctx, dev, ct->is_ps, rc.desc->reg_idx + rc.reg_offset, v, 1);
    }
    ret_stdcall(ctx, 16, 0);
}
void ctab_SetFloatArray(CpuCtx* ctx) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    uint32_t dev = arg32(ctx, 1), handle = arg32(ctx, 2), data_va = arg32(ctx, 3), cnt = arg32(ctx, 4);
    if (auto rc = ctab_resolve(ctx, ct, handle); rc.desc && data_va && cnt > 0) {
        uint32_t nvec = std::min<uint32_t>((cnt + 3) / 4, rc.desc->reg_cnt ? rc.desc->reg_cnt : 1u);
        std::vector<float> tmp(nvec * 4, 0.0f);
        std::memcpy(tmp.data(), ctx->mem + data_va, std::min<uint32_t>(cnt, nvec * 4) * 4);
        d3d9_helper_set_const_f(ctx, dev, ct->is_ps, rc.desc->reg_idx + rc.reg_offset, tmp.data(), nvec);
    }
    ret_stdcall(ctx, 20, 0);
}
constexpr float kParticleSpread = 4.6f; // box lengths between the two ends of a cloud
void ctab_SetVector(CpuCtx* ctx) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    uint32_t dev = arg32(ctx, 1), handle = arg32(ctx, 2), vec_va = arg32(ctx, 3);
    if (auto rc = ctab_resolve(ctx, ct, handle); rc.desc && vec_va) {
        float v[4];
        std::memcpy(v, ctx->mem + vec_va, 16);
        // The quad particle shaders (g_ofs_pos) place a particle at frac((g_r_spd * random + g_spd) * time +
        // offset), so the random speed is all that spreads them. Some emitters have none in the game's data
        // (the small rubble around Fortitudo in Chapter 3) and all 1,001 quads land on one point; the console
        // versions show them spread out and hanging still. The game sets the time (g_Param.x) just before the
        // speeds, so a speed of spread / time puts every quad on its own fixed spot.
        static float particle_time = 0.0f;
        if (!ct->is_ps && rc.desc->name == "g_Param") particle_time = v[0];
        if (!ct->is_ps && rc.desc->name == "g_r_spd" && v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f && particle_time > 0.0f &&
            std::any_of(ct->consts.begin(), ct->consts.end(), [](const ConstDesc& c) { return c.name == "g_ofs_pos"; })) {
            v[0] = v[1] = v[2] = kParticleSpread / particle_time;
        }
        d3d9_helper_set_const_f(ctx, dev, ct->is_ps, rc.desc->reg_idx + rc.reg_offset, v, 1);
    }
    ret_stdcall(ctx, 16, 0);
}
void ctab_SetVectorArray(CpuCtx* ctx) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    uint32_t dev = arg32(ctx, 1), handle = arg32(ctx, 2), vec_va = arg32(ctx, 3), cnt = arg32(ctx, 4);
    if (auto rc = ctab_resolve(ctx, ct, handle); rc.desc && vec_va && cnt > 0) {
        d3d9_helper_set_const_f(ctx, dev, ct->is_ps, rc.desc->reg_idx + rc.reg_offset, reinterpret_cast<const float*>(ctx->mem + vec_va), cnt);
    }
    ret_stdcall(ctx, 20, 0);
}
void ctab_SetMatrix(CpuCtx* ctx) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    uint32_t dev = arg32(ctx, 1), handle = arg32(ctx, 2), mat_va = arg32(ctx, 3);
    if (auto rc = ctab_resolve(ctx, ct, handle); rc.desc && mat_va) {
        Mat4 src = rd_mat4(ctx->mem, mat_va);
        uint32_t ridx = rc.desc->reg_idx + rc.reg_offset;
        if (rc.desc->klass == 3) {
            Mat4 tr{};
            for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) tr.m[i * 4 + j] = src.m[j * 4 + i];
            d3d9_helper_set_const_f(ctx, dev, ct->is_ps, ridx, tr.m, std::min<uint32_t>(rc.desc->reg_cnt ? rc.desc->reg_cnt : 4u, 4u));
        } else {
            d3d9_helper_set_const_f(ctx, dev, ct->is_ps, ridx, src.m, std::min<uint32_t>(rc.desc->reg_cnt ? rc.desc->reg_cnt : 4u, 4u));
        }
    }
    ret_stdcall(ctx, 16, 0);
}
void ctab_SetMatrixTranspose(CpuCtx* ctx) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    uint32_t dev = arg32(ctx, 1), handle = arg32(ctx, 2), mat_va = arg32(ctx, 3);
    if (auto rc = ctab_resolve(ctx, ct, handle); rc.desc && mat_va) {
        Mat4 src = rd_mat4(ctx->mem, mat_va);
        d3d9_helper_set_const_f(ctx, dev, ct->is_ps, rc.desc->reg_idx + rc.reg_offset, src.m, std::min<uint32_t>(rc.desc->reg_cnt ? rc.desc->reg_cnt : 4u, 4u));
    }
    ret_stdcall(ctx, 16, 0);
}
void ctab_set_matrix_array_impl(CpuCtx* ctx, bool is_transpose, bool is_ptr_array) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    uint32_t dev = arg32(ctx, 1), handle = arg32(ctx, 2), arr_va = arg32(ctx, 3), cnt = arg32(ctx, 4);
    if (auto rc = ctab_resolve(ctx, ct, handle); rc.desc && arr_va && cnt > 0) {
        const auto& c = *rc.desc;
        uint32_t ridx = c.reg_idx + rc.reg_offset;
        uint32_t regs_per = (c.klass == 3) ? (c.cols ? c.cols : 4u) : (c.rows ? c.rows : 4u);
        if (c.elems > 1 && c.reg_cnt >= c.elems) {
            uint32_t st = c.reg_cnt / c.elems;
            if (st >= 1 && st <= 4) regs_per = st;
        }
        regs_per = std::clamp(regs_per, 1u, 4u);
        uint32_t max_regs = (ridx < 256) ? (256u - ridx) : 0u;
        uint32_t max_mats = std::min(cnt, max_regs / regs_per);
        bool do_transpose = is_transpose ? (c.klass != 3) : (c.klass == 3);
        if (max_mats > 0) {
            std::vector<float> buf(max_mats * regs_per * 4, 0.0f);
            for (uint32_t m = 0; m < max_mats; ++m) {
                uint32_t mva = is_ptr_array ? rd32(ctx->mem, arr_va + m * 4) : (arr_va + m * 64);
                if (!mva) continue;
                Mat4 src = rd_mat4(ctx->mem, mva);
                if (do_transpose) {
                    Mat4 tr{};
                    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) tr.m[i * 4 + j] = src.m[j * 4 + i];
                    std::memcpy(&buf[m * regs_per * 4], tr.m, regs_per * 16);
                } else {
                    std::memcpy(&buf[m * regs_per * 4], src.m, regs_per * 16);
                }
            }
            d3d9_helper_set_const_f(ctx, dev, ct->is_ps, ridx, buf.data(), max_mats * regs_per);
        }
    }
    ret_stdcall(ctx, 20, 0);
}
void ctab_SetMatrixArray(CpuCtx* ctx)                 { ctab_set_matrix_array_impl(ctx, false, false); }
void ctab_SetMatrixPointerArray(CpuCtx* ctx)          { ctab_set_matrix_array_impl(ctx, false, true); }
void ctab_SetMatrixTransposeArray(CpuCtx* ctx)        { ctab_set_matrix_array_impl(ctx, true,  false); }
void ctab_SetMatrixTransposePointerArray(CpuCtx* ctx) { ctab_set_matrix_array_impl(ctx, true,  true); }

void ctab_SetValue(CpuCtx* ctx) {
    auto* ct = com_get<ConstTableObj>(ctx, arg32(ctx, 0));
    uint32_t dev = arg32(ctx, 1), handle = arg32(ctx, 2), data_va = arg32(ctx, 3), bytes = arg32(ctx, 4);
    if (auto rc = ctab_resolve(ctx, ct, handle); rc.desc && data_va && bytes > 0) {
        uint32_t nvec = std::max(1u, (bytes + 15) / 16);
        std::vector<float> tmp(nvec * 4, 0.0f);
        std::memcpy(tmp.data(), ctx->mem + data_va, std::min<uint32_t>(bytes, nvec * 16));
        d3d9_helper_set_const_f(ctx, dev, ct->is_ps, rc.desc->reg_idx + rc.reg_offset, tmp.data(), nvec);
    }
    ret_stdcall(ctx, 20, 0);
}

template <uint32_t ArgBytes>
void ctab_ok(CpuCtx* ctx) { ret_stdcall(ctx, ArgBytes, 0); }

void init_ctab_vtable() {
    if (g_vt_ctab) return;
    g_vt_ctab = com_create_vtable("ID3DXConstantTable", {
        /* 0  */ { "QueryInterface",    [](CpuCtx* c) { ret_stdcall(c, 12, 0x80004002u); } },
        /* 1  */ { "AddRef",            [](CpuCtx* c) { ret_stdcall(c, 4, 2); } },
        /* 2  */ { "Release",           [](CpuCtx* c) { ret_stdcall(c, 4, 1); } },
        /* 3  */ { "GetBufferPointer",  &ctab_ok<4> },
        /* 4  */ { "GetBufferSize",     &ctab_ok<4> },
        /* 5  */ { "GetDesc",           &ctab_GetDesc },
        /* 6  */ { "GetConstantDesc",   &ctab_GetConstantDesc },
        /* 7  */ { "GetSamplerIndex",   &ctab_GetSamplerIndex },
        /* 8  */ { "GetConstant",       &ctab_GetConstant },
        /* 9  */ { "GetConstantByName", &ctab_GetConstantByName },
        /* 10 */ { "GetConstantElement",[](CpuCtx* c) {
            uint32_t h = arg32(c, 1), idx = arg32(c, 2);
            ret_stdcall(c, 12, h ? ((idx << 16) | (h & 0xFFFFu)) : 0u);
        } },
        /* 11 */ { "SetDefaults",       &ctab_ok<8> },
        /* 12 */ { "SetValue",          &ctab_SetValue },
        /* 13 */ { "SetBool",           &ctab_ok<16> },
        /* 14 */ { "SetBoolArray",      &ctab_ok<20> },
        /* 15 */ { "SetInt",            &ctab_ok<16> },
        /* 16 */ { "SetIntArray",       &ctab_ok<20> },
        /* 17 */ { "SetFloat",          &ctab_SetFloat },
        /* 18 */ { "SetFloatArray",     &ctab_SetFloatArray },
        /* 19 */ { "SetVector",         &ctab_SetVector },
        /* 20 */ { "SetVectorArray",    &ctab_SetVectorArray },
        /* 21 */ { "SetMatrix",         &ctab_SetMatrix },
        /* 22 */ { "SetMatrixArray",    &ctab_SetMatrixArray },
        /* 23 */ { "SetMatrixPointerArray", &ctab_SetMatrixPointerArray },
        /* 24 */ { "SetMatrixTranspose",&ctab_SetMatrixTranspose },
        /* 25 */ { "SetMatrixTransposeArray", &ctab_SetMatrixTransposeArray },
        /* 26 */ { "SetMatrixTransposePointerArray", &ctab_SetMatrixTransposePointerArray },
    });
}

void d3dx_GetShaderConstantTable(CpuCtx* ctx) {
    init_ctab_vtable();
    uint32_t func_va = arg32(ctx, 0);
    uint32_t out_va  = arg32(ctx, 1);
    auto* ct = new ConstTableObj();

    // Scan shader tokens for CTAB comment token (opcode 0xFFFE, magic 'CTAB')
    if (func_va) {
        uint32_t ver = rd32(ctx->mem, func_va);
        ct->is_ps = (((ver >> 16) & 0xFFFFu) == 0xFFFFu);
        const uint32_t* tok = reinterpret_cast<const uint32_t*>(ctx->mem + func_va);
        for (size_t i = 1; i < 65536; ++i) {
            uint32_t t = tok[i];
            if (t == 0x0000FFFFu) break; // D3DSIO_END
            if ((t & 0xFFFFu) == 0xFFFEu) {
                uint32_t dwords = (t >> 16) & 0x7FFFu;
                if (dwords >= 7 && tok[i + 1] == 0x42415443u /*'CTAB'*/) {
                    const uint8_t* ctab = reinterpret_cast<const uint8_t*>(&tok[i + 2]);
                    uint32_t num_consts = 0, const_info_off = 0;
                    std::memcpy(&num_consts, ctab + 12, 4);
                    std::memcpy(&const_info_off, ctab + 16, 4);
                    for (uint32_t k = 0; k < num_consts && k < 512; ++k) {
                        const uint8_t* ci = ctab + const_info_off + k * 20;
                        uint32_t name_off = 0, type_off = 0;
                        uint16_t rset = 0, ridx = 0, rcnt = 0;
                        std::memcpy(&name_off, ci + 0, 4);
                        std::memcpy(&rset, ci + 4, 2);
                        std::memcpy(&ridx, ci + 6, 2);
                        std::memcpy(&rcnt, ci + 8, 2);
                        std::memcpy(&type_off, ci + 12, 4);
                        ConstDesc cd;
                        cd.name = reinterpret_cast<const char*>(ctab + name_off);
                        cd.name_va = get_memory().alloc_cstr(cd.name);
                        cd.reg_set = rset;
                        cd.reg_idx = ridx;
                        cd.reg_cnt = rcnt;
                        const uint8_t* ti = ctab + type_off;
                        std::memcpy(&cd.klass, ti + 0, 2);
                        std::memcpy(&cd.type,  ti + 2, 2);
                        std::memcpy(&cd.rows,  ti + 4, 2);
                        std::memcpy(&cd.cols,  ti + 6, 2);
                        std::memcpy(&cd.elems, ti + 8, 2);
                        ct->consts.push_back(std::move(cd));
                    }
                    break;
                }
                i += dwords;
            }
        }
    }
    if (ct->consts.empty() && !ct->is_ps) {
        ct->synthetic = true;
    }
    uint32_t obj = com_create_object(g_vt_ctab, ct);
    if (out_va) wr32(ctx->mem, out_va, obj);
    ret_stdcall(ctx, 8, 0);
}

// ---------------- Texture / Shader / Effect Helpers ----------------
void d3dx_CreateTexture(CpuCtx* ctx) {
    uint32_t dev = arg32(ctx, 0), w = arg32(ctx, 1), h = arg32(ctx, 2), lvl = arg32(ctx, 3);
    uint32_t usage = arg32(ctx, 4), fmt = arg32(ctx, 5), pool = arg32(ctx, 6), out = arg32(ctx, 7);
    uint32_t tex = d3d9_helper_create_texture(ctx, dev, w, h, lvl, usage, fmt, pool);
    if (out) wr32(ctx->mem, out, tex);
    ret_stdcall(ctx, 32, tex ? 0u : 0x8007000Eu);
}

void d3dx_CreateCubeTexture(CpuCtx* ctx) {
    uint32_t dev = arg32(ctx, 0), edge = arg32(ctx, 1), lvl = arg32(ctx, 2);
    uint32_t usage = arg32(ctx, 3), fmt = arg32(ctx, 4), pool = arg32(ctx, 5), out = arg32(ctx, 6);
    uint32_t tex = d3d9_helper_create_cube_texture(ctx, dev, edge, lvl, usage, fmt, pool);
    if (out) wr32(ctx->mem, out, tex);
    ret_stdcall(ctx, 28, tex ? 0u : 0x8007000Eu);
}

void parse_dds_dims(const uint8_t* data, size_t sz, uint32_t& w, uint32_t& h, uint32_t& mips, uint32_t& fmt) {
    if (sz >= 128 && std::memcmp(data, "DDS ", 4) == 0) {
        std::memcpy(&h, data + 12, 4);
        std::memcpy(&w, data + 16, 4);
        std::memcpy(&mips, data + 28, 4);
        if (mips == 0) mips = 1;
        uint32_t pf_flags = 0, fourcc = 0, rgb_bits = 0, r_mask = 0, a_mask = 0;
        std::memcpy(&pf_flags, data + 80, 4);
        std::memcpy(&fourcc,   data + 84, 4);
        std::memcpy(&rgb_bits, data + 88, 4);
        std::memcpy(&r_mask,   data + 92, 4);
        std::memcpy(&a_mask,   data + 104, 4);
        if (pf_flags & 0x4u) {
            fmt = fourcc; // DXT1/DXT3/DXT5 or D3DFMT_A16B16G16R16F (113) etc.
        } else if (rgb_bits == 32) {
            if (r_mask == 0x000000FFu) fmt = a_mask ? 32 : 33; // A8B8G8R8 / X8B8G8R8
            else fmt = a_mask ? 21 : 22; // A8R8G8B8 / X8R8G8B8
        } else if (rgb_bits == 24) {
            fmt = 20; // R8G8B8
        } else if (rgb_bits == 16) {
            if (pf_flags & 0x20000u) fmt = 51; // A8L8
            else if (a_mask == 0xF000u) fmt = 26; // A4R4G4B4
            else if (a_mask == 0x8000u) fmt = 25; // A1R5G5B5
            else fmt = 23; // R5G6B5
        } else if (rgb_bits == 8) {
            fmt = (pf_flags & 0x2u) ? 28 : 50; // A8 / L8
        } else {
            fmt = 21;
        }
    }
}

bool decode_tga_bgra(const uint8_t* data, size_t sz, uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_bgra) {
    if (!data || sz < 18) return false;
    uint8_t id_len = data[0];
    uint8_t cmap_type = data[1];
    uint8_t img_type = data[2];
    if (cmap_type != 0) return false;
    bool is_rle = (img_type == 10 || img_type == 11);
    bool is_gray = (img_type == 3 || img_type == 11);
    bool is_truecolor = (img_type == 2 || img_type == 10);
    if (!is_gray && !is_truecolor) return false;

    uint16_t w = 0, h = 0;
    std::memcpy(&w, data + 12, 2);
    std::memcpy(&h, data + 14, 2);
    uint8_t bpp = data[16];
    uint8_t desc = data[17];
    if (w == 0 || h == 0 || w > 16384 || h > 16384) return false;
    if (is_gray && bpp != 8) return false;
    if (is_truecolor && bpp != 16 && bpp != 24 && bpp != 32) return false;

    size_t bpp_bytes = bpp / 8;
    size_t pos = 18u + id_len;
    if (pos >= sz) return false;

    size_t total_px = static_cast<size_t>(w) * static_cast<size_t>(h);
    std::vector<uint8_t> raw(total_px * 4);
    auto read_px = [&](size_t src_off, uint8_t* dst) {
        if (bpp == 8) {
            uint8_t v = data[src_off];
            dst[0] = v; dst[1] = v; dst[2] = v; dst[3] = 255;
        } else if (bpp == 16) {
            uint16_t v = 0;
            std::memcpy(&v, data + src_off, 2);
            dst[0] = static_cast<uint8_t>(((v >> 0) & 31) * 255 / 31);
            dst[1] = static_cast<uint8_t>(((v >> 5) & 31) * 255 / 31);
            dst[2] = static_cast<uint8_t>(((v >> 10) & 31) * 255 / 31);
            dst[3] = (v & 0x8000u) ? 255 : 0;
        } else if (bpp == 24) {
            dst[0] = data[src_off + 0];
            dst[1] = data[src_off + 1];
            dst[2] = data[src_off + 2];
            dst[3] = 255;
        } else {
            dst[0] = data[src_off + 0];
            dst[1] = data[src_off + 1];
            dst[2] = data[src_off + 2];
            dst[3] = data[src_off + 3];
        }
    };

    if (!is_rle) {
        if (pos + total_px * bpp_bytes > sz) return false;
        for (size_t i = 0; i < total_px; ++i) {
            read_px(pos + i * bpp_bytes, raw.data() + i * 4);
        }
    } else {
        size_t px_idx = 0;
        while (px_idx < total_px) {
            if (pos >= sz) return false;
            uint8_t hdr = data[pos++];
            size_t count = static_cast<size_t>(hdr & 0x7Fu) + 1u;
            if (px_idx + count > total_px) return false;
            if (hdr & 0x80u) {
                if (pos + bpp_bytes > sz) return false;
                uint8_t px[4];
                read_px(pos, px);
                pos += bpp_bytes;
                for (size_t k = 0; k < count; ++k) {
                    std::memcpy(raw.data() + (px_idx + k) * 4, px, 4);
                }
            } else {
                if (pos + count * bpp_bytes > sz) return false;
                for (size_t k = 0; k < count; ++k) {
                    read_px(pos + k * bpp_bytes, raw.data() + (px_idx + k) * 4);
                }
                pos += count * bpp_bytes;
            }
            px_idx += count;
        }
    }

    bool top_down = (desc & 0x20u) != 0;
    bool right_to_left = (desc & 0x10u) != 0;
    out_bgra.resize(total_px * 4);
    for (uint32_t y = 0; y < h; ++y) {
        uint32_t dst_y = top_down ? y : (h - 1u - y);
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t dst_x = right_to_left ? (w - 1u - x) : x;
            std::memcpy(out_bgra.data() + (static_cast<size_t>(dst_y) * w + dst_x) * 4,
                        raw.data() + (static_cast<size_t>(y) * w + x) * 4, 4);
        }
    }
    out_w = w;
    out_h = h;
    return true;
}

void d3dx_CreateTextureFromFileInMemoryEx(CpuCtx* ctx) {
    uint32_t dev = arg32(ctx, 0), data_va = arg32(ctx, 1), data_sz = arg32(ctx, 2);
    uint32_t w = arg32(ctx, 3), h = arg32(ctx, 4), lvl = arg32(ctx, 5);
    uint32_t usage = arg32(ctx, 6), fmt = arg32(ctx, 7), pool = arg32(ctx, 8);
    uint32_t info_va = arg32(ctx, 12), out = arg32(ctx, 14);
    const uint8_t* src = data_va ? (ctx->mem + data_va) : nullptr;
    auto is_d3dx_default = [](uint32_t v) { return v == 0 || v == 0xFFFFFFFFu || v == 0xFFFFFFFEu; };
    uint32_t dw = is_d3dx_default(w) ? 64 : w;
    uint32_t dh = is_d3dx_default(h) ? 64 : h;
    uint32_t dm = is_d3dx_default(lvl) ? 1 : lvl;
    uint32_t df = is_d3dx_default(fmt) ? 21 : fmt;
    uint32_t iff = 4; // D3DXIFF_DDS

    bool is_dds = src && data_sz >= 128 && std::memcmp(src, "DDS ", 4) == 0;
    bool is_tga = false;
    std::vector<uint8_t> tga_bgra;
    if (is_dds) {
        parse_dds_dims(src, data_sz, dw, dh, dm, df);
    } else if (src && data_sz >= 18) {
        uint32_t tw = 0, th = 0;
        if (decode_tga_bgra(src, data_sz, tw, th, tga_bgra)) {
            is_tga = true;
            if (is_d3dx_default(w)) dw = tw;
            if (is_d3dx_default(h)) dh = th;
            if (is_d3dx_default(lvl)) dm = 1;
            df = 21; // D3DFMT_A8R8G8B8
            iff = 3; // D3DXIFF_TGA
        }
    }

    uint32_t tex = d3d9_helper_create_texture(ctx, dev, dw, dh, dm, usage, df, pool);
    if (tex && is_dds) {
        d3d9_helper_upload_dds_2d(ctx, tex, src, data_sz);
    } else if (tex && is_tga && !tga_bgra.empty()) {
        d3d9_helper_upload_raw_2d(ctx, tex, tga_bgra.data(), tga_bgra.size());
    }
    if (info_va) {
        wr32(ctx->mem, info_va + 0, dw);
        wr32(ctx->mem, info_va + 4, dh);
        wr32(ctx->mem, info_va + 8, 1);
        wr32(ctx->mem, info_va + 12, dm);
        wr32(ctx->mem, info_va + 16, df);
        wr32(ctx->mem, info_va + 20, 3); // D3DRTYPE_TEXTURE
        wr32(ctx->mem, info_va + 24, iff);
    }
    if (out) wr32(ctx->mem, out, tex);
    ret_stdcall(ctx, 60, tex ? 0u : 0x8007000Eu);
}

void d3dx_CreateCubeTextureFromFileInMemoryEx(CpuCtx* ctx) {
    uint32_t dev = arg32(ctx, 0), data_va = arg32(ctx, 1), data_sz = arg32(ctx, 2);
    uint32_t size = arg32(ctx, 3), lvl = arg32(ctx, 4);
    uint32_t usage = arg32(ctx, 5), fmt = arg32(ctx, 6), pool = arg32(ctx, 7);
    uint32_t info_va = arg32(ctx, 11), out = arg32(ctx, 13);
    const uint8_t* dds = data_va ? (ctx->mem + data_va) : nullptr;
    uint32_t dw = (size == 0 || size == 0xFFFFFFFFu) ? 64 : size, dh = dw;
    uint32_t dm = (lvl == 0 || lvl == 0xFFFFFFFFu) ? 1 : lvl;
    uint32_t df = (fmt == 0 || fmt == 0xFFFFFFFFu) ? 21 : fmt;
    if (dds && data_sz >= 128) parse_dds_dims(dds, data_sz, dw, dh, dm, df);
    uint32_t tex = d3d9_helper_create_cube_texture(ctx, dev, dw, dm, usage, df, pool);
    if (tex && dds) d3d9_helper_upload_dds_cube(ctx, tex, dds, data_sz);
    if (info_va) {
        wr32(ctx->mem, info_va + 0, dw);
        wr32(ctx->mem, info_va + 4, dh);
        wr32(ctx->mem, info_va + 8, 1);
        wr32(ctx->mem, info_va + 12, dm);
        wr32(ctx->mem, info_va + 16, df);
        wr32(ctx->mem, info_va + 20, 5); // D3DRTYPE_CUBETEXTURE
        wr32(ctx->mem, info_va + 24, 4); // D3DXIFF_DDS
    }
    if (out) wr32(ctx->mem, out, tex);
    ret_stdcall(ctx, 56, tex ? 0u : 0x8007000Eu);
}

struct D3dxBufferObj {
    uint32_t data_va = 0;
    uint32_t size = 0;
};

uint32_t g_vt_d3dx_buf = 0;

uint32_t make_d3dx_buffer(const void* data, uint32_t size) {
    if (!g_vt_d3dx_buf) {
        g_vt_d3dx_buf = com_create_vtable("ID3DXBuffer", {
            { "QueryInterface", [](CpuCtx* c) { ret_stdcall(c, 12, 0x80004002u); } },
            { "AddRef",  [](CpuCtx* c) { ret_stdcall(c, 4, 2); } },
            { "Release", [](CpuCtx* c) { ret_stdcall(c, 4, 1); } },
            { "GetBufferPointer", [](CpuCtx* c) {
                auto* b = com_get<D3dxBufferObj>(c, arg32(c, 0));
                ret_stdcall(c, 4, b ? b->data_va : 0u);
            }},
            { "GetBufferSize", [](CpuCtx* c) {
                auto* b = com_get<D3dxBufferObj>(c, arg32(c, 0));
                ret_stdcall(c, 4, b ? b->size : 0u);
            }},
        });
    }
    auto* b = new D3dxBufferObj();
    b->size = size;
    b->data_va = get_memory().heap_alloc(std::max(size, 16u), 16, true);
    if (data && size > 0) std::memcpy(get_memory().base + b->data_va, data, size);
    return com_create_object(g_vt_d3dx_buf, b);
}

struct CtabEntrySpec {
    const char* name;
    uint16_t reg_set; // 2=float4, 3=sampler
    uint16_t reg_idx;
    uint16_t reg_cnt;
    uint16_t klass;   // 1=vec, 3=col-major matrix, 4=object
    uint16_t type;    // 3=float, 12=sampler2d
    uint16_t rows;
    uint16_t cols;
};

void append_ctab_comment(std::vector<uint32_t>& bc, uint32_t version, const std::vector<CtabEntrySpec>& entries) {
    // Build CTAB payload in bytes
    std::vector<uint8_t> buf;
    auto push_u16 = [&](uint16_t v) { buf.push_back(v & 0xFF); buf.push_back((v >> 8) & 0xFF); };
    auto push_u32 = [&](uint32_t v) {
        buf.push_back(v & 0xFF); buf.push_back((v >> 8) & 0xFF);
        buf.push_back((v >> 16) & 0xFF); buf.push_back((v >> 24) & 0xFF);
    };
    // 28-byte D3DXSHADER_CONSTANTTABLE header
    uint32_t n = static_cast<uint32_t>(entries.size());
    uint32_t info_off = 28;
    uint32_t type_base = info_off + n * 20;
    uint32_t str_base = type_base + n * 16;
    push_u32(28);       // Size
    push_u32(0);        // Creator
    push_u32(version);  // Version
    push_u32(n);        // Constants
    push_u32(info_off); // ConstantInfo offset
    push_u32(0);        // Flags
    push_u32(0);        // Target

    // Compute string offsets
    std::vector<uint32_t> name_offs;
    uint32_t cur_str = str_base;
    for (const auto& e : entries) {
        name_offs.push_back(cur_str);
        cur_str += static_cast<uint32_t>(std::strlen(e.name) + 1);
    }
    // 20-byte D3DXSHADER_CONSTANTINFO per entry
    for (uint32_t k = 0; k < n; ++k) {
        const auto& e = entries[k];
        push_u32(name_offs[k]);
        push_u16(e.reg_set);
        push_u16(e.reg_idx);
        push_u16(e.reg_cnt);
        push_u16(0); // Reserved
        push_u32(type_base + k * 16);
        push_u32(0); // DefaultValue
    }
    // 16-byte D3DXSHADER_TYPEINFO per entry
    for (uint32_t k = 0; k < n; ++k) {
        const auto& e = entries[k];
        push_u16(e.klass);
        push_u16(e.type);
        push_u16(e.rows);
        push_u16(e.cols);
        push_u16(1); // Elements
        push_u16(0); // StructMembers
        push_u32(0); // StructMemberInfo
    }
    for (const auto& e : entries) {
        const char* s = e.name;
        while (*s) buf.push_back(static_cast<uint8_t>(*s++));
        buf.push_back(0);
    }
    while (buf.size() & 3) buf.push_back(0);

    uint32_t payload_dwords = static_cast<uint32_t>(buf.size() / 4) + 1; // +1 for 'CTAB'
    bc.push_back(0x0000FFFEu | (payload_dwords << 16));
    bc.push_back(0x42415443u); // 'CTAB'
    for (size_t i = 0; i < buf.size(); i += 4) {
        uint32_t w = 0;
        std::memcpy(&w, &buf[i], 4);
        bc.push_back(w);
    }
}

void d3dx_SaveTextureToFileA(CpuCtx* ctx) { ret_stdcall(ctx, 16, 0); }
void d3dx_CompileShader(CpuCtx* ctx) {
    // D3DXCompileShader(pSrcData, SrcDataLen, pDefines, pInclude, pFunctionName, pProfile, Flags, ppShader, ppErrorMsgs, ppConstantTable)
    uint32_t src_va  = arg32(ctx, 0);
    uint32_t src_len = arg32(ctx, 1);
    const char* entry = arg_cstr(ctx, 4);
    const char* prof  = arg_cstr(ctx, 5);
    uint32_t pp_shader = arg32(ctx, 7);
    uint32_t pp_err    = arg32(ctx, 8);
    uint32_t pp_ctab   = arg32(ctx, 9);

    bool is_ps = (prof && (prof[0] == 'p' || prof[0] == 'P'));
    std::string hlsl;
    if (src_va && src_len > 0) {
        hlsl.assign(reinterpret_cast<const char*>(ctx->mem + src_va), src_len);
    }
    std::fprintf(stderr, "[scarborough] D3DXCompileShader(entry='%s', profile='%s', len=%u)\n",
                 entry ? entry : "?", prof ? prof : "?", src_len);
    if (!hlsl.empty() && std::getenv("SCARBOROUGH_DUMP_HLSL")) {
        static int idx = 0;
        char path[128];
        std::snprintf(path, sizeof(path), "/tmp/bayo_hlsl_%d_%s_%s.hlsl", idx++, entry ? entry : "x", prof ? prof : "x");
        if (auto* fp = std::fopen(path, "wb")) {
            std::fwrite(hlsl.data(), 1, hlsl.size(), fp);
            std::fclose(fp);
        }
    }

    auto sm_op  = [](uint32_t op, uint32_t len) -> uint32_t { return (len << 24) | op; };
    auto sm_dst = [](uint32_t rt, uint32_t rn, uint32_t mask = 0xFu) -> uint32_t {
        return 0x80000000u | ((rt & 7u) << 28) | (((rt >> 3) & 3u) << 11) | (mask << 16) | (rn & 0x7FFu);
    };
    auto sm_src = [](uint32_t rt, uint32_t rn, uint32_t sw = 0xE4u) -> uint32_t {
        return 0x80000000u | ((rt & 7u) << 28) | (((rt >> 3) & 3u) << 11) | (sw << 16) | (rn & 0x7FFu);
    };

    bool has_uvpos   = hlsl.find("g_UVPos") != std::string::npos;
    bool has_outline = hlsl.find("g_OutLineColor") != std::string::npos;
    bool has_sampler = hlsl.find("g_Sampler0") != std::string::npos;

    std::vector<uint32_t> bc;
    std::vector<CtabEntrySpec> ctab_entries;
    if (!is_ps) {
        bc.push_back(0xFFFE0300u); // vs_3_0
        ctab_entries.push_back({ "g_ViewProjMatrix", 2, 54, 4, 3, 3, 4, 4 });
        ctab_entries.push_back({ "g_WorldMatrix",    2, 58, 4, 3, 3, 4, 4 });
        if (has_uvpos) ctab_entries.push_back({ "g_UVPos", 2, 63, 1, 1, 3, 1, 4 });
        append_ctab_comment(bc, 0xFFFE0300u, ctab_entries);

        // dcl_position v0
        bc.push_back(sm_op(31, 2)); bc.push_back(0x80000000u | 0u); bc.push_back(sm_dst(1, 0, 0xF));
        // dcl_texcoord0 v1 (for HwShaderPTF with input UVs)
        if (has_sampler && !has_uvpos) {
            bc.push_back(sm_op(31, 2)); bc.push_back(0x80000000u | 5u); bc.push_back(sm_dst(1, 1, 0xF));
        }
        // dcl_position o0
        bc.push_back(sm_op(31, 2)); bc.push_back(0x80000000u | 0u); bc.push_back(sm_dst(6, 0, 0xF));
        // dcl_texcoord0 o1
        if (has_sampler || has_uvpos) {
            bc.push_back(sm_op(31, 2)); bc.push_back(0x80000000u | 5u); bc.push_back(sm_dst(6, 1, 0xF));
        }
        // m4x4 r0, v0, c58 (g_WorldMatrix)
        bc.push_back(sm_op(20, 3)); bc.push_back(sm_dst(0, 0, 0xF)); bc.push_back(sm_src(1, 0)); bc.push_back(sm_src(2, 58));
        // m4x4 o0, r0, c54 (g_ViewProjMatrix)
        bc.push_back(sm_op(20, 3)); bc.push_back(sm_dst(6, 0, 0xF)); bc.push_back(sm_src(0, 0)); bc.push_back(sm_src(2, 54));
        if (has_uvpos) {
            // mad o1.xy, c63.zwzw, v0.xyxy, c63.xyxy
            bc.push_back(sm_op(4, 4)); bc.push_back(sm_dst(6, 1, 0x3));
            bc.push_back(sm_src(2, 63, 0xEE)); bc.push_back(sm_src(1, 0, 0x44)); bc.push_back(sm_src(2, 63, 0x44));
        } else if (has_sampler) {
            // mov o1.xy, v1.xy
            bc.push_back(sm_op(1, 2)); bc.push_back(sm_dst(6, 1, 0x3)); bc.push_back(sm_src(1, 1, 0x44));
        }
        bc.push_back(0x0000FFFFu); // END
    } else {
        bc.push_back(0xFFFF0300u); // ps_3_0
        ctab_entries.push_back({ "g_MatrialColor", 2, 62, 1, 1, 3, 1, 4 });
        if (has_outline) ctab_entries.push_back({ "g_OutLineColor", 2, 63, 1, 1, 3, 1, 4 });
        if (has_sampler) {
            ctab_entries.push_back({ "g_Sampler0", 3, 0, 1, 4, 12, 1, 1 });
            ctab_entries.push_back({ "g_Texture0", 3, 0, 1, 4, 12, 1, 1 });
        }
        append_ctab_comment(bc, 0xFFFF0300u, ctab_entries);

        if (has_sampler) {
            // dcl_texcoord0 v0
            bc.push_back(sm_op(31, 2)); bc.push_back(0x80000000u | 5u); bc.push_back(sm_dst(1, 0, 0xF));
            // dcl_2d s0
            bc.push_back(sm_op(31, 2)); bc.push_back(0x80000000u | (2u << 27)); bc.push_back(sm_dst(10, 0, 0xF));
            // texld r0, v0, s0
            bc.push_back(sm_op(66, 3)); bc.push_back(sm_dst(0, 0, 0xF)); bc.push_back(sm_src(1, 0)); bc.push_back(sm_src(10, 0));
            // mul oC0, r0, c62
            bc.push_back(sm_op(5, 3));  bc.push_back(sm_dst(8, 0, 0xF)); bc.push_back(sm_src(0, 0)); bc.push_back(sm_src(2, 62));
        } else {
            // mov oC0, c62
            bc.push_back(sm_op(1, 2));  bc.push_back(sm_dst(8, 0, 0xF)); bc.push_back(sm_src(2, 62));
        }
        bc.push_back(0x0000FFFFu); // END
    }

    if (pp_shader) wr32(ctx->mem, pp_shader, make_d3dx_buffer(bc.data(), static_cast<uint32_t>(bc.size() * 4)));
    if (pp_err)    wr32(ctx->mem, pp_err, 0);
    if (pp_ctab) {
        init_ctab_vtable();
        auto* ct = new ConstTableObj();
        ct->is_ps = is_ps;
        for (const auto& e : ctab_entries) {
            ConstDesc cd;
            cd.name = e.name;
            cd.name_va = get_memory().alloc_cstr(e.name);
            cd.reg_set = e.reg_set; cd.reg_idx = e.reg_idx; cd.reg_cnt = e.reg_cnt;
            cd.klass = e.klass; cd.type = e.type; cd.rows = e.rows; cd.cols = e.cols; cd.elems = 1;
            ct->consts.push_back(std::move(cd));
        }
        wr32(ctx->mem, pp_ctab, com_create_object(g_vt_ctab, ct));
    }
    ret_stdcall(ctx, 40, 0);
}
void d3dx_CreateEffectPool(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 0);
    uint32_t vt = com_create_vtable("ID3DXEffectPool", {
        { "QueryInterface", [](CpuCtx* c) { ret_stdcall(c, 12, 0x80004002u); } },
        { "AddRef",  [](CpuCtx* c) { ret_stdcall(c, 4, 2); } },
        { "Release", [](CpuCtx* c) { ret_stdcall(c, 4, 1); } },
    });
    if (out) wr32(ctx->mem, out, com_create_object(vt, nullptr));
    ret_stdcall(ctx, 4, 0);
}

} // namespace

void register_d3dx9_shims() {
#define D3DX(name) register_dll_export("d3dx9_43.dll", "D3DX" #name, &d3dx_##name)
    D3DX(MatrixMultiply);
    D3DX(MatrixTranspose);
    D3DX(MatrixInverse);
    D3DX(MatrixTranslation);
    D3DX(MatrixScaling);
    D3DX(MatrixRotationX);
    D3DX(MatrixRotationY);
    D3DX(MatrixRotationZ);
    D3DX(MatrixRotationAxis);
    D3DX(MatrixRotationQuaternion);
    D3DX(QuaternionMultiply);
    D3DX(QuaternionNormalize);
    D3DX(QuaternionRotationAxis);
    D3DX(QuaternionSlerp);
    D3DX(Vec3Normalize);
    D3DX(Vec3TransformCoord);
    D3DX(Vec3TransformNormal);
    D3DX(PlaneTransform);
    D3DX(Vec3Project);
    D3DX(Float32To16Array);
    D3DX(GetShaderConstantTable);
    D3DX(CreateTexture);
    D3DX(CreateCubeTexture);
    D3DX(CreateTextureFromFileInMemoryEx);
    D3DX(CreateCubeTextureFromFileInMemoryEx);
    D3DX(SaveTextureToFileA);
    D3DX(CompileShader);
    D3DX(CreateEffectPool);
#undef D3DX
}

} // namespace scarborough

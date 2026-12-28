#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace scarborough {

struct ShaderSemanticDecl {
    uint8_t reg = 0;
    uint8_t usage = 0;       // D3DDECLUSAGE
    uint8_t usage_index = 0;
};

enum class SamplerDim : uint8_t {
    Tex2D = 0,
    Cube  = 1,
    Tex3D = 2,
};

struct TranslatedShader {
    bool is_pixel = false;
    std::string glsl;
    std::vector<uint32_t> spirv;
    uint32_t sampler_mask = 0; // bitmask of samplers s0..s15 used
    uint32_t input_mask = 0;   // bitmask of VS inputs a_in_0..a_in_15 declared/used
    bool c194_is_blur = false; // true if shader steps multi-tap blur offsets by 1/c194 (not SSAO or single-tap alignment)
    bool is_tone_map = false;  // the pass that gives the finished 3D scene its colours, c184 is the tint
    SamplerDim sampler_dim[16] = {};
    std::vector<ShaderSemanticDecl> inputs;
    std::vector<ShaderSemanticDecl> outputs;
};

// Translate D3D9 Shader Model 2.0 / 3.0 bytecode tokens to Vulkan GLSL 450 & SPIR-V (with disk cache)
TranslatedShader translate_d3d9_shader_to_spirv(const uint32_t* tokens);

} // namespace scarborough

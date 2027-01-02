/**
 * gfx_shader_trans.h — In-process GLSL 4.10 -> SPIR-V -> MSL 2.4 translator
 *
 * Implements Metal Ticket 03 decisions:
 *   - Rewrites #version 150 core -> #version 410 core
 *   - Injects `invariant gl_Position;` on vertex shaders (BS_SHADER_INVARIANT=1)
 *   - Links vertex + fragment together in one glslang program so inter-stage
 *     varyings match by name (identical [[user(locnN)]] across stages)
 *   - Translates via glslang + SPIRV-Cross (MSL 2.4, macOS 12+ compatible)
 *   - Applies explicit glBindAttribLocation / glBindFragDataLocation remapping
 *   - Applies fixup_clipspace (GL [-1, 1] Z -> Metal [0, 1] Z) and optional flip_vert_y
 *   - Reflects vertex attributes, fragment outputs, UBO blocks, and typed samplers
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum BsGfxShaderStage {
    BS_GFX_STAGE_VERT = 0,
    BS_GFX_STAGE_FRAG = 1,
} BsGfxShaderStage;

typedef enum BsGfxSamplerDim {
    BS_GFX_SAMPLER_2D       = 0,
    BS_GFX_SAMPLER_CUBE     = 1,
    BS_GFX_SAMPLER_3D       = 2,
    BS_GFX_SAMPLER_2D_ARRAY = 3,
    BS_GFX_SAMPLER_2D_MS    = 4,
    BS_GFX_SAMPLER_BUFFER   = 5,
} BsGfxSamplerDim;

typedef enum BsGfxAttrType {
    BS_GFX_ATTR_FLOAT = 0,
    BS_GFX_ATTR_UINT  = 1,
    BS_GFX_ATTR_INT   = 2,
} BsGfxAttrType;

typedef struct BsGfxShaderBinding {
    char     name[64];
    uint32_t binding;   /* MSL [[buffer(N)]], [[texture(N)]], [[attribute(N)]], or [[color(N)]] */
    uint32_t aux;       /* byte size for UBOs, sampler slot for textures */
    uint32_t dim;       /* BsGfxSamplerDim for samplers, BsGfxAttrType for vertex attribs */
} BsGfxShaderBinding;

typedef struct BsGfxLocationOverride {
    const char* name;
    uint32_t    location;
} BsGfxLocationOverride;

enum {
    BS_GFX_MAX_REFLECT_ATTRIBS  = 16,
    BS_GFX_MAX_REFLECT_OUTPUTS  = 8,
    BS_GFX_MAX_REFLECT_UBOS     = 16,
    BS_GFX_MAX_REFLECT_SAMPLERS = 16,
};

typedef struct BsGfxTranslatedShader {
    bool               ok;
    char*              msl_source; /* heap-allocated; release with bs_gfx_translated_shader_free */
    char               error_log[512];

    uint32_t           attrib_count;
    BsGfxShaderBinding attribs[BS_GFX_MAX_REFLECT_ATTRIBS];

    uint32_t           output_count;
    BsGfxShaderBinding outputs[BS_GFX_MAX_REFLECT_OUTPUTS];

    uint32_t           ubo_count;
    BsGfxShaderBinding ubos[BS_GFX_MAX_REFLECT_UBOS];

    uint32_t           sampler_count;
    BsGfxShaderBinding samplers[BS_GFX_MAX_REFLECT_SAMPLERS];
} BsGfxTranslatedShader;

/* Link vertex + fragment GLSL together in one glslang program so inter-stage
 * varyings receive matching locations, then translate both stages to MSL 2.4. */
bool bs_gfx_translate_program_glsl_to_msl(const char*                  vert_glsl,
                                          const char*                  frag_glsl,
                                          bool                         fixup_clipspace,
                                          bool                         flip_vert_y,
                                          bool                         inject_invariant,
                                          const BsGfxLocationOverride* vert_overrides,
                                          uint32_t                     vert_override_count,
                                          const BsGfxLocationOverride* frag_overrides,
                                          uint32_t                     frag_override_count,
                                          BsGfxTranslatedShader*       out_vert,
                                          BsGfxTranslatedShader*       out_frag);

/* Translate a single GLSL stage to MSL 2.4 with optional explicit location overrides. */
bool bs_gfx_translate_glsl_to_msl_ex(const char*                  glsl_source,
                                     BsGfxShaderStage             stage,
                                     bool                         fixup_clipspace,
                                     bool                         inject_invariant,
                                     const BsGfxLocationOverride* loc_overrides,
                                     uint32_t                     loc_override_count,
                                     BsGfxTranslatedShader*       out);

/* Convenience wrapper with no location overrides. */
bool bs_gfx_translate_glsl_to_msl(const char*            glsl_source,
                                  BsGfxShaderStage       stage,
                                  bool                   fixup_clipspace,
                                  bool                   inject_invariant,
                                  BsGfxTranslatedShader* out);

void bs_gfx_translated_shader_free(BsGfxTranslatedShader* s);

/* Returns true if built with glslang + spirv-cross support. */
bool bs_gfx_shader_translator_available(void);

#ifdef __cplusplus
}
#endif

/**
 * test_metal_shader_trans.c — Unit test for in-process GLSL -> SPIR-V -> MSL 2.4 translation.
 */
#include "gfx_shader_trans.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const char* kSampleVert =
    "#version 150 core\n"
    "#extension GL_ARB_shader_bit_encoding : require\n"
    "#define v0 attribPOSITION0\n"
    "#define v1 attribTEXCOORD0\n"
    "#define o0 varyingTEXCOORD0\n"
    "#define o1 gl_Position\n"
    "in vec4 v0;\n"
    "in vec4 v1;\n"
    "out vec4 o0;\n"
    "void main() {\n"
    "    o0.xy = v1.xy;\n"
    "    o1.xyzw = v0.xyzw;\n"
    "    gl_Position.z = gl_Position.z * 2.0 - gl_Position.w;\n"
    "}\n";

static const char* kSampleFrag =
    "#version 150 core\n"
    "#extension GL_ARB_shader_bit_encoding : require\n"
    "layout (std140) uniform ps_cbf0 { vec4 cb0[4]; } ps0;\n"
    "#define cb0 ps0.cb0\n"
    "#define v0 varyingTEXCOORD0\n"
    "#define o0 fragdata0\n"
    "in vec4 v0;\n"
    "out vec4 o0;\n"
    "uniform sampler2D samplerPS0;\n"
    "uniform sampler2D samplerPS1;\n"
    "uniform sampler2D samplerPS2;\n"
    "void main() {\n"
    "    vec4 r0, r1;\n"
    "    o0.w = cb0[3].w;\n"
    "    r0 = texture(samplerPS0, v0.xy);\n"
    "    r1 = texture(samplerPS1, v0.xy);\n"
    "    r0.y = r1.x;\n"
    "    r1 = texture(samplerPS2, v0.xy);\n"
    "    r0.z = r1.x;\n"
    "    r0.w = cb0[3].x;\n"
    "    o0.x = dot(cb0[0], r0);\n"
    "    o0.y = dot(cb0[1], r0);\n"
    "    o0.z = dot(cb0[2], r0);\n"
    "}\n";

/* Vertex outputs varyings in order (TEXCOORD0, TEXCOORD1, TEXCOORD4);
 * Fragment declares inputs in reversed order (TEXCOORD4, TEXCOORD0) + 3D/Cube samplers. */
static const char* kLinkedVert =
    "#version 150 core\n"
    "#extension GL_ARB_shader_bit_encoding : require\n"
    "in ivec4 attribPOSITION0;\n"
    "in vec4 attribTEXCOORD0;\n"
    "in uvec4 attribBLENDINDICES0;\n"
    "out vec4 varyingTEXCOORD0;\n"
    "out vec4 varyingTEXCOORD1;\n"
    "out vec4 varyingTEXCOORD4;\n"
    "void main() {\n"
    "    varyingTEXCOORD0 = attribTEXCOORD0;\n"
    "    varyingTEXCOORD1 = vec4(attribBLENDINDICES0);\n"
    "    varyingTEXCOORD4 = vec4(attribPOSITION0) * 0.5;\n"
    "    gl_Position = vec4(attribPOSITION0);\n"
    "}\n";

static const char* kLinkedFrag =
    "#version 150 core\n"
    "#extension GL_ARB_shader_bit_encoding : require\n"
    "in vec4 varyingTEXCOORD4;\n"
    "in vec4 varyingTEXCOORD0;\n"
    "out vec4 fragdata0;\n"
    "uniform sampler2D s2d;\n"
    "uniform samplerCube scube;\n"
    "uniform sampler3D s3d;\n"
    "void main() {\n"
    "    vec4 a = texture(s2d, varyingTEXCOORD0.xy);\n"
    "    vec4 b = texture(scube, varyingTEXCOORD4.xyz);\n"
    "    vec4 c = texture(s3d, varyingTEXCOORD0.xyz);\n"
    "    fragdata0 = a + b + c;\n"
    "}\n";

int main(void) {
    if (!bs_gfx_shader_translator_available()) {
        printf("[test_metal_shader_trans] SKIP (built without glslang/spirv-cross)\n");
        return 77;
    }

    BsGfxTranslatedShader vs = {0};
    bool ok_v = bs_gfx_translate_glsl_to_msl(kSampleVert, BS_GFX_STAGE_VERT, true, true, &vs);
    if (!ok_v) {
        fprintf(stderr, "vert translate failed: %s\n", vs.error_log);
        return 1;
    }
    assert(vs.msl_source != NULL);
    assert(strstr(vs.msl_source, "[[position, invariant]]") != NULL);
    assert(vs.attrib_count == 2);
    bs_gfx_translated_shader_free(&vs);

    BsGfxTranslatedShader fs = {0};
    bool ok_f = bs_gfx_translate_glsl_to_msl(kSampleFrag, BS_GFX_STAGE_FRAG, true, true, &fs);
    if (!ok_f) {
        fprintf(stderr, "frag translate failed: %s\n", fs.error_log);
        return 1;
    }
    assert(fs.msl_source != NULL);
    assert(fs.output_count == 1);
    assert(fs.ubo_count == 1);
    assert(strcmp(fs.ubos[0].name, "ps_cbf0") == 0);
    assert(fs.ubos[0].aux == 64); /* 4 * vec4 = 64 bytes */
    assert(fs.sampler_count == 3);
    bs_gfx_translated_shader_free(&fs);

    /* Test linked VS+FS translation: reversed varying order + flip_vert_y + typed samplers */
    BsGfxTranslatedShader lvs = {0}, lfs = {0};
    BsGfxLocationOverride v_ov[2] = {{"attribPOSITION0", 0}, {"attribTEXCOORD0", 3}};
    BsGfxLocationOverride f_ov[1] = {{"fragdata0", 0}};
    bool ok_link = bs_gfx_translate_program_glsl_to_msl(
        kLinkedVert, kLinkedFrag, true, true, true, v_ov, 2, f_ov, 1, &lvs, &lfs);
    if (!ok_link) {
        fprintf(stderr, "linked translate failed: v=%s f=%s\n", lvs.error_log, lfs.error_log);
        return 1;
    }
    assert(lvs.msl_source != NULL && lfs.msl_source != NULL);
    /* flip_vert_y must negate gl_Position.y */
    assert(strstr(lvs.msl_source, "gl_Position.y = -(out.gl_Position.y)") != NULL);
    /* Verify varyingTEXCOORD4 got the exact same [[user(locnN)]] in both VS and FS */
    const char* v_tc4 = strstr(lvs.msl_source, "varyingTEXCOORD4 [[user(locn");
    const char* f_tc4 = strstr(lfs.msl_source, "varyingTEXCOORD4 [[user(locn");
    assert(v_tc4 != NULL && f_tc4 != NULL);
    assert(strncmp(v_tc4, f_tc4, strlen("varyingTEXCOORD4 [[user(locn0)]]")) == 0);
    /* Verify sampler dimensions and vertex attribute base types reflected accurately */
    bool saw_pos_int = false, saw_uv_flt = false, saw_bi_uint = false;
    for (uint32_t i = 0; i < lvs.attrib_count; i++) {
        if (strcmp(lvs.attribs[i].name, "attribPOSITION0") == 0)     { assert(lvs.attribs[i].dim == BS_GFX_ATTR_INT);   saw_pos_int = true; }
        if (strcmp(lvs.attribs[i].name, "attribTEXCOORD0") == 0)     { assert(lvs.attribs[i].dim == BS_GFX_ATTR_FLOAT); saw_uv_flt  = true; }
        if (strcmp(lvs.attribs[i].name, "attribBLENDINDICES0") == 0) { assert(lvs.attribs[i].dim == BS_GFX_ATTR_UINT);  saw_bi_uint = true; }
    }
    assert(saw_pos_int && saw_uv_flt && saw_bi_uint);

    assert(lfs.sampler_count == 3);
    bool saw_2d = false, saw_cube = false, saw_3d = false;
    for (uint32_t i = 0; i < lfs.sampler_count; i++) {
        if (strcmp(lfs.samplers[i].name, "s2d") == 0)   { assert(lfs.samplers[i].dim == BS_GFX_SAMPLER_2D);   saw_2d = true; }
        if (strcmp(lfs.samplers[i].name, "scube") == 0) { assert(lfs.samplers[i].dim == BS_GFX_SAMPLER_CUBE); saw_cube = true; }
        if (strcmp(lfs.samplers[i].name, "s3d") == 0)   { assert(lfs.samplers[i].dim == BS_GFX_SAMPLER_3D);   saw_3d = true; }
    }
    assert(saw_2d && saw_cube && saw_3d);
    /* Verify HDR NaN/Inf + RG11B10F/FP16 clamp sanitizer is injected into fragment MSL */
    assert(strstr(lfs.msl_source, "isfinite(out.") != NULL);
    assert(strstr(lfs.msl_source, "64000.0f") != NULL);
    /* Verify fast::clamp / fast::max / fast::min are rewritten to IEEE precise:: equivalents */
    static const char* kMathFrag =
        "#version 150 core\n"
        "in vec4 varyingTEXCOORD0;\n"
        "out vec4 fragdata0;\n"
        "void main() {\n"
        "    vec4 a = clamp(varyingTEXCOORD0, 0.0, 1.0);\n"
        "    vec4 b = max(a, vec4(0.0001));\n"
        "    vec4 c = min(b, vec4(10.0));\n"
        "    fragdata0 = c;\n"
        "}\n";
    BsGfxTranslatedShader mfs = {0};
    bool ok_m = bs_gfx_translate_glsl_to_msl(kMathFrag, BS_GFX_STAGE_FRAG, true, true, &mfs);
    if (!ok_m) {
        fprintf(stderr, "math frag translate failed: %s\n", mfs.error_log);
        return 1;
    }
    assert(mfs.msl_source != NULL);
    assert(strstr(mfs.msl_source, "fast::clamp(") == NULL);
    assert(strstr(mfs.msl_source, "fast::max(") == NULL);
    assert(strstr(mfs.msl_source, "fast::min(") == NULL);
    assert(strstr(mfs.msl_source, "precise::clamp(") != NULL);
    assert(strstr(mfs.msl_source, "precise::max(") != NULL);
    assert(strstr(mfs.msl_source, "precise::min(") != NULL);
    bs_gfx_translated_shader_free(&mfs);
    bs_gfx_translated_shader_free(&lvs);
    bs_gfx_translated_shader_free(&lfs);

    printf("[test_metal_shader_trans] PASS (single + linked VS/FS varying match + flip_vert_y + sampler dims + precise math verified)\n");
    return 0;
}

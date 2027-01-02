/**
 * test_phase8_rhi.cpp — Verify Aspyr ASL D3D9-on-OpenGL 4.1 Core RHI:
 *   - S3TC/DXT1 texture upload
 *   - #version 150 core shader program
 *   - VBO/IBO + glDrawElementsBaseVertex (ASL_PT_TRIANGLELIST)
 */
#define GL_SILENCE_DEPRECATION
#include "asl_rhi.h"
#include "event_loop_sdl2.h"
#include "gl_context_sdl2.h"
#include <OpenGL/gl3.h>
#include <cassert>
#include <cstdio>

int main(void) {
    assert(bs_event_loop_init(nullptr) == 0);

    BioShockGLConfig cfg{};
    cfg.title        = "Phase 8 ASL RHI Test";
    cfg.width        = 320;
    cfg.height       = 240;
    cfg.core_profile = true;
    cfg.vsync        = 0;
    assert(bs_gl_init(&cfg) == 0);

    ASLDevice dev;
    assert(dev.init());
    std::printf("[phase8] S3TC/DXT support: %s\n", dev.supports_s3tc() ? "YES" : "NO");

    const char* vs =
        "#version 150 core\n"
        "in vec2 aPos;\n"
        "in vec2 aUV;\n"
        "out vec2 vUV;\n"
        "void main() { vUV = aUV; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const char* fs =
        "#version 150 core\n"
        "in vec2 vUV;\n"
        "out vec4 fragColor;\n"
        "uniform sampler2D uTex;\n"
        "uniform vec4 uTint;\n"
        "void main() { fragColor = texture(uTex, vUV) * uTint; }\n";

    uint32_t prog = dev.create_shader_program(vs, fs);
    assert(prog != 0);

    /* 4x4 DXT1 block (8 bytes) */
    const uint8_t dxt1_block[8] = { 0xe0, 0x07, 0x1f, 0x00, 0xaa, 0xaa, 0xaa, 0xaa };
    uint32_t tex = dev.create_texture_2d(4, 4, ASL_FMT_DXT1, dxt1_block, sizeof(dxt1_block));
    assert(tex != 0);

    const float verts[] = {
        -0.5f,  0.5f, 0.0f, 0.0f,
        -0.5f, -0.5f, 0.0f, 1.0f,
         0.5f, -0.5f, 1.0f, 1.0f,
         0.5f,  0.5f, 1.0f, 0.0f,
    };
    const uint16_t indices[] = { 0, 1, 2, 0, 2, 3 };
    uint32_t vbo = dev.create_vertex_buffer(verts, sizeof(verts));
    uint32_t ibo = dev.create_index_buffer(indices, sizeof(indices));

    const ASLVertexAttrib attribs[2] = {
        { 0, 2, 0 },
        { 1, 2, 2 * sizeof(float) },
    };

    dev.clear(0.1f, 0.1f, 0.2f, 1.0f);
    dev.set_shader_program(prog);
    const float tint[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    dev.set_uniform_vec4(prog, "uTint", tint);
    dev.set_uniform_int(prog, "uTex", 0);
    dev.bind_texture(0, tex);
    dev.set_stream_source(vbo, 4 * sizeof(float), attribs, 2);
    dev.set_indices(ibo, false);
    assert(dev.draw_indexed_primitive(ASL_PT_TRIANGLELIST, 0, 0, 2));
    assert(glGetError() == GL_NO_ERROR);
    dev.present();

    dev.destroy_buffer(vbo);
    dev.destroy_buffer(ibo);
    dev.destroy_texture(tex);
    dev.destroy_shader_program(prog);
    dev.shutdown();
    bs_gl_shutdown();

    std::printf("PASS: test_phase8_rhi\n");
    return 0;
}

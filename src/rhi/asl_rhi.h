/**
 * asl_rhi.h — Aspyr ASL D3D9-on-OpenGL 4.1 Core RHI (Phase 8)
 *
 * Implements the core rendering primitives lifted from:
 *   - FUN_0005e2f0 (0x0005e2f0): DrawIndexedPrimitive (D3DPRIMITIVETYPE 1..6)
 *   - FUN_000a3fa6 (0x000a3fa6): DrawIndexed (glDrawElementsBaseVertex)
 *   - FUN_00016ca4 / FUN_000af163: #version 150 core shader compile + link
 *   - FUN_000e2066 (0x000e2066): Present -> bs_gl_swap_buffers()
 */
#pragma once
#include <cstdint>
#include <cstddef>

enum ASLPrimitiveType {
    ASL_PT_POINTLIST     = 1,
    ASL_PT_LINELIST      = 2,
    ASL_PT_LINESTRIP     = 3,
    ASL_PT_TRIANGLELIST  = 4,
    ASL_PT_TRIANGLESTRIP = 5,
    ASL_PT_TRIANGLEFAN   = 6,
};

enum ASLPixelFormat {
    ASL_FMT_RGBA8 = 0,
    ASL_FMT_R8    = 1,
    ASL_FMT_DXT1  = 2,
    ASL_FMT_DXT3  = 3,
    ASL_FMT_DXT5  = 4,
};

struct ASLVertexAttrib {
    uint32_t location;
    int32_t  components; /* 1..4 floats */
    uint32_t offset;
};

class ASLDevice {
public:
    bool init();
    void shutdown();

    bool supports_s3tc() const { return s3tc_supported_; }

    void clear(float r, float g, float b, float a);
    void present();

    /* Buffers (VBO / EBO) */
    uint32_t create_vertex_buffer(const void* data, size_t size_bytes);
    uint32_t create_index_buffer(const void* data, size_t size_bytes);
    void     destroy_buffer(uint32_t buf);

    void set_stream_source(uint32_t vbo, uint32_t stride,
                           const ASLVertexAttrib* attribs, uint32_t attrib_count);
    void set_indices(uint32_t ibo, bool is_32bit);

    /* Textures (RGBA8, R8, DXT1/3/5) */
    uint32_t create_texture_2d(uint32_t width, uint32_t height, ASLPixelFormat fmt,
                               const void* data, size_t data_bytes);
    void     bind_texture(uint32_t slot, uint32_t tex);
    void     destroy_texture(uint32_t tex);

    /* Shaders (#version 150 core) */
    uint32_t create_shader_program(const char* vs_src, const char* fs_src);
    void     set_shader_program(uint32_t prog);
    void     set_uniform_vec4(uint32_t prog, const char* name, const float v[4]);
    void     set_uniform_mat4(uint32_t prog, const char* name, const float m[16]);
    void     set_uniform_int(uint32_t prog, const char* name, int val);
    void     destroy_shader_program(uint32_t prog);

    /* Draw (FUN_0005e2f0 / FUN_000a3fa6) */
    bool draw_indexed_primitive(ASLPrimitiveType prim_type, int32_t base_vertex,
                                uint32_t start_index, uint32_t prim_count,
                                uint32_t instance_count = 0);

private:
    uint32_t vao_ = 0;
    bool     s3tc_supported_ = false;
    bool     index_32bit_ = false;
};

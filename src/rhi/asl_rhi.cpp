/**
 * asl_rhi.cpp — Aspyr ASL D3D9-on-OpenGL 4.1 Core RHI (Phase 8)
 */
#define GL_SILENCE_DEPRECATION
#include "asl_rhi.h"
#include "gl_context_sdl2.h"
#include <OpenGL/gl3.h>
#include <OpenGL/gl3ext.h>
#include <SDL.h>
#include <cstdio>

static GLuint compile_gl_shader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        std::fprintf(stderr, "[asl_rhi] Shader compile error: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

bool ASLDevice::init() {
    s3tc_supported_ = SDL_GL_ExtensionSupported("GL_EXT_texture_compression_s3tc") == SDL_TRUE;
    glGenVertexArrays(1, &vao_);
    glBindVertexArray(vao_);
    return vao_ != 0;
}

void ASLDevice::shutdown() {
    if (vao_) {
        glDeleteVertexArrays(1, &vao_);
        vao_ = 0;
    }
}

void ASLDevice::clear(float r, float g, float b, float a) {
    int dw = 0, dh = 0;
    bs_gl_get_drawable_size(&dw, &dh);
    glViewport(0, 0, dw, dh);
    glClearColor(r, g, b, a);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

void ASLDevice::present() {
    bs_gl_swap_buffers();
}

uint32_t ASLDevice::create_vertex_buffer(const void* data, size_t size_bytes) {
    GLuint buf = 0;
    glGenBuffers(1, &buf);
    glBindBuffer(GL_ARRAY_BUFFER, buf);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)size_bytes, data, GL_STATIC_DRAW);
    return buf;
}

uint32_t ASLDevice::create_index_buffer(const void* data, size_t size_bytes) {
    GLuint buf = 0;
    glGenBuffers(1, &buf);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buf);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)size_bytes, data, GL_STATIC_DRAW);
    return buf;
}

void ASLDevice::destroy_buffer(uint32_t buf) {
    if (buf) glDeleteBuffers(1, &buf);
}

void ASLDevice::set_stream_source(uint32_t vbo, uint32_t stride,
                                  const ASLVertexAttrib* attribs, uint32_t attrib_count) {
    glBindVertexArray(vao_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    for (uint32_t i = 0; i < attrib_count; i++) {
        glEnableVertexAttribArray(attribs[i].location);
        glVertexAttribPointer(attribs[i].location, attribs[i].components,
                              GL_FLOAT, GL_FALSE, (GLsizei)stride,
                              (const void*)(uintptr_t)attribs[i].offset);
    }
}

void ASLDevice::set_indices(uint32_t ibo, bool is_32bit) {
    glBindVertexArray(vao_);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    index_32bit_ = is_32bit;
}

uint32_t ASLDevice::create_texture_2d(uint32_t width, uint32_t height, ASLPixelFormat fmt,
                                      const void* data, size_t data_bytes) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    switch (fmt) {
    case ASL_FMT_RGBA8:
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)width, (GLsizei)height,
                     0, GL_RGBA, GL_UNSIGNED_BYTE, data);
        break;
    case ASL_FMT_R8:
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, (GLsizei)width, (GLsizei)height,
                     0, GL_RED, GL_UNSIGNED_BYTE, data);
        break;
    case ASL_FMT_DXT1:
        glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT,
                               (GLsizei)width, (GLsizei)height, 0,
                               (GLsizei)data_bytes, data);
        break;
    case ASL_FMT_DXT3:
        glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT3_EXT,
                               (GLsizei)width, (GLsizei)height, 0,
                               (GLsizei)data_bytes, data);
        break;
    case ASL_FMT_DXT5:
        glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT,
                               (GLsizei)width, (GLsizei)height, 0,
                               (GLsizei)data_bytes, data);
        break;
    }
    return tex;
}

void ASLDevice::bind_texture(uint32_t slot, uint32_t tex) {
    glActiveTexture(GL_TEXTURE0 + slot);
    glBindTexture(GL_TEXTURE_2D, tex);
}

void ASLDevice::destroy_texture(uint32_t tex) {
    if (tex) glDeleteTextures(1, &tex);
}

uint32_t ASLDevice::create_shader_program(const char* vs_src, const char* fs_src) {
    GLuint vs = compile_gl_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_gl_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    /* #version 150 core lacks layout(location=); bind standard attribute names pre-link */
    glBindAttribLocation(prog, 0, "aPos");
    glBindAttribLocation(prog, 1, "aUV");
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

void ASLDevice::set_shader_program(uint32_t prog) {
    glUseProgram(prog);
}

void ASLDevice::set_uniform_vec4(uint32_t prog, const char* name, const float v[4]) {
    GLint loc = glGetUniformLocation(prog, name);
    if (loc >= 0) glUniform4fv(loc, 1, v);
}

void ASLDevice::set_uniform_mat4(uint32_t prog, const char* name, const float m[16]) {
    GLint loc = glGetUniformLocation(prog, name);
    if (loc >= 0) glUniformMatrix4fv(loc, 1, GL_FALSE, m);
}

void ASLDevice::set_uniform_int(uint32_t prog, const char* name, int val) {
    GLint loc = glGetUniformLocation(prog, name);
    if (loc >= 0) glUniform1i(loc, val);
}

void ASLDevice::destroy_shader_program(uint32_t prog) {
    if (prog) glDeleteProgram(prog);
}

bool ASLDevice::draw_indexed_primitive(ASLPrimitiveType prim_type, int32_t base_vertex,
                                       uint32_t start_index, uint32_t prim_count,
                                       uint32_t instance_count) {
    /* Exact D3DPRIMITIVETYPE -> GL mode & index count mapping from FUN_0005e2f0 */
    GLenum mode = GL_TRIANGLES;
    GLsizei index_count = 0;
    switch (prim_type) {
    case ASL_PT_POINTLIST:     mode = GL_POINTS;         index_count = (GLsizei)prim_count; break;
    case ASL_PT_LINELIST:      mode = GL_LINES;          index_count = (GLsizei)(prim_count * 2); break;
    case ASL_PT_LINESTRIP:     mode = GL_LINE_STRIP;     index_count = (GLsizei)(prim_count + 1); break;
    case ASL_PT_TRIANGLELIST:  mode = GL_TRIANGLES;      index_count = (GLsizei)(prim_count * 3); break;
    case ASL_PT_TRIANGLESTRIP: mode = GL_TRIANGLE_STRIP; index_count = (GLsizei)(prim_count + 2); break;
    case ASL_PT_TRIANGLEFAN:   mode = GL_TRIANGLE_FAN;   index_count = (GLsizei)(prim_count + 2); break;
    default: return false;
    }

    GLenum idx_type = index_32bit_ ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
    size_t idx_byte_offset = (size_t)start_index * (index_32bit_ ? 4 : 2);
    const void* offset_ptr = (const void*)(uintptr_t)idx_byte_offset;

    glBindVertexArray(vao_);
    if (instance_count == 0) {
        glDrawElementsBaseVertex(mode, index_count, idx_type, offset_ptr, base_vertex);
    } else {
        glDrawElementsInstancedBaseVertex(mode, index_count, idx_type, offset_ptr,
                                          (GLsizei)instance_count, base_vertex);
    }
    return true;
}

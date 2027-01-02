/**
 * gfx_metal.mm — Native Apple Silicon Metal backend (BS_BACKEND=metal)
 *
 * Milestone 2b + core Milestone 3:
 *   - SDL_WINDOW_METAL + SDL_Metal_CreateView + CAMetalLayer presentation
 *   - Persistent MTLBinaryArchive disk cache (macOS 12+ compatible)
 *   - In-process GLSL -> SPIR-V -> MSL 2.4 translation with explicit
 *     glBindAttribLocation / glBindFragDataLocation remapping at glLinkProgram
 *   - Triple-buffered MTLStorageModeShared ring for dynamic VBO/IBO/UBO streaming
 *   - All 16 Ticket 01 pixel formats (BC1/BC3/BC5/RGBA/HDR/3D LUT/Depth32F_S8)
 *   - FBO -> MTLRenderPassDescriptor coalescing + fullscreen blit PSO
 *   - VAO -> MTLVertexDescriptor + MTLRenderPipelineState / MTLDepthStencilState caches
 *   - Full ~100 runtime GL 4.1 Core entry-point dispatch table
 */
#import <Cocoa/Cocoa.h>
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <SDL.h>
#include <SDL_syswm.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <string>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "bs_gfx.h"
#include "event_loop_sdl2.h"
#include "gfx_shader_trans.h"

namespace {

constexpr uint32_t kMetalCacheSchemaVersion = 8;
constexpr uint32_t kMaxFramesInFlight       = 3;
constexpr size_t   kFrameRingBytes          = 64 * 1024 * 1024; /* 64 MB per frame in flight */
constexpr uint32_t kVertexBufferSlotBase    = 15;               /* [[buffer(0..14)]] UBOs, [[buffer(15..30)]] VBOs */
constexpr uint32_t kMaxUboSlots             = kVertexBufferSlotBase;
constexpr uint32_t kMaxVertexAttribs        = 16;
constexpr uint32_t kMaxTextureUnits         = 32;
constexpr uint32_t kMaxUboBindings          = 32;
constexpr uint32_t kMaxColorAttachments     = 8;
constexpr size_t   kMaxPooledSharedBufs     = 6;

/* Named OpenGL constants used across buffer, vertex, FBO, and sync paths */
constexpr uint32_t kGLByte                      = 0x1400u;
constexpr uint32_t kGLUnsignedByte              = 0x1401u;
constexpr uint32_t kGLShort                     = 0x1402u;
constexpr uint32_t kGLUnsignedShort             = 0x1403u;
constexpr uint32_t kGLFloat                     = 0x1406u;
constexpr uint32_t kGLHalfFloat                 = 0x140Bu;
constexpr uint32_t kGLColorBufferBit            = 0x4000u;
constexpr uint32_t kGLBgra                      = 0x80E1u;
constexpr uint32_t kGLUnsignedInt2_10_10_10Rev  = 0x8368u;
constexpr uint32_t kGLInt2_10_10_10Rev          = 0x8D9Fu;
constexpr uint32_t kGLElementArrayBuffer        = 0x8893u;
constexpr uint32_t kGLUniformBuffer             = 0x8A11u;
constexpr uint32_t kGLReadFramebuffer           = 0x8CA8u;
constexpr uint32_t kGLDrawFramebuffer           = 0x8CA9u;
constexpr uint32_t kGLFramebuffer               = 0x8D40u;
constexpr uint32_t kGLMapInvalidateRangeBit     = 0x0004u;
constexpr uint32_t kGLMapInvalidateBufferBit    = 0x0008u;
constexpr uint32_t kGLMapUnsynchronizedBit      = 0x0020u;
constexpr uint32_t kGLSyncFlushCommandsBit      = 0x0001u;
constexpr uint32_t kGLAlreadySignaled           = 0x911Au;
constexpr uint32_t kGLTimeoutExpired            = 0x911Bu;
constexpr uint32_t kGLConditionSatisfied        = 0x911Cu;

/* ---- Hashing helpers ----------------------------------------------------- */

static uint64_t fnv1a_bytes(const void* data, size_t len, uint64_t h = 14695981039346656037ULL) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t fnv1a_u64(uint64_t v, uint64_t h) {
    return fnv1a_bytes(&v, sizeof(v), h);
}

/* ---- GL -> Metal enum mappers -------------------------------------------- */

static bool mtl_diag_enabled() {
    static int s_diag = -1;
    if (s_diag < 0) {
        const char* e = getenv("BS_MTL_DIAG");
        s_diag = (e && e[0] == '1') ? 1 : 0;
    }
    return s_diag != 0;
}

static MTLPixelFormat gl_to_mtl_pixel_format(uint32_t gl_intfmt) {
    switch (gl_intfmt) {
        case 0x83F0u: return MTLPixelFormatBC1_RGBA;           /* GL_COMPRESSED_RGB_S3TC_DXT1_EXT */
        case 0x83F1u: return MTLPixelFormatBC1_RGBA;           /* GL_COMPRESSED_RGBA_S3TC_DXT1_EXT */
        case 0x8C4Cu: return MTLPixelFormatBC1_RGBA_sRGB;      /* GL_COMPRESSED_SRGB_S3TC_DXT1_EXT */
        case 0x8C4Du: return MTLPixelFormatBC1_RGBA_sRGB;      /* GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT */
        case 0x83F2u: return MTLPixelFormatBC2_RGBA;           /* GL_COMPRESSED_RGBA_S3TC_DXT3_EXT */
        case 0x8C4Eu: return MTLPixelFormatBC2_RGBA_sRGB;      /* GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT */
        case 0x83F3u: return MTLPixelFormatBC3_RGBA;           /* GL_COMPRESSED_RGBA_S3TC_DXT5_EXT */
        case 0x8C4Fu: return MTLPixelFormatBC3_RGBA_sRGB;      /* GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT */
        case 0x8DBBu: return MTLPixelFormatBC4_RUnorm;         /* GL_COMPRESSED_RED_RGTC1 */
        case 0x8DBCu: return MTLPixelFormatBC4_RSnorm;         /* GL_COMPRESSED_SIGNED_RED_RGTC1 */
        case 0x8DBDu: return MTLPixelFormatBC5_RGUnorm;        /* GL_COMPRESSED_RG_RGTC2 */
        case 0x8DBEu: return MTLPixelFormatBC5_RGSnorm;        /* GL_COMPRESSED_SIGNED_RG_RGTC2 */
        case 0x8058u: return MTLPixelFormatRGBA8Unorm;         /* GL_RGBA8 */
        case 0x1908u: return MTLPixelFormatRGBA8Unorm;         /* GL_RGBA */
        case 0x1907u: return MTLPixelFormatRGBA8Unorm;         /* GL_RGB -> RGBA8 */
        case 0x8051u: return MTLPixelFormatRGBA8Unorm;         /* GL_RGB8 -> RGBA8 */
        case 0x8C41u: return MTLPixelFormatRGBA8Unorm_sRGB;    /* GL_SRGB8 -> RGBA8_sRGB */
        case 0x8C43u: return MTLPixelFormatRGBA8Unorm_sRGB;    /* GL_SRGB8_ALPHA8 */
        case 0x8059u: return MTLPixelFormatRGB10A2Unorm;       /* GL_RGB10_A2 */
        case 0x8229u: return MTLPixelFormatR8Unorm;            /* GL_R8 */
        case 0x1903u: return MTLPixelFormatR8Unorm;            /* GL_RED */
        case 0x8F94u: return MTLPixelFormatR8Snorm;            /* GL_R8_SNORM */
        case 0x8F95u: return MTLPixelFormatRG8Snorm;           /* GL_RG8_SNORM */
        case 0x8F97u: return MTLPixelFormatRGBA8Snorm;         /* GL_RGBA8_SNORM */
        case 0x8227u: return MTLPixelFormatRG8Unorm;           /* GL_RG */
        case 0x822Bu: return MTLPixelFormatRG8Unorm;           /* GL_RG8 */
        case 0x822Au: return MTLPixelFormatR16Unorm;           /* GL_R16 */
        case 0x8F98u: return MTLPixelFormatR16Snorm;           /* GL_R16_SNORM */
        case 0x822Cu: return MTLPixelFormatRG16Unorm;          /* GL_RG16 */
        case 0x8F99u: return MTLPixelFormatRG16Snorm;          /* GL_RG16_SNORM */
        case 0x8054u: return MTLPixelFormatRGBA16Unorm;        /* GL_RGB16 -> RGBA16 */
        case 0x805Bu: return MTLPixelFormatRGBA16Unorm;        /* GL_RGBA16 */
        case 0x8F9Bu: return MTLPixelFormatRGBA16Snorm;        /* GL_RGBA16_SNORM */
        case 0x881Bu: return MTLPixelFormatRGBA16Float;        /* GL_RGB16F -> RGBA16F */
        case 0x881Au: return MTLPixelFormatRGBA16Float;        /* GL_RGBA16F */
        case 0x8815u: return MTLPixelFormatRGBA32Float;        /* GL_RGB32F -> RGBA32F */
        case 0x8814u: return MTLPixelFormatRGBA32Float;        /* GL_RGBA32F */
        case 0x8C3Au: return MTLPixelFormatRG11B10Float;       /* GL_R11F_G11F_B10F */
        case 0x822Eu: return MTLPixelFormatR32Float;           /* GL_R32F */
        case 0x822Du: return MTLPixelFormatR16Float;           /* GL_R16F */
        case 0x822Fu: return MTLPixelFormatRG16Float;          /* GL_RG16F */
        case 0x8230u: return MTLPixelFormatRG32Float;          /* GL_RG32F */
        case 0x8231u: return MTLPixelFormatR8Sint;             /* GL_R8I */
        case 0x8232u: return MTLPixelFormatR8Uint;             /* GL_R8UI */
        case 0x8233u: return MTLPixelFormatR16Sint;            /* GL_R16I */
        case 0x8234u: return MTLPixelFormatR16Uint;            /* GL_R16UI */
        case 0x8235u: return MTLPixelFormatR32Sint;            /* GL_R32I */
        case 0x8236u: return MTLPixelFormatR32Uint;            /* GL_R32UI */
        case 0x8237u: return MTLPixelFormatRG8Sint;            /* GL_RG8I */
        case 0x8238u: return MTLPixelFormatRG8Uint;            /* GL_RG8UI */
        case 0x8239u: return MTLPixelFormatRG16Sint;           /* GL_RG16I */
        case 0x823Au: return MTLPixelFormatRG16Uint;           /* GL_RG16UI */
        case 0x823Bu: return MTLPixelFormatRG32Sint;           /* GL_RG32I */
        case 0x823Cu: return MTLPixelFormatRG32Uint;           /* GL_RG32UI */
        case 0x8D8Eu: return MTLPixelFormatRGBA8Sint;          /* GL_RGBA8I */
        case 0x8D7Cu: return MTLPixelFormatRGBA8Uint;          /* GL_RGBA8UI */
        case 0x8D88u: return MTLPixelFormatRGBA16Sint;         /* GL_RGBA16I */
        case 0x8D76u: return MTLPixelFormatRGBA16Uint;         /* GL_RGBA16UI */
        case 0x8D82u: return MTLPixelFormatRGBA32Sint;         /* GL_RGBA32I */
        case 0x8D70u: return MTLPixelFormatRGBA32Uint;         /* GL_RGBA32UI */
        case 0x81A5u: return MTLPixelFormatDepth32Float;       /* GL_DEPTH_COMPONENT16 */
        case 0x81A7u: return MTLPixelFormatDepth32Float;       /* GL_DEPTH_COMPONENT32 */
        case 0x8CACu: return MTLPixelFormatDepth32Float;       /* GL_DEPTH_COMPONENT32F */
        case 0x81A6u: return MTLPixelFormatDepth32Float;       /* GL_DEPTH_COMPONENT24 */
        case 0x1902u: return MTLPixelFormatDepth32Float;       /* GL_DEPTH_COMPONENT */
        case 0x88F0u: return MTLPixelFormatDepth32Float_Stencil8; /* GL_DEPTH24_STENCIL8 -> D32F_S8 */
        case 0x8CADu: return MTLPixelFormatDepth32Float_Stencil8; /* GL_DEPTH32F_STENCIL8 */
        default: {
            if (mtl_diag_enabled()) {
                static std::unordered_set<uint32_t> s_seen_fmt;
                if (s_seen_fmt.insert(gl_intfmt).second) {
                    fprintf(stderr, "[gfx-metal-diag] unmapped gl_intfmt=0x%04x\n", gl_intfmt);
                }
            }
            return MTLPixelFormatRGBA8Unorm;
        }
    }
}

static uint16_t f32_to_f16(float f) {
    __fp16 h = static_cast<__fp16>(f);
    uint16_t bits = 0;
    memcpy(&bits, &h, sizeof(bits));
    return bits;
}

static float f16_to_f32(uint16_t bits) {
    __fp16 h = 0;
    memcpy(&h, &bits, sizeof(h));
    return static_cast<float>(h);
}

static bool is_depth_format(MTLPixelFormat fmt) {
    return fmt == MTLPixelFormatDepth32Float || fmt == MTLPixelFormatDepth32Float_Stencil8;
}

static bool is_compressed_format(MTLPixelFormat fmt) {
    return fmt == MTLPixelFormatBC1_RGBA || fmt == MTLPixelFormatBC1_RGBA_sRGB ||
           fmt == MTLPixelFormatBC2_RGBA || fmt == MTLPixelFormatBC2_RGBA_sRGB ||
           fmt == MTLPixelFormatBC3_RGBA || fmt == MTLPixelFormatBC3_RGBA_sRGB ||
           fmt == MTLPixelFormatBC4_RUnorm || fmt == MTLPixelFormatBC4_RSnorm ||
           fmt == MTLPixelFormatBC5_RGUnorm || fmt == MTLPixelFormatBC5_RGSnorm;
}

static size_t bytes_per_pixel_or_block(MTLPixelFormat fmt) {
    switch (fmt) {
        case MTLPixelFormatBC1_RGBA:
        case MTLPixelFormatBC1_RGBA_sRGB:
        case MTLPixelFormatBC4_RUnorm:
        case MTLPixelFormatBC4_RSnorm:    return 8;
        case MTLPixelFormatBC2_RGBA:
        case MTLPixelFormatBC2_RGBA_sRGB:
        case MTLPixelFormatBC3_RGBA:
        case MTLPixelFormatBC3_RGBA_sRGB:
        case MTLPixelFormatBC5_RGUnorm:
        case MTLPixelFormatBC5_RGSnorm:   return 16;
        case MTLPixelFormatR8Unorm:
        case MTLPixelFormatR8Snorm:
        case MTLPixelFormatR8Sint:
        case MTLPixelFormatR8Uint:        return 1;
        case MTLPixelFormatRG8Snorm:
        case MTLPixelFormatRG8Unorm:
        case MTLPixelFormatRG8Sint:
        case MTLPixelFormatRG8Uint:
        case MTLPixelFormatR16Unorm:
        case MTLPixelFormatR16Snorm:
        case MTLPixelFormatR16Sint:
        case MTLPixelFormatR16Uint:
        case MTLPixelFormatR16Float:      return 2;
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatRGBA8Unorm_sRGB:
        case MTLPixelFormatRGBA8Snorm:
        case MTLPixelFormatRGBA8Sint:
        case MTLPixelFormatRGBA8Uint:
        case MTLPixelFormatRGB10A2Unorm:
        case MTLPixelFormatBGRA8Unorm:
        case MTLPixelFormatRG11B10Float:
        case MTLPixelFormatR32Float:
        case MTLPixelFormatR32Sint:
        case MTLPixelFormatR32Uint:
        case MTLPixelFormatRG16Unorm:
        case MTLPixelFormatRG16Snorm:
        case MTLPixelFormatRG16Sint:
        case MTLPixelFormatRG16Uint:
        case MTLPixelFormatRG16Float:
        case MTLPixelFormatDepth32Float:  return 4;
        case MTLPixelFormatRGBA16Unorm:
        case MTLPixelFormatRGBA16Snorm:
        case MTLPixelFormatRGBA16Sint:
        case MTLPixelFormatRGBA16Uint:
        case MTLPixelFormatRGBA16Float:
        case MTLPixelFormatRG32Float:
        case MTLPixelFormatRG32Sint:
        case MTLPixelFormatRG32Uint:
        case MTLPixelFormatDepth32Float_Stencil8: return 8;
        case MTLPixelFormatRGBA32Float:
        case MTLPixelFormatRGBA32Sint:
        case MTLPixelFormatRGBA32Uint:    return 16;
        default:                          return 4;
    }
}

static MTLCompareFunction gl_to_mtl_compare(uint32_t fn) {
    switch (fn) {
        case 0x0200u: return MTLCompareFunctionNever;
        case 0x0201u: return MTLCompareFunctionLess;
        case 0x0202u: return MTLCompareFunctionEqual;
        case 0x0203u: return MTLCompareFunctionLessEqual;
        case 0x0204u: return MTLCompareFunctionGreater;
        case 0x0205u: return MTLCompareFunctionNotEqual;
        case 0x0206u: return MTLCompareFunctionGreaterEqual;
        case 0x0207u: return MTLCompareFunctionAlways;
        default:      return MTLCompareFunctionLess;
    }
}

static MTLBlendFactor gl_to_mtl_blend_factor(uint32_t f) {
    switch (f) {
        case 0x0000u: return MTLBlendFactorZero;
        case 0x0001u: return MTLBlendFactorOne;
        case 0x0300u: return MTLBlendFactorSourceColor;
        case 0x0301u: return MTLBlendFactorOneMinusSourceColor;
        case 0x0302u: return MTLBlendFactorSourceAlpha;
        case 0x0303u: return MTLBlendFactorOneMinusSourceAlpha;
        case 0x0304u: return MTLBlendFactorDestinationAlpha;
        case 0x0305u: return MTLBlendFactorOneMinusDestinationAlpha;
        case 0x0306u: return MTLBlendFactorDestinationColor;
        case 0x0307u: return MTLBlendFactorOneMinusDestinationColor;
        case 0x0308u: return MTLBlendFactorSourceAlphaSaturated;
        case 0x8001u: return MTLBlendFactorBlendColor;
        case 0x8002u: return MTLBlendFactorOneMinusBlendColor;
        case 0x8003u: return MTLBlendFactorBlendAlpha;
        case 0x8004u: return MTLBlendFactorOneMinusBlendAlpha;
        case 0x88F9u: return MTLBlendFactorSource1Color;
        case 0x88FAu: return MTLBlendFactorOneMinusSource1Color;
        case 0x8589u: return MTLBlendFactorSource1Alpha;
        case 0x88FBu: return MTLBlendFactorOneMinusSource1Alpha;
        default:      return MTLBlendFactorOne;
    }
}

static MTLBlendOperation gl_to_mtl_blend_op(uint32_t op) {
    switch (op) {
        case 0x8006u: return MTLBlendOperationAdd;
        case 0x800Au: return MTLBlendOperationSubtract;
        case 0x800Bu: return MTLBlendOperationReverseSubtract;
        case 0x8007u: return MTLBlendOperationMin;
        case 0x8008u: return MTLBlendOperationMax;
        default:      return MTLBlendOperationAdd;
    }
}

static MTLStencilOperation gl_to_mtl_stencil_op(uint32_t op) {
    switch (op) {
        case 0x1E00u: return MTLStencilOperationKeep;
        case 0x0000u: return MTLStencilOperationZero;
        case 0x1E01u: return MTLStencilOperationReplace;
        case 0x1E02u: return MTLStencilOperationIncrementClamp;
        case 0x1E03u: return MTLStencilOperationDecrementClamp;
        case 0x150Au: return MTLStencilOperationInvert;
        case 0x8507u: return MTLStencilOperationIncrementWrap;
        case 0x8508u: return MTLStencilOperationDecrementWrap;
        default:      return MTLStencilOperationKeep;
    }
}

static MTLPrimitiveType gl_to_mtl_primitive(uint32_t mode) {
    switch (mode) {
        case 0x0000u: return MTLPrimitiveTypePoint;
        case 0x0001u: return MTLPrimitiveTypeLine;
        case 0x0003u: return MTLPrimitiveTypeLineStrip;
        case 0x0004u: return MTLPrimitiveTypeTriangle;
        case 0x0005u: return MTLPrimitiveTypeTriangleStrip;
        default:      return MTLPrimitiveTypeTriangle;
    }
}

static MTLVertexFormat gl_to_mtl_vertex_format(int32_t size, uint32_t type, bool norm, bool is_int,
                                               uint32_t attr_base_type) {
    (void)is_int;
    const bool is_bgra = (static_cast<uint32_t>(size) == kGLBgra);
    const int32_t comps = is_bgra ? 4 : size;

    if (attr_base_type == BS_GFX_ATTR_UINT) {
        if (type == kGLUnsignedByte || type == kGLByte) {
            switch (comps) {
                case 1: return MTLVertexFormatUChar;
                case 2: return MTLVertexFormatUChar2;
                case 3: return MTLVertexFormatUChar3;
                default: return MTLVertexFormatUChar4;
            }
        }
        if (type == kGLUnsignedShort || type == kGLShort) {
            switch (comps) {
                case 1: return MTLVertexFormatUShort;
                case 2: return MTLVertexFormatUShort2;
                case 3: return MTLVertexFormatUShort3;
                default: return MTLVertexFormatUShort4;
            }
        }
        switch (comps) {
            case 1: return MTLVertexFormatUInt;
            case 2: return MTLVertexFormatUInt2;
            case 3: return MTLVertexFormatUInt3;
            default: return MTLVertexFormatUInt4;
        }
    }

    if (attr_base_type == BS_GFX_ATTR_INT) {
        if (type == kGLByte || type == kGLUnsignedByte) {
            switch (comps) {
                case 1: return MTLVertexFormatChar;
                case 2: return MTLVertexFormatChar2;
                case 3: return MTLVertexFormatChar3;
                default: return MTLVertexFormatChar4;
            }
        }
        if (type == kGLShort || type == kGLUnsignedShort) {
            switch (comps) {
                case 1: return MTLVertexFormatShort;
                case 2: return MTLVertexFormatShort2;
                case 3: return MTLVertexFormatShort3;
                default: return MTLVertexFormatShort4;
            }
        }
        switch (comps) {
            case 1: return MTLVertexFormatInt;
            case 2: return MTLVertexFormatInt2;
            case 3: return MTLVertexFormatInt3;
            default: return MTLVertexFormatInt4;
        }
    }

    if (is_bgra && type == kGLUnsignedByte) return MTLVertexFormatUChar4Normalized_BGRA;
    if (type == kGLUnsignedInt2_10_10_10Rev) return MTLVertexFormatUInt1010102Normalized;
    if (type == kGLInt2_10_10_10Rev) return MTLVertexFormatInt1010102Normalized;
    if (type == kGLFloat) {
        switch (comps) {
            case 1: return MTLVertexFormatFloat;
            case 2: return MTLVertexFormatFloat2;
            case 3: return MTLVertexFormatFloat3;
            default: return MTLVertexFormatFloat4;
        }
    }
    if (type == kGLHalfFloat) {
        switch (comps) {
            case 1: return MTLVertexFormatHalf;
            case 2: return MTLVertexFormatHalf2;
            case 3: return MTLVertexFormatHalf3;
            default: return MTLVertexFormatHalf4;
        }
    }
    if (type == 0x1401u) {
        if (norm) {
            switch (comps) {
                case 1: return MTLVertexFormatUCharNormalized;
                case 2: return MTLVertexFormatUChar2Normalized;
                case 3: return MTLVertexFormatUChar3Normalized;
                default: return MTLVertexFormatUChar4Normalized;
            }
        }
        switch (comps) {
            case 1: return MTLVertexFormatUChar;
            case 2: return MTLVertexFormatUChar2;
            case 3: return MTLVertexFormatUChar3;
            default: return MTLVertexFormatUChar4;
        }
    }
    if (type == 0x1400u) {
        if (norm) {
            switch (comps) {
                case 1: return MTLVertexFormatCharNormalized;
                case 2: return MTLVertexFormatChar2Normalized;
                case 3: return MTLVertexFormatChar3Normalized;
                default: return MTLVertexFormatChar4Normalized;
            }
        }
        switch (comps) {
            case 1: return MTLVertexFormatChar;
            case 2: return MTLVertexFormatChar2;
            case 3: return MTLVertexFormatChar3;
            default: return MTLVertexFormatChar4;
        }
    }
    if (type == 0x1403u) {
        if (norm) {
            switch (comps) {
                case 1: return MTLVertexFormatUShortNormalized;
                case 2: return MTLVertexFormatUShort2Normalized;
                case 3: return MTLVertexFormatUShort3Normalized;
                default: return MTLVertexFormatUShort4Normalized;
            }
        }
        switch (comps) {
            case 1: return MTLVertexFormatUShort;
            case 2: return MTLVertexFormatUShort2;
            case 3: return MTLVertexFormatUShort3;
            default: return MTLVertexFormatUShort4;
        }
    }
    if (type == 0x1402u) {
        if (norm) {
            switch (comps) {
                case 1: return MTLVertexFormatShortNormalized;
                case 2: return MTLVertexFormatShort2Normalized;
                case 3: return MTLVertexFormatShort3Normalized;
                default: return MTLVertexFormatShort4Normalized;
            }
        }
        switch (comps) {
            case 1: return MTLVertexFormatShort;
            case 2: return MTLVertexFormatShort2;
            case 3: return MTLVertexFormatShort3;
            default: return MTLVertexFormatShort4;
        }
    }
    return MTLVertexFormatFloat4;
}

static size_t gl_vertex_attr_byte_size(int32_t size, uint32_t type) {
    if (type == 0x8368u || type == 0x8D9Fu) return 4;
    const size_t comps = (size == 0x80E1) ? 4u : static_cast<size_t>(size > 0 ? size : 4);
    size_t comp = 4;
    switch (type) {
        case 0x1400u: case 0x1401u: comp = 1; break;
        case 0x1402u: case 0x1403u: case 0x140Bu: comp = 2; break;
        default: comp = 4; break;
    }
    return comp * comps;
}

static MTLSamplerAddressMode gl_to_mtl_wrap(int32_t w) {
    switch (w) {
        case 0x812F: return MTLSamplerAddressModeClampToEdge;
        case 0x8370: return MTLSamplerAddressModeMirrorRepeat;
        case 0x812D: return MTLSamplerAddressModeClampToBorderColor;
        default:     return MTLSamplerAddressModeRepeat;
    }
}

/* ---- Resource structs ---------------------------------------------------- */

struct MetalBufferObj {
    struct PooledBuf {
        id<MTLBuffer> buf        = nil;
        size_t        size       = 0;
        uint64_t      retire_seq = 0;
    };
    std::vector<uint8_t>   data;
    uint64_t               gen                = 1;
    uint64_t               cached_frame       = 0;
    uint64_t               cached_gen         = 0;
    size_t                 cached_offset      = 0;
    id<MTLBuffer>          cached_ring        = nil;
    id<MTLBuffer>          shared_mtl_buf     = nil;
    size_t                 shared_size        = 0;
    uint64_t               last_gpu_use_seq   = 0;
    uint64_t               shared_owner_frame = 0;
    size_t                 frame_write_cursor = 0;
    bool                   drawn_since_write  = false;
    std::vector<PooledBuf> pool;
};

struct MetalSyncObj {
    id<MTLCommandBuffer> cmd = nil;
    uint64_t             seq = 0;
};

struct MetalTextureObj {
    id<MTLTexture> tex              = nil;
    id<MTLTexture> linear_view      = nil;
    MTLTextureType tex_type         = MTLTextureType2D;
    MTLPixelFormat format           = MTLPixelFormatRGBA8Unorm;
    uint32_t       width            = 0;
    uint32_t       height           = 0;
    uint32_t       depth            = 1;
    uint32_t       mip_levels        = 1;
    uint32_t       sample_count      = 1;
    uint32_t       max_uploaded_mip  = 0;
    uint32_t       uploaded_mip_mask = 0;
    bool           is_render_target  = false;
    uint64_t       last_gpu_use_seq = 0;
    uint64_t       last_frame_used  = 0;
    uint32_t       tbo_buf_id       = 0;
    uint64_t       tbo_cached_gen   = 0;
    id<MTLBuffer>  tbo_cached_mtl   = nil;
    int32_t        min_filter       = 0x2601; /* GL_LINEAR */
    int32_t        mag_filter       = 0x2601;
    int32_t        wrap_s           = 0x2901; /* GL_REPEAT */
    int32_t        wrap_t           = 0x2901;
    int32_t        wrap_r           = 0x2901;
    float          max_aniso        = 1.0f;
    float          min_lod          = -1000.0f;
    float          max_lod          = 1000.0f;
    int32_t        base_level       = 0;
    int32_t        max_level        = 1000;
    uint32_t       compare_mode     = 0;
    uint32_t       compare_func     = 0x0203u; /* GL_LEQUAL */
    uint32_t       border_color     = 0;       /* 0=TransparentBlack, 1=OpaqueBlack, 2=OpaqueWhite */
};

struct MetalSamplerObj {
    int32_t  min_filter   = 0x2702; /* GL_NEAREST_MIPMAP_LINEAR */
    int32_t  mag_filter   = 0x2601; /* GL_LINEAR */
    int32_t  wrap_s       = 0x2901; /* GL_REPEAT */
    int32_t  wrap_t       = 0x2901;
    int32_t  wrap_r       = 0x2901;
    float    max_aniso    = 1.0f;
    float    min_lod      = -1000.0f;
    float    max_lod      = 1000.0f;
    uint32_t compare_mode = 0;
    uint32_t compare_func = 0x0203u; /* GL_LEQUAL */
    uint32_t border_color = 0;
};

struct MetalRboObj {
    id<MTLTexture> tex          = nil;
    id<MTLTexture> linear_view  = nil;
    MTLPixelFormat format       = MTLPixelFormatRGBA8Unorm;
    uint32_t       width        = 0;
    uint32_t       height       = 0;
    uint32_t       sample_count = 1;
};

struct MetalFboAttachment {
    bool     is_rbo = false;
    uint32_t id     = 0;
    int32_t  level  = 0;
    uint32_t slice  = 0;
};

struct MetalFboObj {
    MetalFboAttachment color[kMaxColorAttachments];
    MetalFboAttachment depth;
    MetalFboAttachment stencil;
    uint32_t           draw_buf_count = 1;
    uint32_t           draw_bufs[kMaxColorAttachments] = {0x8CE0u, 0, 0, 0, 0, 0, 0, 0};
    uint32_t           read_buf       = 0x8CE0u;
    float              clear_color[kMaxColorAttachments][4] = {};
    double             clear_depth    = 1.0;
    int32_t            clear_stencil  = 0;
    bool               pend_clear_color[kMaxColorAttachments] = {};
    bool               pend_clear_depth   = false;
    bool               pend_clear_stencil = false;
};

struct MetalVertexAttrib {
    bool     enabled    = false;
    uint32_t buffer_id  = 0;
    int32_t  size       = 4;
    uint32_t type       = 0x1406u;
    bool     normalized = false;
    bool     is_int     = false;
    int32_t  stride     = 0;
    uintptr_t offset    = 0;
    uint32_t divisor    = 0;
};

struct MetalVaoObj {
    MetalVertexAttrib attribs[kMaxVertexAttribs];
    uint32_t          element_array_buf = 0;
};

struct MetalShaderObj {
    uint32_t    gl_type  = 0;
    std::string glsl_src;
    bool        compiled = false;
    std::string info_log;
};

struct MetalUboRef {
    std::string name;
    int32_t     vert_slot = -1;
    int32_t     frag_slot = -1;
    uint32_t    gl_bind   = 0;
};

struct MetalSamplerRef {
    std::string name;
    int32_t     vert_slot = -1;
    int32_t     frag_slot = -1;
    int32_t     tex_unit  = 0;
    uint32_t    dim       = BS_GFX_SAMPLER_2D;
};

struct MetalProgramObj {
    uint32_t              vert_shader = 0;
    uint32_t              frag_shader = 0;
    bool                  linked      = false;
    std::string           info_log;
    BsGfxTranslatedShader vert_trans  = {};
    BsGfxTranslatedShader frag_trans  = {};
    id<MTLFunction>       vert_fn     = nil;
    id<MTLFunction>       frag_fn     = nil;
    std::unordered_map<std::string, uint32_t> attrib_binds;
    std::unordered_map<std::string, uint32_t> fragdata_binds;
    std::vector<MetalUboRef>     ubos;
    std::vector<MetalSamplerRef> samplers;
    uint64_t                     cache_h1 = 0;
    uint64_t                     cache_h2 = 0;

    ~MetalProgramObj() {
        bs_gfx_translated_shader_free(&vert_trans);
        bs_gfx_translated_shader_free(&frag_trans);
    }
};

struct MslCacheKey {
    uint64_t h1 = 0;
    uint64_t h2 = 0;
    bool operator==(const MslCacheKey& o) const { return h1 == o.h1 && h2 == o.h2; }
};
struct MslCacheKeyHash {
    size_t operator()(const MslCacheKey& k) const {
        return static_cast<size_t>(k.h1 ^ (k.h2 * 0x9E3779B97F4A7C15ULL));
    }
};
struct CachedTranslatedStage {
    std::string        msl_source;
    uint32_t           attrib_count  = 0;
    BsGfxShaderBinding attribs[BS_GFX_MAX_REFLECT_ATTRIBS]   = {};
    uint32_t           output_count  = 0;
    BsGfxShaderBinding outputs[BS_GFX_MAX_REFLECT_OUTPUTS]   = {};
    uint32_t           ubo_count     = 0;
    BsGfxShaderBinding ubos[BS_GFX_MAX_REFLECT_UBOS]         = {};
    uint32_t           sampler_count = 0;
    BsGfxShaderBinding samplers[BS_GFX_MAX_REFLECT_SAMPLERS] = {};
};
struct CachedProgramTranslation {
    CachedTranslatedStage vert;
    CachedTranslatedStage frag;
};

struct MetalThreadBindings {
    uint32_t cur_array_buf    = 0;
    uint32_t cur_elem_buf     = 0;
    uint32_t cur_ubo_buf      = 0;
    uint32_t cur_tex_buf      = 0;
    uint32_t active_tex_unit  = 0;
    uint32_t bound_tex_2d[kMaxTextureUnits]       = {};
    uint32_t bound_tex_cube[kMaxTextureUnits]     = {};
    uint32_t bound_tex_3d[kMaxTextureUnits]       = {};
    uint32_t bound_tex_2d_array[kMaxTextureUnits] = {};
    uint32_t bound_tex_2d_ms[kMaxTextureUnits]    = {};
    uint32_t bound_tex_buf[kMaxTextureUnits]      = {};
    int32_t  unpack_alignment = 4;
    int32_t  pack_alignment   = 4;
};

static inline MetalThreadBindings& tl_bind() {
    static thread_local MetalThreadBindings s_bind;
    return s_bind;
}

struct MetalBackendState {
    id<MTLDevice>        device         = nil;
    id<MTLCommandQueue>  queue          = nil;
    id<MTLBinaryArchive> binary_archive = nil;
    NSString*            archive_path   = nil;
    NSString*            meta_path      = nil;
    NSString*            msl_cache_path = nil;
    dispatch_queue_t     cache_io_queue = nil;
    dispatch_group_t     prewarm_group  = nil;
    std::mutex           lib_cache_mtx;
    std::unordered_map<MslCacheKey, CachedProgramTranslation, MslCacheKeyHash> msl_cache;
    bool                 msl_cache_dirty = false;
    std::atomic<bool>    msl_save_inflight{false};
    std::atomic<bool>    archive_dirty{false};
    std::mutex           archive_mtx;
    std::vector<MTLRenderPipelineDescriptor*> pending_archive_descs;
    uint32_t             archive_pso_hits = 0;
    uint32_t             archive_pso_misses = 0;
    std::atomic<bool>    shutting_down{false};
    std::atomic<uint32_t> lib_prewarmed{0};
    uint32_t             msl_cache_loaded = 0;
    uint32_t             msl_cache_hits = 0;
    uint32_t             msl_cache_misses = 0;
    uint32_t             msl_cache_unsaved = 0;
    uint64_t             msl_cache_last_flush_seq = 0;
    uint32_t             shader_trans_fails = 0;
    uint32_t             msl_compile_fails = 0;
    uint64_t             draw_skip_unlinked = 0;
    uint64_t             draw_skip_no_enc = 0;
    uint64_t             draw_skip_no_pso = 0;

    SDL_Window*          window         = nullptr;
    SDL_MetalView        metal_view     = nullptr;
    CAMetalLayer*        layer          = nil;

    /* Frame-in-flight ring buffers & retired transient buffers */
    dispatch_semaphore_t        in_flight_sem  = nullptr;
    id<MTLBuffer>               ring_bufs[kMaxFramesInFlight] = {nil, nil, nil};
    std::mutex                  transient_mtx;
    std::vector<id<MTLBuffer>>  transient_bufs[kMaxFramesInFlight];
    size_t                      ring_pos       = 0;
    uint32_t             frame_idx      = 0;
    uint64_t             frame_seq      = 1;
    std::atomic<uint64_t> completed_frame_seq{0};
    bool                 frame_started  = false;

    /* Active frame command buffer & encoder */
    id<MTLCommandBuffer>        cur_cmd            = nil;
    id<MTLCommandBuffer>        last_committed_cmd = nil;
    id<MTLRenderCommandEncoder> cur_enc            = nil;
    id<CAMetalDrawable>         cur_drawable = nil;
    id<MTLTexture>              backbuffer_tex = nil;
    id<MTLTexture>              default_depth_tex = nil;
    uint32_t                    enc_fbo_id   = ~0u;
    MTLPixelFormat              enc_color_fmts[kMaxColorAttachments] = {};
    MTLPixelFormat              enc_depth_fmt = MTLPixelFormatInvalid;
    uint32_t                    enc_rt_w         = 0;
    uint32_t                    enc_rt_h         = 0;
    uint32_t                    enc_sample_count = 1;
    bool                        enc_depth_written = false;
    std::unordered_map<uint64_t, id<MTLTexture>> fb_scratch_tex;
    uint64_t                    fb_depth_flushes   = 0;
    uint64_t                    fb_color_copies    = 0;
    std::atomic<uint64_t>       staged_tex_uploads{0};
    std::atomic<uint64_t>       off_thread_tex_uploads{0};
    std::atomic<uint64_t>       off_thread_buf_uploads{0};
    uint64_t                    rt_zero_inits      = 0;
    uint64_t                    hdr_frame_clears   = 0;

    /* Single-frame draw dump (F9 / BS_MTL_CAPTURE_FRAME) & GPU trace (F10 / BS_MTL_GPUTRACE_FRAME) */
    struct CaptureProbeRgb {
        float    r   = 0.0f;
        float    g   = 0.0f;
        float    b   = 0.0f;
        uint32_t raw = 0u;
    };
    uint64_t                    capture_target_frame  = 0;
    uint64_t                    gputrace_target_frame = 0;
    FILE*                       capture_fp            = nullptr;
    std::string                 capture_path;
    std::string                 gputrace_path;
    uint32_t                    capture_draw_idx      = 0;
    uint32_t                    capture_probe_hits    = 0;
    uint32_t                    capture_probe_x       = 0;
    uint32_t                    capture_probe_y       = 0;
    bool                        capture_f9_prev       = false;
    bool                        capture_f10_prev      = false;
    bool                        gputrace_active       = false;
    bool                        sync_all              = false;
    bool                        direct_tex_upload     = false;
    bool                        no_hdr_frame_clear    = false;
    std::atomic<uintptr_t>      render_tid{0};
    std::atomic<uint32_t>       thread_race_logs{0};
    uint32_t                    tex_anomaly_logs      = 0;
    bool                        auto_trap             = false;
    uint32_t                    auto_trap_count       = 0;
    id<MTLBuffer>               capture_probe_buf     = nil;
    id<MTLBuffer>               auto_trap_buf         = nil;
    id<MTLTexture>              last_hdr_tex          = nil;
    uint32_t                    last_hdr_tex_id       = 0;
    std::unordered_map<uint32_t, CaptureProbeRgb> capture_probe_rgb;
    std::unordered_set<uint32_t>                  capture_dumped_progs;

    /* Built-in blit/present pipelines & dummy resources */
    id<MTLFunction>             blit_vert_fn    = nil;
    id<MTLFunction>             present_vert_fn = nil;
    id<MTLFunction>             blit_frag_fn    = nil;
    id<MTLFunction>             blit_ms_frag_fn = nil;
    id<MTLFunction>             clear_vert_fn   = nil;
    id<MTLFunction>             clear_frag_fn   = nil;
    id<MTLSamplerState>         blit_sampler    = nil;
    id<MTLTexture>              dummy_tex_2d       = nil;
    id<MTLTexture>              dummy_tex_cube     = nil;
    id<MTLTexture>              dummy_tex_3d       = nil;
    id<MTLTexture>              dummy_tex_2d_array = nil;
    id<MTLTexture>              dummy_tex_2d_ms    = nil;
    id<MTLTexture>              dummy_tex_buf      = nil;
    id<MTLBuffer>               dummy_vbo          = nil;
    id<MTLSamplerState>         default_sampler    = nil;

    int32_t  width          = 1280;
    int32_t  height         = 720;
    int      vsync          = 0;
    int      target_fps     = 0;
    uint64_t last_swap_ns   = 0;
    bool     prev_win_focus = false;

    /* Clear & viewport state */
    float    clear_color_state[4] = {};
    double   clear_depth_state    = 1.0;
    int32_t  clear_stencil_state  = 0;

    int32_t  vp_x = 0, vp_y = 0, vp_w = 1280, vp_h = 720;
    double   depth_near = 0.0, depth_far = 1.0;
    int32_t  sc_x = 0, sc_y = 0, sc_w = 1280, sc_h = 720;
    bool     scissor_enabled = false;

    /* Raster / depth / stencil / blend state */
    bool     cull_enabled   = false;
    uint32_t cull_mode      = 0x0405u; /* GL_BACK */
    uint32_t front_face     = 0x0901u; /* GL_CCW */
    bool     depth_test     = false;
    bool     depth_write    = true;
    uint32_t depth_func     = 0x0201u; /* GL_LESS */
    bool     stencil_test   = false;
    uint32_t stencil_mask   = 0xFFFFFFFFu;
    uint32_t st_func_f = 0x0207u, st_func_b = 0x0207u;
    int32_t  st_ref_f  = 0,       st_ref_b  = 0;
    uint32_t st_rmask_f = 0xFFu,  st_rmask_b = 0xFFu;
    uint32_t st_sfail_f = 0x1E00u, st_dfail_f = 0x1E00u, st_dpass_f = 0x1E00u;
    uint32_t st_sfail_b = 0x1E00u, st_dfail_b = 0x1E00u, st_dpass_b = 0x1E00u;

    bool     blend_enabled[kMaxColorAttachments] = {};
    uint32_t blend_src_rgb[kMaxColorAttachments] = {0x0001u, 0x0001u, 0x0001u, 0x0001u, 0x0001u, 0x0001u, 0x0001u, 0x0001u};
    uint32_t blend_dst_rgb[kMaxColorAttachments] = {0x0000u, 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0x0000u};
    uint32_t blend_src_a[kMaxColorAttachments]   = {0x0001u, 0x0001u, 0x0001u, 0x0001u, 0x0001u, 0x0001u, 0x0001u, 0x0001u};
    uint32_t blend_dst_a[kMaxColorAttachments]   = {0x0000u, 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0x0000u};
    uint32_t blend_eq_rgb[kMaxColorAttachments]  = {0x8006u, 0x8006u, 0x8006u, 0x8006u, 0x8006u, 0x8006u, 0x8006u, 0x8006u};
    uint32_t blend_eq_a[kMaxColorAttachments]    = {0x8006u, 0x8006u, 0x8006u, 0x8006u, 0x8006u, 0x8006u, 0x8006u, 0x8006u};
    float    blend_color[4] = {0, 0, 0, 0};
    uint8_t  color_mask[kMaxColorAttachments] = {0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF};
    float    poly_factor = 0.0f, poly_units = 0.0f;
    bool     poly_offset_fill = false;
    bool     depth_clamp      = false;
    bool     framebuffer_srgb = false;
    uint32_t sample_mask      = 0xFFFFFFFFu;

    /* Bindings (per-thread buffer/texture/pixel-store bindings live in tl_bind()) */
    uint32_t cur_program      = 0;
    uint32_t cur_vao          = 0;
    uint32_t ubo_bindings[kMaxUboBindings] = {};
    uint32_t bound_samplers[kMaxTextureUnits]     = {};
    uint32_t cur_draw_fbo     = 0;
    uint32_t cur_read_fbo     = 0;
    uint32_t cur_rbo          = 0;

    /* Object tables & caches */
    std::atomic<uint32_t> next_id{1};
    std::recursive_mutex  res_mtx;
    std::unordered_map<uint32_t, MetalBufferObj*>  buffers;
    std::unordered_map<uint32_t, MetalTextureObj*> textures;
    std::unordered_map<uint32_t, MetalSamplerObj*> samplers;
    std::unordered_map<uint32_t, MetalRboObj*>     rbos;
    std::unordered_map<uint32_t, MetalFboObj*>     fbos;
    std::unordered_map<uint32_t, MetalVaoObj*>     vaos;
    std::unordered_map<uint32_t, MetalShaderObj*>  shaders;
    std::unordered_map<uint32_t, MetalProgramObj*> programs;
    std::unordered_set<MetalSyncObj*>              sync_objs;
    std::unordered_map<uint64_t, id<MTLLibrary>>   lib_cache;
    std::unordered_map<uint64_t, id<MTLRenderPipelineState>> pso_cache;
    std::unordered_map<uint64_t, id<MTLRenderPipelineState>> blit_pso_cache;
    std::unordered_map<uint64_t, id<MTLRenderPipelineState>> blit_ms_pso_cache;
    std::unordered_map<uint64_t, id<MTLRenderPipelineState>> present_pso_cache;
    std::unordered_map<uint64_t, id<MTLRenderPipelineState>> clear_pso_cache;
    std::unordered_map<uint64_t, id<MTLDepthStencilState>>   clear_dss_cache;
    std::unordered_map<uint64_t, id<MTLDepthStencilState>>   dss_cache;
    std::unordered_map<uint64_t, id<MTLSamplerState>>        smp_cache;
    MetalFboObj default_fbo;
    MetalVaoObj default_vao;

    ~MetalBackendState() {
        if (cur_enc) {
            [cur_enc endEncoding];
            cur_enc = nil;
        }
        if (cur_cmd) {
            [cur_cmd commit];
            [cur_cmd waitUntilCompleted];
            cur_cmd = nil;
        }
        if (last_committed_cmd) {
            [last_committed_cmd waitUntilCompleted];
            last_committed_cmd = nil;
        }
        if (in_flight_sem) {
            if (frame_started) {
                dispatch_semaphore_signal(in_flight_sem);
                frame_started = false;
            }
            for (uint32_t i = 0; i < kMaxFramesInFlight; i++) {
                dispatch_semaphore_wait(in_flight_sem, DISPATCH_TIME_FOREVER);
            }
            for (uint32_t i = 0; i < kMaxFramesInFlight; i++) {
                dispatch_semaphore_signal(in_flight_sem);
            }
            in_flight_sem = nil;
        }
    }
};

MetalBackendState g_mtl;

/* ---- Archive & built-in blit helpers ------------------------------------- */

static NSString* current_cache_stamp(id<MTLDevice> dev) {
    NSOperatingSystemVersion v = [[NSProcessInfo processInfo] operatingSystemVersion];
    NSString* build = [[NSProcessInfo processInfo] operatingSystemVersionString];
    return [NSString stringWithFormat:@"schema=%u|os=%ld.%ld.%ld|build=%@|gpu=%@",
            kMetalCacheSchemaVersion, (long)v.majorVersion, (long)v.minorVersion,
            (long)v.patchVersion, build ?: @"", dev ? dev.name : @""];
}

static void start_msl_library_prewarm() {
    const char* pw_env = getenv("BS_METAL_PREWARM");
    if (pw_env && strcmp(pw_env, "0") == 0) return;
    if (!g_mtl.device || !g_mtl.prewarm_group || g_mtl.msl_cache.empty()) return;

    auto work = std::make_shared<std::vector<std::pair<uint64_t, std::string>>>();
    std::unordered_set<uint64_t> seen;
    seen.reserve(g_mtl.msl_cache.size() * 2u);
    work->reserve(g_mtl.msl_cache.size() * 2u);
    auto enqueue_src = [&](const std::string& src) {
        if (src.empty()) return;
        uint64_t h = fnv1a_bytes(src.data(), src.size());
        if (seen.insert(h).second) {
            work->emplace_back(h, src);
        }
    };
    for (const auto& kv : g_mtl.msl_cache) {
        enqueue_src(kv.second.vert.msl_source);
        enqueue_src(kv.second.frag.msl_source);
    }
    if (work->empty()) return;

    auto next_idx = std::make_shared<std::atomic<size_t>>(0);
    id<MTLDevice> dev = g_mtl.device;
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    const uint32_t workers = std::min<uint32_t>(4u, static_cast<uint32_t>(work->size()));
    for (uint32_t w = 0; w < workers; w++) {
        dispatch_group_async(g_mtl.prewarm_group, q, ^{
            MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
            opts.languageVersion = MTLLanguageVersion2_4;
            opts.fastMathEnabled = NO;
            while (!g_mtl.shutting_down.load(std::memory_order_relaxed)) {
                size_t idx = next_idx->fetch_add(1, std::memory_order_relaxed);
                if (idx >= work->size()) break;
                const uint64_t h = (*work)[idx].first;
                {
                    std::lock_guard<std::mutex> lk(g_mtl.lib_cache_mtx);
                    if (g_mtl.lib_cache.find(h) != g_mtl.lib_cache.end()) continue;
                }
                @autoreleasepool {
                    const std::string& src = (*work)[idx].second;
                    NSString* ns = [[NSString alloc] initWithBytes:src.data()
                                                            length:src.size()
                                                          encoding:NSUTF8StringEncoding];
                    if (!ns) continue;
                    NSError* err = nil;
                    id<MTLLibrary> lib = [dev newLibraryWithSource:ns options:opts error:&err];
                    if (lib) {
                        std::lock_guard<std::mutex> lk(g_mtl.lib_cache_mtx);
                        if (g_mtl.lib_cache.find(h) == g_mtl.lib_cache.end()) {
                            g_mtl.lib_cache[h] = lib;
                            g_mtl.lib_prewarmed.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            }
        });
    }
}

static void init_binary_archive() {
    const char* disable_env = getenv("BS_METAL_CACHE");
    if (disable_env && strcmp(disable_env, "0") == 0) return;

    g_mtl.shutting_down.store(false, std::memory_order_relaxed);
    g_mtl.lib_prewarmed.store(0, std::memory_order_relaxed);
    g_mtl.msl_save_inflight.store(false, std::memory_order_relaxed);
    g_mtl.archive_dirty.store(false, std::memory_order_relaxed);
    if (!g_mtl.cache_io_queue) {
        g_mtl.cache_io_queue = dispatch_queue_create("com.bioshock.metal.cache_io", DISPATCH_QUEUE_SERIAL);
    }
    if (!g_mtl.prewarm_group) {
        g_mtl.prewarm_group = dispatch_group_create();
    }

    NSString* dir = nil;
    const char* custom_dir = getenv("BS_METAL_CACHE_DIR");
    if (custom_dir && custom_dir[0]) {
        dir = [NSString stringWithUTF8String:custom_dir];
    } else {
        NSArray<NSString*>* caches =
            NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES);
        NSString* base = (caches.count > 0) ? caches[0] : NSTemporaryDirectory();
        dir = [base stringByAppendingPathComponent:@"bioshock-infinite-arm64"];
    }

    NSFileManager* fm = [NSFileManager defaultManager];
    [fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];

    g_mtl.archive_path   = [dir stringByAppendingPathComponent:@"metal_pipelines.metallib.bin"];
    g_mtl.meta_path      = [dir stringByAppendingPathComponent:@"metal_pipelines.meta"];
    g_mtl.msl_cache_path = [dir stringByAppendingPathComponent:@"metal_msl_cache.bin"];

    NSString* expected_stamp = current_cache_stamp(g_mtl.device);
    NSString* saved_stamp = [NSString stringWithContentsOfFile:g_mtl.meta_path
                                                      encoding:NSUTF8StringEncoding
                                                         error:nil];
    BOOL stamp_matches = (saved_stamp != nil && [saved_stamp isEqualToString:expected_stamp]);
    BOOL valid_existing = (stamp_matches && [fm fileExistsAtPath:g_mtl.archive_path]);

    MTLBinaryArchiveDescriptor* desc = [[MTLBinaryArchiveDescriptor alloc] init];
    if (valid_existing) {
        desc.url = [NSURL fileURLWithPath:g_mtl.archive_path];
    } else {
        [fm removeItemAtPath:g_mtl.archive_path error:nil];
    }
    if (!stamp_matches) {
        [fm removeItemAtPath:g_mtl.msl_cache_path error:nil];
    }

    NSError* err = nil;
    g_mtl.binary_archive = [g_mtl.device newBinaryArchiveWithDescriptor:desc error:&err];
    if (!g_mtl.binary_archive && valid_existing) {
        [fm removeItemAtPath:g_mtl.archive_path error:nil];
        desc.url = nil;
        g_mtl.binary_archive = [g_mtl.device newBinaryArchiveWithDescriptor:desc error:&err];
    }
    [expected_stamp writeToFile:g_mtl.meta_path
                     atomically:YES
                       encoding:NSUTF8StringEncoding
                          error:nil];

    /* Load on-disk translated MSL + reflection cache if stamp matches. */
    if (stamp_matches && [fm fileExistsAtPath:g_mtl.msl_cache_path]) {
        FILE* fp = fopen(g_mtl.msl_cache_path.UTF8String, "rb");
        if (fp) {
            uint32_t hdr[3] = {0, 0, 0};
            auto read_stage = [&](CachedTranslatedStage& st) -> bool {
                uint32_t msl_len = 0;
                if (fread(&msl_len, sizeof(msl_len), 1, fp) != 1 || msl_len > (16u << 20)) return false;
                st.msl_source.resize(msl_len);
                if (msl_len > 0 && fread(&st.msl_source[0], 1, msl_len, fp) != msl_len) return false;
                uint32_t counts[4] = {0, 0, 0, 0};
                if (fread(counts, sizeof(counts), 1, fp) != 1) return false;
                if (counts[0] > BS_GFX_MAX_REFLECT_ATTRIBS ||
                    counts[1] > BS_GFX_MAX_REFLECT_OUTPUTS ||
                    counts[2] > BS_GFX_MAX_REFLECT_UBOS ||
                    counts[3] > BS_GFX_MAX_REFLECT_SAMPLERS) return false;
                st.attrib_count  = counts[0];
                st.output_count  = counts[1];
                st.ubo_count     = counts[2];
                st.sampler_count = counts[3];
                if (st.attrib_count  > 0 && fread(st.attribs,  sizeof(BsGfxShaderBinding), st.attrib_count,  fp) != st.attrib_count)  return false;
                if (st.output_count  > 0 && fread(st.outputs,  sizeof(BsGfxShaderBinding), st.output_count,  fp) != st.output_count)  return false;
                if (st.ubo_count     > 0 && fread(st.ubos,     sizeof(BsGfxShaderBinding), st.ubo_count,     fp) != st.ubo_count)     return false;
                if (st.sampler_count > 0 && fread(st.samplers, sizeof(BsGfxShaderBinding), st.sampler_count, fp) != st.sampler_count) return false;
                return true;
            };
            if (fread(hdr, sizeof(hdr), 1, fp) == 1 && hdr[0] == 0x4C4D5342u && hdr[1] == 1u && hdr[2] <= 65536u) {
                g_mtl.msl_cache.reserve(hdr[2]);
                for (uint32_t i = 0; i < hdr[2]; i++) {
                    MslCacheKey key;
                    if (fread(&key.h1, sizeof(uint64_t), 1, fp) != 1 ||
                        fread(&key.h2, sizeof(uint64_t), 1, fp) != 1) {
                        break;
                    }
                    CachedProgramTranslation entry;
                    if (!read_stage(entry.vert) || !read_stage(entry.frag)) break;
                    g_mtl.msl_cache.emplace(key, std::move(entry));
                }
                g_mtl.msl_cache_loaded = static_cast<uint32_t>(g_mtl.msl_cache.size());
            }
            fclose(fp);
        }
    }
    start_msl_library_prewarm();
}

static bool write_msl_cache_entries(
    const std::string& final_path,
    const std::vector<std::pair<MslCacheKey, CachedProgramTranslation>>& entries) {
    std::string tmp_path = final_path + ".tmp";
    FILE* fp = fopen(tmp_path.c_str(), "wb");
    if (!fp) return false;
    uint32_t hdr[3] = { 0x4C4D5342u, 1u, static_cast<uint32_t>(entries.size()) };
    bool ok = (fwrite(hdr, sizeof(hdr), 1, fp) == 1);
    auto write_stage = [&](const CachedTranslatedStage& st) -> bool {
        uint32_t msl_len = static_cast<uint32_t>(st.msl_source.size());
        if (fwrite(&msl_len, sizeof(msl_len), 1, fp) != 1) return false;
        if (msl_len > 0 && fwrite(st.msl_source.data(), 1, msl_len, fp) != msl_len) return false;
        uint32_t counts[4] = { st.attrib_count, st.output_count, st.ubo_count, st.sampler_count };
        if (fwrite(counts, sizeof(counts), 1, fp) != 1) return false;
        if (st.attrib_count  > 0 && fwrite(st.attribs,  sizeof(BsGfxShaderBinding), st.attrib_count,  fp) != st.attrib_count)  return false;
        if (st.output_count  > 0 && fwrite(st.outputs,  sizeof(BsGfxShaderBinding), st.output_count,  fp) != st.output_count)  return false;
        if (st.ubo_count     > 0 && fwrite(st.ubos,     sizeof(BsGfxShaderBinding), st.ubo_count,     fp) != st.ubo_count)     return false;
        if (st.sampler_count > 0 && fwrite(st.samplers, sizeof(BsGfxShaderBinding), st.sampler_count, fp) != st.sampler_count) return false;
        return true;
    };
    for (const auto& kv : entries) {
        if (!ok) break;
        if (fwrite(&kv.first.h1, sizeof(uint64_t), 1, fp) != 1 ||
            fwrite(&kv.first.h2, sizeof(uint64_t), 1, fp) != 1 ||
            !write_stage(kv.second.vert) ||
            !write_stage(kv.second.frag)) {
            ok = false;
            break;
        }
    }
    if (fclose(fp) != 0) ok = false;
    if (ok) {
        rename(tmp_path.c_str(), final_path.c_str());
        return true;
    }
    unlink(tmp_path.c_str());
    return false;
}

static void save_msl_cache() {
    if (!g_mtl.msl_cache_dirty || !g_mtl.msl_cache_path || g_mtl.msl_cache.empty()) return;
    std::vector<std::pair<MslCacheKey, CachedProgramTranslation>> entries;
    entries.reserve(g_mtl.msl_cache.size());
    for (const auto& kv : g_mtl.msl_cache) {
        entries.emplace_back(kv.first, kv.second);
    }
    if (write_msl_cache_entries(g_mtl.msl_cache_path.UTF8String, entries)) {
        g_mtl.msl_cache_dirty = false;
        g_mtl.msl_cache_unsaved = 0;
        g_mtl.msl_cache_last_flush_seq = g_mtl.frame_seq;
    }
}

static void save_msl_cache_async() {
    if (!g_mtl.msl_cache_dirty || !g_mtl.msl_cache_path || g_mtl.msl_cache.empty()) return;
    if (!g_mtl.cache_io_queue) {
        save_msl_cache();
        return;
    }
    if (g_mtl.msl_save_inflight.exchange(true, std::memory_order_acq_rel)) return;
    auto snapshot = std::make_shared<std::vector<std::pair<MslCacheKey, CachedProgramTranslation>>>();
    snapshot->reserve(g_mtl.msl_cache.size());
    for (const auto& kv : g_mtl.msl_cache) {
        snapshot->emplace_back(kv.first, kv.second);
    }
    std::string final_path = g_mtl.msl_cache_path.UTF8String;
    g_mtl.msl_cache_dirty = false;
    g_mtl.msl_cache_unsaved = 0;
    g_mtl.msl_cache_last_flush_seq = g_mtl.frame_seq;
    dispatch_async(g_mtl.cache_io_queue, ^{
        (void)write_msl_cache_entries(final_path, *snapshot);
        g_mtl.msl_save_inflight.store(false, std::memory_order_release);
    });
}

static void save_binary_archive() {
    if (g_mtl.cache_io_queue) {
        dispatch_sync(g_mtl.cache_io_queue, ^{});
    }
    save_msl_cache();
    std::vector<MTLRenderPipelineDescriptor*> pending;
    {
        std::lock_guard<std::mutex> lk(g_mtl.archive_mtx);
        pending.swap(g_mtl.pending_archive_descs);
    }
    if (!g_mtl.binary_archive || !g_mtl.archive_path) return;
    for (MTLRenderPipelineDescriptor* desc_copy : pending) {
        @autoreleasepool {
            if ([g_mtl.binary_archive addRenderPipelineFunctionsWithDescriptor:desc_copy error:nil]) {
                g_mtl.archive_dirty.store(true, std::memory_order_relaxed);
            }
        }
    }
    NSFileManager* fm = [NSFileManager defaultManager];
    if (!g_mtl.archive_dirty.exchange(false, std::memory_order_acq_rel) &&
        [fm fileExistsAtPath:g_mtl.archive_path]) {
        return;
    }
    NSError* err = nil;
    NSURL* url = [NSURL fileURLWithPath:g_mtl.archive_path];
    (void)[g_mtl.binary_archive serializeToURL:url error:&err];
}

static uint32_t clamp_sample_count(int32_t samples) {
    uint32_t want = (samples <= 1) ? 1u : static_cast<uint32_t>(samples);
    if (want > 4u) want = 4u;
    while (want > 1u && g_mtl.device && ![g_mtl.device supportsTextureSampleCount:want]) {
        want >>= 1;
    }
    return std::max(1u, want);
}

static void init_builtin_resources() {
    static NSString* const kBlitMSL = @R"(
#include <metal_stdlib>
using namespace metal;
struct BlitParams { float4 srcRect; };
struct BlitOut { float4 pos [[position]]; float2 uv; };
/* FBO-to-FBO copy: both src and dst store GL bottom at row 0 (v=0), GL top at row H-1 (v=1).
 * In Metal NDC, (-1,+1) is dst row 0 -> sample v0; (-1,-1) is dst row H-1 -> sample v1. */
vertex BlitOut blit_vs(uint vid [[vertex_id]], constant BlitParams& p [[buffer(0)]]) {
    const float2 corners[4] = { float2(-1,-1), float2(1,-1), float2(-1,1), float2(1,1) };
    const float2 uvs[4]     = { float2(0,1),   float2(1,1),  float2(0,0),  float2(1,0) };
    BlitOut o;
    o.pos = float4(corners[vid], 0.0, 1.0);
    o.uv  = mix(p.srcRect.xy, p.srcRect.zw, uvs[vid]);
    return o;
}
/* Present backbuffer_tex -> CAMetalDrawable: screen top (-1,+1) samples v=1 (GL top),
 * screen bottom (-1,-1) samples v=0 (GL bottom). */
vertex BlitOut present_vs(uint vid [[vertex_id]], constant BlitParams& p [[buffer(0)]]) {
    const float2 corners[4] = { float2(-1,-1), float2(1,-1), float2(-1,1), float2(1,1) };
    const float2 uvs[4]     = { float2(0,0),   float2(1,0),  float2(0,1),  float2(1,1) };
    BlitOut o;
    o.pos = float4(corners[vid], 0.0, 1.0);
    o.uv  = mix(p.srcRect.xy, p.srcRect.zw, uvs[vid]);
    return o;
}
fragment float4 blit_fs(BlitOut in [[stage_in]],
                        texture2d<float> tex [[texture(0)]],
                        sampler smp [[sampler(0)]]) {
    return tex.sample(smp, in.uv);
}
fragment float4 blit_ms_fs(BlitOut in [[stage_in]],
                           texture2d_ms<float> tex [[texture(0)]]) {
    uint w = tex.get_width();
    uint h = tex.get_height();
    uint2 coord = uint2(clamp(int(in.uv.x * float(w)), 0, int(w) - 1),
                        clamp(int(in.uv.y * float(h)), 0, int(h) - 1));
    uint n = tex.get_num_samples();
    float4 acc = float4(0.0);
    for (uint i = 0; i < n; i++) acc += tex.read(coord, i);
    return acc / float(max(n, 1u));
}
struct ClearOut { float4 pos [[position]]; };
vertex ClearOut clear_vs(uint vid [[vertex_id]], constant float& depth [[buffer(0)]]) {
    const float2 corners[4] = { float2(-1,-1), float2(1,-1), float2(-1,1), float2(1,1) };
    ClearOut o;
    o.pos = float4(corners[vid], depth, 1.0);
    return o;
}
struct ClearFragOut {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float4 c2 [[color(2)]];
    float4 c3 [[color(3)]];
    float4 c4 [[color(4)]];
    float4 c5 [[color(5)]];
    float4 c6 [[color(6)]];
    float4 c7 [[color(7)]];
};
fragment ClearFragOut clear_fs(constant float4& col [[buffer(0)]]) {
    ClearFragOut o;
    o.c0 = col; o.c1 = col; o.c2 = col; o.c3 = col;
    o.c4 = col; o.c5 = col; o.c6 = col; o.c7 = col;
    return o;
}
)";
    NSError* err = nil;
    id<MTLLibrary> lib = [g_mtl.device newLibraryWithSource:kBlitMSL options:nil error:&err];
    if (lib) {
        g_mtl.blit_vert_fn    = [lib newFunctionWithName:@"blit_vs"];
        g_mtl.present_vert_fn = [lib newFunctionWithName:@"present_vs"];
        g_mtl.blit_frag_fn    = [lib newFunctionWithName:@"blit_fs"];
        g_mtl.blit_ms_frag_fn = [lib newFunctionWithName:@"blit_ms_fs"];
        g_mtl.clear_vert_fn   = [lib newFunctionWithName:@"clear_vs"];
        g_mtl.clear_frag_fn   = [lib newFunctionWithName:@"clear_fs"];
    }
    MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    g_mtl.blit_sampler = [g_mtl.device newSamplerStateWithDescriptor:sd];

    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    sd.sAddressMode = MTLSamplerAddressModeRepeat;
    sd.tAddressMode = MTLSamplerAddressModeRepeat;
    sd.rAddressMode = MTLSamplerAddressModeRepeat;
    g_mtl.default_sampler = [g_mtl.device newSamplerStateWithDescriptor:sd];

    uint32_t zero_px = 0;
    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:1 height:1 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    g_mtl.dummy_tex_2d = [g_mtl.device newTextureWithDescriptor:td];
    [g_mtl.dummy_tex_2d replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                          mipmapLevel:0 withBytes:&zero_px bytesPerRow:4];

    MTLTextureDescriptor* cd =
        [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                              size:1 mipmapped:NO];
    cd.usage = MTLTextureUsageShaderRead;
    g_mtl.dummy_tex_cube = [g_mtl.device newTextureWithDescriptor:cd];
    for (NSUInteger s = 0; s < 6; s++) {
        [g_mtl.dummy_tex_cube replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                                mipmapLevel:0 slice:s withBytes:&zero_px bytesPerRow:4 bytesPerImage:4];
    }

    MTLTextureDescriptor* td3 = [[MTLTextureDescriptor alloc] init];
    td3.textureType = MTLTextureType3D;
    td3.pixelFormat = MTLPixelFormatRGBA8Unorm;
    td3.width = 1; td3.height = 1; td3.depth = 1;
    td3.usage = MTLTextureUsageShaderRead;
    g_mtl.dummy_tex_3d = [g_mtl.device newTextureWithDescriptor:td3];
    [g_mtl.dummy_tex_3d replaceRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1)
                          mipmapLevel:0 slice:0 withBytes:&zero_px bytesPerRow:4 bytesPerImage:4];

    MTLTextureDescriptor* tda = [[MTLTextureDescriptor alloc] init];
    tda.textureType = MTLTextureType2DArray;
    tda.pixelFormat = MTLPixelFormatRGBA8Unorm;
    tda.width = 1; tda.height = 1; tda.arrayLength = 1;
    tda.usage = MTLTextureUsageShaderRead;
    g_mtl.dummy_tex_2d_array = [g_mtl.device newTextureWithDescriptor:tda];
    [g_mtl.dummy_tex_2d_array replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                                mipmapLevel:0 slice:0 withBytes:&zero_px bytesPerRow:4 bytesPerImage:4];

    MTLTextureDescriptor* tdms = [[MTLTextureDescriptor alloc] init];
    tdms.textureType = MTLTextureType2DMultisample;
    tdms.pixelFormat = MTLPixelFormatRGBA8Unorm;
    tdms.width = 1; tdms.height = 1;
    tdms.sampleCount = clamp_sample_count(4);
    tdms.storageMode = MTLStorageModePrivate;
    tdms.usage = MTLTextureUsageShaderRead;
    g_mtl.dummy_tex_2d_ms = [g_mtl.device newTextureWithDescriptor:tdms];

    uint32_t zero_tbo[4] = {0, 0, 0, 0};
    id<MTLBuffer> dummy_tb = [g_mtl.device newBufferWithBytes:zero_tbo length:sizeof(zero_tbo)
                                                      options:MTLResourceStorageModeShared];
    if (dummy_tb) {
        MTLTextureDescriptor* tdb = [[MTLTextureDescriptor alloc] init];
        tdb.textureType = MTLTextureTypeTextureBuffer;
        tdb.pixelFormat = MTLPixelFormatRGBA8Unorm;
        tdb.width = 4; tdb.height = 1; tdb.depth = 1;
        tdb.resourceOptions = MTLResourceStorageModeShared;
        tdb.usage = MTLTextureUsageShaderRead;
        g_mtl.dummy_tex_buf = [dummy_tb newTextureWithDescriptor:tdb offset:0 bytesPerRow:sizeof(zero_tbo)];
    }

    uint8_t zero_vtx[64] = {};
    g_mtl.dummy_vbo = [g_mtl.device newBufferWithBytes:zero_vtx length:sizeof(zero_vtx)
                                               options:MTLResourceStorageModeShared];

    g_mtl.in_flight_sem = dispatch_semaphore_create(kMaxFramesInFlight);
    for (uint32_t i = 0; i < kMaxFramesInFlight; i++) {
        g_mtl.ring_bufs[i] =
            [g_mtl.device newBufferWithLength:kFrameRingBytes options:MTLResourceStorageModeShared];
    }
}

static void apply_window_shadow(SDL_Window* win, bool fullscreen) {
    if (!win) return;
    SDL_SysWMinfo wm;
    SDL_VERSION(&wm.version);
    if (!SDL_GetWindowWMInfo(win, &wm)) return;
    if (wm.subsystem != SDL_SYSWM_COCOA || !wm.info.cocoa.window) return;
    NSWindow* nswin = wm.info.cocoa.window;
    [nswin setHasShadow:!fullscreen];
}

/* ---- Frame / encoder / ring helpers -------------------------------------- */

static inline bool is_render_thread() {
    const uintptr_t rtid = g_mtl.render_tid.load(std::memory_order_acquire);
    return rtid == 0u || rtid == reinterpret_cast<uintptr_t>(pthread_self());
}

static void ensure_frame_started() {
    g_mtl.render_tid.store(reinterpret_cast<uintptr_t>(pthread_self()), std::memory_order_release);
    if (g_mtl.frame_started || !g_mtl.queue) return;
    dispatch_semaphore_wait(g_mtl.in_flight_sem, DISPATCH_TIME_FOREVER);
    {
        std::lock_guard<std::mutex> tlk(g_mtl.transient_mtx);
        g_mtl.transient_bufs[g_mtl.frame_idx].clear();
    }
    g_mtl.frame_started = true;
    g_mtl.ring_pos = 0;
    g_mtl.cur_cmd = [g_mtl.queue commandBuffer];
}

static void end_render_encoder() {
    if (g_mtl.cur_enc) {
        [g_mtl.cur_enc endEncoding];
        g_mtl.cur_enc = nil;
        g_mtl.enc_fbo_id = ~0u;
        g_mtl.enc_depth_written = false;
    }
}

static id<CAMetalDrawable> ensure_drawable() {
    if (!g_mtl.cur_drawable && g_mtl.layer) {
        g_mtl.cur_drawable = [g_mtl.layer nextDrawable];
    }
    return g_mtl.cur_drawable;
}

static id<MTLTexture> ensure_backbuffer_tex(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return nil;
    if (g_mtl.backbuffer_tex &&
        g_mtl.backbuffer_tex.width == w && g_mtl.backbuffer_tex.height == h) {
        return g_mtl.backbuffer_tex;
    }
    MTLTextureDescriptor* d =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    g_mtl.backbuffer_tex = [g_mtl.device newTextureWithDescriptor:d];
    return g_mtl.backbuffer_tex;
}

static id<MTLTexture> ensure_default_depth(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return nil;
    if (g_mtl.default_depth_tex &&
        g_mtl.default_depth_tex.width == w && g_mtl.default_depth_tex.height == h) {
        return g_mtl.default_depth_tex;
    }
    MTLTextureDescriptor* d =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                           width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget;
    g_mtl.default_depth_tex = [g_mtl.device newTextureWithDescriptor:d];
    return g_mtl.default_depth_tex;
}

static MTLPixelFormat srgb_to_linear_fmt(MTLPixelFormat fmt) {
    if (fmt == MTLPixelFormatRGBA8Unorm_sRGB) return MTLPixelFormatRGBA8Unorm;
    if (fmt == MTLPixelFormatBGRA8Unorm_sRGB) return MTLPixelFormatBGRA8Unorm;
    return MTLPixelFormatInvalid;
}

static id<MTLTexture> resolve_attachment_tex(const MetalFboAttachment& att, bool mark_rt = false, bool respect_fb_srgb = false) {
    if (att.id == 0) return nil;
    if (att.is_rbo) {
        auto it = g_mtl.rbos.find(att.id);
        if (it == g_mtl.rbos.end() || !it->second->tex) return nil;
        if (respect_fb_srgb && !g_mtl.framebuffer_srgb) {
            MTLPixelFormat lin = srgb_to_linear_fmt(it->second->tex.pixelFormat);
            if (lin != MTLPixelFormatInvalid) {
                if (!it->second->linear_view) {
                    it->second->linear_view = [it->second->tex newTextureViewWithPixelFormat:lin];
                }
                if (it->second->linear_view) return it->second->linear_view;
            }
        }
        return it->second->tex;
    }
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    auto it = g_mtl.textures.find(att.id);
    if (it == g_mtl.textures.end() || !it->second->tex) return nil;
    it->second->last_gpu_use_seq = g_mtl.frame_seq;
    if (mark_rt) {
        it->second->is_render_target = true;
        if (att.level >= 0 && att.level < 31) {
            const uint32_t lv = static_cast<uint32_t>(att.level);
            it->second->uploaded_mip_mask |= (1u << lv);
            if (lv > it->second->max_uploaded_mip) it->second->max_uploaded_mip = lv;
        }
    }
    if (respect_fb_srgb && !g_mtl.framebuffer_srgb) {
        MTLPixelFormat lin = srgb_to_linear_fmt(it->second->tex.pixelFormat);
        if (lin != MTLPixelFormatInvalid) {
            if (!it->second->linear_view) {
                it->second->linear_view = [it->second->tex newTextureViewWithPixelFormat:lin];
            }
            if (it->second->linear_view) return it->second->linear_view;
        }
    }
    return it->second->tex;
}

static MetalFboObj* active_draw_fbo() {
    if (g_mtl.cur_draw_fbo == 0) return &g_mtl.default_fbo;
    auto it = g_mtl.fbos.find(g_mtl.cur_draw_fbo);
    return (it != g_mtl.fbos.end()) ? it->second : &g_mtl.default_fbo;
}

static uint64_t completed_gpu_seq() {
    return g_mtl.completed_frame_seq.load(std::memory_order_acquire);
}

static void retire_shared_buf(MetalBufferObj* buf) {
    if (!buf) return;
    if (buf->shared_mtl_buf) {
        const uint64_t completed = completed_gpu_seq();
        const uint64_t retire_seq = (buf->last_gpu_use_seq > completed) ? buf->last_gpu_use_seq : 0u;
        if (buf->pool.size() < kMaxPooledSharedBufs) {
            buf->pool.push_back({buf->shared_mtl_buf, buf->shared_size, retire_seq});
        } else if (retire_seq > 0u) {
            std::lock_guard<std::mutex> tlk(g_mtl.transient_mtx);
            g_mtl.transient_bufs[g_mtl.frame_idx].push_back(buf->shared_mtl_buf);
        }
    }
    buf->shared_mtl_buf     = nil;
    buf->shared_size        = 0;
    buf->last_gpu_use_seq   = 0;
    buf->shared_owner_frame = 0;
    buf->frame_write_cursor = 0;
    buf->drawn_since_write  = false;
}

static void acquire_shared_buf(MetalBufferObj* buf, size_t new_sz, bool preserve_contents) {
    if (!buf || !g_mtl.device || new_sz == 0) return;
    id<MTLBuffer> old_buf = buf->shared_mtl_buf;
    const size_t old_sz = buf->shared_size;
    const uint64_t completed = completed_gpu_seq();
    const size_t max_reuse_sz = std::max(new_sz * 2u, new_sz + 65536u);

    id<MTLBuffer> next_buf = nil;
    size_t next_sz = new_sz;
    for (auto it = buf->pool.begin(); it != buf->pool.end(); ++it) {
        if (it->buf && it->retire_seq <= completed && it->size >= new_sz && it->size <= max_reuse_sz) {
            next_buf = it->buf;
            next_sz = it->size;
            buf->pool.erase(it);
            break;
        }
    }

    retire_shared_buf(buf);
    if (!next_buf) {
        next_buf = [g_mtl.device newBufferWithLength:new_sz options:MTLResourceStorageModeShared];
        next_sz = next_buf ? new_sz : 0;
    }
    buf->shared_mtl_buf     = next_buf;
    buf->shared_size        = next_sz;
    buf->shared_owner_frame = g_mtl.frame_seq;
    buf->last_gpu_use_seq   = 0;
    buf->frame_write_cursor = 0;
    buf->drawn_since_write  = false;

    if (next_buf && preserve_contents) {
        if (old_buf && old_sz > 0) {
            memcpy(next_buf.contents, old_buf.contents, std::min(old_sz, next_sz));
        } else if (!buf->data.empty()) {
            memcpy(next_buf.contents, buf->data.data(), std::min(buf->data.size(), next_sz));
        }
    }
    buf->data.clear();
}

static void destroy_buffer_obj(MetalBufferObj* buf) {
    if (!buf) return;
    const uint64_t completed = completed_gpu_seq();
    if (buf->shared_mtl_buf && buf->last_gpu_use_seq > completed) {
        std::lock_guard<std::mutex> tlk(g_mtl.transient_mtx);
        g_mtl.transient_bufs[g_mtl.frame_idx].push_back(buf->shared_mtl_buf);
    }
    for (const auto& p : buf->pool) {
        if (p.buf && p.retire_seq > completed) {
            std::lock_guard<std::mutex> tlk(g_mtl.transient_mtx);
            g_mtl.transient_bufs[g_mtl.frame_idx].push_back(p.buf);
        }
    }
    delete buf;
}

static bool ring_upload(MetalBufferObj* buf, __strong id<MTLBuffer>& out_buf, NSUInteger& out_off) {
    if (!buf) return false;
    if (buf->shared_mtl_buf && buf->shared_size > 0) {
        buf->last_gpu_use_seq = g_mtl.frame_seq;
        buf->drawn_since_write = true;
        out_buf = buf->shared_mtl_buf;
        out_off = 0;
        return true;
    }
    if (buf->data.empty()) return false;
    if (buf->cached_frame == g_mtl.frame_seq && buf->cached_gen == buf->gen && buf->cached_ring) {
        out_buf = buf->cached_ring;
        out_off = buf->cached_offset;
        return true;
    }
    const size_t sz = buf->data.size();
    const size_t aligned_pos = (g_mtl.ring_pos + 255u) & ~255u;
    if (aligned_pos + sz <= kFrameRingBytes && g_mtl.ring_bufs[g_mtl.frame_idx]) {
        id<MTLBuffer> rb = g_mtl.ring_bufs[g_mtl.frame_idx];
        memcpy(static_cast<uint8_t*>(rb.contents) + aligned_pos, buf->data.data(), sz);
        g_mtl.ring_pos = aligned_pos + sz;
        buf->cached_frame  = g_mtl.frame_seq;
        buf->cached_gen    = buf->gen;
        buf->cached_offset = aligned_pos;
        buf->cached_ring   = rb;
        out_buf = rb;
        out_off = aligned_pos;
        return true;
    }
    id<MTLBuffer> tb = [g_mtl.device newBufferWithBytes:buf->data.data()
                                                 length:sz
                                                options:MTLResourceStorageModeShared];
    if (!tb) return false;
    {
        std::lock_guard<std::mutex> tlk(g_mtl.transient_mtx);
        g_mtl.transient_bufs[g_mtl.frame_idx].push_back(tb);
    }
    buf->cached_frame  = g_mtl.frame_seq;
    buf->cached_gen    = buf->gen;
    buf->cached_offset = 0;
    buf->cached_ring   = tb;
    out_buf = tb;
    out_off = 0;
    return true;
}

static bool ensure_render_encoder() {
    ensure_frame_started();
    if (!g_mtl.cur_cmd) return false;
    if (g_mtl.cur_enc && g_mtl.enc_fbo_id == g_mtl.cur_draw_fbo) return true;
    end_render_encoder();

    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    for (uint32_t i = 0; i < kMaxColorAttachments; i++) g_mtl.enc_color_fmts[i] = MTLPixelFormatInvalid;
    g_mtl.enc_depth_fmt = MTLPixelFormatInvalid;
    uint32_t rt_w = 0, rt_h = 0;
    uint32_t sample_count = 1;

    if (g_mtl.cur_draw_fbo == 0) {
        rt_w = static_cast<uint32_t>(std::max(1, g_mtl.width));
        rt_h = static_cast<uint32_t>(std::max(1, g_mtl.height));
        id<MTLTexture> ctex = ensure_backbuffer_tex(rt_w, rt_h);
        if (!ctex) return false;
        MetalFboObj& f0 = g_mtl.default_fbo;
        rpd.colorAttachments[0].texture     = ctex;
        rpd.colorAttachments[0].loadAction  = f0.pend_clear_color[0] ? MTLLoadActionClear : MTLLoadActionLoad;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor  = MTLClearColorMake(
            f0.clear_color[0][0], f0.clear_color[0][1],
            f0.clear_color[0][2], f0.clear_color[0][3]);
        g_mtl.enc_color_fmts[0] = ctex.pixelFormat;
        f0.pend_clear_color[0] = false;

        id<MTLTexture> dtex = ensure_default_depth(rt_w, rt_h);
        if (dtex) {
            rpd.depthAttachment.texture     = dtex;
            rpd.depthAttachment.loadAction  = f0.pend_clear_depth ? MTLLoadActionClear : MTLLoadActionLoad;
            rpd.depthAttachment.storeAction = MTLStoreActionStore;
            rpd.depthAttachment.clearDepth  = f0.clear_depth;
            rpd.stencilAttachment.texture     = dtex;
            rpd.stencilAttachment.loadAction  = f0.pend_clear_stencil ? MTLLoadActionClear : MTLLoadActionLoad;
            rpd.stencilAttachment.storeAction = MTLStoreActionStore;
            rpd.stencilAttachment.clearStencil = static_cast<uint32_t>(f0.clear_stencil);
            g_mtl.enc_depth_fmt = dtex.pixelFormat;
            f0.pend_clear_depth   = false;
            f0.pend_clear_stencil = false;
        }
    } else {
        auto fit = g_mtl.fbos.find(g_mtl.cur_draw_fbo);
        if (fit == g_mtl.fbos.end()) return false;
        MetalFboObj* fbo = fit->second;
        uint32_t db_cnt = std::min(fbo->draw_buf_count, kMaxColorAttachments);
        for (uint32_t i = 0; i < db_cnt; i++) {
            uint32_t db = fbo->draw_bufs[i];
            if (db == 0u /* GL_NONE */) continue;
            uint32_t att_idx = (db >= 0x8CE0u && db < 0x8CE0u + kMaxColorAttachments)
                                   ? (db - 0x8CE0u) : i;
            id<MTLTexture> ctex = resolve_attachment_tex(fbo->color[att_idx], true, true);
            if (!ctex) continue;
            if (rt_w == 0) {
                rt_w = std::max(1u, static_cast<uint32_t>(ctex.width) >> fbo->color[att_idx].level);
                rt_h = std::max(1u, static_cast<uint32_t>(ctex.height) >> fbo->color[att_idx].level);
                sample_count = std::max<uint32_t>(1u, static_cast<uint32_t>(ctex.sampleCount));
            }
            rpd.colorAttachments[i].texture = ctex;
            rpd.colorAttachments[i].level   = static_cast<NSUInteger>(fbo->color[att_idx].level);
            if (ctex.textureType == MTLTextureType3D) {
                rpd.colorAttachments[i].depthPlane = fbo->color[att_idx].slice;
                rpd.colorAttachments[i].slice      = 0;
            } else {
                rpd.colorAttachments[i].slice      = fbo->color[att_idx].slice;
            }
            MetalTextureObj* cto = nullptr;
            if (!fbo->color[att_idx].is_rbo && fbo->color[att_idx].id != 0u) {
                std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
                auto tit = g_mtl.textures.find(fbo->color[att_idx].id);
                if (tit != g_mtl.textures.end()) cto = tit->second;
            }
            const bool auto_hdr_clear =
                (cto != nullptr && !fbo->pend_clear_color[i] && !g_mtl.no_hdr_frame_clear &&
                 fbo->color[att_idx].level == 0 &&
                 ctex.pixelFormat == MTLPixelFormatRG11B10Float &&
                 ctex.width >= 640u && ctex.height >= 480u &&
                 cto->last_frame_used != g_mtl.frame_seq);
            if (auto_hdr_clear) {
                g_mtl.hdr_frame_clears++;
            }
            if (cto) cto->last_frame_used = g_mtl.frame_seq;
            rpd.colorAttachments[i].loadAction  = (fbo->pend_clear_color[i] || auto_hdr_clear)
                                                      ? MTLLoadActionClear : MTLLoadActionLoad;
            rpd.colorAttachments[i].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[i].clearColor  = fbo->pend_clear_color[i]
                ? MTLClearColorMake(fbo->clear_color[i][0], fbo->clear_color[i][1],
                                    fbo->clear_color[i][2], fbo->clear_color[i][3])
                : MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
            g_mtl.enc_color_fmts[i] = ctex.pixelFormat;
            fbo->pend_clear_color[i] = false;
        }
        id<MTLTexture> dtex = resolve_attachment_tex(fbo->depth, true);
        if (dtex) {
            if (rt_w == 0) {
                rt_w = std::max(1u, static_cast<uint32_t>(dtex.width) >> fbo->depth.level);
                rt_h = std::max(1u, static_cast<uint32_t>(dtex.height) >> fbo->depth.level);
                sample_count = std::max<uint32_t>(1u, static_cast<uint32_t>(dtex.sampleCount));
            }
            rpd.depthAttachment.texture = dtex;
            rpd.depthAttachment.level   = static_cast<NSUInteger>(fbo->depth.level);
            if (dtex.textureType == MTLTextureType3D) {
                rpd.depthAttachment.depthPlane = fbo->depth.slice;
                rpd.depthAttachment.slice      = 0;
            } else {
                rpd.depthAttachment.slice      = fbo->depth.slice;
            }
            rpd.depthAttachment.loadAction  = fbo->pend_clear_depth ? MTLLoadActionClear : MTLLoadActionLoad;
            rpd.depthAttachment.storeAction = MTLStoreActionStore;
            rpd.depthAttachment.clearDepth  = fbo->clear_depth;
            g_mtl.enc_depth_fmt = dtex.pixelFormat;
            fbo->pend_clear_depth = false;
        }
        id<MTLTexture> stex = resolve_attachment_tex(fbo->stencil, true);
        if (!stex && dtex && dtex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) stex = dtex;
        if (stex && stex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
            const MetalFboAttachment& satt = (fbo->stencil.id != 0) ? fbo->stencil : fbo->depth;
            rpd.stencilAttachment.texture = stex;
            rpd.stencilAttachment.level   = static_cast<NSUInteger>(satt.level);
            if (stex.textureType == MTLTextureType3D) {
                rpd.stencilAttachment.depthPlane = satt.slice;
                rpd.stencilAttachment.slice      = 0;
            } else {
                rpd.stencilAttachment.slice      = satt.slice;
            }
            rpd.stencilAttachment.loadAction   = fbo->pend_clear_stencil ? MTLLoadActionClear : MTLLoadActionLoad;
            rpd.stencilAttachment.storeAction  = MTLStoreActionStore;
            rpd.stencilAttachment.clearStencil = static_cast<uint32_t>(fbo->clear_stencil);
            fbo->pend_clear_stencil = false;
        }
        if (rt_w == 0) return false;
    }

    g_mtl.enc_rt_w         = rt_w;
    g_mtl.enc_rt_h         = rt_h;
    g_mtl.enc_sample_count = sample_count;
    g_mtl.cur_enc = [g_mtl.cur_cmd renderCommandEncoderWithDescriptor:rpd];
    g_mtl.enc_fbo_id = g_mtl.cur_draw_fbo;
    return g_mtl.cur_enc != nil;
}

static bool fbo_has_pending_clears(const MetalFboObj* fbo) {
    if (!fbo) return false;
    if (fbo->pend_clear_depth || fbo->pend_clear_stencil) return true;
    for (uint32_t i = 0; i < kMaxColorAttachments; i++) {
        if (fbo->pend_clear_color[i]) return true;
    }
    return false;
}

static void flush_pending_clears() {
    if (!fbo_has_pending_clears(active_draw_fbo())) return;
    if (ensure_render_encoder()) {
        end_render_encoder();
    }
}

static uint32_t classify_border_color(float r, float g, float b, float a) {
    if (r > 0.5f || g > 0.5f || b > 0.5f) return 2u; /* OpaqueWhite */
    if (a > 0.5f) return 1u;                         /* OpaqueBlack */
    return 0u;                                       /* TransparentBlack */
}

static id<MTLSamplerState> get_sampler_for_unit(uint32_t unit, const MetalTextureObj* t) {
    const MetalSamplerObj* so = nullptr;
    if (unit < kMaxTextureUnits && g_mtl.bound_samplers[unit] != 0u) {
        auto sit = g_mtl.samplers.find(g_mtl.bound_samplers[unit]);
        if (sit != g_mtl.samplers.end()) so = sit->second;
    }
    if (!t && !so) return g_mtl.default_sampler;

    const int32_t  min_filter   = so ? so->min_filter   : t->min_filter;
    const int32_t  mag_filter   = so ? so->mag_filter   : t->mag_filter;
    const int32_t  wrap_s       = so ? so->wrap_s       : t->wrap_s;
    const int32_t  wrap_t       = so ? so->wrap_t       : t->wrap_t;
    const int32_t  wrap_r       = so ? so->wrap_r       : t->wrap_r;
    const float    max_aniso    = so ? so->max_aniso    : t->max_aniso;
    const float    s_min_lod    = so ? so->min_lod      : t->min_lod;
    const float    s_max_lod    = so ? so->max_lod      : t->max_lod;
    const uint32_t compare_mode = so ? so->compare_mode : t->compare_mode;
    const uint32_t compare_func = so ? so->compare_func : t->compare_func;
    const uint32_t border_color = so ? so->border_color : t->border_color;

    uint32_t min_up = 0u;
    uint32_t max_up = 0u;
    if (t && t->uploaded_mip_mask != 0u) {
        min_up = static_cast<uint32_t>(__builtin_ctz(t->uploaded_mip_mask));
        uint32_t m = min_up;
        while (m + 1u < t->mip_levels && (t->uploaded_mip_mask & (1u << (m + 1u))) != 0u) {
            m++;
        }
        max_up = m;
    } else if (t) {
        max_up = t->max_uploaded_mip;
    }
    const uint32_t base_l  = t ? std::max(min_up, static_cast<uint32_t>(std::max(0, t->base_level))) : 0u;
    const uint32_t max_l   = t ? static_cast<uint32_t>(std::max(0, t->max_level)) : 0u;
    const uint32_t tex_max = std::max(base_l, std::min(max_up, max_l));
    const float lod_min = std::max(static_cast<float>(base_l), std::min(static_cast<float>(tex_max), s_min_lod));
    const float lod_max = std::max(lod_min, std::min(static_cast<float>(tex_max), s_max_lod));
    const uint32_t lod_min_q = static_cast<uint32_t>(lod_min * 16.0f + 0.5f);
    const uint32_t lod_max_q = static_cast<uint32_t>(lod_max * 16.0f + 0.5f);
    const bool cmp_on = (compare_mode == 0x884Eu /* GL_COMPARE_REF_TO_TEXTURE */);
    uint32_t aniso = std::max(1u, std::min(16u, static_cast<uint32_t>(max_aniso)));

    uint64_t key = fnv1a_u64(static_cast<uint32_t>(min_filter), 14695981039346656037ULL);
    key = fnv1a_u64(static_cast<uint32_t>(mag_filter), key);
    key = fnv1a_u64(static_cast<uint32_t>(wrap_s), key);
    key = fnv1a_u64(static_cast<uint32_t>(wrap_t), key);
    key = fnv1a_u64(static_cast<uint32_t>(wrap_r), key);
    key = fnv1a_u64(aniso, key);
    key = fnv1a_u64(lod_min_q, key);
    key = fnv1a_u64(lod_max_q, key);
    key = fnv1a_u64(border_color, key);
    key = fnv1a_u64(cmp_on ? (0x10000u | compare_func) : 0u, key);

    auto it = g_mtl.smp_cache.find(key);
    if (it != g_mtl.smp_cache.end()) return it->second;

    MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
    sd.magFilter = (mag_filter == 0x2600) ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    switch (min_filter) {
        case 0x2600: sd.minFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNotMipmapped; break;
        case 0x2601: sd.minFilter = MTLSamplerMinMagFilterLinear;  sd.mipFilter = MTLSamplerMipFilterNotMipmapped; break;
        case 0x2700: sd.minFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest; break;
        case 0x2701: sd.minFilter = MTLSamplerMinMagFilterLinear;  sd.mipFilter = MTLSamplerMipFilterNearest; break;
        case 0x2702: sd.minFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterLinear; break;
        default:     sd.minFilter = MTLSamplerMinMagFilterLinear;  sd.mipFilter = MTLSamplerMipFilterLinear; break;
    }
    sd.lodMinClamp = lod_min;
    if (tex_max == 0u || lod_max <= 0.0f) {
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
        sd.lodMaxClamp = 0.0f;
    } else {
        sd.lodMaxClamp = lod_max;
    }
    sd.sAddressMode  = gl_to_mtl_wrap(wrap_s);
    sd.tAddressMode  = gl_to_mtl_wrap(wrap_t);
    sd.rAddressMode  = gl_to_mtl_wrap(wrap_r);
    sd.maxAnisotropy = aniso;
    if (border_color == 2u)      sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
    else if (border_color == 1u) sd.borderColor = MTLSamplerBorderColorOpaqueBlack;
    else                         sd.borderColor = MTLSamplerBorderColorTransparentBlack;
    if (cmp_on) {
        sd.compareFunction = gl_to_mtl_compare(compare_func);
    }

    id<MTLSamplerState> smp = [g_mtl.device newSamplerStateWithDescriptor:sd];
    if (smp) g_mtl.smp_cache[key] = smp;
    return smp ?: g_mtl.default_sampler;
}

static MTLStencilDescriptor* make_stencil_desc(uint32_t fn, uint32_t sfail, uint32_t dfail,
                                               uint32_t dpass, uint32_t rmask, uint32_t wmask) {
    MTLStencilDescriptor* s = [[MTLStencilDescriptor alloc] init];
    s.stencilCompareFunction    = gl_to_mtl_compare(fn);
    s.stencilFailureOperation   = gl_to_mtl_stencil_op(sfail);
    s.depthFailureOperation     = gl_to_mtl_stencil_op(dfail);
    s.depthStencilPassOperation = gl_to_mtl_stencil_op(dpass);
    s.readMask                  = rmask;
    s.writeMask                 = wmask & 0xFFu;
    return s;
}

static id<MTLDepthStencilState> get_depth_stencil_state() {
    uint64_t key = 14695981039346656037ULL;
    key = fnv1a_u64(g_mtl.depth_test ? 1 : 0, key);
    key = fnv1a_u64(g_mtl.depth_write ? 1 : 0, key);
    key = fnv1a_u64(g_mtl.depth_func, key);
    key = fnv1a_u64(g_mtl.stencil_test ? 1 : 0, key);
    if (g_mtl.stencil_test) {
        key = fnv1a_u64(g_mtl.stencil_mask, key);
        key = fnv1a_u64(g_mtl.st_func_f, key);
        key = fnv1a_u64(g_mtl.st_rmask_f, key);
        key = fnv1a_u64(g_mtl.st_sfail_f, key);
        key = fnv1a_u64(g_mtl.st_dfail_f, key);
        key = fnv1a_u64(g_mtl.st_dpass_f, key);
        key = fnv1a_u64(g_mtl.st_func_b, key);
        key = fnv1a_u64(g_mtl.st_rmask_b, key);
        key = fnv1a_u64(g_mtl.st_sfail_b, key);
        key = fnv1a_u64(g_mtl.st_dfail_b, key);
        key = fnv1a_u64(g_mtl.st_dpass_b, key);
    }
    auto it = g_mtl.dss_cache.find(key);
    if (it != g_mtl.dss_cache.end()) return it->second;

    MTLDepthStencilDescriptor* dsd = [[MTLDepthStencilDescriptor alloc] init];
    dsd.depthCompareFunction = g_mtl.depth_test ? gl_to_mtl_compare(g_mtl.depth_func) : MTLCompareFunctionAlways;
    dsd.depthWriteEnabled    = (g_mtl.depth_test && g_mtl.depth_write) ? YES : NO;
    if (g_mtl.stencil_test) {
        dsd.frontFaceStencil = make_stencil_desc(
            g_mtl.st_func_f, g_mtl.st_sfail_f, g_mtl.st_dfail_f, g_mtl.st_dpass_f,
            g_mtl.st_rmask_f, g_mtl.stencil_mask);
        dsd.backFaceStencil = make_stencil_desc(
            g_mtl.st_func_b, g_mtl.st_sfail_b, g_mtl.st_dfail_b, g_mtl.st_dpass_b,
            g_mtl.st_rmask_b, g_mtl.stencil_mask);
    }
    id<MTLDepthStencilState> dss = [g_mtl.device newDepthStencilStateWithDescriptor:dsd];
    if (dss) g_mtl.dss_cache[key] = dss;
    return dss;
}

static MetalVaoObj* current_vao() {
    if (g_mtl.cur_vao == 0) return &g_mtl.default_vao;
    auto it = g_mtl.vaos.find(g_mtl.cur_vao);
    return (it != g_mtl.vaos.end()) ? it->second : &g_mtl.default_vao;
}

static bool is_attrib_active(const MetalVertexAttrib& a) {
    return a.enabled && a.buffer_id != 0;
}

static id<MTLRenderPipelineState> get_or_build_pso(MetalProgramObj* prog, const MetalVaoObj* vao) {
    if (!prog || !prog->linked || !prog->vert_fn || !prog->frag_fn) return nil;

    uint64_t key = fnv1a_u64(reinterpret_cast<uintptr_t>(prog), 14695981039346656037ULL);
    for (uint32_t i = 0; i < kMaxColorAttachments; i++) {
        key = fnv1a_u64(static_cast<uint64_t>(g_mtl.enc_color_fmts[i]), key);
        key = fnv1a_u64(g_mtl.blend_enabled[i] ? 1 : 0, key);
        key = fnv1a_u64(g_mtl.color_mask[i], key);
        if (g_mtl.blend_enabled[i]) {
            key = fnv1a_u64(g_mtl.blend_src_rgb[i], key);
            key = fnv1a_u64(g_mtl.blend_dst_rgb[i], key);
            key = fnv1a_u64(g_mtl.blend_src_a[i], key);
            key = fnv1a_u64(g_mtl.blend_dst_a[i], key);
            key = fnv1a_u64(g_mtl.blend_eq_rgb[i], key);
            key = fnv1a_u64(g_mtl.blend_eq_a[i], key);
        }
    }
    key = fnv1a_u64(static_cast<uint64_t>(g_mtl.enc_depth_fmt), key);
    key = fnv1a_u64(g_mtl.enc_sample_count, key);

    for (uint32_t i = 0; i < prog->vert_trans.attrib_count; i++) {
        uint32_t loc = prog->vert_trans.attribs[i].binding;
        if (loc >= kMaxVertexAttribs) continue;
        const MetalVertexAttrib& a = vao->attribs[loc];
        key = fnv1a_u64(loc, key);
        key = fnv1a_u64(is_attrib_active(a) ? 1 : 0, key);
        key = fnv1a_u64(static_cast<uint32_t>(a.size), key);
        key = fnv1a_u64(a.type, key);
        key = fnv1a_u64(a.normalized ? 1 : 0, key);
        key = fnv1a_u64(a.is_int ? 1 : 0, key);
        key = fnv1a_u64(static_cast<uint32_t>(a.stride), key);
        key = fnv1a_u64(a.divisor, key);
        key = fnv1a_u64(is_attrib_active(a) ? static_cast<uint32_t>(a.offset & 3u) : 0u, key);
    }

    auto it = g_mtl.pso_cache.find(key);
    if (it != g_mtl.pso_cache.end()) return it->second;

    MTLRenderPipelineDescriptor* desc = [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction    = prog->vert_fn;
    desc.fragmentFunction  = prog->frag_fn;
    desc.rasterSampleCount = g_mtl.enc_sample_count;

    MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
    for (uint32_t i = 0; i < prog->vert_trans.attrib_count; i++) {
        uint32_t loc = prog->vert_trans.attribs[i].binding;
        uint32_t attr_base = prog->vert_trans.attribs[i].dim;
        if (loc >= kMaxVertexAttribs) continue;
        const MetalVertexAttrib& a = vao->attribs[loc];
        const uint32_t buf_slot = kVertexBufferSlotBase + loc;
        MTLVertexFormat disabled_fmt =
            (attr_base == BS_GFX_ATTR_UINT) ? MTLVertexFormatUInt4
          : (attr_base == BS_GFX_ATTR_INT)  ? MTLVertexFormatInt4
                                            : MTLVertexFormatFloat4;
        vd.attributes[loc].format = !is_attrib_active(a)
            ? disabled_fmt
            : gl_to_mtl_vertex_format(a.size, a.type, a.normalized, a.is_int, attr_base);
        vd.attributes[loc].offset      = is_attrib_active(a) ? static_cast<NSUInteger>(a.offset & 3u) : 0u;
        vd.attributes[loc].bufferIndex = buf_slot;
        if (!is_attrib_active(a)) {
            vd.layouts[buf_slot].stride       = 16;
            vd.layouts[buf_slot].stepFunction = MTLVertexStepFunctionConstant;
            vd.layouts[buf_slot].stepRate     = 0;
        } else {
            size_t stride = (a.stride > 0) ? static_cast<size_t>(a.stride) : gl_vertex_attr_byte_size(a.size, a.type);
            vd.layouts[buf_slot].stride       = stride;
            vd.layouts[buf_slot].stepFunction = (a.divisor > 0) ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
            vd.layouts[buf_slot].stepRate     = (a.divisor > 0) ? a.divisor : 1;
        }
    }
    desc.vertexDescriptor = vd;

    for (uint32_t i = 0; i < kMaxColorAttachments; i++) {
        if (g_mtl.enc_color_fmts[i] == MTLPixelFormatInvalid) continue;
        MTLRenderPipelineColorAttachmentDescriptor* ca = desc.colorAttachments[i];
        ca.pixelFormat = g_mtl.enc_color_fmts[i];
        ca.writeMask   = static_cast<MTLColorWriteMask>(g_mtl.color_mask[i] & 0xFu);
        if (g_mtl.blend_enabled[i]) {
            ca.blendingEnabled             = YES;
            ca.sourceRGBBlendFactor        = gl_to_mtl_blend_factor(g_mtl.blend_src_rgb[i]);
            ca.destinationRGBBlendFactor   = gl_to_mtl_blend_factor(g_mtl.blend_dst_rgb[i]);
            ca.rgbBlendOperation           = gl_to_mtl_blend_op(g_mtl.blend_eq_rgb[i]);
            ca.sourceAlphaBlendFactor      = gl_to_mtl_blend_factor(g_mtl.blend_src_a[i]);
            ca.destinationAlphaBlendFactor = gl_to_mtl_blend_factor(g_mtl.blend_dst_a[i]);
            ca.alphaBlendOperation         = gl_to_mtl_blend_op(g_mtl.blend_eq_a[i]);
        }
    }
    if (g_mtl.enc_depth_fmt != MTLPixelFormatInvalid) {
        desc.depthAttachmentPixelFormat = g_mtl.enc_depth_fmt;
        if (g_mtl.enc_depth_fmt == MTLPixelFormatDepth32Float_Stencil8) {
            desc.stencilAttachmentPixelFormat = g_mtl.enc_depth_fmt;
        }
    }
    NSError* err = nil;
    id<MTLRenderPipelineState> pso = nil;
    bool archive_hit = false;
    if (g_mtl.binary_archive) {
        desc.binaryArchives = @[g_mtl.binary_archive];
        pso = [g_mtl.device newRenderPipelineStateWithDescriptor:desc
                                                         options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                      reflection:nil
                                                           error:nil];
        if (pso) {
            archive_hit = true;
            g_mtl.archive_pso_hits++;
        } else {
            g_mtl.archive_pso_misses++;
            desc.binaryArchives = nil;
            pso = [g_mtl.device newRenderPipelineStateWithDescriptor:desc error:&err];
        }
    } else {
        pso = [g_mtl.device newRenderPipelineStateWithDescriptor:desc error:&err];
    }
    if (!pso) {
        static int s_err_n = 0;
        if (s_err_n < 10) {
            s_err_n++;
            fprintf(stderr, "[gfx-metal] PSO build failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "unknown");
        }
        return nil;
    }
    if (g_mtl.binary_archive && !archive_hit) {
        MTLRenderPipelineDescriptor* desc_copy = [desc copy];
        desc_copy.binaryArchives = nil;
        std::lock_guard<std::mutex> lk(g_mtl.archive_mtx);
        g_mtl.pending_archive_descs.push_back(desc_copy);
    }
    g_mtl.pso_cache[key] = pso;
    return pso;
}

static id<MTLTexture> get_fb_scratch_tex(id<MTLTexture> src) {
    if (!src || !g_mtl.device) return nil;
    uint64_t key = fnv1a_u64(static_cast<uint64_t>(src.textureType), 14695981039346656037ULL);
    key = fnv1a_u64(static_cast<uint64_t>(src.pixelFormat), key);
    key = fnv1a_u64(static_cast<uint64_t>(src.width), key);
    key = fnv1a_u64(static_cast<uint64_t>(src.height), key);
    key = fnv1a_u64(static_cast<uint64_t>(src.mipmapLevelCount), key);
    key = fnv1a_u64(static_cast<uint64_t>(src.arrayLength), key);
    auto it = g_mtl.fb_scratch_tex.find(key);
    if (it != g_mtl.fb_scratch_tex.end() && it->second) return it->second;
    MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
    td.textureType      = src.textureType;
    td.pixelFormat      = src.pixelFormat;
    td.width            = src.width;
    td.height           = src.height;
    td.depth            = src.depth;
    td.mipmapLevelCount = src.mipmapLevelCount;
    td.arrayLength      = src.arrayLength;
    td.sampleCount      = src.sampleCount;
    td.storageMode      = MTLStorageModePrivate;
    td.usage            = MTLTextureUsageShaderRead;
    id<MTLTexture> copy = [g_mtl.device newTextureWithDescriptor:td];
    if (copy) g_mtl.fb_scratch_tex[key] = copy;
    return copy;
}

static bool prepare_draw(MetalProgramObj*& out_prog, MetalVaoObj*& out_vao) {
    auto pit = g_mtl.programs.find(g_mtl.cur_program);
    if (pit == g_mtl.programs.end() || !pit->second->linked) { g_mtl.draw_skip_unlinked++; return false; }
    out_prog = pit->second;
    out_vao  = current_vao();

    /* Detect Apple Silicon TBDR render-target / texture feedback hazards BEFORE opening
     * or continuing the render encoder:
     * 1) Sampling the active FBO's depth attachment after prior draws in the same encoder
     *    wrote depth requires ending the encoder so tile depth flushes to device memory.
     * 2) Sampling an active color attachment of the current FBO requires ending the encoder
     *    and snapshotting that texture into a private scratch copy so the draw does not
     *    read and write the same MTLTexture in a single render pass. */
    std::unordered_map<uint32_t, id<MTLTexture>> fb_snapshots;
    if (g_mtl.cur_draw_fbo != 0) {
        auto fit = g_mtl.fbos.find(g_mtl.cur_draw_fbo);
        if (fit != g_mtl.fbos.end()) {
            const MetalFboObj* fbo = fit->second;
            uint32_t att_color_ids[kMaxColorAttachments] = {};
            uint32_t db_cnt = std::min(fbo->draw_buf_count, kMaxColorAttachments);
            for (uint32_t i = 0; i < db_cnt; i++) {
                uint32_t db = fbo->draw_bufs[i];
                if (db == 0u) continue;
                uint32_t att_idx = (db >= 0x8CE0u && db < 0x8CE0u + kMaxColorAttachments)
                                       ? (db - 0x8CE0u) : i;
                if (!fbo->color[att_idx].is_rbo) att_color_ids[i] = fbo->color[att_idx].id;
            }
            const uint32_t att_depth_id = (!fbo->depth.is_rbo) ? fbo->depth.id : 0u;
            const uint32_t att_stenc_id = (!fbo->stencil.is_rbo) ? fbo->stencil.id : 0u;

            for (const auto& s : out_prog->samplers) {
                uint32_t unit = (s.tex_unit >= 0 && s.tex_unit < static_cast<int32_t>(kMaxTextureUnits))
                                    ? static_cast<uint32_t>(s.tex_unit) : 0u;
                uint32_t tid = 0;
                if (s.dim == BS_GFX_SAMPLER_CUBE)          tid = tl_bind().bound_tex_cube[unit];
                else if (s.dim == BS_GFX_SAMPLER_3D)       tid = tl_bind().bound_tex_3d[unit];
                else if (s.dim == BS_GFX_SAMPLER_2D_ARRAY) tid = tl_bind().bound_tex_2d_array[unit];
                else if (s.dim == BS_GFX_SAMPLER_2D_MS)    tid = tl_bind().bound_tex_2d_ms[unit];
                else if (s.dim == BS_GFX_SAMPLER_BUFFER)   tid = tl_bind().bound_tex_buf[unit];
                else                                       tid = tl_bind().bound_tex_2d[unit];
                if (tid == 0) continue;

                bool is_color_fb = false;
                for (uint32_t i = 0; i < db_cnt; i++) {
                    if (att_color_ids[i] == tid) { is_color_fb = true; break; }
                }
                if (is_color_fb) {
                    if (fb_snapshots.find(tid) == fb_snapshots.end()) {
                        std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
                        auto tit = g_mtl.textures.find(tid);
                        if (tit != g_mtl.textures.end() && tit->second->tex) {
                            flush_pending_clears();
                            end_render_encoder();
                            ensure_frame_started();
                            id<MTLTexture> src = tit->second->tex;
                            id<MTLTexture> dst = get_fb_scratch_tex(src);
                            if (dst && g_mtl.cur_cmd) {
                                id<MTLBlitCommandEncoder> bc = [g_mtl.cur_cmd blitCommandEncoder];
                                if (bc) {
                                    [bc copyFromTexture:src toTexture:dst];
                                    [bc endEncoding];
                                    fb_snapshots[tid] = dst;
                                    g_mtl.fb_color_copies++;
                                }
                            }
                        }
                    }
                } else if ((tid == att_depth_id || tid == att_stenc_id) &&
                           g_mtl.cur_enc && g_mtl.enc_fbo_id == g_mtl.cur_draw_fbo &&
                           g_mtl.enc_depth_written) {
                    end_render_encoder();
                    g_mtl.fb_depth_flushes++;
                }
            }
        }
    }

    if (!ensure_render_encoder()) { g_mtl.draw_skip_no_enc++; return false; }

    id<MTLRenderPipelineState> pso = get_or_build_pso(out_prog, out_vao);
    if (!pso) { g_mtl.draw_skip_no_pso++; return false; }

    id<MTLRenderCommandEncoder> enc = g_mtl.cur_enc;
    [enc setRenderPipelineState:pso];
    if (g_mtl.enc_depth_fmt != MTLPixelFormatInvalid) {
        id<MTLDepthStencilState> dss = get_depth_stencil_state();
        if (dss) [enc setDepthStencilState:dss];
        if (g_mtl.depth_write) g_mtl.enc_depth_written = true;
    }

    /* With flip_vert_y=true, texture row 0 IS GL bottom, so vp_y and sc_y map 1:1. */
    double vw = (g_mtl.vp_w > 0) ? g_mtl.vp_w : g_mtl.enc_rt_w;
    double vh = (g_mtl.vp_h > 0) ? g_mtl.vp_h : g_mtl.enc_rt_h;
    double vx = g_mtl.vp_x;
    double vy = g_mtl.vp_y;
    [enc setViewport:(MTLViewport){vx, vy, vw, vh, g_mtl.depth_near, g_mtl.depth_far}];

    if (g_mtl.scissor_enabled && g_mtl.sc_w > 0 && g_mtl.sc_h > 0) {
        int32_t sx = std::max(0, std::min<int32_t>(g_mtl.sc_x, static_cast<int32_t>(g_mtl.enc_rt_w)));
        int32_t sy = std::max(0, std::min<int32_t>(g_mtl.sc_y, static_cast<int32_t>(g_mtl.enc_rt_h)));
        int32_t sw = std::min<int32_t>(g_mtl.sc_w, static_cast<int32_t>(g_mtl.enc_rt_w) - sx);
        int32_t sh = std::min<int32_t>(g_mtl.sc_h, static_cast<int32_t>(g_mtl.enc_rt_h) - sy);
        if (sw > 0 && sh > 0) {
            [enc setScissorRect:(MTLScissorRect){static_cast<NSUInteger>(sx), static_cast<NSUInteger>(sy),
                                                 static_cast<NSUInteger>(sw), static_cast<NSUInteger>(sh)}];
        }
    } else {
        [enc setScissorRect:(MTLScissorRect){0, 0, g_mtl.enc_rt_w, g_mtl.enc_rt_h}];
    }

    /* flip_vert_y=true inverts 2D winding, so swap CW <-> CCW to match GL culling & gl_FrontFacing. */
    [enc setFrontFacingWinding:(g_mtl.front_face == 0x0900u /* GL_CW */) ? MTLWindingCounterClockwise : MTLWindingClockwise];
    if (!g_mtl.cull_enabled) {
        [enc setCullMode:MTLCullModeNone];
    } else {
        [enc setCullMode:(g_mtl.cull_mode == 0x0404u /* GL_FRONT */) ? MTLCullModeFront : MTLCullModeBack];
    }
    if (g_mtl.poly_offset_fill) {
        [enc setDepthBias:g_mtl.poly_units slopeScale:g_mtl.poly_factor clamp:0.0f];
    } else {
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
    }
    [enc setDepthClipMode:g_mtl.depth_clamp ? MTLDepthClipModeClamp : MTLDepthClipModeClip];
    [enc setBlendColorRed:g_mtl.blend_color[0] green:g_mtl.blend_color[1]
                     blue:g_mtl.blend_color[2] alpha:g_mtl.blend_color[3]];
    [enc setStencilFrontReferenceValue:static_cast<uint32_t>(g_mtl.st_ref_f)
                    backReferenceValue:static_cast<uint32_t>(g_mtl.st_ref_b)];

    /* Bind vertex attribute buffers at [[buffer(kVertexBufferSlotBase + loc)]] (dummy_vbo if disabled) */
    for (uint32_t i = 0; i < out_prog->vert_trans.attrib_count; i++) {
        uint32_t loc = out_prog->vert_trans.attribs[i].binding;
        if (loc >= kMaxVertexAttribs) continue;
        const MetalVertexAttrib& a = out_vao->attribs[loc];
        if (!is_attrib_active(a)) {
            [enc setVertexBuffer:g_mtl.dummy_vbo offset:0 atIndex:kVertexBufferSlotBase + loc];
            continue;
        }
        std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
        auto bit = g_mtl.buffers.find(a.buffer_id);
        if (bit == g_mtl.buffers.end()) {
            [enc setVertexBuffer:g_mtl.dummy_vbo offset:0 atIndex:kVertexBufferSlotBase + loc];
            continue;
        }
        id<MTLBuffer> mb = nil;
        NSUInteger off = 0;
        if (ring_upload(bit->second, mb, off)) {
            const NSUInteger aligned_off = off + (a.offset & ~static_cast<size_t>(3u));
            [enc setVertexBuffer:mb offset:aligned_off atIndex:kVertexBufferSlotBase + loc];
        } else {
            [enc setVertexBuffer:g_mtl.dummy_vbo offset:0 atIndex:kVertexBufferSlotBase + loc];
        }
    }

    /* Bind UBOs at [[buffer(0..14)]] (to both stages if referenced by both) */
    for (const auto& u : out_prog->ubos) {
        if (u.gl_bind >= kMaxUboBindings) continue;
        uint32_t bid = g_mtl.ubo_bindings[u.gl_bind];
        std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
        auto bit = g_mtl.buffers.find(bid);
        if (bit == g_mtl.buffers.end()) continue;
        id<MTLBuffer> mb = nil;
        NSUInteger off = 0;
        if (ring_upload(bit->second, mb, off)) {
            if (u.vert_slot >= 0 && u.vert_slot < static_cast<int32_t>(kMaxUboSlots)) {
                [enc setVertexBuffer:mb offset:off atIndex:static_cast<NSUInteger>(u.vert_slot)];
            }
            if (u.frag_slot >= 0) [enc setFragmentBuffer:mb offset:off atIndex:static_cast<NSUInteger>(u.frag_slot)];
        }
    }

    /* Bind textures & samplers matching reflected dimension (2D / Cube / 3D / 2DArray / 2DMS / Buffer) */
    for (const auto& s : out_prog->samplers) {
        uint32_t unit = (s.tex_unit >= 0 && s.tex_unit < static_cast<int32_t>(kMaxTextureUnits))
                            ? static_cast<uint32_t>(s.tex_unit) : 0u;
        MetalTextureObj* tobj = nullptr;
        uint32_t tid = 0;
        id<MTLTexture> fallback = g_mtl.dummy_tex_2d;
        MTLTextureType want_type = MTLTextureType2D;
        bool needs_sampler = true;
        if (s.dim == BS_GFX_SAMPLER_CUBE) {
            tid = tl_bind().bound_tex_cube[unit];
            fallback = g_mtl.dummy_tex_cube;
            want_type = MTLTextureTypeCube;
        } else if (s.dim == BS_GFX_SAMPLER_3D) {
            tid = tl_bind().bound_tex_3d[unit];
            fallback = g_mtl.dummy_tex_3d;
            want_type = MTLTextureType3D;
        } else if (s.dim == BS_GFX_SAMPLER_2D_ARRAY) {
            tid = tl_bind().bound_tex_2d_array[unit];
            fallback = g_mtl.dummy_tex_2d_array;
            want_type = MTLTextureType2DArray;
        } else if (s.dim == BS_GFX_SAMPLER_2D_MS) {
            tid = tl_bind().bound_tex_2d_ms[unit];
            fallback = g_mtl.dummy_tex_2d_ms;
            want_type = MTLTextureType2DMultisample;
            needs_sampler = false;
        } else if (s.dim == BS_GFX_SAMPLER_BUFFER) {
            tid = tl_bind().bound_tex_buf[unit];
            fallback = g_mtl.dummy_tex_buf;
            want_type = MTLTextureTypeTextureBuffer;
            needs_sampler = false;
        } else {
            tid = tl_bind().bound_tex_2d[unit];
            fallback = g_mtl.dummy_tex_2d;
            want_type = MTLTextureType2D;
        }
        if (tid) {
            std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
            auto tit = g_mtl.textures.find(tid);
            if (tit != g_mtl.textures.end()) tobj = tit->second;
        }
        if (tobj && s.dim == BS_GFX_SAMPLER_BUFFER && tobj->tbo_buf_id != 0) {
            auto bit = g_mtl.buffers.find(tobj->tbo_buf_id);
            if (bit != g_mtl.buffers.end()) {
                MetalBufferObj* b = bit->second;
                if (!b->shared_mtl_buf && !b->data.empty()) {
                    acquire_shared_buf(b, b->data.size(), true);
                }
                if (b->shared_mtl_buf && b->shared_size > 0) {
                    b->last_gpu_use_seq = g_mtl.frame_seq;
                    b->drawn_since_write = true;
                    if (!tobj->tex || tobj->tbo_cached_gen != b->gen || tobj->tbo_cached_mtl != b->shared_mtl_buf) {
                        size_t bpp = bytes_per_pixel_or_block(tobj->format);
                        size_t elems = (bpp > 0) ? (b->shared_size / bpp) : 0;
                        if (elems > 0) {
                            MTLTextureDescriptor* tdb = [[MTLTextureDescriptor alloc] init];
                            tdb.textureType = MTLTextureTypeTextureBuffer;
                            tdb.pixelFormat = tobj->format;
                            tdb.width = elems; tdb.height = 1; tdb.depth = 1;
                            tdb.resourceOptions = MTLResourceStorageModeShared;
                            tdb.usage = MTLTextureUsageShaderRead;
                            tobj->tex = [b->shared_mtl_buf newTextureWithDescriptor:tdb offset:0 bytesPerRow:elems * bpp];
                            tobj->width = static_cast<uint32_t>(elems);
                            tobj->height = 1;
                            tobj->tbo_cached_gen = b->gen;
                            tobj->tbo_cached_mtl = b->shared_mtl_buf;
                        }
                    }
                }
            }
        }
        const bool tex_has_data = tobj && tobj->tex &&
            (tobj->uploaded_mip_mask != 0u || tobj->is_render_target ||
             tobj->tex_type == MTLTextureTypeTextureBuffer);
        if (tex_has_data) tobj->last_gpu_use_seq = g_mtl.frame_seq;
        id<MTLTexture> mt = (tex_has_data && tobj->tex.textureType == want_type) ? tobj->tex : fallback;
        if (tid != 0 && !fb_snapshots.empty()) {
            auto sit = fb_snapshots.find(tid);
            if (sit != fb_snapshots.end() && sit->second && sit->second.textureType == want_type) {
                mt = sit->second;
            }
        }
        id<MTLSamplerState> ms = needs_sampler ? get_sampler_for_unit(unit, tobj) : nil;
        if (s.vert_slot >= 0) {
            [enc setVertexTexture:mt atIndex:static_cast<NSUInteger>(s.vert_slot)];
            if (ms) [enc setVertexSamplerState:ms atIndex:static_cast<NSUInteger>(s.vert_slot)];
        }
        if (s.frag_slot >= 0) {
            [enc setFragmentTexture:mt atIndex:static_cast<NSUInteger>(s.frag_slot)];
            if (ms) [enc setFragmentSamplerState:ms atIndex:static_cast<NSUInteger>(s.frag_slot)];
        }
    }
    return true;
}

/* ---- Metal GL 4.1 Core entry points -------------------------------------- */

static uint32_t mtl_glGetError(void) { return 0u; }
static void mtl_glFlush(void) {}
static void mtl_glFinish(void) {
    end_render_encoder();
    if (g_mtl.cur_cmd) {
        [g_mtl.cur_cmd commit];
        [g_mtl.cur_cmd waitUntilCompleted];
        g_mtl.cur_cmd = [g_mtl.queue commandBuffer];
    }
}

static void mtl_glViewport(int32_t x, int32_t y, int32_t w, int32_t h) {
    g_mtl.vp_x = x; g_mtl.vp_y = y; g_mtl.vp_w = w; g_mtl.vp_h = h;
}
static void mtl_glScissor(int32_t x, int32_t y, int32_t w, int32_t h) {
    g_mtl.sc_x = x; g_mtl.sc_y = y; g_mtl.sc_w = w; g_mtl.sc_h = h;
}
static void mtl_glClearColor(float r, float g, float b, float a) {
    g_mtl.clear_color_state[0] = r; g_mtl.clear_color_state[1] = g;
    g_mtl.clear_color_state[2] = b; g_mtl.clear_color_state[3] = a;
}
static void mtl_glClearDepth(double d) { g_mtl.clear_depth_state = d; }
static void mtl_glClearStencil(int32_t s) { g_mtl.clear_stencil_state = s; }

static id<MTLRenderPipelineState> get_clear_pso(uint32_t color_slot_mask) {
    if (!g_mtl.clear_vert_fn) return nil;
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ULL; };
    bool any_color = false;
    mix(color_slot_mask);
    mix(g_mtl.enc_sample_count);
    for (uint32_t i = 0; i < kMaxColorAttachments; i++) {
        mix(static_cast<uint64_t>(g_mtl.enc_color_fmts[i]));
        bool slot_on = ((color_slot_mask & (1u << i)) != 0u) && (g_mtl.enc_color_fmts[i] != MTLPixelFormatInvalid);
        uint32_t wm = slot_on ? (g_mtl.color_mask[i] & 0xFu) : 0u;
        mix(wm);
        if (wm != 0u) any_color = true;
    }
    mix(static_cast<uint64_t>(g_mtl.enc_depth_fmt));
    auto it = g_mtl.clear_pso_cache.find(h);
    if (it != g_mtl.clear_pso_cache.end()) return it->second;
    MTLRenderPipelineDescriptor* d = [[MTLRenderPipelineDescriptor alloc] init];
    d.vertexFunction = g_mtl.clear_vert_fn;
    d.fragmentFunction = any_color ? g_mtl.clear_frag_fn : nil;
    d.rasterSampleCount = g_mtl.enc_sample_count;
    for (uint32_t i = 0; i < kMaxColorAttachments; i++) {
        if (g_mtl.enc_color_fmts[i] != MTLPixelFormatInvalid) {
            d.colorAttachments[i].pixelFormat = g_mtl.enc_color_fmts[i];
            uint32_t m = ((color_slot_mask & (1u << i)) != 0u) ? (g_mtl.color_mask[i] & 0xFu) : 0u;
            d.colorAttachments[i].writeMask = static_cast<MTLColorWriteMask>(m);
        }
    }
    if (g_mtl.enc_depth_fmt != MTLPixelFormatInvalid) {
        d.depthAttachmentPixelFormat = g_mtl.enc_depth_fmt;
        if (g_mtl.enc_depth_fmt == MTLPixelFormatDepth32Float_Stencil8) {
            d.stencilAttachmentPixelFormat = g_mtl.enc_depth_fmt;
        }
    }
    NSError* err = nil;
    id<MTLRenderPipelineState> pso = [g_mtl.device newRenderPipelineStateWithDescriptor:d error:&err];
    if (pso) g_mtl.clear_pso_cache[h] = pso;
    return pso;
}

static id<MTLDepthStencilState> get_clear_dss(bool want_depth, bool want_stencil, uint32_t stencil_wmask) {
    uint64_t key = (static_cast<uint64_t>(want_depth ? 1u : 0u) << 9) |
                   (static_cast<uint64_t>(want_stencil ? 1u : 0u) << 8) |
                   (stencil_wmask & 0xFFu);
    auto it = g_mtl.clear_dss_cache.find(key);
    if (it != g_mtl.clear_dss_cache.end()) return it->second;
    MTLDepthStencilDescriptor* ds = [[MTLDepthStencilDescriptor alloc] init];
    ds.depthCompareFunction = MTLCompareFunctionAlways;
    ds.depthWriteEnabled = want_depth ? YES : NO;
    if (want_stencil) {
        MTLStencilDescriptor* st = [[MTLStencilDescriptor alloc] init];
        st.stencilCompareFunction = MTLCompareFunctionAlways;
        st.stencilFailureOperation = MTLStencilOperationReplace;
        st.depthFailureOperation = MTLStencilOperationReplace;
        st.depthStencilPassOperation = MTLStencilOperationReplace;
        st.readMask = 0xFFu;
        st.writeMask = stencil_wmask & 0xFFu;
        ds.frontFaceStencil = st;
        ds.backFaceStencil = st;
    }
    id<MTLDepthStencilState> dss = [g_mtl.device newDepthStencilStateWithDescriptor:ds];
    if (dss) g_mtl.clear_dss_cache[key] = dss;
    return dss;
}

static void run_clear_quad(uint32_t color_slot_mask, const float color[4],
                           bool want_depth, float depth,
                           bool want_stencil, int32_t stencil) {
    if (!ensure_render_encoder()) return;
    MTLScissorRect sc = {0, 0, g_mtl.enc_rt_w, g_mtl.enc_rt_h};
    if (g_mtl.scissor_enabled) {
        if (g_mtl.sc_w <= 0 || g_mtl.sc_h <= 0) return;
        int32_t sx = std::max(0, std::min<int32_t>(g_mtl.sc_x, static_cast<int32_t>(g_mtl.enc_rt_w)));
        int32_t sy = std::max(0, std::min<int32_t>(g_mtl.sc_y, static_cast<int32_t>(g_mtl.enc_rt_h)));
        int32_t sw = std::min<int32_t>(g_mtl.sc_w, static_cast<int32_t>(g_mtl.enc_rt_w) - sx);
        int32_t sh = std::min<int32_t>(g_mtl.sc_h, static_cast<int32_t>(g_mtl.enc_rt_h) - sy);
        if (sw <= 0 || sh <= 0) return;
        sc = {static_cast<NSUInteger>(sx), static_cast<NSUInteger>(sy),
              static_cast<NSUInteger>(sw), static_cast<NSUInteger>(sh)};
    }
    id<MTLRenderPipelineState> pso = get_clear_pso(color_slot_mask);
    if (!pso) return;
    id<MTLRenderCommandEncoder> enc = g_mtl.cur_enc;
    [enc setViewport:(MTLViewport){0.0, 0.0, static_cast<double>(g_mtl.enc_rt_w),
                                   static_cast<double>(g_mtl.enc_rt_h), 0.0, 1.0}];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setDepthClipMode:MTLDepthClipModeClip];
    [enc setRenderPipelineState:pso];
    if (g_mtl.enc_depth_fmt != MTLPixelFormatInvalid) {
        bool has_stencil = (g_mtl.enc_depth_fmt == MTLPixelFormatDepth32Float_Stencil8);
        id<MTLDepthStencilState> dss = get_clear_dss(want_depth, want_stencil && has_stencil, g_mtl.stencil_mask);
        if (dss) [enc setDepthStencilState:dss];
        if (want_stencil && has_stencil) {
            [enc setStencilReferenceValue:static_cast<uint32_t>(stencil & 0xFF)];
        }
    }
    [enc setVertexBytes:&depth length:sizeof(depth) atIndex:0];
    if (color_slot_mask != 0u && color) {
        [enc setFragmentBytes:color length:16 atIndex:0];
    }
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}

static void mtl_glClear(uint32_t mask) {
    if (g_mtl.capture_fp) {
        fprintf(g_mtl.capture_fp,
                "CLEAR fbo=%u mask=0x%x col=(%.3f,%.3f,%.3f,%.3f) d=%.3f s=%d sc=%d(%d,%d,%d,%d)\n",
                g_mtl.cur_draw_fbo, mask,
                g_mtl.clear_color_state[0], g_mtl.clear_color_state[1],
                g_mtl.clear_color_state[2], g_mtl.clear_color_state[3],
                g_mtl.clear_depth_state, g_mtl.clear_stencil_state,
                g_mtl.scissor_enabled ? 1 : 0, g_mtl.sc_x, g_mtl.sc_y, g_mtl.sc_w, g_mtl.sc_h);
        if ((mask & 0x4000u) != 0u) g_mtl.capture_probe_rgb.clear();
    }
    const bool want_color   = (mask & 0x4000u) != 0u;
    const bool want_depth   = (mask & 0x0100u) != 0u && g_mtl.depth_write;
    const bool want_stencil = (mask & 0x0400u) != 0u && (g_mtl.stencil_mask & 0xFFu) != 0u;
    if (!want_color && !want_depth && !want_stencil) return;

    bool partial_color_mask = false;
    if (want_color) {
        for (uint32_t i = 0; i < kMaxColorAttachments; i++) {
            uint32_t m = g_mtl.color_mask[i] & 0xFu;
            if (m != 0u && m != 0xFu) { partial_color_mask = true; break; }
        }
    }
    const bool partial_stencil_mask = want_stencil && ((g_mtl.stencil_mask & 0xFFu) != 0xFFu);

    if (g_mtl.scissor_enabled || partial_color_mask || partial_stencil_mask) {
        run_clear_quad(want_color ? 0xFFu : 0u, g_mtl.clear_color_state,
                       want_depth, static_cast<float>(g_mtl.clear_depth_state),
                       want_stencil, g_mtl.clear_stencil_state);
        return;
    }

    end_render_encoder();
    MetalFboObj* fbo = active_draw_fbo();
    if (want_color) {
        if (g_mtl.cur_draw_fbo == 0u) {
            if ((g_mtl.color_mask[0] & 0xFu) != 0u) {
                memcpy(fbo->clear_color[0], g_mtl.clear_color_state, 16);
                fbo->pend_clear_color[0] = true;
            }
        } else {
            uint32_t db_cnt = std::min(fbo->draw_buf_count, kMaxColorAttachments);
            for (uint32_t i = 0; i < db_cnt; i++) {
                if (fbo->draw_bufs[i] != 0u && (g_mtl.color_mask[i] & 0xFu) != 0u) {
                    memcpy(fbo->clear_color[i], g_mtl.clear_color_state, 16);
                    fbo->pend_clear_color[i] = true;
                }
            }
        }
    }
    if (want_depth) {
        fbo->clear_depth = g_mtl.clear_depth_state;
        fbo->pend_clear_depth = true;
    }
    if (want_stencil) {
        fbo->clear_stencil = g_mtl.clear_stencil_state;
        fbo->pend_clear_stencil = true;
    }
}

static void mtl_glClearBufferfv(uint32_t buf, int32_t drawbuf, const float* val) {
    if (!val) return;
    if (g_mtl.capture_fp) {
        if (buf == 0x1800u) {
            fprintf(g_mtl.capture_fp,
                    "CLEARBUF fbo=%u buf=COLOR db=%d val=(%.3f,%.3f,%.3f,%.3f) sc=%d(%d,%d,%d,%d)\n",
                    g_mtl.cur_draw_fbo, drawbuf, val[0], val[1], val[2], val[3],
                    g_mtl.scissor_enabled ? 1 : 0, g_mtl.sc_x, g_mtl.sc_y, g_mtl.sc_w, g_mtl.sc_h);
            g_mtl.capture_probe_rgb.clear();
        } else {
            fprintf(g_mtl.capture_fp,
                    "CLEARBUF fbo=%u buf=0x%x db=%d val=%.3f sc=%d(%d,%d,%d,%d)\n",
                    g_mtl.cur_draw_fbo, buf, drawbuf, val[0],
                    g_mtl.scissor_enabled ? 1 : 0, g_mtl.sc_x, g_mtl.sc_y, g_mtl.sc_w, g_mtl.sc_h);
        }
    }
    if (buf == 0x1800u /* GL_COLOR */ && drawbuf >= 0 && drawbuf < static_cast<int32_t>(kMaxColorAttachments)) {
        uint32_t m = g_mtl.color_mask[drawbuf] & 0xFu;
        if (m == 0u) return;
        if (g_mtl.scissor_enabled || m != 0xFu) {
            run_clear_quad(1u << static_cast<uint32_t>(drawbuf), val, false, 1.0f, false, 0);
            return;
        }
        end_render_encoder();
        MetalFboObj* fbo = active_draw_fbo();
        memcpy(fbo->clear_color[drawbuf], val, 16);
        fbo->pend_clear_color[drawbuf] = true;
    } else if (buf == 0x1801u /* GL_DEPTH */) {
        if (!g_mtl.depth_write) return;
        if (g_mtl.scissor_enabled) {
            run_clear_quad(0u, nullptr, true, val[0], false, 0);
            return;
        }
        end_render_encoder();
        MetalFboObj* fbo = active_draw_fbo();
        fbo->clear_depth = val[0];
        fbo->pend_clear_depth = true;
    }
}
static void mtl_glClearBufferiv(uint32_t buf, int32_t drawbuf, const int32_t* val) {
    (void)drawbuf;
    if (!val || buf != 0x1802u /* GL_STENCIL */) return;
    if (g_mtl.capture_fp) {
        fprintf(g_mtl.capture_fp, "CLEARBUF fbo=%u buf=STENCIL val=%d sc=%d(%d,%d,%d,%d)\n",
                g_mtl.cur_draw_fbo, val[0],
                g_mtl.scissor_enabled ? 1 : 0, g_mtl.sc_x, g_mtl.sc_y, g_mtl.sc_w, g_mtl.sc_h);
    }
    uint32_t sm = g_mtl.stencil_mask & 0xFFu;
    if (sm == 0u) return;
    if (g_mtl.scissor_enabled || sm != 0xFFu) {
        run_clear_quad(0u, nullptr, false, 1.0f, true, val[0]);
        return;
    }
    end_render_encoder();
    MetalFboObj* fbo = active_draw_fbo();
    fbo->clear_stencil = val[0];
    fbo->pend_clear_stencil = true;
}
static void mtl_glClearBufferfi(uint32_t buf, int32_t drawbuf, float depth, int32_t stencil) {
    (void)buf; (void)drawbuf;
    if (g_mtl.capture_fp) {
        fprintf(g_mtl.capture_fp, "CLEARBUF fbo=%u buf=DS d=%.3f s=%d sc=%d(%d,%d,%d,%d)\n",
                g_mtl.cur_draw_fbo, depth, stencil,
                g_mtl.scissor_enabled ? 1 : 0, g_mtl.sc_x, g_mtl.sc_y, g_mtl.sc_w, g_mtl.sc_h);
    }
    const bool want_depth   = g_mtl.depth_write;
    const bool want_stencil = (g_mtl.stencil_mask & 0xFFu) != 0u;
    if (!want_depth && !want_stencil) return;
    const bool partial_stencil = want_stencil && ((g_mtl.stencil_mask & 0xFFu) != 0xFFu);
    if (g_mtl.scissor_enabled || partial_stencil) {
        run_clear_quad(0u, nullptr, want_depth, depth, want_stencil, stencil);
        return;
    }
    end_render_encoder();
    MetalFboObj* fbo = active_draw_fbo();
    if (want_depth) {
        fbo->clear_depth = depth;
        fbo->pend_clear_depth = true;
    }
    if (want_stencil) {
        fbo->clear_stencil = stencil;
        fbo->pend_clear_stencil = true;
    }
}

static void set_cap(uint32_t cap, bool on) {
    switch (cap) {
        case 0x0B44u: g_mtl.cull_enabled = on; break;
        case 0x0B71u: g_mtl.depth_test   = on; break;
        case 0x0B90u: g_mtl.stencil_test = on; break;
        case 0x0C11u: g_mtl.scissor_enabled = on; break;
        case 0x0BE2u:
            for (uint32_t i = 0; i < kMaxColorAttachments; i++) g_mtl.blend_enabled[i] = on;
            break;
        case 0x8037u: g_mtl.poly_offset_fill = on; break;
        case 0x864Fu: g_mtl.depth_clamp = on; break; /* GL_DEPTH_CLAMP */
        case 0x8DB9u: /* GL_FRAMEBUFFER_SRGB */
            if (g_mtl.framebuffer_srgb != on) {
                end_render_encoder();
                g_mtl.framebuffer_srgb = on;
            }
            break;
        default: break;
    }
}
static uint8_t mtl_glIsEnabled(uint32_t cap) {
    switch (cap) {
        case 0x0B44u: return g_mtl.cull_enabled ? 1u : 0u;
        case 0x0B71u: return g_mtl.depth_test ? 1u : 0u;
        case 0x0B90u: return g_mtl.stencil_test ? 1u : 0u;
        case 0x0C11u: return g_mtl.scissor_enabled ? 1u : 0u;
        case 0x0BE2u: return g_mtl.blend_enabled[0] ? 1u : 0u;
        case 0x8037u: return g_mtl.poly_offset_fill ? 1u : 0u;
        case 0x864Fu: return g_mtl.depth_clamp ? 1u : 0u;
        case 0x8DB9u: return g_mtl.framebuffer_srgb ? 1u : 0u;
        default: return 0u;
    }
}
static void mtl_glEnable(uint32_t cap)  { set_cap(cap, true); }
static void mtl_glDisable(uint32_t cap) { set_cap(cap, false); }
static void mtl_glEnablei(uint32_t cap, uint32_t idx) {
    if (cap == 0x0BE2u && idx < kMaxColorAttachments) g_mtl.blend_enabled[idx] = true;
}
static void mtl_glDisablei(uint32_t cap, uint32_t idx) {
    if (cap == 0x0BE2u && idx < kMaxColorAttachments) g_mtl.blend_enabled[idx] = false;
}
static void mtl_glCullFace(uint32_t mode)   { g_mtl.cull_mode = mode; }
static void mtl_glFrontFace(uint32_t mode)  { g_mtl.front_face = mode; }
static void mtl_glDepthFunc(uint32_t fn)    { g_mtl.depth_func = fn; }
static void mtl_glDepthMask(uint8_t flag)   { g_mtl.depth_write = (flag != 0); }
static void mtl_glDepthRange(double n, double f) {
    g_mtl.depth_near = std::max(0.0, std::min(1.0, n));
    g_mtl.depth_far  = std::max(0.0, std::min(1.0, f));
}
static void mtl_glPolygonMode(uint32_t face, uint32_t mode) { (void)face; (void)mode; }
static void mtl_glPolygonOffset(float factor, float units) {
    g_mtl.poly_factor = factor; g_mtl.poly_units = units;
}
static void mtl_glStencilMask(uint32_t m) { g_mtl.stencil_mask = m; }
static void mtl_glStencilFunc(uint32_t fn, int32_t ref, uint32_t mask) {
    g_mtl.st_func_f = g_mtl.st_func_b = fn;
    g_mtl.st_ref_f  = g_mtl.st_ref_b  = ref;
    g_mtl.st_rmask_f = g_mtl.st_rmask_b = mask;
}
static void mtl_glStencilFuncSeparate(uint32_t face, uint32_t fn, int32_t ref, uint32_t mask) {
    if (face != 0x0405u) { g_mtl.st_func_f = fn; g_mtl.st_ref_f = ref; g_mtl.st_rmask_f = mask; }
    if (face != 0x0404u) { g_mtl.st_func_b = fn; g_mtl.st_ref_b = ref; g_mtl.st_rmask_b = mask; }
}
static void mtl_glStencilOp(uint32_t sf, uint32_t df, uint32_t dp) {
    g_mtl.st_sfail_f = g_mtl.st_sfail_b = sf;
    g_mtl.st_dfail_f = g_mtl.st_dfail_b = df;
    g_mtl.st_dpass_f = g_mtl.st_dpass_b = dp;
}
static void mtl_glStencilOpSeparate(uint32_t face, uint32_t sf, uint32_t df, uint32_t dp) {
    if (face != 0x0405u) { g_mtl.st_sfail_f = sf; g_mtl.st_dfail_f = df; g_mtl.st_dpass_f = dp; }
    if (face != 0x0404u) { g_mtl.st_sfail_b = sf; g_mtl.st_dfail_b = df; g_mtl.st_dpass_b = dp; }
}
static void mtl_glBlendFunc(uint32_t s, uint32_t d) {
    for (uint32_t i = 0; i < kMaxColorAttachments; i++) {
        g_mtl.blend_src_rgb[i] = g_mtl.blend_src_a[i] = s;
        g_mtl.blend_dst_rgb[i] = g_mtl.blend_dst_a[i] = d;
    }
}
static void mtl_glBlendFuncSeparate(uint32_t sr, uint32_t dr, uint32_t sa, uint32_t da) {
    for (uint32_t i = 0; i < kMaxColorAttachments; i++) {
        g_mtl.blend_src_rgb[i] = sr; g_mtl.blend_dst_rgb[i] = dr;
        g_mtl.blend_src_a[i]   = sa; g_mtl.blend_dst_a[i]   = da;
    }
}
static void mtl_glBlendFunci(uint32_t buf, uint32_t s, uint32_t d) {
    if (buf >= kMaxColorAttachments) return;
    g_mtl.blend_src_rgb[buf] = g_mtl.blend_src_a[buf] = s;
    g_mtl.blend_dst_rgb[buf] = g_mtl.blend_dst_a[buf] = d;
}
static void mtl_glBlendFuncSeparatei(uint32_t buf, uint32_t sr, uint32_t dr, uint32_t sa, uint32_t da) {
    if (buf >= kMaxColorAttachments) return;
    g_mtl.blend_src_rgb[buf] = sr; g_mtl.blend_dst_rgb[buf] = dr;
    g_mtl.blend_src_a[buf]   = sa; g_mtl.blend_dst_a[buf]   = da;
}
static void mtl_glBlendEquation(uint32_t mode) {
    if (mtl_diag_enabled() && mode != 0x8006u) {
        static std::unordered_set<uint32_t> s_seen_eq;
        if (s_seen_eq.insert(mode).second) {
            fprintf(stderr, "[gfx-metal-diag] glBlendEquation(0x%04x)\n", mode);
        }
    }
    for (uint32_t i = 0; i < kMaxColorAttachments; i++) {
        g_mtl.blend_eq_rgb[i] = g_mtl.blend_eq_a[i] = mode;
    }
}
static void mtl_glBlendEquationSeparate(uint32_t mr, uint32_t ma) {
    if (mtl_diag_enabled() && (mr != 0x8006u || ma != 0x8006u)) {
        static std::unordered_set<uint64_t> s_seen_eqs;
        uint64_t k = (static_cast<uint64_t>(mr) << 32) | ma;
        if (s_seen_eqs.insert(k).second) {
            fprintf(stderr, "[gfx-metal-diag] glBlendEquationSeparate(0x%04x, 0x%04x)\n", mr, ma);
        }
    }
    for (uint32_t i = 0; i < kMaxColorAttachments; i++) {
        g_mtl.blend_eq_rgb[i] = mr; g_mtl.blend_eq_a[i] = ma;
    }
}
static void mtl_glBlendEquationi(uint32_t buf, uint32_t mode) {
    if (buf >= kMaxColorAttachments) return;
    g_mtl.blend_eq_rgb[buf] = g_mtl.blend_eq_a[buf] = mode;
}
static void mtl_glBlendEquationSeparatei(uint32_t buf, uint32_t mr, uint32_t ma) {
    if (buf >= kMaxColorAttachments) return;
    g_mtl.blend_eq_rgb[buf] = mr; g_mtl.blend_eq_a[buf] = ma;
}
static void mtl_glBlendColor(float r, float g, float b, float a) {
    g_mtl.blend_color[0] = r; g_mtl.blend_color[1] = g;
    g_mtl.blend_color[2] = b; g_mtl.blend_color[3] = a;
}
static void mtl_glColorMask(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint8_t m = (r ? 8u : 0u) | (g ? 4u : 0u) | (b ? 2u : 0u) | (a ? 1u : 0u);
    for (uint32_t i = 0; i < kMaxColorAttachments; i++) g_mtl.color_mask[i] = m;
}
static void mtl_glColorMaski(uint32_t idx, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (idx >= kMaxColorAttachments) return;
    g_mtl.color_mask[idx] = (r ? 8u : 0u) | (g ? 4u : 0u) | (b ? 2u : 0u) | (a ? 1u : 0u);
}

static void mtl_glSampleMaski(uint32_t maskNumber, uint32_t mask) {
    if (maskNumber == 0u) g_mtl.sample_mask = mask;
}

static const char* const kMetalExtensions[] = {
    "GL_ARB_blend_func_extended",
    "GL_ARB_color_buffer_float",
    "GL_ARB_depth_buffer_float",
    "GL_ARB_depth_clamp",
    "GL_ARB_draw_buffers",
    "GL_ARB_draw_buffers_blend",
    "GL_ARB_draw_elements_base_vertex",
    "GL_ARB_draw_instanced",
    "GL_ARB_explicit_attrib_location",
    "GL_ARB_framebuffer_object",
    "GL_ARB_framebuffer_sRGB",
    "GL_ARB_half_float_pixel",
    "GL_ARB_half_float_vertex",
    "GL_ARB_instanced_arrays",
    "GL_ARB_map_buffer_range",
    "GL_ARB_occlusion_query",
    "GL_ARB_occlusion_query2",
    "GL_ARB_pixel_buffer_object",
    "GL_ARB_sampler_objects",
    "GL_ARB_seamless_cube_map",
    "GL_ARB_shader_bit_encoding",
    "GL_ARB_shader_texture_lod",
    "GL_ARB_sync",
    "GL_ARB_texture_buffer_object",
    "GL_ARB_texture_compression_rgtc",
    "GL_ARB_texture_cube_map_array",
    "GL_ARB_texture_float",
    "GL_ARB_texture_multisample",
    "GL_ARB_texture_rg",
    "GL_ARB_texture_rgb10_a2ui",
    "GL_ARB_timer_query",
    "GL_ARB_uniform_buffer_object",
    "GL_ARB_vertex_array_object",
    "GL_ARB_vertex_type_2_10_10_10_rev",
    "GL_ATI_separate_stencil",
    "GL_EXT_blend_equation_separate",
    "GL_EXT_blend_func_separate",
    "GL_EXT_framebuffer_blit",
    "GL_EXT_framebuffer_multisample",
    "GL_EXT_framebuffer_object",
    "GL_EXT_framebuffer_sRGB",
    "GL_EXT_packed_depth_stencil",
    "GL_EXT_packed_float",
    "GL_EXT_texture_array",
    "GL_EXT_texture_compression_s3tc",
    "GL_EXT_texture_filter_anisotropic",
    "GL_EXT_texture_integer",
    "GL_EXT_texture_sRGB",
    "GL_EXT_texture_shared_exponent",
    "GL_EXT_texture_snorm"
};
static constexpr uint32_t kMetalExtensionCount =
    static_cast<uint32_t>(sizeof(kMetalExtensions) / sizeof(kMetalExtensions[0]));

static const char* mtl_glGetString(uint32_t name) {
    switch (name) {
        case 0x1F00u: return "Apple";                          /* GL_VENDOR */
        case 0x1F01u: return "Apple Metal";                    /* GL_RENDERER */
        case 0x1F02u: return "4.1 Metal - 88";                 /* GL_VERSION */
        case 0x8B8Cu: return "4.10";                           /* GL_SHADING_LANGUAGE_VERSION */
        case 0x1F03u: {                                        /* GL_EXTENSIONS */
            static std::string s_ext_joined;
            if (s_ext_joined.empty()) {
                for (uint32_t i = 0; i < kMetalExtensionCount; i++) {
                    if (i > 0) s_ext_joined.push_back(' ');
                    s_ext_joined.append(kMetalExtensions[i]);
                }
            }
            return s_ext_joined.c_str();
        }
        default: return "";
    }
}

static const char* mtl_glGetStringi(uint32_t name, uint32_t index) {
    if (name == 0x1F03u && index < kMetalExtensionCount) {
        return kMetalExtensions[index];
    }
    return nullptr;
}

static void mtl_glGetIntegerv(uint32_t pname, int32_t* out) {
    if (!out) return;
    switch (pname) {
        case 0x0BA2u: out[0] = g_mtl.vp_x; out[1] = g_mtl.vp_y; out[2] = g_mtl.vp_w; out[3] = g_mtl.vp_h; break;
        case 0x0B74u: *out = static_cast<int32_t>(g_mtl.depth_func); break;
        case 0x8CA6u: *out = static_cast<int32_t>(g_mtl.cur_draw_fbo); break;
        case 0x8CAAu: *out = static_cast<int32_t>(g_mtl.cur_read_fbo); break;
        case 0x8869u: *out = static_cast<int32_t>(kMaxVertexAttribs); break;
        case 0x8824u: *out = 8; break;
        case 0x8CDFu: *out = 8; break;
        case 0x8872u: *out = 16; break;
        case 0x0D33u: *out = 16384; break;
        case 0x8B4Du: *out = 32; break;
        case 0x8A2Fu: *out = static_cast<int32_t>(kMaxUboBindings); break;
        case 0x8A34u: *out = 256; break;
        case 0x821Bu: *out = 4; break;
        case 0x821Cu: *out = 1; break;
        case 0x821Du: *out = static_cast<int32_t>(kMetalExtensionCount); break;  /* GL_NUM_EXTENSIONS */
        case 0x8D57u: *out = static_cast<int32_t>(clamp_sample_count(4)); break; /* GL_MAX_SAMPLES */
        case 0x8E59u: *out = 1; break;                                           /* GL_MAX_SAMPLE_MASK_WORDS */
        case 0x88FFu: *out = 2048; break;                                        /* GL_MAX_ARRAY_TEXTURE_LAYERS */
        case 0x8C2Bu: *out = 134217728; break;                                   /* GL_MAX_TEXTURE_BUFFER_SIZE */
        default: *out = 0; break;
    }
}

static void mtl_glGetIntegeri_v(uint32_t pname, uint32_t index, int32_t* out) {
    if (!out) return;
    if (pname == 0x8A28u /* GL_UNIFORM_BUFFER_BINDING */ && index < kMaxUboBindings) {
        *out = static_cast<int32_t>(g_mtl.ubo_bindings[index]);
        return;
    }
    *out = 0;
}

static void mtl_glGetBooleanv(uint32_t pname, uint8_t* out) {
    if (!out) return;
    switch (pname) {
        case 0x0B72u: *out = g_mtl.depth_write ? 1u : 0u; break;  /* GL_DEPTH_WRITEMASK */
        case 0x0C23u: {                                           /* GL_COLOR_WRITEMASK */
            uint8_t m = g_mtl.color_mask[0];
            out[0] = (m & 8u) ? 1u : 0u;
            out[1] = (m & 4u) ? 1u : 0u;
            out[2] = (m & 2u) ? 1u : 0u;
            out[3] = (m & 1u) ? 1u : 0u;
            break;
        }
        case 0x0BE2u: *out = g_mtl.blend_enabled[0] ? 1u : 0u; break;
        case 0x0B71u: *out = g_mtl.depth_test ? 1u : 0u; break;
        case 0x0B90u: *out = g_mtl.stencil_test ? 1u : 0u; break;
        case 0x0B44u: *out = g_mtl.cull_enabled ? 1u : 0u; break;
        case 0x0C11u: *out = g_mtl.scissor_enabled ? 1u : 0u; break;
        case 0x8DB9u: *out = g_mtl.framebuffer_srgb ? 1u : 0u; break;
        default: *out = 0u; break;
    }
}

static void mtl_glGetFloatv(uint32_t pname, float* out) {
    if (!out) return;
    switch (pname) {
        case 0x84FFu: *out = 16.0f; break; /* GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT */
        case 0x0B70u: out[0] = static_cast<float>(g_mtl.depth_near); out[1] = static_cast<float>(g_mtl.depth_far); break; /* GL_DEPTH_RANGE */
        case 0x0C22u: /* GL_COLOR_CLEAR_VALUE */
            for (int i = 0; i < 4; i++) out[i] = g_mtl.clear_color_state[i];
            break;
        default:      *out = 0.0f;  break;
    }
}

static void mtl_glGetDoublev(uint32_t pname, double* out) {
    if (!out) return;
    if (pname == 0x0B70u) {
        out[0] = g_mtl.depth_near;
        out[1] = g_mtl.depth_far;
        return;
    }
    if (pname == 0x0B73u) { /* GL_DEPTH_CLEAR_VALUE */
        *out = g_mtl.clear_depth_state;
        return;
    }
    float tmp[4] = {};
    mtl_glGetFloatv(pname, tmp);
    if (pname == 0x0C22u) {
        for (int i = 0; i < 4; i++) out[i] = static_cast<double>(tmp[i]);
    } else {
        *out = static_cast<double>(tmp[0]);
    }
}

static void mtl_glGetPointerv(uint32_t pname, void** params) {
    (void)pname;
    if (params) *params = nullptr;
}

/* ---- Buffers ------------------------------------------------------------- */

static uint32_t* target_buf_slot(uint32_t target) {
    switch (target) {
        case 0x8892u: return &tl_bind().cur_array_buf;
        case 0x8893u: return is_render_thread() ? &current_vao()->element_array_buf : &tl_bind().cur_elem_buf;
        case 0x8A11u: return &tl_bind().cur_ubo_buf;
        case 0x8C2Au: return &tl_bind().cur_tex_buf; /* GL_TEXTURE_BUFFER */
        default:      return &tl_bind().cur_array_buf;
    }
}

static void mtl_glGenBuffers(int32_t n, uint32_t* out) {
    if (!out || n <= 0) return;
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    for (int32_t i = 0; i < n; i++) {
        uint32_t id = g_mtl.next_id.fetch_add(1, std::memory_order_relaxed);
        g_mtl.buffers[id] = new MetalBufferObj();
        out[i] = id;
    }
}

static void mtl_glDeleteBuffers(int32_t n, const uint32_t* ids) {
    if (!ids || n <= 0) return;
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    for (int32_t i = 0; i < n; i++) {
        auto it = g_mtl.buffers.find(ids[i]);
        if (it != g_mtl.buffers.end()) {
            destroy_buffer_obj(it->second);
            g_mtl.buffers.erase(it);
        }
    }
}

static void mtl_glBindBuffer(uint32_t target, uint32_t buf) {
    *target_buf_slot(target) = buf;
    if (target == kGLElementArrayBuffer && is_render_thread()) current_vao()->element_array_buf = buf;
}

static void mtl_glBindBufferBase(uint32_t target, uint32_t index, uint32_t buf) {
    if (target == kGLUniformBuffer && index < kMaxUboBindings) {
        if (is_render_thread()) g_mtl.ubo_bindings[index] = buf;
        tl_bind().cur_ubo_buf = buf;
    }
}

static void mtl_glBufferData(uint32_t target, ptrdiff_t size, const void* data, uint32_t usage) {
    if (!is_render_thread()) g_mtl.off_thread_buf_uploads.fetch_add(1, std::memory_order_relaxed);
    (void)usage;
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    uint32_t bid = *target_buf_slot(target);
    auto it = g_mtl.buffers.find(bid);
    if (it == g_mtl.buffers.end() || size < 0) return;
    MetalBufferObj* b = it->second;
    const size_t sz = static_cast<size_t>(size);
    if (target != kGLUniformBuffer && sz >= 65536u && g_mtl.device) {
        acquire_shared_buf(b, sz, /*preserve_contents=*/false);
        if (b->shared_mtl_buf && data && sz > 0) {
            memcpy(b->shared_mtl_buf.contents, data, sz);
            b->frame_write_cursor = sz;
        }
        b->gen++;
        return;
    }
    retire_shared_buf(b);
    b->data.resize(sz);
    if (data && sz > 0) memcpy(b->data.data(), data, sz);
    b->gen++;
}

static void mtl_glBufferSubData(uint32_t target, ptrdiff_t offset, ptrdiff_t size, const void* data) {
    if (!is_render_thread()) g_mtl.off_thread_buf_uploads.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    uint32_t bid = *target_buf_slot(target);
    auto it = g_mtl.buffers.find(bid);
    if (it == g_mtl.buffers.end() || !data || offset < 0 || size <= 0) return;
    MetalBufferObj* b = it->second;
    const size_t end = static_cast<size_t>(offset + size);
    if (b->shared_mtl_buf) {
        const uint64_t completed = completed_gpu_seq();
        const bool in_flight_prev_frame =
            (b->last_gpu_use_seq > completed && b->last_gpu_use_seq < g_mtl.frame_seq);
        if (b->shared_owner_frame != g_mtl.frame_seq && !in_flight_prev_frame) {
            b->shared_owner_frame = g_mtl.frame_seq;
            b->frame_write_cursor = 0;
            b->drawn_since_write  = false;
        }
        if (end > b->shared_size || in_flight_prev_frame || b->drawn_since_write) {
            acquire_shared_buf(b, std::max(b->shared_size, end), /*preserve_contents=*/true);
        }
        if (b->shared_mtl_buf) {
            memcpy(static_cast<uint8_t*>(b->shared_mtl_buf.contents) + offset, data, static_cast<size_t>(size));
            b->frame_write_cursor = std::max(b->frame_write_cursor, end);
        }
        return;
    }
    if (end > b->data.size()) b->data.resize(end);
    memcpy(b->data.data() + offset, data, static_cast<size_t>(size));
    b->gen++;
}

static void* mtl_glMapBufferRange(uint32_t target, ptrdiff_t offset, ptrdiff_t length, uint32_t access) {
    if (!is_render_thread()) g_mtl.off_thread_buf_uploads.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    uint32_t bid = *target_buf_slot(target);
    auto it = g_mtl.buffers.find(bid);
    if (it == g_mtl.buffers.end() || offset < 0 || length <= 0) return nullptr;
    MetalBufferObj* b = it->second;
    const size_t end = static_cast<size_t>(offset + length);
    if (target != kGLUniformBuffer && g_mtl.device) {
        const bool invalidate_buf   = (access & kGLMapInvalidateBufferBit) != 0u;
        const bool invalidate_range = (access & kGLMapInvalidateRangeBit) != 0u;
        const bool unsync           = (access & kGLMapUnsynchronizedBit) != 0u;
        const uint64_t completed    = completed_gpu_seq();
        const bool in_flight_prev_frame =
            (b->last_gpu_use_seq > completed && b->last_gpu_use_seq < g_mtl.frame_seq);
        if (b->shared_mtl_buf && b->shared_owner_frame != g_mtl.frame_seq && !in_flight_prev_frame) {
            b->shared_owner_frame = g_mtl.frame_seq;
            b->frame_write_cursor = 0;
            b->drawn_since_write  = false;
        }
        const bool same_frame_overlap =
            b->drawn_since_write && (static_cast<size_t>(offset) < b->frame_write_cursor);
        if (!b->shared_mtl_buf || end > b->shared_size || invalidate_buf ||
            in_flight_prev_frame || same_frame_overlap ||
            (!unsync && !invalidate_range && b->drawn_since_write)) {
            const size_t new_sz = std::max(std::max(b->shared_size, b->data.size()), end);
            acquire_shared_buf(b, new_sz, /*preserve_contents=*/!invalidate_buf);
        }
        if (!b->shared_mtl_buf) return nullptr;
        b->frame_write_cursor = std::max(b->frame_write_cursor, end);
        return static_cast<uint8_t*>(b->shared_mtl_buf.contents) + offset;
    }
    if (end > b->data.size()) b->data.resize(end);
    b->gen++;
    return b->data.data() + offset;
}

static uint8_t mtl_glUnmapBuffer(uint32_t target) {
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    uint32_t bid = *target_buf_slot(target);
    auto it = g_mtl.buffers.find(bid);
    if (it != g_mtl.buffers.end() && !it->second->shared_mtl_buf) it->second->gen++;
    return 1u;
}

static void mtl_glFlushMappedBufferRange(uint32_t target, ptrdiff_t offset, ptrdiff_t length) {
    (void)offset; (void)length;
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    uint32_t bid = *target_buf_slot(target);
    auto it = g_mtl.buffers.find(bid);
    if (it != g_mtl.buffers.end() && !it->second->shared_mtl_buf) it->second->gen++;
}

static void* mtl_glMapBuffer(uint32_t target, uint32_t access) {
    ptrdiff_t full_sz = 0;
    {
        std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
        uint32_t bid = *target_buf_slot(target);
        auto it = g_mtl.buffers.find(bid);
        if (it == g_mtl.buffers.end() || !it->second) return nullptr;
        MetalBufferObj* b = it->second;
        full_sz = static_cast<ptrdiff_t>(b->shared_mtl_buf ? b->shared_size : b->data.size());
    }
    if (full_sz <= 0) return nullptr;
    uint32_t bits = 0u;
    if (access == 0x88B8u /* GL_READ_ONLY */)       bits = 0x0001u;
    else if (access == 0x88B9u /* GL_WRITE_ONLY */) bits = 0x0002u;
    else                                            bits = 0x0003u; /* GL_READ_WRITE */
    return mtl_glMapBufferRange(target, 0, full_sz, bits);
}

static void mtl_glGetBufferSubData(uint32_t target, ptrdiff_t offset, ptrdiff_t size, void* data) {
    if (!data || offset < 0 || size <= 0) return;
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    uint32_t bid = *target_buf_slot(target);
    auto it = g_mtl.buffers.find(bid);
    if (it == g_mtl.buffers.end() || !it->second) return;
    MetalBufferObj* b = it->second;
    const size_t off = static_cast<size_t>(offset);
    const size_t len = static_cast<size_t>(size);
    if (b->shared_mtl_buf) {
        if (off + len <= b->shared_size) {
            memcpy(data, static_cast<const uint8_t*>(b->shared_mtl_buf.contents) + off, len);
        }
        return;
    }
    if (off + len <= b->data.size()) {
        memcpy(data, b->data.data() + off, len);
    }
}

/* ---- VAOs ---------------------------------------------------------------- */

static void mtl_glGenVertexArrays(int32_t n, uint32_t* out) {
    if (!out || n <= 0) return;
    for (int32_t i = 0; i < n; i++) {
        uint32_t id = g_mtl.next_id++;
        g_mtl.vaos[id] = new MetalVaoObj();
        out[i] = id;
    }
}

static void mtl_glDeleteVertexArrays(int32_t n, const uint32_t* ids) {
    if (!ids || n <= 0) return;
    for (int32_t i = 0; i < n; i++) {
        auto it = g_mtl.vaos.find(ids[i]);
        if (it != g_mtl.vaos.end()) {
            delete it->second;
            g_mtl.vaos.erase(it);
        }
    }
}

static void mtl_glBindVertexArray(uint32_t vao) {
    if (vao != 0 && g_mtl.vaos.find(vao) == g_mtl.vaos.end()) {
        g_mtl.vaos[vao] = new MetalVaoObj();
    }
    g_mtl.cur_vao = vao;
}

static void mtl_glEnableVertexAttribArray(uint32_t idx) {
    if (idx < kMaxVertexAttribs) current_vao()->attribs[idx].enabled = true;
}
static void mtl_glDisableVertexAttribArray(uint32_t idx) {
    if (idx < kMaxVertexAttribs) current_vao()->attribs[idx].enabled = false;
}
static void mtl_glVertexAttribPointer(uint32_t idx, int32_t size, uint32_t type,
                                      uint8_t norm, int32_t stride, const void* ptr) {
    if (idx >= kMaxVertexAttribs) return;
    MetalVertexAttrib& a = current_vao()->attribs[idx];
    a.buffer_id  = tl_bind().cur_array_buf;
    a.size       = size;
    a.type       = type;
    a.normalized = (norm != 0);
    a.is_int     = false;
    a.stride     = stride;
    a.offset     = reinterpret_cast<uintptr_t>(ptr);
}
static void mtl_glVertexAttribIPointer(uint32_t idx, int32_t size, uint32_t type,
                                       int32_t stride, const void* ptr) {
    if (idx >= kMaxVertexAttribs) return;
    MetalVertexAttrib& a = current_vao()->attribs[idx];
    a.buffer_id  = tl_bind().cur_array_buf;
    a.size       = size;
    a.type       = type;
    a.normalized = false;
    a.is_int     = true;
    a.stride     = stride;
    a.offset     = reinterpret_cast<uintptr_t>(ptr);
}
static void mtl_glVertexAttribDivisor(uint32_t idx, uint32_t div) {
    if (idx < kMaxVertexAttribs) current_vao()->attribs[idx].divisor = div;
}

static void mtl_glGetVertexAttribiv(uint32_t idx, uint32_t pname, int32_t* params) {
    if (!params || idx >= kMaxVertexAttribs) return;
    const MetalVertexAttrib& a = current_vao()->attribs[idx];
    switch (pname) {
        case 0x8622u: *params = a.enabled ? 1 : 0; break;            /* GL_VERTEX_ATTRIB_ARRAY_ENABLED */
        case 0x8623u: *params = a.size; break;                       /* GL_VERTEX_ATTRIB_ARRAY_SIZE */
        case 0x8624u: *params = a.stride; break;                     /* GL_VERTEX_ATTRIB_ARRAY_STRIDE */
        case 0x8625u: *params = static_cast<int32_t>(a.type); break; /* GL_VERTEX_ATTRIB_ARRAY_TYPE */
        case 0x886Au: *params = a.normalized ? 1 : 0; break;         /* GL_VERTEX_ATTRIB_ARRAY_NORMALIZED */
        case 0x88FDu: *params = a.is_int ? 1 : 0; break;             /* GL_VERTEX_ATTRIB_ARRAY_INTEGER */
        case 0x88FEu: *params = static_cast<int32_t>(a.divisor); break; /* GL_VERTEX_ATTRIB_ARRAY_DIVISOR */
        case 0x889Fu: *params = static_cast<int32_t>(a.buffer_id); break; /* GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING */
        default:      *params = 0; break;
    }
}

static void mtl_glGetVertexAttribPointerv(uint32_t idx, uint32_t pname, void** pointer) {
    if (!pointer || idx >= kMaxVertexAttribs) return;
    if (pname == 0x8645u /* GL_VERTEX_ATTRIB_ARRAY_POINTER */) {
        *pointer = reinterpret_cast<void*>(current_vao()->attribs[idx].offset);
    } else {
        *pointer = nullptr;
    }
}

/* ---- Textures ------------------------------------------------------------ */

static MetalTextureObj* bound_tex_for_target(uint32_t target) {
    uint32_t unit = (tl_bind().active_tex_unit < kMaxTextureUnits) ? tl_bind().active_tex_unit : 0u;
    uint32_t tid = 0;
    if (target == 0x806Fu) tid = tl_bind().bound_tex_3d[unit];
    else if (target == 0x8513u || (target >= 0x8515u && target <= 0x851Au)) tid = tl_bind().bound_tex_cube[unit];
    else if (target == 0x8C1Au) tid = tl_bind().bound_tex_2d_array[unit];
    else if (target == 0x9100u) tid = tl_bind().bound_tex_2d_ms[unit];
    else if (target == 0x8C2Au) tid = tl_bind().bound_tex_buf[unit];
    else tid = tl_bind().bound_tex_2d[unit];
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    auto it = g_mtl.textures.find(tid);
    return (it != g_mtl.textures.end()) ? it->second : nullptr;
}

static void mtl_glGenTextures(int32_t n, uint32_t* out) {
    if (!out || n <= 0) return;
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    for (int32_t i = 0; i < n; i++) {
        uint32_t id = g_mtl.next_id.fetch_add(1, std::memory_order_relaxed);
        g_mtl.textures[id] = new MetalTextureObj();
        out[i] = id;
    }
}

static void mtl_glDeleteTextures(int32_t n, const uint32_t* ids) {
    if (!ids || n <= 0) return;
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    for (int32_t i = 0; i < n; i++) {
        auto it = g_mtl.textures.find(ids[i]);
        if (it != g_mtl.textures.end()) {
            delete it->second;
            g_mtl.textures.erase(it);
        }
    }
}

static void mtl_glActiveTexture(uint32_t tex) {
    if (tex >= 0x84C0u && tex < 0x84C0u + kMaxTextureUnits) {
        tl_bind().active_tex_unit = tex - 0x84C0u;
    }
}

static void mtl_glBindTexture(uint32_t target, uint32_t tex) {
    uint32_t unit = (tl_bind().active_tex_unit < kMaxTextureUnits) ? tl_bind().active_tex_unit : 0u;
    if (target == 0x806Fu) tl_bind().bound_tex_3d[unit] = tex;
    else if (target == 0x8513u) tl_bind().bound_tex_cube[unit] = tex;
    else if (target == 0x8C1Au) tl_bind().bound_tex_2d_array[unit] = tex;
    else if (target == 0x9100u) tl_bind().bound_tex_2d_ms[unit] = tex;
    else if (target == 0x8C2Au) tl_bind().bound_tex_buf[unit] = tex;
    else tl_bind().bound_tex_2d[unit] = tex;
}

static void mtl_glPixelStorei(uint32_t pname, int32_t param) {
    if (pname == 0x0CF5u /* GL_UNPACK_ALIGNMENT */ && param > 0) tl_bind().unpack_alignment = param;
    else if (pname == 0x0D05u /* GL_PACK_ALIGNMENT */ && param > 0) tl_bind().pack_alignment = param;
}

static void mtl_glTexParameteri(uint32_t target, uint32_t pname, int32_t param) {
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t) return;
    switch (pname) {
        case 0x2801u: t->min_filter = param; break;
        case 0x2800u: t->mag_filter = param; break;
        case 0x2802u: t->wrap_s = param; break;
        case 0x2803u: t->wrap_t = param; break;
        case 0x8072u: t->wrap_r = param; break;
        case 0x84FEu: t->max_aniso = static_cast<float>(param); break;
        case 0x813Au: t->min_lod = static_cast<float>(param); break;
        case 0x813Bu: t->max_lod = static_cast<float>(param); break;
        case 0x813Cu: t->base_level = param; break;
        case 0x813Du: t->max_level = param; break;
        case 0x884Cu: t->compare_mode = static_cast<uint32_t>(param); break;
        case 0x884Du: t->compare_func = static_cast<uint32_t>(param); break;
        default: break;
    }
}

static void mtl_glTexParameterf(uint32_t target, uint32_t pname, float param) {
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t) return;
    if (pname == 0x84FEu) t->max_aniso = param;
    else if (pname == 0x813Au) t->min_lod = param;
    else if (pname == 0x813Bu) t->max_lod = param;
    else mtl_glTexParameteri(target, pname, static_cast<int32_t>(param));
}
static void mtl_glTexParameterfv(uint32_t target, uint32_t pname, const float* params) {
    if (!params) return;
    if (pname == 0x1004u /* GL_TEXTURE_BORDER_COLOR */) {
        MetalTextureObj* t = bound_tex_for_target(target);
        if (t) t->border_color = classify_border_color(params[0], params[1], params[2], params[3]);
        return;
    }
    mtl_glTexParameterf(target, pname, params[0]);
}
static void mtl_glTexParameteriv(uint32_t target, uint32_t pname, const int32_t* params) {
    if (!params) return;
    if (pname == 0x1004u /* GL_TEXTURE_BORDER_COLOR */) {
        MetalTextureObj* t = bound_tex_for_target(target);
        if (t) t->border_color = classify_border_color(params[0] ? 1.0f : 0.0f, params[1] ? 1.0f : 0.0f,
                                                       params[2] ? 1.0f : 0.0f, params[3] ? 1.0f : 0.0f);
        return;
    }
    mtl_glTexParameteri(target, pname, params[0]);
}

static void mtl_glGenSamplers(int32_t n, uint32_t* out) {
    if (!out || n <= 0) return;
    for (int32_t i = 0; i < n; i++) {
        uint32_t id = g_mtl.next_id++;
        g_mtl.samplers[id] = new MetalSamplerObj();
        out[i] = id;
    }
}
static void mtl_glDeleteSamplers(int32_t n, const uint32_t* ids) {
    if (!ids || n <= 0) return;
    for (int32_t i = 0; i < n; i++) {
        for (uint32_t u = 0; u < kMaxTextureUnits; u++) {
            if (g_mtl.bound_samplers[u] == ids[i]) g_mtl.bound_samplers[u] = 0u;
        }
        auto it = g_mtl.samplers.find(ids[i]);
        if (it != g_mtl.samplers.end()) { delete it->second; g_mtl.samplers.erase(it); }
    }
}
static void mtl_glBindSampler(uint32_t unit, uint32_t sampler) {
    if (unit < kMaxTextureUnits) g_mtl.bound_samplers[unit] = sampler;
}
static void mtl_glSamplerParameteri(uint32_t sampler, uint32_t pname, int32_t param) {
    auto it = g_mtl.samplers.find(sampler);
    if (it == g_mtl.samplers.end()) return;
    MetalSamplerObj* s = it->second;
    switch (pname) {
        case 0x2801u: s->min_filter = param; break;
        case 0x2800u: s->mag_filter = param; break;
        case 0x2802u: s->wrap_s = param; break;
        case 0x2803u: s->wrap_t = param; break;
        case 0x8072u: s->wrap_r = param; break;
        case 0x84FEu: s->max_aniso = static_cast<float>(param); break;
        case 0x813Au: s->min_lod = static_cast<float>(param); break;
        case 0x813Bu: s->max_lod = static_cast<float>(param); break;
        case 0x884Cu: s->compare_mode = static_cast<uint32_t>(param); break;
        case 0x884Du: s->compare_func = static_cast<uint32_t>(param); break;
        default: break;
    }
}
static void mtl_glSamplerParameterf(uint32_t sampler, uint32_t pname, float param) {
    auto it = g_mtl.samplers.find(sampler);
    if (it == g_mtl.samplers.end()) return;
    MetalSamplerObj* s = it->second;
    if (pname == 0x84FEu) s->max_aniso = param;
    else if (pname == 0x813Au) s->min_lod = param;
    else if (pname == 0x813Bu) s->max_lod = param;
    else mtl_glSamplerParameteri(sampler, pname, static_cast<int32_t>(param));
}
static void mtl_glSamplerParameterfv(uint32_t sampler, uint32_t pname, const float* params) {
    if (!params) return;
    if (pname == 0x1004u /* GL_TEXTURE_BORDER_COLOR */) {
        auto it = g_mtl.samplers.find(sampler);
        if (it != g_mtl.samplers.end()) {
            it->second->border_color = classify_border_color(params[0], params[1], params[2], params[3]);
        }
        return;
    }
    mtl_glSamplerParameterf(sampler, pname, params[0]);
}
static void mtl_glSamplerParameteriv(uint32_t sampler, uint32_t pname, const int32_t* params) {
    if (!params) return;
    if (pname == 0x1004u /* GL_TEXTURE_BORDER_COLOR */) {
        auto it = g_mtl.samplers.find(sampler);
        if (it != g_mtl.samplers.end()) {
            it->second->border_color = classify_border_color(params[0] ? 1.0f : 0.0f, params[1] ? 1.0f : 0.0f,
                                                             params[2] ? 1.0f : 0.0f, params[3] ? 1.0f : 0.0f);
        }
        return;
    }
    mtl_glSamplerParameteri(sampler, pname, params[0]);
}

static void mtl_glGetTexParameteriv(uint32_t target, uint32_t pname, int32_t* out) {
    if (!out) return;
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t) { *out = 0; return; }
    switch (pname) {
        case 0x2801u: *out = t->min_filter; break;
        case 0x2800u: *out = t->mag_filter; break;
        case 0x2802u: *out = t->wrap_s; break;
        case 0x2803u: *out = t->wrap_t; break;
        case 0x8072u: *out = t->wrap_r; break;
        default: *out = 0; break;
    }
}

static void mtl_glGetTexParameterfv(uint32_t target, uint32_t pname, float* out) {
    if (!out) return;
    MetalTextureObj* t = bound_tex_for_target(target);
    if (t && pname == 0x84FEu) *out = t->max_aniso;
    else *out = 0.0f;
}

static void mtl_glGetTexLevelParameteriv(uint32_t target, int32_t level, uint32_t pname, int32_t* out) {
    if (!out) return;
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t || level < 0) { *out = 0; return; }
    uint32_t lv = static_cast<uint32_t>(level);
    switch (pname) {
        case 0x1000u: *out = static_cast<int32_t>(std::max(1u, t->width >> lv)); break;  /* GL_TEXTURE_WIDTH */
        case 0x1001u: *out = static_cast<int32_t>(std::max(1u, t->height >> lv)); break; /* GL_TEXTURE_HEIGHT */
        case 0x8071u: *out = static_cast<int32_t>(std::max(1u, t->depth >> lv)); break;  /* GL_TEXTURE_DEPTH */
        case 0x9106u: *out = static_cast<int32_t>(t->sample_count); break;               /* GL_TEXTURE_SAMPLES */
        default: *out = 0; break;
    }
}

static uint32_t calc_mip_count(uint32_t w, uint32_t h, uint32_t d = 1) {
    uint32_t m = std::max({w, h, d, 1u});
    uint32_t levels = 1;
    while (m > 1u) { m >>= 1; levels++; }
    return levels;
}

/* Zero-initialize newly allocated render targets so recycled Metal VRAM
 * never leaks stale pixels from previous frames or processes into RTs
 * that UE3 reads or partially renders without a full-screen clear. */
static inline void mark_mip_uploaded(MetalTextureObj* t, int32_t level) {
    if (!t || level < 0 || level >= 31) return;
    const uint32_t lv = static_cast<uint32_t>(level);
    t->uploaded_mip_mask |= (1u << lv);
    if (lv > t->max_uploaded_mip) t->max_uploaded_mip = lv;
}

static void zero_clear_new_texture(id<MTLTexture> tex, MTLPixelFormat fmt, bool is_cube,
                                   MetalTextureObj* owner_tex = nullptr) {
    if (!tex || is_compressed_format(fmt)) return;
    if ((tex.usage & MTLTextureUsageRenderTarget) == 0) return;
    if (tex.textureType == MTLTextureType3D || tex.textureType == MTLTextureTypeTextureBuffer) return;
    flush_pending_clears();
    end_render_encoder();
    ensure_frame_started();
    if (!g_mtl.cur_cmd) return;
    const bool is_depth = is_depth_format(fmt);
    const NSUInteger slices = is_cube ? 6u
        : ((tex.textureType == MTLTextureType2DArray) ? tex.arrayLength : 1u);
    for (NSUInteger s = 0; s < slices; s++) {
        MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        if (is_depth) {
            rpd.depthAttachment.texture     = tex;
            rpd.depthAttachment.slice       = s;
            rpd.depthAttachment.loadAction  = MTLLoadActionClear;
            rpd.depthAttachment.storeAction = MTLStoreActionStore;
            rpd.depthAttachment.clearDepth  = 1.0;
            if (fmt == MTLPixelFormatDepth32Float_Stencil8) {
                rpd.stencilAttachment.texture      = tex;
                rpd.stencilAttachment.slice        = s;
                rpd.stencilAttachment.loadAction   = MTLLoadActionClear;
                rpd.stencilAttachment.storeAction  = MTLStoreActionStore;
                rpd.stencilAttachment.clearStencil = 0;
            }
        } else {
            rpd.colorAttachments[0].texture     = tex;
            rpd.colorAttachments[0].slice       = s;
            rpd.colorAttachments[0].loadAction  = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor  = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
        }
        id<MTLRenderCommandEncoder> enc = [g_mtl.cur_cmd renderCommandEncoderWithDescriptor:rpd];
        if (enc) [enc endEncoding];
    }
    if (owner_tex) {
        owner_tex->last_gpu_use_seq = g_mtl.frame_seq;
        mark_mip_uploaded(owner_tex, 0);
    }
    g_mtl.rt_zero_inits++;
}

/* Race-free texture upload: always stage into a transient shared MTLBuffer and
 * copy on the GPU timeline via MTLBlitCommandEncoder (async, zero CPU stall).
 * Direct CPU replaceRegion is opt-in via BS_MTL_DIRECT_TEX=1 for A/B testing. */
static void upload_bytes_to_texture(MetalTextureObj* t, MTLRegion region,
                                    NSUInteger level, NSUInteger slice,
                                    const void* bytes, size_t bpr, size_t bpi) {
    if (!t || !t->tex || !bytes) return;
    const bool allow_direct = g_mtl.direct_tex_upload && !g_mtl.sync_all &&
                              (t->last_gpu_use_seq == 0u || t->last_gpu_use_seq <= completed_gpu_seq());
    if (allow_direct) {
        [t->tex replaceRegion:region
                  mipmapLevel:level
                        slice:slice
                    withBytes:bytes
                  bytesPerRow:bpr
                bytesPerImage:bpi];
        return;
    }
    const size_t depth_slices = (region.size.depth > 0u) ? static_cast<size_t>(region.size.depth) : 1u;
    const size_t total_bytes = (bpi > 0u) ? (bpi * depth_slices) : (bpr * static_cast<size_t>(region.size.height));
    if (total_bytes == 0u) return;
    if (!is_render_thread()) {
        if (!g_mtl.queue || !g_mtl.device) return;
        id<MTLBuffer> stage = [g_mtl.device newBufferWithBytes:bytes
                                                        length:total_bytes
                                                       options:MTLResourceStorageModeShared];
        if (!stage) {
            [t->tex replaceRegion:region
                      mipmapLevel:level
                            slice:slice
                        withBytes:bytes
                      bytesPerRow:bpr
                    bytesPerImage:bpi];
            return;
        }
        id<MTLCommandBuffer> cb = [g_mtl.queue commandBuffer];
        id<MTLBlitCommandEncoder> bc = cb ? [cb blitCommandEncoder] : nil;
        if (bc) {
            [bc copyFromBuffer:stage
                  sourceOffset:0
             sourceBytesPerRow:bpr
           sourceBytesPerImage:bpi
                    sourceSize:region.size
                     toTexture:t->tex
              destinationSlice:slice
              destinationLevel:level
             destinationOrigin:region.origin];
            [bc endEncoding];
            [cb commit];
            if (g_mtl.sync_all) [cb waitUntilCompleted];
            g_mtl.staged_tex_uploads.fetch_add(1, std::memory_order_relaxed);
            g_mtl.off_thread_tex_uploads.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    flush_pending_clears();
    end_render_encoder();
    ensure_frame_started();
    if (!g_mtl.cur_cmd) return;
    id<MTLBuffer> stage = [g_mtl.device newBufferWithBytes:bytes
                                                    length:total_bytes
                                                   options:MTLResourceStorageModeShared];
    if (!stage) {
        [t->tex replaceRegion:region
                  mipmapLevel:level
                        slice:slice
                    withBytes:bytes
                  bytesPerRow:bpr
                bytesPerImage:bpi];
        return;
    }
    {
        std::lock_guard<std::mutex> tlk(g_mtl.transient_mtx);
        g_mtl.transient_bufs[g_mtl.frame_idx].push_back(stage);
    }
    id<MTLBlitCommandEncoder> bc = [g_mtl.cur_cmd blitCommandEncoder];
    if (bc) {
        [bc copyFromBuffer:stage
              sourceOffset:0
         sourceBytesPerRow:bpr
       sourceBytesPerImage:bpi
                sourceSize:region.size
                 toTexture:t->tex
          destinationSlice:slice
          destinationLevel:level
         destinationOrigin:region.origin];
        [bc endEncoding];
        t->last_gpu_use_seq = g_mtl.frame_seq;
        g_mtl.staged_tex_uploads.fetch_add(1, std::memory_order_relaxed);
        if (g_mtl.sync_all && g_mtl.cur_cmd) {
            [g_mtl.cur_cmd commit];
            [g_mtl.cur_cmd waitUntilCompleted];
            g_mtl.cur_cmd = [g_mtl.queue commandBuffer];
        }
    }
}

static bool ensure_mtl_texture_2d(MetalTextureObj* t, uint32_t target, int32_t level,
                                  MTLPixelFormat fmt, int32_t w, int32_t h) {
    if (!t || w <= 0 || h <= 0) return false;
    const bool is_cube = (target >= 0x8515u && target <= 0x851Au);
    const MTLTextureType want_type = is_cube ? MTLTextureTypeCube : MTLTextureType2D;
    if (level == 0 && (!t->tex || t->width != static_cast<uint32_t>(w) ||
                       t->height != static_cast<uint32_t>(h) ||
                       t->format != fmt || t->tex_type != want_type)) {
        uint32_t mips = is_depth_format(fmt) ? 1u : calc_mip_count(static_cast<uint32_t>(w), static_cast<uint32_t>(h));
        MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
        td.textureType      = want_type;
        td.pixelFormat      = fmt;
        td.width            = static_cast<NSUInteger>(w);
        td.height           = static_cast<NSUInteger>(h);
        td.mipmapLevelCount = mips;
        td.storageMode      = is_depth_format(fmt) ? MTLStorageModePrivate : MTLStorageModeShared;
        MTLTextureUsage u   = is_compressed_format(fmt)
                                  ? MTLTextureUsageShaderRead
                                  : (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
        if (srgb_to_linear_fmt(fmt) != MTLPixelFormatInvalid) u |= MTLTextureUsagePixelFormatView;
        td.usage            = u;
        t->tex              = [g_mtl.device newTextureWithDescriptor:td];
        t->linear_view      = nil;
        t->tex_type         = want_type;
        t->format           = fmt;
        t->width            = static_cast<uint32_t>(w);
        t->height           = static_cast<uint32_t>(h);
        t->depth             = 1;
        t->mip_levels        = mips;
        t->max_uploaded_mip  = 0;
        t->uploaded_mip_mask = 0;
        t->last_gpu_use_seq  = 0;
        return (t->tex != nil);
    }
    return false;
}

static size_t aligned_row_bytes(int32_t w, size_t bpp) {
    size_t raw = static_cast<size_t>(w) * bpp;
    size_t align = static_cast<size_t>(tl_bind().unpack_alignment > 0 ? tl_bind().unpack_alignment : 4);
    return (raw + align - 1u) & ~(align - 1u);
}

static void upload_tex_2d_region(MetalTextureObj* t, uint32_t target, int32_t level,
                                 int32_t x, int32_t y, int32_t w, int32_t h,
                                 uint32_t gl_fmt, uint32_t gl_type, const void* data) {
    if (!t || !t->tex || !data || w <= 0 || h <= 0 || is_depth_format(t->format)) return;
    if (level < 0 || static_cast<uint32_t>(level) >= t->mip_levels) return;
    mark_mip_uploaded(t, level);
    NSUInteger slice = (target >= 0x8515u && target <= 0x851Au) ? (target - 0x8515u) : 0u;
    size_t bpp = bytes_per_pixel_or_block(t->format);
    size_t bpr = aligned_row_bytes(w, bpp);

    /* Case 1: GL_FLOAT (0x1406) source uploaded into FP16 destination (R16F/RG16F/RGBA16F). */
    if (gl_type == 0x1406u &&
        (t->format == MTLPixelFormatR16Float || t->format == MTLPixelFormatRG16Float ||
         t->format == MTLPixelFormatRGBA16Float)) {
        const size_t src_ch = (gl_fmt == 0x1903u) ? 1u : (gl_fmt == 0x8227u) ? 2u :
                              (gl_fmt == 0x1907u || gl_fmt == 0x80E0u) ? 3u : 4u;
        const size_t dst_ch = (t->format == MTLPixelFormatR16Float) ? 1u :
                              (t->format == MTLPixelFormatRG16Float) ? 2u : 4u;
        const bool swap_rb  = (gl_fmt == 0x80E0u || gl_fmt == 0x80E1u);
        const size_t src_bpr = aligned_row_bytes(w, src_ch * 4u);
        const size_t dst_bpr = static_cast<size_t>(w) * dst_ch * 2u;
        std::vector<uint16_t> tmp(static_cast<size_t>(w) * static_cast<size_t>(h) * dst_ch);
        const uint8_t* src_bytes = static_cast<const uint8_t*>(data);
        const uint16_t one_h = f32_to_f16(1.0f);
        for (int32_t row = 0; row < h; row++) {
            const float* srow = reinterpret_cast<const float*>(src_bytes + static_cast<size_t>(row) * src_bpr);
            uint16_t* drow = tmp.data() + static_cast<size_t>(row) * static_cast<size_t>(w) * dst_ch;
            for (int32_t col = 0; col < w; col++) {
                const float* sp = srow + static_cast<size_t>(col) * src_ch;
                uint16_t* dp = drow + static_cast<size_t>(col) * dst_ch;
                for (size_t c = 0; c < dst_ch; c++) {
                    size_t sc = c;
                    if (swap_rb && c == 0 && src_ch >= 3) sc = 2;
                    else if (swap_rb && c == 2 && src_ch >= 3) sc = 0;
                    dp[c] = (sc < src_ch) ? f32_to_f16(sp[sc]) : ((c == 3) ? one_h : 0u);
                }
            }
        }
        upload_bytes_to_texture(t,
                                MTLRegionMake2D(static_cast<NSUInteger>(x), static_cast<NSUInteger>(y),
                                                static_cast<NSUInteger>(w), static_cast<NSUInteger>(h)),
                                static_cast<NSUInteger>(level), slice,
                                tmp.data(), dst_bpr, dst_bpr * static_cast<size_t>(h));
        return;
    }

    /* Case 2: 3-channel GL_RGB (0x1907) or GL_BGR (0x80E0) uploaded into 4-channel RGBA*. */
    if ((gl_fmt == 0x1907u || gl_fmt == 0x80E0u) &&
        (t->format == MTLPixelFormatRGBA8Unorm || t->format == MTLPixelFormatRGBA8Unorm_sRGB ||
         t->format == MTLPixelFormatRGBA16Float || t->format == MTLPixelFormatRGBA32Float ||
         t->format == MTLPixelFormatRGBA16Unorm)) {
        const bool swap_rb = (gl_fmt == 0x80E0u);
        const size_t dst_bpr = static_cast<size_t>(w) * bpp;
        std::vector<uint8_t> tmp(dst_bpr * static_cast<size_t>(h));
        const uint8_t* src_bytes = static_cast<const uint8_t*>(data);
        if (t->format == MTLPixelFormatRGBA8Unorm || t->format == MTLPixelFormatRGBA8Unorm_sRGB) {
            const size_t src_bpr = aligned_row_bytes(w, 3u);
            for (int32_t row = 0; row < h; row++) {
                const uint8_t* srow = src_bytes + static_cast<size_t>(row) * src_bpr;
                uint8_t* drow = tmp.data() + static_cast<size_t>(row) * dst_bpr;
                for (int32_t col = 0; col < w; col++) {
                    drow[col * 4 + 0] = srow[col * 3 + (swap_rb ? 2 : 0)];
                    drow[col * 4 + 1] = srow[col * 3 + 1];
                    drow[col * 4 + 2] = srow[col * 3 + (swap_rb ? 0 : 2)];
                    drow[col * 4 + 3] = 255u;
                }
            }
        } else if (t->format == MTLPixelFormatRGBA32Float) {
            const size_t src_bpr = aligned_row_bytes(w, 12u);
            for (int32_t row = 0; row < h; row++) {
                const float* srow = reinterpret_cast<const float*>(src_bytes + static_cast<size_t>(row) * src_bpr);
                float* drow = reinterpret_cast<float*>(tmp.data() + static_cast<size_t>(row) * dst_bpr);
                for (int32_t col = 0; col < w; col++) {
                    drow[col * 4 + 0] = srow[col * 3 + (swap_rb ? 2 : 0)];
                    drow[col * 4 + 1] = srow[col * 3 + 1];
                    drow[col * 4 + 2] = srow[col * 3 + (swap_rb ? 0 : 2)];
                    drow[col * 4 + 3] = 1.0f;
                }
            }
        } else {
            const size_t src_bpr = aligned_row_bytes(w, 6u);
            const uint16_t a_val = (t->format == MTLPixelFormatRGBA16Float) ? f32_to_f16(1.0f) : 0xFFFFu;
            for (int32_t row = 0; row < h; row++) {
                const uint16_t* srow = reinterpret_cast<const uint16_t*>(src_bytes + static_cast<size_t>(row) * src_bpr);
                uint16_t* drow = reinterpret_cast<uint16_t*>(tmp.data() + static_cast<size_t>(row) * dst_bpr);
                for (int32_t col = 0; col < w; col++) {
                    drow[col * 4 + 0] = srow[col * 3 + (swap_rb ? 2 : 0)];
                    drow[col * 4 + 1] = srow[col * 3 + 1];
                    drow[col * 4 + 2] = srow[col * 3 + (swap_rb ? 0 : 2)];
                    drow[col * 4 + 3] = a_val;
                }
            }
        }
        upload_bytes_to_texture(t,
                                MTLRegionMake2D(static_cast<NSUInteger>(x), static_cast<NSUInteger>(y),
                                                static_cast<NSUInteger>(w), static_cast<NSUInteger>(h)),
                                static_cast<NSUInteger>(level), slice,
                                tmp.data(), dst_bpr, dst_bpr * static_cast<size_t>(h));
        return;
    }

    /* Case 3: Swizzle GL_BGRA (0x80E1) -> RGBA when uploading into RGBA8Unorm / RGBA8Unorm_sRGB. */
    if (gl_fmt == 0x80E1u && bpp == 4 &&
        (t->format == MTLPixelFormatRGBA8Unorm || t->format == MTLPixelFormatRGBA8Unorm_sRGB)) {
        std::vector<uint8_t> tmp(bpr * static_cast<size_t>(h));
        const uint8_t* src = static_cast<const uint8_t*>(data);
        for (int32_t row = 0; row < h; row++) {
            const uint8_t* srow = src + static_cast<size_t>(row) * bpr;
            uint8_t* drow = tmp.data() + static_cast<size_t>(row) * bpr;
            for (int32_t col = 0; col < w; col++) {
                drow[col * 4 + 0] = srow[col * 4 + 2];
                drow[col * 4 + 1] = srow[col * 4 + 1];
                drow[col * 4 + 2] = srow[col * 4 + 0];
                drow[col * 4 + 3] = srow[col * 4 + 3];
            }
        }
        upload_bytes_to_texture(t,
                                MTLRegionMake2D(static_cast<NSUInteger>(x), static_cast<NSUInteger>(y),
                                                static_cast<NSUInteger>(w), static_cast<NSUInteger>(h)),
                                static_cast<NSUInteger>(level), slice,
                                tmp.data(), bpr, bpr * static_cast<size_t>(h));
        return;
    }

    upload_bytes_to_texture(t,
                            MTLRegionMake2D(static_cast<NSUInteger>(x), static_cast<NSUInteger>(y),
                                            static_cast<NSUInteger>(w), static_cast<NSUInteger>(h)),
                            static_cast<NSUInteger>(level), slice,
                            data, bpr, bpr * static_cast<size_t>(h));
}

static void mtl_glTexImage2D(uint32_t target, int32_t level, int32_t intfmt, int32_t w, int32_t h,
                             int32_t border, uint32_t fmt, uint32_t type, const void* data) {
    (void)border;
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t || w <= 0 || h <= 0) return;
    MTLPixelFormat mfmt = gl_to_mtl_pixel_format(static_cast<uint32_t>(intfmt));
    bool newly_alloc = ensure_mtl_texture_2d(t, target, level, mfmt, w, h);
    if (level == 0 && !data) {
        t->max_uploaded_mip = 0;
        if (newly_alloc && !is_compressed_format(mfmt)) {
            zero_clear_new_texture(t->tex, mfmt, target >= 0x8515u && target <= 0x851Au, t);
        }
    }
    upload_tex_2d_region(t, target, level, 0, 0, w, h, fmt, type, data);
}

static void mtl_glTexSubImage2D(uint32_t target, int32_t level, int32_t x, int32_t y,
                                int32_t w, int32_t h, uint32_t fmt, uint32_t type, const void* data) {
    MetalTextureObj* t = bound_tex_for_target(target);
    upload_tex_2d_region(t, target, level, x, y, w, h, fmt, type, data);
}

static void mtl_glTexImage2DMultisample(uint32_t target, int32_t samples, uint32_t intfmt,
                                        int32_t w, int32_t h, uint8_t fixed_sample_locs) {
    (void)fixed_sample_locs;
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t || w <= 0 || h <= 0) return;
    MTLPixelFormat mfmt = gl_to_mtl_pixel_format(intfmt);
    uint32_t sc = clamp_sample_count(samples);
    MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
    td.textureType      = (sc > 1u) ? MTLTextureType2DMultisample : MTLTextureType2D;
    td.pixelFormat      = mfmt;
    td.width            = static_cast<NSUInteger>(w);
    td.height           = static_cast<NSUInteger>(h);
    td.mipmapLevelCount = 1;
    td.sampleCount      = sc;
    td.storageMode      = MTLStorageModePrivate;
    MTLTextureUsage u   = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    if (srgb_to_linear_fmt(mfmt) != MTLPixelFormatInvalid) u |= MTLTextureUsagePixelFormatView;
    td.usage            = u;
    t->tex              = [g_mtl.device newTextureWithDescriptor:td];
    t->linear_view      = nil;
    t->tex_type         = td.textureType;
    t->format           = mfmt;
    t->width            = static_cast<uint32_t>(w);
    t->height           = static_cast<uint32_t>(h);
    t->depth            = 1;
    t->mip_levels       = 1;
    t->sample_count      = sc;
    t->max_uploaded_mip  = 0;
    t->uploaded_mip_mask = 1u;
    t->is_render_target  = true;
    t->last_gpu_use_seq  = 0;
    zero_clear_new_texture(t->tex, mfmt, false, t);
}

static void mtl_glTexBuffer(uint32_t target, uint32_t intfmt, uint32_t buf) {
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t) return;
    t->tex_type          = MTLTextureTypeTextureBuffer;
    t->format            = gl_to_mtl_pixel_format(intfmt);
    t->tbo_buf_id        = buf;
    t->tbo_cached_gen    = 0;
    t->tbo_cached_mtl    = nil;
    t->tex               = nil;
    t->linear_view       = nil;
    t->sample_count      = 1;
    t->mip_levels        = 1;
    t->uploaded_mip_mask = 1u;
}

static void mtl_glCompressedTexImage2D(uint32_t target, int32_t level, uint32_t intfmt,
                                       int32_t w, int32_t h, int32_t border, int32_t img_sz, const void* data) {
    (void)border; (void)img_sz;
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t || w <= 0 || h <= 0) return;
    MTLPixelFormat mfmt = gl_to_mtl_pixel_format(intfmt);
    ensure_mtl_texture_2d(t, target, level, mfmt, w, h);
    if ((!t->tex || !data) && g_mtl.tex_anomaly_logs < 16u) {
        g_mtl.tex_anomaly_logs++;
        fprintf(stderr, "[metal-TEX-ANOMALY] CompressedTexImage2D level=%d %dx%d fmt=0x%x tex=%d data=%d\n",
                level, w, h, intfmt, t->tex ? 1 : 0, data ? 1 : 0);
    }
    if (!t->tex || !data || level < 0 || static_cast<uint32_t>(level) >= t->mip_levels) return;
    mark_mip_uploaded(t, level);
    NSUInteger slice = (target >= 0x8515u && target <= 0x851Au) ? (target - 0x8515u) : 0u;
    size_t blocks_x = (static_cast<size_t>(w) + 3u) / 4u;
    size_t blocks_y = (static_cast<size_t>(h) + 3u) / 4u;
    size_t bpr = blocks_x * bytes_per_pixel_or_block(mfmt);
    upload_bytes_to_texture(t,
                            MTLRegionMake2D(0, 0, static_cast<NSUInteger>(w), static_cast<NSUInteger>(h)),
                            static_cast<NSUInteger>(level), slice,
                            data, bpr, bpr * blocks_y);
}

static void mtl_glCompressedTexSubImage2D(uint32_t target, int32_t level, int32_t x, int32_t y,
                                          int32_t w, int32_t h, uint32_t fmt, int32_t img_sz, const void* data) {
    (void)fmt; (void)img_sz;
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t || !t->tex || !data || w <= 0 || h <= 0 || level < 0 || static_cast<uint32_t>(level) >= t->mip_levels) return;
    if ((x != 0 || y != 0) && g_mtl.tex_anomaly_logs < 16u) {
        g_mtl.tex_anomaly_logs++;
        fprintf(stderr, "[metal-TEX-ANOMALY] CompressedTexSubImage2D level=%d rect=(%d,%d %dx%d) tex=%ux%u\n",
                level, x, y, w, h, t->width, t->height);
    }
    mark_mip_uploaded(t, level);
    NSUInteger slice = (target >= 0x8515u && target <= 0x851Au) ? (target - 0x8515u) : 0u;
    size_t blocks_x = (static_cast<size_t>(w) + 3u) / 4u;
    size_t blocks_y = (static_cast<size_t>(h) + 3u) / 4u;
    size_t bpr = blocks_x * bytes_per_pixel_or_block(t->format);
    upload_bytes_to_texture(t,
                            MTLRegionMake2D(static_cast<NSUInteger>(x), static_cast<NSUInteger>(y),
                                            static_cast<NSUInteger>(w), static_cast<NSUInteger>(h)),
                            static_cast<NSUInteger>(level), slice,
                            data, bpr, bpr * blocks_y);
}

static void upload_tex_3d_region(MetalTextureObj* t, int32_t x, int32_t y, int32_t z,
                                 int32_t w, int32_t h, int32_t d, uint32_t gl_fmt, const void* data) {
    if (!t || !t->tex || !data || w <= 0 || h <= 0 || d <= 0) return;
    mark_mip_uploaded(t, 0);
    size_t bpp = bytes_per_pixel_or_block(t->format);
    size_t bpr = static_cast<size_t>(w) * bpp;
    size_t bpi = bpr * static_cast<size_t>(h);
    if (gl_fmt == 0x80E1u && bpp == 4 &&
        (t->format == MTLPixelFormatRGBA8Unorm || t->format == MTLPixelFormatRGBA8Unorm_sRGB)) {
        const size_t total = bpi * static_cast<size_t>(d);
        std::vector<uint8_t> tmp(total);
        const uint8_t* src = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < total; i += 4) {
            tmp[i + 0] = src[i + 2];
            tmp[i + 1] = src[i + 1];
            tmp[i + 2] = src[i + 0];
            tmp[i + 3] = src[i + 3];
        }
        upload_bytes_to_texture(t,
                                MTLRegionMake3D(static_cast<NSUInteger>(x), static_cast<NSUInteger>(y),
                                                static_cast<NSUInteger>(z), static_cast<NSUInteger>(w),
                                                static_cast<NSUInteger>(h), static_cast<NSUInteger>(d)),
                                0u, 0u, tmp.data(), bpr, bpi);
        return;
    }
    upload_bytes_to_texture(t,
                            MTLRegionMake3D(static_cast<NSUInteger>(x), static_cast<NSUInteger>(y),
                                            static_cast<NSUInteger>(z), static_cast<NSUInteger>(w),
                                            static_cast<NSUInteger>(h), static_cast<NSUInteger>(d)),
                            0u, 0u, data, bpr, bpi);
}

static void upload_tex_2d_array_region(MetalTextureObj* t, int32_t level,
                                       int32_t x, int32_t y, int32_t z,
                                       int32_t w, int32_t h, int32_t d,
                                       uint32_t gl_fmt, uint32_t gl_type, const void* data) {
    if (!t || !t->tex || !data || w <= 0 || h <= 0 || d <= 0 || is_depth_format(t->format)) return;
    if (level < 0 || static_cast<uint32_t>(level) >= t->mip_levels) return;
    mark_mip_uploaded(t, level);
    size_t bpp = bytes_per_pixel_or_block(t->format);
    size_t bpr = aligned_row_bytes(w, bpp);
    size_t bpi = bpr * static_cast<size_t>(h);
    const uint8_t* src = static_cast<const uint8_t*>(data);
    for (int32_t s = 0; s < d; s++) {
        int32_t layer = z + s;
        if (layer < 0 || static_cast<uint32_t>(layer) >= t->depth) continue;
        const uint8_t* layer_ptr = src + static_cast<size_t>(s) * bpi;
        if (gl_fmt == 0x80E1u && bpp == 4 &&
            (t->format == MTLPixelFormatRGBA8Unorm || t->format == MTLPixelFormatRGBA8Unorm_sRGB)) {
            std::vector<uint8_t> tmp(bpi);
            for (int32_t row = 0; row < h; row++) {
                const uint8_t* srow = layer_ptr + static_cast<size_t>(row) * bpr;
                uint8_t* drow = tmp.data() + static_cast<size_t>(row) * bpr;
                for (int32_t col = 0; col < w; col++) {
                    drow[col * 4 + 0] = srow[col * 4 + 2];
                    drow[col * 4 + 1] = srow[col * 4 + 1];
                    drow[col * 4 + 2] = srow[col * 4 + 0];
                    drow[col * 4 + 3] = srow[col * 4 + 3];
                }
            }
            upload_bytes_to_texture(t,
                                    MTLRegionMake2D(static_cast<NSUInteger>(x), static_cast<NSUInteger>(y),
                                                    static_cast<NSUInteger>(w), static_cast<NSUInteger>(h)),
                                    static_cast<NSUInteger>(level), static_cast<NSUInteger>(layer),
                                    tmp.data(), bpr, bpi);
        } else {
            (void)gl_type;
            upload_bytes_to_texture(t,
                                    MTLRegionMake2D(static_cast<NSUInteger>(x), static_cast<NSUInteger>(y),
                                                    static_cast<NSUInteger>(w), static_cast<NSUInteger>(h)),
                                    static_cast<NSUInteger>(level), static_cast<NSUInteger>(layer),
                                    layer_ptr, bpr, bpi);
        }
    }
}

static void mtl_glTexImage3D(uint32_t target, int32_t level, int32_t intfmt,
                             int32_t w, int32_t h, int32_t d, int32_t border,
                             uint32_t fmt, uint32_t type, const void* data) {
    (void)border;
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t || w <= 0 || h <= 0 || d <= 0) return;
    MTLPixelFormat mfmt = gl_to_mtl_pixel_format(static_cast<uint32_t>(intfmt));
    const bool is_arr = (target == 0x8C1Au /* GL_TEXTURE_2D_ARRAY */);
    if (level == 0) {
        uint32_t mips = (is_depth_format(mfmt) || !is_arr) ? 1u
                            : calc_mip_count(static_cast<uint32_t>(w), static_cast<uint32_t>(h));
        MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
        td.textureType = is_arr ? MTLTextureType2DArray : MTLTextureType3D;
        td.pixelFormat = mfmt;
        td.width  = static_cast<NSUInteger>(w);
        td.height = static_cast<NSUInteger>(h);
        if (is_arr) {
            td.depth       = 1;
            td.arrayLength = static_cast<NSUInteger>(d);
        } else {
            td.depth       = static_cast<NSUInteger>(d);
            td.arrayLength = 1;
        }
        td.mipmapLevelCount = mips;
        td.storageMode      = is_depth_format(mfmt) ? MTLStorageModePrivate : MTLStorageModeShared;
        MTLTextureUsage u   = is_compressed_format(mfmt)
                                  ? MTLTextureUsageShaderRead
                                  : (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
        if (srgb_to_linear_fmt(mfmt) != MTLPixelFormatInvalid) u |= MTLTextureUsagePixelFormatView;
        td.usage            = u;
        t->tex         = [g_mtl.device newTextureWithDescriptor:td];
        t->linear_view = nil;
        t->tex_type    = td.textureType;
        t->format      = mfmt;
        t->width       = static_cast<uint32_t>(w);
        t->height      = static_cast<uint32_t>(h);
        t->depth       = static_cast<uint32_t>(d);
        t->mip_levels        = mips;
        t->sample_count      = 1;
        t->max_uploaded_mip  = 0;
        t->uploaded_mip_mask = 0;
        t->last_gpu_use_seq  = 0;
        if (!data) {
            if (is_arr && !is_compressed_format(mfmt)) {
                zero_clear_new_texture(t->tex, mfmt, false, t);
            }
        }
    }
    if (is_arr) {
        upload_tex_2d_array_region(t, level, 0, 0, 0, w, h, d, fmt, type, data);
    } else if (level == 0) {
        upload_tex_3d_region(t, 0, 0, 0, w, h, d, fmt, data);
    }
}

static void mtl_glTexSubImage3D(uint32_t target, int32_t level, int32_t x, int32_t y, int32_t z,
                                int32_t w, int32_t h, int32_t d, uint32_t fmt, uint32_t type, const void* data) {
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t) return;
    if (target == 0x8C1Au || t->tex_type == MTLTextureType2DArray) {
        upload_tex_2d_array_region(t, level, x, y, z, w, h, d, fmt, type, data);
    } else if (level == 0) {
        upload_tex_3d_region(t, x, y, z, w, h, d, fmt, data);
    }
}

static void mtl_glCompressedTexImage3D(uint32_t target, int32_t level, uint32_t intfmt,
                                       int32_t w, int32_t h, int32_t d, int32_t border,
                                       int32_t img_sz, const void* data) {
    (void)border; (void)img_sz;
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t || w <= 0 || h <= 0 || d <= 0) return;
    MTLPixelFormat mfmt = gl_to_mtl_pixel_format(intfmt);
    const bool is_arr = (target == 0x8C1Au);
    if (level == 0) {
        uint32_t mips = is_arr ? calc_mip_count(static_cast<uint32_t>(w), static_cast<uint32_t>(h)) : 1u;
        MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
        td.textureType = is_arr ? MTLTextureType2DArray : MTLTextureType3D;
        td.pixelFormat = mfmt;
        td.width  = static_cast<NSUInteger>(w);
        td.height = static_cast<NSUInteger>(h);
        if (is_arr) { td.depth = 1; td.arrayLength = static_cast<NSUInteger>(d); }
        else        { td.depth = static_cast<NSUInteger>(d); td.arrayLength = 1; }
        td.mipmapLevelCount = mips;
        td.storageMode      = MTLStorageModeShared;
        td.usage            = MTLTextureUsageShaderRead;
        t->tex         = [g_mtl.device newTextureWithDescriptor:td];
        t->linear_view = nil;
        t->tex_type    = td.textureType;
        t->format      = mfmt;
        t->width       = static_cast<uint32_t>(w);
        t->height      = static_cast<uint32_t>(h);
        t->depth            = static_cast<uint32_t>(d);
        t->mip_levels        = mips;
        t->sample_count      = 1;
        t->max_uploaded_mip  = 0;
        t->uploaded_mip_mask = 0;
        t->last_gpu_use_seq  = 0;
    }
    if (!t->tex || !data || level < 0 || static_cast<uint32_t>(level) >= t->mip_levels) return;
    mark_mip_uploaded(t, level);
    size_t bx = (static_cast<size_t>(w) + 3u) / 4u;
    size_t by = (static_cast<size_t>(h) + 3u) / 4u;
    size_t bpr = bx * bytes_per_pixel_or_block(mfmt);
    size_t bpi = bpr * by;
    if (is_arr) {
        const uint8_t* src = static_cast<const uint8_t*>(data);
        for (int32_t s = 0; s < d; s++) {
            upload_bytes_to_texture(t,
                                    MTLRegionMake2D(0, 0, static_cast<NSUInteger>(w), static_cast<NSUInteger>(h)),
                                    static_cast<NSUInteger>(level), static_cast<NSUInteger>(s),
                                    src + static_cast<size_t>(s) * bpi, bpr, bpi);
        }
    } else {
        upload_bytes_to_texture(t,
                                MTLRegionMake3D(0, 0, 0, static_cast<NSUInteger>(w), static_cast<NSUInteger>(h), static_cast<NSUInteger>(d)),
                                static_cast<NSUInteger>(level), 0u, data, bpr, bpi);
    }
}

static void mtl_glCompressedTexSubImage3D(uint32_t target, int32_t level,
                                          int32_t x, int32_t y, int32_t z,
                                          int32_t w, int32_t h, int32_t d,
                                          uint32_t fmt, int32_t img_sz, const void* data) {
    (void)fmt; (void)img_sz;
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t || !t->tex || !data || w <= 0 || h <= 0 || d <= 0) return;
    if (level < 0 || static_cast<uint32_t>(level) >= t->mip_levels) return;
    mark_mip_uploaded(t, level);
    size_t bx = (static_cast<size_t>(w) + 3u) / 4u;
    size_t by = (static_cast<size_t>(h) + 3u) / 4u;
    size_t bpr = bx * bytes_per_pixel_or_block(t->format);
    size_t bpi = bpr * by;
    if (target == 0x8C1Au || t->tex_type == MTLTextureType2DArray) {
        const uint8_t* src = static_cast<const uint8_t*>(data);
        for (int32_t s = 0; s < d; s++) {
            int32_t layer = z + s;
            if (layer < 0 || static_cast<uint32_t>(layer) >= t->depth) continue;
            upload_bytes_to_texture(t,
                                    MTLRegionMake2D(static_cast<NSUInteger>(x), static_cast<NSUInteger>(y),
                                                    static_cast<NSUInteger>(w), static_cast<NSUInteger>(h)),
                                    static_cast<NSUInteger>(level), static_cast<NSUInteger>(layer),
                                    src + static_cast<size_t>(s) * bpi, bpr, bpi);
        }
    } else {
        upload_bytes_to_texture(t,
                                MTLRegionMake3D(static_cast<NSUInteger>(x), static_cast<NSUInteger>(y), static_cast<NSUInteger>(z),
                                                static_cast<NSUInteger>(w), static_cast<NSUInteger>(h), static_cast<NSUInteger>(d)),
                                static_cast<NSUInteger>(level), 0u, data, bpr, bpi);
    }
}

static bool is_mipmap_generatable_format(MTLPixelFormat fmt) {
    if (is_depth_format(fmt) || is_compressed_format(fmt)) return false;
    switch (fmt) {
        case MTLPixelFormatR8Sint:
        case MTLPixelFormatR8Uint:
        case MTLPixelFormatRG8Sint:
        case MTLPixelFormatRG8Uint:
        case MTLPixelFormatRGBA8Sint:
        case MTLPixelFormatRGBA8Uint:
        case MTLPixelFormatR16Sint:
        case MTLPixelFormatR16Uint:
        case MTLPixelFormatRG16Sint:
        case MTLPixelFormatRG16Uint:
        case MTLPixelFormatRGBA16Sint:
        case MTLPixelFormatRGBA16Uint:
        case MTLPixelFormatR32Sint:
        case MTLPixelFormatR32Uint:
        case MTLPixelFormatRG32Sint:
        case MTLPixelFormatRG32Uint:
        case MTLPixelFormatRGBA32Sint:
        case MTLPixelFormatRGBA32Uint:
        case MTLPixelFormatR32Float:
        case MTLPixelFormatRG32Float:
        case MTLPixelFormatRGBA32Float:
            return false;
        default:
            return true;
    }
}

static void mtl_glGenerateMipmap(uint32_t target) {
    MetalTextureObj* t = bound_tex_for_target(target);
    if (!t || !t->tex || t->mip_levels <= 1u || t->sample_count > 1u ||
        t->tex_type == MTLTextureTypeTextureBuffer || !is_mipmap_generatable_format(t->format)) return;
    if (mtl_diag_enabled()) {
        static uint32_t s_mip_log = 0;
        if (s_mip_log++ < 16u) {
            fprintf(stderr, "[gfx-metal-diag] glGenerateMipmap(target=0x%04x fmt=%lu %ux%u mips=%u rt=%d)\n",
                    target, static_cast<unsigned long>(t->format), t->width, t->height,
                    t->mip_levels, t->is_render_target ? 1 : 0);
        }
    }
    if (!is_render_thread()) {
        if (!g_mtl.queue) return;
        id<MTLCommandBuffer> cb = [g_mtl.queue commandBuffer];
        id<MTLBlitCommandEncoder> bc = cb ? [cb blitCommandEncoder] : nil;
        if (bc) {
            [bc generateMipmapsForTexture:t->tex];
            [bc endEncoding];
            [cb commit];
            if (g_mtl.sync_all) [cb waitUntilCompleted];
            t->max_uploaded_mip  = t->mip_levels - 1u;
            t->uploaded_mip_mask = (t->mip_levels >= 31u) ? 0x7FFFFFFFu : ((1u << t->mip_levels) - 1u);
        }
        return;
    }
    flush_pending_clears();
    end_render_encoder();
    ensure_frame_started();
    if (!g_mtl.cur_cmd) return;
    id<MTLBlitCommandEncoder> bc = [g_mtl.cur_cmd blitCommandEncoder];
    if (bc) {
        [bc generateMipmapsForTexture:t->tex];
        [bc endEncoding];
        t->max_uploaded_mip  = t->mip_levels - 1u;
        t->uploaded_mip_mask = (t->mip_levels >= 31u) ? 0x7FFFFFFFu : ((1u << t->mip_levels) - 1u);
        t->last_gpu_use_seq  = g_mtl.frame_seq;
    }
}

/* ---- Renderbuffers & Framebuffers ---------------------------------------- */

static void mtl_glGenRenderbuffers(int32_t n, uint32_t* out) {
    if (!out || n <= 0) return;
    for (int32_t i = 0; i < n; i++) {
        uint32_t id = g_mtl.next_id++;
        g_mtl.rbos[id] = new MetalRboObj();
        out[i] = id;
    }
}
static void mtl_glDeleteRenderbuffers(int32_t n, const uint32_t* ids) {
    if (!ids || n <= 0) return;
    for (int32_t i = 0; i < n; i++) {
        auto it = g_mtl.rbos.find(ids[i]);
        if (it != g_mtl.rbos.end()) { delete it->second; g_mtl.rbos.erase(it); }
    }
}
static void mtl_glBindRenderbuffer(uint32_t target, uint32_t rb) { (void)target; g_mtl.cur_rbo = rb; }
static void mtl_glRenderbufferStorageMultisample(uint32_t target, int32_t samples, uint32_t intfmt, int32_t w, int32_t h) {
    (void)target;
    auto it = g_mtl.rbos.find(g_mtl.cur_rbo);
    if (it == g_mtl.rbos.end() || w <= 0 || h <= 0) return;
    MTLPixelFormat fmt = gl_to_mtl_pixel_format(intfmt);
    uint32_t sc = clamp_sample_count(samples);
    MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
    td.textureType      = (sc > 1u) ? MTLTextureType2DMultisample : MTLTextureType2D;
    td.pixelFormat      = fmt;
    td.width            = static_cast<NSUInteger>(w);
    td.height           = static_cast<NSUInteger>(h);
    td.mipmapLevelCount = 1;
    td.sampleCount      = sc;
    td.storageMode      = MTLStorageModePrivate;
    MTLTextureUsage u   = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    if (srgb_to_linear_fmt(fmt) != MTLPixelFormatInvalid) u |= MTLTextureUsagePixelFormatView;
    td.usage            = u;
    it->second->tex          = [g_mtl.device newTextureWithDescriptor:td];
    it->second->linear_view  = nil;
    it->second->format       = fmt;
    it->second->width        = static_cast<uint32_t>(w);
    it->second->height       = static_cast<uint32_t>(h);
    it->second->sample_count = sc;
    zero_clear_new_texture(it->second->tex, fmt, false);
}
static void mtl_glRenderbufferStorage(uint32_t target, uint32_t intfmt, int32_t w, int32_t h) {
    mtl_glRenderbufferStorageMultisample(target, 1, intfmt, w, h);
}

static void mtl_glGenFramebuffers(int32_t n, uint32_t* out) {
    if (!out || n <= 0) return;
    for (int32_t i = 0; i < n; i++) {
        uint32_t id = g_mtl.next_id++;
        g_mtl.fbos[id] = new MetalFboObj();
        out[i] = id;
    }
}
static void mtl_glDeleteFramebuffers(int32_t n, const uint32_t* ids) {
    if (!ids || n <= 0) return;
    for (int32_t i = 0; i < n; i++) {
        if (g_mtl.cur_draw_fbo == ids[i]) { end_render_encoder(); g_mtl.cur_draw_fbo = 0; }
        if (g_mtl.cur_read_fbo == ids[i]) g_mtl.cur_read_fbo = 0;
        auto it = g_mtl.fbos.find(ids[i]);
        if (it != g_mtl.fbos.end()) { delete it->second; g_mtl.fbos.erase(it); }
    }
}
static void mtl_glBindFramebuffer(uint32_t target, uint32_t fb) {
    if (target == kGLFramebuffer || target == kGLDrawFramebuffer) {
        if (g_mtl.cur_draw_fbo != fb) {
            flush_pending_clears();
            end_render_encoder();
            g_mtl.cur_draw_fbo = fb;
        }
    }
    if (target == kGLFramebuffer || target == kGLReadFramebuffer) {
        g_mtl.cur_read_fbo = fb;
    }
}
static void mtl_glFramebufferTexture2D(uint32_t target, uint32_t att, uint32_t textarget,
                                       uint32_t tex, int32_t level) {
    uint32_t fbid = (target == 0x8CA8u) ? g_mtl.cur_read_fbo : g_mtl.cur_draw_fbo;
    auto it = g_mtl.fbos.find(fbid);
    if (it == g_mtl.fbos.end()) return;
    if (fbid == g_mtl.cur_draw_fbo) { flush_pending_clears(); end_render_encoder(); }
    MetalFboAttachment a;
    a.is_rbo = false;
    a.id     = tex;
    a.level  = level;
    a.slice  = (textarget >= 0x8515u && textarget <= 0x851Au) ? (textarget - 0x8515u) : 0u;
    if (tex != 0 && level >= 0) {
        auto tit = g_mtl.textures.find(tex);
        if (tit != g_mtl.textures.end() && static_cast<uint32_t>(level) < tit->second->mip_levels) {
            mark_mip_uploaded(tit->second, level);
        }
    }
    if (att >= 0x8CE0u && att < 0x8CE0u + kMaxColorAttachments) {
        it->second->color[att - 0x8CE0u] = a;
    } else if (att == 0x8D00u || att == 0x821Au) {
        it->second->depth = a;
        if (att == 0x821Au) it->second->stencil = a;
    } else if (att == 0x8D20u) {
        it->second->stencil = a;
    }
}
static void mtl_glFramebufferTextureLayer(uint32_t target, uint32_t att, uint32_t tex,
                                          int32_t level, int32_t layer) {
    uint32_t fbid = (target == 0x8CA8u) ? g_mtl.cur_read_fbo : g_mtl.cur_draw_fbo;
    auto it = g_mtl.fbos.find(fbid);
    if (it == g_mtl.fbos.end()) return;
    if (fbid == g_mtl.cur_draw_fbo) { flush_pending_clears(); end_render_encoder(); }
    MetalFboAttachment a;
    a.is_rbo = false;
    a.id     = tex;
    a.level  = level;
    a.slice  = (layer > 0) ? static_cast<uint32_t>(layer) : 0u;
    if (tex != 0 && level >= 0) {
        auto tit = g_mtl.textures.find(tex);
        if (tit != g_mtl.textures.end() && static_cast<uint32_t>(level) < tit->second->mip_levels) {
            mark_mip_uploaded(tit->second, level);
        }
    }
    if (att >= 0x8CE0u && att < 0x8CE0u + kMaxColorAttachments) {
        it->second->color[att - 0x8CE0u] = a;
    } else if (att == 0x8D00u || att == 0x821Au) {
        it->second->depth = a;
        if (att == 0x821Au) it->second->stencil = a;
    } else if (att == 0x8D20u) {
        it->second->stencil = a;
    }
}
static void mtl_glFramebufferRenderbuffer(uint32_t target, uint32_t att, uint32_t rbtarget, uint32_t rb) {
    (void)rbtarget;
    uint32_t fbid = (target == 0x8CA8u) ? g_mtl.cur_read_fbo : g_mtl.cur_draw_fbo;
    auto it = g_mtl.fbos.find(fbid);
    if (it == g_mtl.fbos.end()) return;
    if (fbid == g_mtl.cur_draw_fbo) { flush_pending_clears(); end_render_encoder(); }
    MetalFboAttachment a;
    a.is_rbo = true;
    a.id     = rb;
    if (att >= 0x8CE0u && att < 0x8CE0u + kMaxColorAttachments) it->second->color[att - 0x8CE0u] = a;
    else if (att == 0x8D00u || att == 0x821Au) {
        it->second->depth = a;
        if (att == 0x821Au) it->second->stencil = a;
    } else if (att == 0x8D20u) {
        it->second->stencil = a;
    }
}
static uint32_t mtl_glCheckFramebufferStatus(uint32_t target) { (void)target; return 0x8CD5u; }

static void mtl_glGetFramebufferAttachmentParameteriv(uint32_t target, uint32_t attachment,
                                                      uint32_t pname, int32_t* params) {
    if (!params) return;
    uint32_t fbo_id = (target == 0x8CA8u /* GL_READ_FRAMEBUFFER */) ? g_mtl.cur_read_fbo : g_mtl.cur_draw_fbo;
    if (fbo_id == 0u) {
        switch (pname) {
            case 0x8CD0u: *params = 0x1100; break; /* GL_FRAMEBUFFER_DEFAULT */
            case 0x8210u: *params = 0x2601; break; /* GL_LINEAR */
            default:      *params = 0; break;
        }
        return;
    }
    auto fit = g_mtl.fbos.find(fbo_id);
    if (fit == g_mtl.fbos.end() || !fit->second) { *params = 0; return; }
    const MetalFboObj* fbo = fit->second;
    const MetalFboAttachment* att = nullptr;
    if (attachment >= 0x8CE0u && attachment < 0x8CE0u + kMaxColorAttachments) {
        att = &fbo->color[attachment - 0x8CE0u];
    } else if (attachment == 0x8D00u || attachment == 0x821Au) {
        att = &fbo->depth;
    } else if (attachment == 0x8D20u) {
        att = &fbo->stencil;
    }
    if (!att || att->id == 0u) {
        *params = 0;
        return;
    }
    switch (pname) {
        case 0x8CD0u: *params = att->is_rbo ? 0x8D41 : 0x1702; break; /* GL_RENDERBUFFER : GL_TEXTURE */
        case 0x8CD1u: *params = static_cast<int32_t>(att->id); break; /* GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME */
        case 0x8CD2u: *params = att->level; break;                    /* GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL */
        case 0x8CD3u: *params = 0; break;                             /* GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE */
        case 0x8CD4u: *params = static_cast<int32_t>(att->slice); break; /* GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER */
        case 0x8210u: *params = 0x2601; break;                        /* GL_LINEAR */
        default:      *params = 0; break;
    }
}
static void mtl_glDrawBuffers(int32_t n, const uint32_t* bufs) {
    auto it = g_mtl.fbos.find(g_mtl.cur_draw_fbo);
    if (it == g_mtl.fbos.end() || !bufs || n <= 0) return;
    flush_pending_clears();
    end_render_encoder();
    uint32_t cnt = std::min<uint32_t>(static_cast<uint32_t>(n), kMaxColorAttachments);
    it->second->draw_buf_count = cnt;
    for (uint32_t i = 0; i < cnt; i++) it->second->draw_bufs[i] = bufs[i];
}
static void mtl_glDrawBuffer(uint32_t mode) {
    flush_pending_clears();
    end_render_encoder();
    MetalFboObj* fbo = active_draw_fbo();
    fbo->draw_buf_count = 1;
    fbo->draw_bufs[0] = mode;
}
static void mtl_glReadBuffer(uint32_t mode) {
    MetalFboObj* fbo = (g_mtl.cur_read_fbo == 0) ? &g_mtl.default_fbo : nullptr;
    if (!fbo) {
        auto it = g_mtl.fbos.find(g_mtl.cur_read_fbo);
        if (it != g_mtl.fbos.end()) fbo = it->second;
    }
    if (fbo) fbo->read_buf = mode;
}

static id<MTLRenderPipelineState> get_blit_pso_impl(id<MTLFunction> vfn,
                                                    id<MTLFunction> ffn,
                                                    MTLPixelFormat dst_fmt,
                                                    std::unordered_map<uint64_t, id<MTLRenderPipelineState>>& cache) {
    uint64_t key = static_cast<uint64_t>(dst_fmt);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    if (!vfn || !ffn) return nil;
    MTLRenderPipelineDescriptor* d = [[MTLRenderPipelineDescriptor alloc] init];
    d.vertexFunction = vfn;
    d.fragmentFunction = ffn;
    d.colorAttachments[0].pixelFormat = dst_fmt;
    NSError* err = nil;
    id<MTLRenderPipelineState> pso = [g_mtl.device newRenderPipelineStateWithDescriptor:d error:&err];
    if (pso) cache[key] = pso;
    return pso;
}

static id<MTLRenderPipelineState> get_blit_pso(MTLPixelFormat dst_fmt) {
    return get_blit_pso_impl(g_mtl.blit_vert_fn, g_mtl.blit_frag_fn, dst_fmt, g_mtl.blit_pso_cache);
}

static id<MTLRenderPipelineState> get_blit_ms_pso(MTLPixelFormat dst_fmt) {
    return get_blit_pso_impl(g_mtl.blit_vert_fn, g_mtl.blit_ms_frag_fn, dst_fmt, g_mtl.blit_ms_pso_cache);
}

static id<MTLRenderPipelineState> get_present_pso(MTLPixelFormat dst_fmt) {
    return get_blit_pso_impl(g_mtl.present_vert_fn, g_mtl.blit_frag_fn, dst_fmt, g_mtl.present_pso_cache);
}

static void mtl_glBlitFramebuffer(int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1,
                                  int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1,
                                  uint32_t mask, uint32_t filter) {
    if (g_mtl.capture_fp) {
        fprintf(g_mtl.capture_fp,
                "BLIT srcFbo=%u dstFbo=%u src=(%d,%d,%d,%d) dst=(%d,%d,%d,%d) mask=0x%x filter=0x%x\n",
                g_mtl.cur_read_fbo, g_mtl.cur_draw_fbo,
                sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter);
    }
    const bool do_color = (mask & kGLColorBufferBit) != 0u;
    const bool do_ds    = (mask & (0x0100u | 0x0400u)) != 0u;
    if (!do_color && !do_ds) return;
    flush_pending_clears();
    end_render_encoder();
    ensure_frame_started();
    if (!g_mtl.cur_cmd) return;

    if (do_ds) {
        id<MTLTexture> src_d = nil, dst_d = nil;
        NSUInteger src_lvl = 0, src_slice = 0, dst_lvl = 0, dst_slice = 0;
        if (g_mtl.cur_read_fbo == 0) {
            src_d = ensure_default_depth(static_cast<uint32_t>(g_mtl.width), static_cast<uint32_t>(g_mtl.height));
        } else {
            auto it = g_mtl.fbos.find(g_mtl.cur_read_fbo);
            if (it != g_mtl.fbos.end()) {
                src_d = resolve_attachment_tex(it->second->depth);
                src_lvl = static_cast<NSUInteger>(it->second->depth.level);
                src_slice = it->second->depth.slice;
            }
        }
        if (g_mtl.cur_draw_fbo == 0) {
            dst_d = ensure_default_depth(static_cast<uint32_t>(g_mtl.width), static_cast<uint32_t>(g_mtl.height));
        } else {
            auto it = g_mtl.fbos.find(g_mtl.cur_draw_fbo);
            if (it != g_mtl.fbos.end()) {
                dst_d = resolve_attachment_tex(it->second->depth, true);
                dst_lvl = static_cast<NSUInteger>(it->second->depth.level);
                dst_slice = it->second->depth.slice;
            }
        }
        int32_t cw = sx1 - sx0, ch = sy1 - sy0;
        if (src_d && dst_d && src_d != dst_d && src_d.pixelFormat == dst_d.pixelFormat &&
            cw > 0 && ch > 0 && cw == (dx1 - dx0) && ch == (dy1 - dy0) &&
            sx0 >= 0 && sy0 >= 0 && dx0 >= 0 && dy0 >= 0 &&
            static_cast<NSUInteger>(sx1) <= (src_d.width >> src_lvl) &&
            static_cast<NSUInteger>(sy1) <= (src_d.height >> src_lvl) &&
            static_cast<NSUInteger>(dx1) <= (dst_d.width >> dst_lvl) &&
            static_cast<NSUInteger>(dy1) <= (dst_d.height >> dst_lvl)) {
            if (src_d.sampleCount > 1 && dst_d.sampleCount == 1 &&
                sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 &&
                static_cast<NSUInteger>(cw) == src_d.width && static_cast<NSUInteger>(ch) == src_d.height &&
                static_cast<NSUInteger>(cw) == (dst_d.width >> dst_lvl) &&
                static_cast<NSUInteger>(ch) == (dst_d.height >> dst_lvl)) {
                MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.depthAttachment.texture            = src_d;
                rpd.depthAttachment.loadAction         = MTLLoadActionLoad;
                rpd.depthAttachment.resolveTexture     = dst_d;
                rpd.depthAttachment.resolveLevel       = dst_lvl;
                rpd.depthAttachment.resolveSlice       = dst_slice;
                rpd.depthAttachment.depthResolveFilter = MTLMultisampleDepthResolveFilterSample0;
                rpd.depthAttachment.storeAction        = MTLStoreActionStoreAndMultisampleResolve;
                if (src_d.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
                    rpd.stencilAttachment.texture        = src_d;
                    rpd.stencilAttachment.loadAction     = MTLLoadActionLoad;
                    rpd.stencilAttachment.resolveTexture = dst_d;
                    rpd.stencilAttachment.resolveLevel   = dst_lvl;
                    rpd.stencilAttachment.resolveSlice   = dst_slice;
                    rpd.stencilAttachment.storeAction    = MTLStoreActionStoreAndMultisampleResolve;
                }
                id<MTLRenderCommandEncoder> renc = [g_mtl.cur_cmd renderCommandEncoderWithDescriptor:rpd];
                if (renc) [renc endEncoding];
            } else if (src_d.sampleCount == dst_d.sampleCount) {
                id<MTLBlitCommandEncoder> blit = [g_mtl.cur_cmd blitCommandEncoder];
                if (blit) {
                    [blit copyFromTexture:src_d
                              sourceSlice:src_slice
                              sourceLevel:src_lvl
                             sourceOrigin:MTLOriginMake(static_cast<NSUInteger>(sx0), static_cast<NSUInteger>(sy0), 0)
                               sourceSize:MTLSizeMake(static_cast<NSUInteger>(cw), static_cast<NSUInteger>(ch), 1)
                                toTexture:dst_d
                         destinationSlice:dst_slice
                         destinationLevel:dst_lvl
                        destinationOrigin:MTLOriginMake(static_cast<NSUInteger>(dx0), static_cast<NSUInteger>(dy0), 0)];
                    [blit endEncoding];
                }
            }
        }
    }

    if (!do_color) return;

    id<MTLTexture> src_tex = nil;
    NSUInteger src_lvl = 0, src_slice = 0;
    if (g_mtl.cur_read_fbo == 0) {
        src_tex = ensure_backbuffer_tex(static_cast<uint32_t>(g_mtl.width), static_cast<uint32_t>(g_mtl.height));
    } else {
        auto it = g_mtl.fbos.find(g_mtl.cur_read_fbo);
        if (it != g_mtl.fbos.end()) {
            uint32_t rb = it->second->read_buf;
            if (rb == 0u /* GL_NONE */) return;
            uint32_t att_idx = (rb >= 0x8CE0u && rb < 0x8CE0u + kMaxColorAttachments) ? (rb - 0x8CE0u) : 0u;
            src_tex = resolve_attachment_tex(it->second->color[att_idx], false, true);
            src_lvl = static_cast<NSUInteger>(it->second->color[att_idx].level);
            src_slice = it->second->color[att_idx].slice;
        }
    }
    id<MTLTexture> dst_tex = nil;
    NSUInteger dst_lvl = 0, dst_slice = 0;
    if (g_mtl.cur_draw_fbo == 0) {
        dst_tex = ensure_backbuffer_tex(static_cast<uint32_t>(g_mtl.width), static_cast<uint32_t>(g_mtl.height));
    } else {
        auto it = g_mtl.fbos.find(g_mtl.cur_draw_fbo);
        if (it != g_mtl.fbos.end()) {
            uint32_t db = (it->second->draw_buf_count > 0) ? it->second->draw_bufs[0] : 0x8CE0u;
            if (db == 0u /* GL_NONE */) return;
            uint32_t att_idx = (db >= 0x8CE0u && db < 0x8CE0u + kMaxColorAttachments) ? (db - 0x8CE0u) : 0u;
            dst_tex = resolve_attachment_tex(it->second->color[att_idx], true, true);
            dst_lvl = static_cast<NSUInteger>(it->second->color[att_idx].level);
            dst_slice = it->second->color[att_idx].slice;
        }
    }
    if (!src_tex || !dst_tex) return;

    NSUInteger dst_w = std::max<NSUInteger>(1, dst_tex.width >> dst_lvl);
    NSUInteger dst_h = std::max<NSUInteger>(1, dst_tex.height >> dst_lvl);

    /* Fast path: 1:1 hardware MSAA color resolve when formats/dimensions match and no scissor. */
    if (src_tex.sampleCount > 1 && dst_tex.sampleCount == 1 && !g_mtl.scissor_enabled &&
        src_tex.pixelFormat == dst_tex.pixelFormat &&
        sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 &&
        sx1 == static_cast<int32_t>(src_tex.width) && sy1 == static_cast<int32_t>(src_tex.height) &&
        dx1 == static_cast<int32_t>(dst_w) && dy1 == static_cast<int32_t>(dst_h) &&
        src_tex.width == dst_w && src_tex.height == dst_h) {
        MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture        = src_tex;
        rpd.colorAttachments[0].loadAction     = MTLLoadActionLoad;
        rpd.colorAttachments[0].resolveTexture = dst_tex;
        rpd.colorAttachments[0].resolveLevel   = dst_lvl;
        rpd.colorAttachments[0].resolveSlice   = dst_slice;
        rpd.colorAttachments[0].storeAction    = MTLStoreActionStoreAndMultisampleResolve;
        id<MTLRenderCommandEncoder> renc = [g_mtl.cur_cmd renderCommandEncoderWithDescriptor:rpd];
        if (renc) [renc endEncoding];
        return;
    }

    const bool src_is_ms = (src_tex.sampleCount > 1);
    id<MTLRenderPipelineState> pso = src_is_ms ? get_blit_ms_pso(dst_tex.pixelFormat)
                                               : get_blit_pso(dst_tex.pixelFormat);
    if (!pso) return;

    id<MTLTexture> sample_src = src_tex;
    NSUInteger mip_w = std::max<NSUInteger>(1, src_tex.width >> src_lvl);
    NSUInteger mip_h = std::max<NSUInteger>(1, src_tex.height >> src_lvl);
    if (!src_is_ms && src_tex == dst_tex && src_lvl == dst_lvl && src_slice == dst_slice) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:src_tex.pixelFormat
                                                                                      width:mip_w
                                                                                     height:mip_h
                                                                                  mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tmp = [g_mtl.device newTextureWithDescriptor:td];
        if (tmp) {
            id<MTLBlitCommandEncoder> bc = [g_mtl.cur_cmd blitCommandEncoder];
            if (bc) {
                [bc copyFromTexture:src_tex
                        sourceSlice:src_slice
                        sourceLevel:src_lvl
                       sourceOrigin:MTLOriginMake(0, 0, 0)
                         sourceSize:MTLSizeMake(mip_w, mip_h, 1)
                          toTexture:tmp
                   destinationSlice:0
                   destinationLevel:0
                  destinationOrigin:MTLOriginMake(0, 0, 0)];
                [bc endEncoding];
                sample_src = tmp;
                src_lvl = 0;
                src_slice = 0;
            }
        }
    }
    if (!src_is_ms && (src_lvl != 0 || src_slice != 0 || sample_src.textureType != MTLTextureType2D)) {
        id<MTLTexture> view = [sample_src newTextureViewWithPixelFormat:sample_src.pixelFormat
                                                            textureType:MTLTextureType2D
                                                                 levels:NSMakeRange(src_lvl, 1)
                                                                 slices:NSMakeRange(src_slice, 1)];
        if (view) sample_src = view;
    }

    MTLScissorRect sc = {0, 0, dst_w, dst_h};
    if (g_mtl.scissor_enabled) {
        if (g_mtl.sc_w <= 0 || g_mtl.sc_h <= 0) return;
        int32_t scx = std::max(0, std::min<int32_t>(g_mtl.sc_x, static_cast<int32_t>(dst_w)));
        int32_t scy = std::max(0, std::min<int32_t>(g_mtl.sc_y, static_cast<int32_t>(dst_h)));
        int32_t scw = std::min<int32_t>(g_mtl.sc_w, static_cast<int32_t>(dst_w) - scx);
        int32_t sch = std::min<int32_t>(g_mtl.sc_h, static_cast<int32_t>(dst_h) - scy);
        if (scw <= 0 || sch <= 0) return;
        sc = {static_cast<NSUInteger>(scx), static_cast<NSUInteger>(scy),
              static_cast<NSUInteger>(scw), static_cast<NSUInteger>(sch)};
    }

    /* Both src_tex and dst_tex store GL bottom at row 0 (v=0) and GL top at row H-1 (v=1). */
    float sw = static_cast<float>(sample_src.width);
    float sh = static_cast<float>(sample_src.height);
    float u0 = sx0 / sw, u1 = sx1 / sw;
    float v0 = sy0 / sh, v1 = sy1 / sh;
    if (dx0 > dx1) std::swap(u0, u1);
    if (dy0 > dy1) std::swap(v0, v1);
    float rect[4] = {u0, v0, u1, v1};

    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture     = dst_tex;
    rpd.colorAttachments[0].level       = dst_lvl;
    rpd.colorAttachments[0].slice       = dst_slice;
    rpd.colorAttachments[0].loadAction  = MTLLoadActionLoad;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [g_mtl.cur_cmd renderCommandEncoderWithDescriptor:rpd];
    if (!enc) return;

    int32_t dmin_x = std::min(dx0, dx1), dmax_x = std::max(dx0, dx1);
    int32_t dmin_y = std::min(dy0, dy1), dmax_y = std::max(dy0, dy1);
    double vw = std::max(1, dmax_x - dmin_x);
    double vh = std::max(1, dmax_y - dmin_y);
    [enc setViewport:(MTLViewport){static_cast<double>(dmin_x), static_cast<double>(dmin_y), vw, vh, 0.0, 1.0}];
    [enc setScissorRect:sc];
    [enc setRenderPipelineState:pso];
    [enc setVertexBytes:rect length:sizeof(rect) atIndex:0];
    [enc setFragmentTexture:sample_src atIndex:0];
    if (!src_is_ms) {
        [enc setFragmentSamplerState:(filter == 0x2601u ? g_mtl.default_sampler : g_mtl.blit_sampler) atIndex:0];
    }
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [enc endEncoding];
}

static void mtl_glReadPixels(int32_t x, int32_t y, int32_t w, int32_t h,
                             uint32_t fmt, uint32_t type, void* data) {
    if (!data || w <= 0 || h <= 0) return;
    flush_pending_clears();
    end_render_encoder();
    ensure_frame_started();
    if (!g_mtl.cur_cmd) return;

    const bool want_depth = (fmt == 0x1902u /* GL_DEPTH_COMPONENT */);
    id<MTLTexture> src_tex = nil;
    NSUInteger src_lvl = 0, src_slice = 0;
    if (g_mtl.cur_read_fbo == 0) {
        src_tex = want_depth
            ? ensure_default_depth(static_cast<uint32_t>(g_mtl.width), static_cast<uint32_t>(g_mtl.height))
            : ensure_backbuffer_tex(static_cast<uint32_t>(g_mtl.width), static_cast<uint32_t>(g_mtl.height));
    } else {
        auto it = g_mtl.fbos.find(g_mtl.cur_read_fbo);
        if (it != g_mtl.fbos.end()) {
            if (want_depth) {
                src_tex   = resolve_attachment_tex(it->second->depth);
                src_lvl   = static_cast<NSUInteger>(it->second->depth.level);
                src_slice = it->second->depth.slice;
            } else {
                uint32_t rb = it->second->read_buf;
                if (rb == 0u /* GL_NONE */) return;
                uint32_t att_idx = (rb >= 0x8CE0u && rb < 0x8CE0u + kMaxColorAttachments) ? (rb - 0x8CE0u) : 0u;
                src_tex   = resolve_attachment_tex(it->second->color[att_idx], false, true);
                src_lvl   = static_cast<NSUInteger>(it->second->color[att_idx].level);
                src_slice = it->second->color[att_idx].slice;
            }
        }
    }
    if (!src_tex) return;

    /* Resolve MSAA source into a temporary single-sample 2D texture before readback. */
    if (src_tex.sampleCount > 1) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:src_tex.pixelFormat
                                                                                      width:src_tex.width
                                                                                     height:src_tex.height
                                                                                  mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> resolved = [g_mtl.device newTextureWithDescriptor:td];
        if (!resolved) return;
        MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        if (want_depth) {
            rpd.depthAttachment.texture            = src_tex;
            rpd.depthAttachment.loadAction         = MTLLoadActionLoad;
            rpd.depthAttachment.resolveTexture     = resolved;
            rpd.depthAttachment.depthResolveFilter = MTLMultisampleDepthResolveFilterSample0;
            rpd.depthAttachment.storeAction        = MTLStoreActionStoreAndMultisampleResolve;
        } else {
            rpd.colorAttachments[0].texture        = src_tex;
            rpd.colorAttachments[0].loadAction     = MTLLoadActionLoad;
            rpd.colorAttachments[0].resolveTexture = resolved;
            rpd.colorAttachments[0].storeAction    = MTLStoreActionStoreAndMultisampleResolve;
        }
        id<MTLRenderCommandEncoder> renc = [g_mtl.cur_cmd renderCommandEncoderWithDescriptor:rpd];
        if (renc) [renc endEncoding];
        src_tex = resolved;
        src_lvl = 0;
        src_slice = 0;
    }

    const int32_t tex_w = std::max<int32_t>(1, static_cast<int32_t>(src_tex.width >> src_lvl));
    const int32_t tex_h = std::max<int32_t>(1, static_cast<int32_t>(src_tex.height >> src_lvl));
    const int32_t rx0 = std::max(0, x);
    const int32_t ry0 = std::max(0, y);
    const int32_t rx1 = std::min(tex_w, x + w);
    const int32_t ry1 = std::min(tex_h, y + h);
    const int32_t rw  = rx1 - rx0;
    const int32_t rh  = ry1 - ry0;
    if (rw <= 0 || rh <= 0) return;

    const MTLPixelFormat sfmt = src_tex.pixelFormat;
    const size_t src_bpp = (sfmt == MTLPixelFormatDepth32Float_Stencil8) ? 4u : bytes_per_pixel_or_block(sfmt);
    const size_t src_bpr = ((static_cast<size_t>(rw) * src_bpp) + 15u) & ~static_cast<size_t>(15u);
    const size_t buf_sz  = src_bpr * static_cast<size_t>(rh);
    id<MTLBuffer> read_buf = [g_mtl.device newBufferWithLength:buf_sz options:MTLResourceStorageModeShared];
    if (!read_buf) return;

    id<MTLBlitCommandEncoder> bc = [g_mtl.cur_cmd blitCommandEncoder];
    if (!bc) return;
    MTLBlitOption blit_opts = (sfmt == MTLPixelFormatDepth32Float_Stencil8)
                                  ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone;
    [bc copyFromTexture:src_tex
            sourceSlice:src_slice
            sourceLevel:src_lvl
           sourceOrigin:MTLOriginMake(static_cast<NSUInteger>(rx0), static_cast<NSUInteger>(ry0), 0)
             sourceSize:MTLSizeMake(static_cast<NSUInteger>(rw), static_cast<NSUInteger>(rh), 1)
               toBuffer:read_buf
      destinationOffset:0
 destinationBytesPerRow:src_bpr
destinationBytesPerImage:buf_sz
                options:blit_opts];
    [bc endEncoding];

    [g_mtl.cur_cmd commit];
    [g_mtl.cur_cmd waitUntilCompleted];
    g_mtl.cur_cmd = [g_mtl.queue commandBuffer];

    const size_t dst_ch = (fmt == 0x1903u || fmt == 0x1902u) ? 1u :
                          (fmt == 0x8227u) ? 2u :
                          (fmt == 0x1907u || fmt == 0x80E0u) ? 3u : 4u;
    const size_t dst_comp_sz = (type == 0x1406u) ? 4u : (type == 0x140Bu || type == 0x1403u) ? 2u : 1u;
    const size_t raw_dst_bpr = static_cast<size_t>(w) * dst_ch * dst_comp_sz;
    const size_t palign = static_cast<size_t>(tl_bind().pack_alignment > 0 ? tl_bind().pack_alignment : 4);
    const size_t dst_bpr = (raw_dst_bpr + palign - 1u) & ~(palign - 1u);
    const bool dst_swap_rb = (fmt == 0x80E0u || fmt == 0x80E1u);
    const uint8_t* src_base = static_cast<const uint8_t*>(read_buf.contents);
    uint8_t* dst_base = static_cast<uint8_t*>(data);

    auto clamp01 = [](float v) -> float { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };
    for (int32_t row = 0; row < rh; row++) {
        const uint8_t* srow = src_base + static_cast<size_t>(row) * src_bpr;
        uint8_t* drow = dst_base + static_cast<size_t>(ry0 - y + row) * dst_bpr
                                 + static_cast<size_t>(rx0 - x) * dst_ch * dst_comp_sz;
        for (int32_t col = 0; col < rw; col++) {
            float rgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            const uint8_t* sp = srow + static_cast<size_t>(col) * src_bpp;
            switch (sfmt) {
                case MTLPixelFormatRGBA8Unorm:
                case MTLPixelFormatRGBA8Unorm_sRGB:
                    rgba[0] = sp[0] / 255.0f; rgba[1] = sp[1] / 255.0f;
                    rgba[2] = sp[2] / 255.0f; rgba[3] = sp[3] / 255.0f; break;
                case MTLPixelFormatBGRA8Unorm:
                    rgba[0] = sp[2] / 255.0f; rgba[1] = sp[1] / 255.0f;
                    rgba[2] = sp[0] / 255.0f; rgba[3] = sp[3] / 255.0f; break;
                case MTLPixelFormatR8Unorm:
                    rgba[0] = sp[0] / 255.0f; break;
                case MTLPixelFormatRG8Unorm:
                    rgba[0] = sp[0] / 255.0f; rgba[1] = sp[1] / 255.0f; break;
                case MTLPixelFormatR16Float: {
                    const uint16_t* hp = reinterpret_cast<const uint16_t*>(sp);
                    rgba[0] = f16_to_f32(hp[0]); break;
                }
                case MTLPixelFormatRG16Float: {
                    const uint16_t* hp = reinterpret_cast<const uint16_t*>(sp);
                    rgba[0] = f16_to_f32(hp[0]); rgba[1] = f16_to_f32(hp[1]); break;
                }
                case MTLPixelFormatRGBA16Float: {
                    const uint16_t* hp = reinterpret_cast<const uint16_t*>(sp);
                    rgba[0] = f16_to_f32(hp[0]); rgba[1] = f16_to_f32(hp[1]);
                    rgba[2] = f16_to_f32(hp[2]); rgba[3] = f16_to_f32(hp[3]); break;
                }
                case MTLPixelFormatR32Float:
                case MTLPixelFormatDepth32Float:
                case MTLPixelFormatDepth32Float_Stencil8:
                    rgba[0] = *reinterpret_cast<const float*>(sp); break;
                case MTLPixelFormatRG32Float: {
                    const float* fp = reinterpret_cast<const float*>(sp);
                    rgba[0] = fp[0]; rgba[1] = fp[1]; break;
                }
                case MTLPixelFormatRGBA32Float: {
                    const float* fp = reinterpret_cast<const float*>(sp);
                    rgba[0] = fp[0]; rgba[1] = fp[1]; rgba[2] = fp[2]; rgba[3] = fp[3]; break;
                }
                default:
                    rgba[0] = sp[0] / 255.0f; rgba[1] = sp[1] / 255.0f;
                    rgba[2] = sp[2] / 255.0f; rgba[3] = sp[3] / 255.0f; break;
            }
            if (dst_swap_rb) std::swap(rgba[0], rgba[2]);
            uint8_t* dp = drow + static_cast<size_t>(col) * dst_ch * dst_comp_sz;
            if (type == 0x1406u) {
                float* df = reinterpret_cast<float*>(dp);
                for (size_t c = 0; c < dst_ch; c++) df[c] = rgba[c];
            } else if (type == 0x140Bu) {
                uint16_t* dh = reinterpret_cast<uint16_t*>(dp);
                for (size_t c = 0; c < dst_ch; c++) dh[c] = f32_to_f16(rgba[c]);
            } else if (type == 0x1403u) {
                uint16_t* du = reinterpret_cast<uint16_t*>(dp);
                for (size_t c = 0; c < dst_ch; c++) du[c] = static_cast<uint16_t>(clamp01(rgba[c]) * 65535.0f + 0.5f);
            } else {
                for (size_t c = 0; c < dst_ch; c++) dp[c] = static_cast<uint8_t>(clamp01(rgba[c]) * 255.0f + 0.5f);
            }
        }
    }
}

/* ---- Shaders & Programs (with link-time location remapping) -------------- */

static id<MTLLibrary> compile_msl_cached(const char* msl_src, std::string& err_out) {
    uint64_t h = fnv1a_bytes(msl_src, strlen(msl_src));
    {
        std::lock_guard<std::mutex> lk(g_mtl.lib_cache_mtx);
        auto it = g_mtl.lib_cache.find(h);
        if (it != g_mtl.lib_cache.end()) return it->second;
    }

    MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
    opts.languageVersion = MTLLanguageVersion2_4;
    opts.fastMathEnabled = NO;
    NSError* err = nil;
    NSString* ns = [NSString stringWithUTF8String:msl_src];
    id<MTLLibrary> lib = [g_mtl.device newLibraryWithSource:ns options:opts error:&err];
    if (!lib) {
        err_out = err ? err.localizedDescription.UTF8String : "newLibraryWithSource failed";
        return nil;
    }
    {
        std::lock_guard<std::mutex> lk(g_mtl.lib_cache_mtx);
        auto it = g_mtl.lib_cache.find(h);
        if (it != g_mtl.lib_cache.end()) return it->second;
        g_mtl.lib_cache[h] = lib;
    }
    return lib;
}

static uint32_t mtl_glCreateShader(uint32_t type) {
    uint32_t id = g_mtl.next_id++;
    auto* s = new MetalShaderObj();
    s->gl_type = type;
    g_mtl.shaders[id] = s;
    return id;
}

static void mtl_glShaderSource(uint32_t shader, int32_t count,
                               const char* const* strings, const int32_t* lengths) {
    auto it = g_mtl.shaders.find(shader);
    if (it == g_mtl.shaders.end() || !strings || count <= 0) return;
    std::string combined;
    for (int32_t i = 0; i < count; i++) {
        if (!strings[i]) continue;
        if (lengths && lengths[i] >= 0) combined.append(strings[i], static_cast<size_t>(lengths[i]));
        else combined.append(strings[i]);
    }
    it->second->glsl_src = std::move(combined);
}

static void mtl_glCompileShader(uint32_t shader) {
    auto it = g_mtl.shaders.find(shader);
    if (it == g_mtl.shaders.end()) return;
    it->second->compiled = !it->second->glsl_src.empty();
}

static void mtl_glGetShaderiv(uint32_t shader, uint32_t pname, int32_t* params) {
    if (!params) return;
    auto it = g_mtl.shaders.find(shader);
    if (it == g_mtl.shaders.end()) { *params = 0; return; }
    if (pname == 0x8B81u) *params = it->second->compiled ? 1 : 0;
    else if (pname == 0x8B84u) *params = static_cast<int32_t>(it->second->info_log.size() + 1);
    else *params = 0;
}

static void mtl_glGetShaderInfoLog(uint32_t shader, int32_t max_len, int32_t* length, char* log) {
    auto it = g_mtl.shaders.find(shader);
    const std::string& msg = (it != g_mtl.shaders.end()) ? it->second->info_log : std::string();
    if (log && max_len > 0) {
        int32_t n = snprintf(log, static_cast<size_t>(max_len), "%s", msg.c_str());
        if (length) *length = (n < max_len) ? n : (max_len - 1);
    } else if (length) *length = 0;
}

static void mtl_glGetShaderSource(uint32_t shader, int32_t buf_size, int32_t* length, char* source) {
    auto it = g_mtl.shaders.find(shader);
    const std::string& src_str = (it != g_mtl.shaders.end() && it->second) ? it->second->glsl_src : std::string();
    if (source && buf_size > 0) {
        int32_t n = snprintf(source, static_cast<size_t>(buf_size), "%s", src_str.c_str());
        if (length) *length = (n < buf_size) ? n : (buf_size - 1);
    } else if (length) {
        *length = static_cast<int32_t>(src_str.size());
    }
}

static void mtl_glDeleteShader(uint32_t shader) {
    auto it = g_mtl.shaders.find(shader);
    if (it == g_mtl.shaders.end()) return;
    delete it->second;
    g_mtl.shaders.erase(it);
}

static uint32_t mtl_glCreateProgram(void) {
    uint32_t id = g_mtl.next_id++;
    g_mtl.programs[id] = new MetalProgramObj();
    return id;
}

static void mtl_glAttachShader(uint32_t prog, uint32_t shader) {
    auto pit = g_mtl.programs.find(prog);
    auto sit = g_mtl.shaders.find(shader);
    if (pit == g_mtl.programs.end() || sit == g_mtl.shaders.end()) return;
    if (sit->second->gl_type == 0x8B31u) pit->second->vert_shader = shader;
    else if (sit->second->gl_type == 0x8B30u) pit->second->frag_shader = shader;
}

static void mtl_glBindAttribLocation(uint32_t prog, uint32_t idx, const char* name) {
    auto pit = g_mtl.programs.find(prog);
    if (pit == g_mtl.programs.end() || !name) return;
    pit->second->attrib_binds[name] = idx;
}

static void mtl_glBindFragDataLocation(uint32_t prog, uint32_t color, const char* name) {
    auto pit = g_mtl.programs.find(prog);
    if (pit == g_mtl.programs.end() || !name) return;
    pit->second->fragdata_binds[name] = color;
}

static MslCacheKey compute_msl_cache_key(
    const std::string& vert_glsl,
    const std::string& frag_glsl,
    const std::unordered_map<std::string, uint32_t>& attrib_binds,
    const std::unordered_map<std::string, uint32_t>& fragdata_binds) {
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 0x84222325CBF29CE4ULL;
    auto mix_bytes = [&](const void* ptr, size_t n) {
        h1 = fnv1a_bytes(ptr, n, h1);
        const uint8_t* b = static_cast<const uint8_t*>(ptr);
        for (size_t i = 0; i < n; i++) {
            h2 ^= static_cast<uint64_t>(b[i]);
            h2 *= 0x100000001B3ULL;
            h2 ^= (h2 >> 33);
        }
    };
    auto mix_u64 = [&](uint64_t v) { mix_bytes(&v, sizeof(v)); };

    mix_u64(vert_glsl.size());
    mix_bytes(vert_glsl.data(), vert_glsl.size());
    mix_u64(0x5645525446524147ULL);
    mix_u64(frag_glsl.size());
    mix_bytes(frag_glsl.data(), frag_glsl.size());

    std::vector<std::pair<std::string, uint32_t>> sorted_a(attrib_binds.begin(), attrib_binds.end());
    std::sort(sorted_a.begin(), sorted_a.end());
    mix_u64(sorted_a.size());
    for (const auto& kv : sorted_a) {
        mix_u64(kv.first.size());
        mix_bytes(kv.first.data(), kv.first.size());
        mix_u64(kv.second);
    }

    std::vector<std::pair<std::string, uint32_t>> sorted_f(fragdata_binds.begin(), fragdata_binds.end());
    std::sort(sorted_f.begin(), sorted_f.end());
    mix_u64(sorted_f.size());
    for (const auto& kv : sorted_f) {
        mix_u64(kv.first.size());
        mix_bytes(kv.first.data(), kv.first.size());
        mix_u64(kv.second);
    }
    return {h1, h2};
}

static void populate_translated_from_cache(const CachedTranslatedStage& src, BsGfxTranslatedShader& dst) {
    memset(&dst, 0, sizeof(dst));
    dst.ok = true;
    dst.msl_source = strdup(src.msl_source.c_str());
    dst.attrib_count  = src.attrib_count;
    dst.output_count  = src.output_count;
    dst.ubo_count     = src.ubo_count;
    dst.sampler_count = src.sampler_count;
    if (src.attrib_count  > 0) memcpy(dst.attribs,  src.attribs,  sizeof(BsGfxShaderBinding) * src.attrib_count);
    if (src.output_count  > 0) memcpy(dst.outputs,  src.outputs,  sizeof(BsGfxShaderBinding) * src.output_count);
    if (src.ubo_count     > 0) memcpy(dst.ubos,     src.ubos,     sizeof(BsGfxShaderBinding) * src.ubo_count);
    if (src.sampler_count > 0) memcpy(dst.samplers, src.samplers, sizeof(BsGfxShaderBinding) * src.sampler_count);
}

static void capture_translated_for_cache(const BsGfxTranslatedShader& src, CachedTranslatedStage& dst) {
    dst.msl_source    = src.msl_source ? src.msl_source : "";
    dst.attrib_count  = std::min<uint32_t>(src.attrib_count,  BS_GFX_MAX_REFLECT_ATTRIBS);
    dst.output_count  = std::min<uint32_t>(src.output_count,  BS_GFX_MAX_REFLECT_OUTPUTS);
    dst.ubo_count     = std::min<uint32_t>(src.ubo_count,     BS_GFX_MAX_REFLECT_UBOS);
    dst.sampler_count = std::min<uint32_t>(src.sampler_count, BS_GFX_MAX_REFLECT_SAMPLERS);
    if (dst.attrib_count  > 0) memcpy(dst.attribs,  src.attribs,  sizeof(BsGfxShaderBinding) * dst.attrib_count);
    if (dst.output_count  > 0) memcpy(dst.outputs,  src.outputs,  sizeof(BsGfxShaderBinding) * dst.output_count);
    if (dst.ubo_count     > 0) memcpy(dst.ubos,     src.ubos,     sizeof(BsGfxShaderBinding) * dst.ubo_count);
    if (dst.sampler_count > 0) memcpy(dst.samplers, src.samplers, sizeof(BsGfxShaderBinding) * dst.sampler_count);
}

static void mtl_glLinkProgram(uint32_t prog) {
    auto pit = g_mtl.programs.find(prog);
    if (pit == g_mtl.programs.end()) return;
    MetalProgramObj* p = pit->second;
    auto vit = g_mtl.shaders.find(p->vert_shader);
    auto fit = g_mtl.shaders.find(p->frag_shader);
    if (vit == g_mtl.shaders.end() || fit == g_mtl.shaders.end()) {
        p->linked = false;
        p->info_log = "missing vertex or fragment shader";
        return;
    }

    bs_gfx_translated_shader_free(&p->vert_trans);
    bs_gfx_translated_shader_free(&p->frag_trans);

    MslCacheKey cache_key = compute_msl_cache_key(
        vit->second->glsl_src, fit->second->glsl_src, p->attrib_binds, p->fragdata_binds);
    p->cache_h1 = cache_key.h1;
    p->cache_h2 = cache_key.h2;
    auto cit = g_mtl.msl_cache.find(cache_key);
    if (cit != g_mtl.msl_cache.end()) {
        populate_translated_from_cache(cit->second.vert, p->vert_trans);
        populate_translated_from_cache(cit->second.frag, p->frag_trans);
        g_mtl.msl_cache_hits++;
    } else {
        std::vector<BsGfxLocationOverride> v_ov, f_ov;
        for (const auto& kv : p->attrib_binds)   v_ov.push_back({kv.first.c_str(), kv.second});
        for (const auto& kv : p->fragdata_binds) f_ov.push_back({kv.first.c_str(), kv.second});

        /* Link vertex + fragment in one glslang program so inter-stage varyings
         * match by name, with fixup_clipspace=true and flip_vert_y=true. */
        if (!bs_gfx_translate_program_glsl_to_msl(vit->second->glsl_src.c_str(),
                                                  fit->second->glsl_src.c_str(),
                                                  true, true, true,
                                                  v_ov.data(), static_cast<uint32_t>(v_ov.size()),
                                                  f_ov.data(), static_cast<uint32_t>(f_ov.size()),
                                                  &p->vert_trans, &p->frag_trans)) {
            p->linked = false;
            p->info_log = p->vert_trans.error_log[0] ? p->vert_trans.error_log : p->frag_trans.error_log;
            g_mtl.shader_trans_fails++;
            if (g_mtl.shader_trans_fails <= 25u) {
                fprintf(stderr, "[metal] shader-translate-fail prog=%u: %s\n", prog, p->info_log.c_str());
            }
            return;
        }
        CachedProgramTranslation entry;
        capture_translated_for_cache(p->vert_trans, entry.vert);
        capture_translated_for_cache(p->frag_trans, entry.frag);
        g_mtl.msl_cache.emplace(cache_key, std::move(entry));
        g_mtl.msl_cache_dirty = true;
        g_mtl.msl_cache_misses++;
        g_mtl.msl_cache_unsaved++;
    }

    @autoreleasepool {
        std::string err;
        id<MTLLibrary> vlib = compile_msl_cached(p->vert_trans.msl_source, err);
        if (!vlib) {
            p->linked = false;
            p->info_log = err;
            g_mtl.msl_compile_fails++;
            if (g_mtl.msl_compile_fails <= 25u) {
                fprintf(stderr, "[metal] msl-compile-fail prog=%u stage=vert: %s\n", prog, err.c_str());
            }
            return;
        }
        id<MTLLibrary> flib = compile_msl_cached(p->frag_trans.msl_source, err);
        if (!flib) {
            p->linked = false;
            p->info_log = err;
            g_mtl.msl_compile_fails++;
            if (g_mtl.msl_compile_fails <= 25u) {
                fprintf(stderr, "[metal] msl-compile-fail prog=%u stage=frag: %s\n", prog, err.c_str());
            }
            return;
        }
        p->vert_fn = [vlib newFunctionWithName:@"main0"];
        p->frag_fn = [flib newFunctionWithName:@"main0"];
        p->linked  = (p->vert_fn != nil && p->frag_fn != nil);
    }

    /* Deduplicate UBOs and samplers by name across VS+FS so glUniformBlockBinding
     * and glUniform1i update both stages when both reference the same block/sampler. */
    p->ubos.clear();
    p->samplers.clear();
    auto add_ubo = [&](const char* name, bool is_vert, uint32_t slot) {
        for (auto& u : p->ubos) {
            if (u.name == name) {
                if (is_vert) u.vert_slot = static_cast<int32_t>(slot);
                else         u.frag_slot = static_cast<int32_t>(slot);
                return;
            }
        }
        MetalUboRef ref;
        ref.name      = name;
        ref.vert_slot = is_vert ? static_cast<int32_t>(slot) : -1;
        ref.frag_slot = is_vert ? -1 : static_cast<int32_t>(slot);
        ref.gl_bind   = 0;
        p->ubos.push_back(std::move(ref));
    };
    auto add_sampler = [&](const char* name, bool is_vert, uint32_t slot, uint32_t dim) {
        for (auto& s : p->samplers) {
            if (s.name == name) {
                if (is_vert) s.vert_slot = static_cast<int32_t>(slot);
                else         s.frag_slot = static_cast<int32_t>(slot);
                return;
            }
        }
        MetalSamplerRef ref;
        ref.name      = name;
        ref.vert_slot = is_vert ? static_cast<int32_t>(slot) : -1;
        ref.frag_slot = is_vert ? -1 : static_cast<int32_t>(slot);
        ref.tex_unit  = 0;
        ref.dim       = dim;
        p->samplers.push_back(std::move(ref));
    };
    for (uint32_t i = 0; i < p->vert_trans.ubo_count; i++) {
        add_ubo(p->vert_trans.ubos[i].name, true, p->vert_trans.ubos[i].binding);
    }
    for (uint32_t i = 0; i < p->frag_trans.ubo_count; i++) {
        add_ubo(p->frag_trans.ubos[i].name, false, p->frag_trans.ubos[i].binding);
    }
    for (uint32_t i = 0; i < p->frag_trans.sampler_count; i++) {
        add_sampler(p->frag_trans.samplers[i].name, false,
                    p->frag_trans.samplers[i].binding, p->frag_trans.samplers[i].dim);
    }
    for (uint32_t i = 0; i < p->vert_trans.sampler_count; i++) {
        add_sampler(p->vert_trans.samplers[i].name, true,
                    p->vert_trans.samplers[i].binding, p->vert_trans.samplers[i].dim);
    }
}

static void mtl_glValidateProgram(uint32_t prog) { (void)prog; }

static void mtl_glGetProgramiv(uint32_t prog, uint32_t pname, int32_t* params) {
    if (!params) return;
    auto pit = g_mtl.programs.find(prog);
    if (pit == g_mtl.programs.end()) { *params = 0; return; }
    if (pname == 0x8B82u || pname == 0x8B83u) *params = pit->second->linked ? 1 : 0;
    else if (pname == 0x8B84u) *params = static_cast<int32_t>(pit->second->info_log.size() + 1);
    else *params = 0;
}

static void mtl_glGetProgramInfoLog(uint32_t prog, int32_t max_len, int32_t* length, char* log) {
    auto pit = g_mtl.programs.find(prog);
    const std::string& msg = (pit != g_mtl.programs.end()) ? pit->second->info_log : std::string();
    if (log && max_len > 0) {
        int32_t n = snprintf(log, static_cast<size_t>(max_len), "%s", msg.c_str());
        if (length) *length = (n < max_len) ? n : (max_len - 1);
    } else if (length) *length = 0;
}

static void mtl_glDeleteProgram(uint32_t prog) {
    auto pit = g_mtl.programs.find(prog);
    if (pit == g_mtl.programs.end()) return;
    delete pit->second;
    g_mtl.programs.erase(pit);
}

static void mtl_glUseProgram(uint32_t prog) { g_mtl.cur_program = prog; }

static int32_t mtl_glGetAttribLocation(uint32_t prog, const char* name) {
    auto pit = g_mtl.programs.find(prog);
    if (pit == g_mtl.programs.end() || !name) return -1;
    for (uint32_t i = 0; i < pit->second->vert_trans.attrib_count; i++) {
        if (strcmp(pit->second->vert_trans.attribs[i].name, name) == 0) {
            return static_cast<int32_t>(pit->second->vert_trans.attribs[i].binding);
        }
    }
    return -1;
}

static int32_t mtl_glGetUniformLocation(uint32_t prog, const char* name) {
    auto pit = g_mtl.programs.find(prog);
    if (pit == g_mtl.programs.end() || !name) return -1;
    for (size_t i = 0; i < pit->second->samplers.size(); i++) {
        if (pit->second->samplers[i].name == name) return static_cast<int32_t>(i);
    }
    return -1;
}

static uint32_t mtl_glGetUniformBlockIndex(uint32_t prog, const char* name) {
    auto pit = g_mtl.programs.find(prog);
    if (pit == g_mtl.programs.end() || !name) return 0xFFFFFFFFu;
    for (size_t i = 0; i < pit->second->ubos.size(); i++) {
        if (pit->second->ubos[i].name == name) return static_cast<uint32_t>(i);
    }
    return 0xFFFFFFFFu;
}

static void mtl_glUniformBlockBinding(uint32_t prog, uint32_t block_idx, uint32_t binding_point) {
    auto pit = g_mtl.programs.find(prog);
    if (pit == g_mtl.programs.end() || block_idx >= pit->second->ubos.size()) return;
    pit->second->ubos[block_idx].gl_bind = binding_point;
}

static void mtl_glUniform1i(int32_t loc, int32_t v0) {
    auto pit = g_mtl.programs.find(g_mtl.cur_program);
    if (pit == g_mtl.programs.end() || loc < 0 || static_cast<size_t>(loc) >= pit->second->samplers.size()) return;
    pit->second->samplers[static_cast<size_t>(loc)].tex_unit = v0;
}

static void mtl_glUniform1iv(int32_t loc, int32_t count, const int32_t* value) {
    if (!value || count <= 0 || loc < 0) return;
    auto pit = g_mtl.programs.find(g_mtl.cur_program);
    if (pit == g_mtl.programs.end()) return;
    for (int32_t i = 0; i < count; i++) {
        size_t idx = static_cast<size_t>(loc + i);
        if (idx < pit->second->samplers.size()) {
            pit->second->samplers[idx].tex_unit = value[i];
        }
    }
}

static void mtl_glUniform1fv(int32_t loc, int32_t count, const float* value)   { (void)loc; (void)count; (void)value; }
static void mtl_glUniform2fv(int32_t loc, int32_t count, const float* value)   { (void)loc; (void)count; (void)value; }
static void mtl_glUniform3fv(int32_t loc, int32_t count, const float* value)   { (void)loc; (void)count; (void)value; }
static void mtl_glUniform4fv(int32_t loc, int32_t count, const float* value)   { (void)loc; (void)count; (void)value; }
static void mtl_glUniform2iv(int32_t loc, int32_t count, const int32_t* value) { (void)loc; (void)count; (void)value; }
static void mtl_glUniform3iv(int32_t loc, int32_t count, const int32_t* value) { (void)loc; (void)count; (void)value; }
static void mtl_glUniform4iv(int32_t loc, int32_t count, const int32_t* value) { (void)loc; (void)count; (void)value; }
static void mtl_glUniformMatrix2fv(int32_t loc, int32_t count, uint8_t transp, const float* value) { (void)loc; (void)count; (void)transp; (void)value; }
static void mtl_glUniformMatrix3fv(int32_t loc, int32_t count, uint8_t transp, const float* value) { (void)loc; (void)count; (void)transp; (void)value; }
static void mtl_glUniformMatrix4fv(int32_t loc, int32_t count, uint8_t transp, const float* value) { (void)loc; (void)count; (void)transp; (void)value; }

static void mtl_glGetAttachedShaders(uint32_t prog, int32_t max_count, int32_t* count, uint32_t* shaders) {
    int32_t n = 0;
    auto pit = g_mtl.programs.find(prog);
    if (pit != g_mtl.programs.end() && pit->second) {
        if (pit->second->vert_shader != 0u && n < max_count) {
            if (shaders) shaders[n] = pit->second->vert_shader;
            n++;
        }
        if (pit->second->frag_shader != 0u && n < max_count) {
            if (shaders) shaders[n] = pit->second->frag_shader;
            n++;
        }
    }
    if (count) *count = n;
}

static void mtl_glGetActiveUniformBlockName(uint32_t prog, uint32_t block_idx,
                                            int32_t buf_size, int32_t* length, char* name_out) {
    auto pit = g_mtl.programs.find(prog);
    if (pit == g_mtl.programs.end() || !pit->second || block_idx >= pit->second->ubos.size()) {
        if (length) *length = 0;
        if (name_out && buf_size > 0) name_out[0] = '\0';
        return;
    }
    const std::string& nm = pit->second->ubos[block_idx].name;
    if (name_out && buf_size > 0) {
        int32_t n = snprintf(name_out, static_cast<size_t>(buf_size), "%s", nm.c_str());
        if (length) *length = (n < buf_size) ? n : (buf_size - 1);
    } else if (length) {
        *length = static_cast<int32_t>(nm.size());
    }
}

static void mtl_glGetActiveUniformBlockiv(uint32_t prog, uint32_t block_idx,
                                          uint32_t pname, int32_t* params) {
    if (!params) return;
    auto pit = g_mtl.programs.find(prog);
    if (pit == g_mtl.programs.end() || !pit->second || block_idx >= pit->second->ubos.size()) {
        *params = 0;
        return;
    }
    const MetalUboRef& u = pit->second->ubos[block_idx];
    switch (pname) {
        case 0x8A3Fu: *params = static_cast<int32_t>(u.gl_bind); break;                 /* GL_UNIFORM_BLOCK_BINDING */
        case 0x8A40u: *params = 4096; break;                                             /* GL_UNIFORM_BLOCK_DATA_SIZE */
        case 0x8A41u: *params = static_cast<int32_t>(u.name.size() + 1); break;          /* GL_UNIFORM_BLOCK_NAME_LENGTH */
        case 0x8A42u: *params = 1; break;                                                /* GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS */
        case 0x8A44u: *params = (u.vert_slot >= 0) ? 1 : 0; break;                       /* GL_UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER */
        case 0x8A46u: *params = (u.frag_slot >= 0) ? 1 : 0; break;                       /* GL_UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER */
        default:      *params = 0; break;
    }
}

static void mtl_glTransformFeedbackVaryings(uint32_t prog, int32_t count,
                                            const char* const* varyings, uint32_t buffer_mode) {
    (void)prog; (void)count; (void)varyings; (void)buffer_mode;
}

/* Legacy fixed-function GL 1.x imports present in binary symbol table (no-ops in core profile) */
static void mtl_glLegacyNoop0(void) {}
static void mtl_glLegacyNoop1u(uint32_t a) { (void)a; }
static void mtl_glLegacyNoop1p(const void* a) { (void)a; }
static void mtl_glLegacyNoop2u(uint32_t a, uint32_t b) { (void)a; (void)b; }
static void mtl_glLegacyNoop2f(float a, float b) { (void)a; (void)b; }
static void mtl_glLegacyNoop1u1f(uint32_t a, float b) { (void)a; (void)b; }
static void mtl_glLegacyNoop1u1i(uint32_t a, int32_t b) { (void)a; (void)b; }
static void mtl_glLegacyNoop1u1p(uint32_t a, const void* b) { (void)a; (void)b; }
static void mtl_glLegacyNoop2u1f(uint32_t a, uint32_t b, float c) { (void)a; (void)b; (void)c; }
static void mtl_glLegacyNoop2u1p(uint32_t a, uint32_t b, const void* c) { (void)a; (void)b; (void)c; }

/* ---- Draw Calls ---------------------------------------------------------- */

static void capture_log_draw(const char* kind, uint32_t mode, int32_t count,
                             int32_t inst_count, int32_t base_vertex, const MetalProgramObj* prog) {
    if (!g_mtl.capture_fp || !prog) return;
    const uint32_t idx = g_mtl.capture_draw_idx++;
    uint32_t att_ids[4] = {0, 0, 0, 0};
    uint32_t att_d = 0;
    if (g_mtl.cur_draw_fbo != 0) {
        auto fit = g_mtl.fbos.find(g_mtl.cur_draw_fbo);
        if (fit != g_mtl.fbos.end() && fit->second) {
            const MetalFboObj* fbo = fit->second;
            uint32_t db_cnt = std::min(fbo->draw_buf_count, 4u);
            for (uint32_t i = 0; i < db_cnt; i++) {
                uint32_t db = fbo->draw_bufs[i];
                if (db == 0u) continue;
                uint32_t ai = (db >= 0x8CE0u && db < 0x8CE0u + kMaxColorAttachments) ? (db - 0x8CE0u) : i;
                att_ids[i] = fbo->color[ai].id;
            }
            att_d = fbo->depth.id;
        }
    }
    fprintf(g_mtl.capture_fp,
            "#%04u %s mode=0x%x cnt=%d inst=%d bv=%d fbo=%u att=[%u,%u,%u,%u d=%u] rt=%ux%u msaa=%u "
            "fmts=[%lu,%lu,%lu,%lu d=%lu] vp=(%d,%d,%d,%d) sc=%d(%d,%d,%d,%d) "
            "prog=%u hash=%016llx_%016llx "
            "blend0=%d(%x/%x) cmask0=0x%x depth=(t=%d w=%d f=0x%x) stenc=(t=%d m=0x%x) "
            "cull=(%d m=0x%x ff=0x%x) srgb=%d\n",
            idx, kind, mode, count, inst_count, base_vertex,
            g_mtl.cur_draw_fbo, att_ids[0], att_ids[1], att_ids[2], att_ids[3], att_d,
            g_mtl.enc_rt_w, g_mtl.enc_rt_h, g_mtl.enc_sample_count,
            static_cast<unsigned long>(g_mtl.enc_color_fmts[0]),
            static_cast<unsigned long>(g_mtl.enc_color_fmts[1]),
            static_cast<unsigned long>(g_mtl.enc_color_fmts[2]),
            static_cast<unsigned long>(g_mtl.enc_color_fmts[3]),
            static_cast<unsigned long>(g_mtl.enc_depth_fmt),
            g_mtl.vp_x, g_mtl.vp_y, g_mtl.vp_w, g_mtl.vp_h,
            g_mtl.scissor_enabled ? 1 : 0, g_mtl.sc_x, g_mtl.sc_y, g_mtl.sc_w, g_mtl.sc_h,
            g_mtl.cur_program,
            static_cast<unsigned long long>(prog->cache_h1),
            static_cast<unsigned long long>(prog->cache_h2),
            g_mtl.blend_enabled[0] ? 1 : 0, g_mtl.blend_src_rgb[0], g_mtl.blend_dst_rgb[0],
            static_cast<unsigned>(g_mtl.color_mask[0] & 0xFu),
            g_mtl.depth_test ? 1 : 0, g_mtl.depth_write ? 1 : 0, g_mtl.depth_func,
            g_mtl.stencil_test ? 1 : 0, g_mtl.stencil_mask & 0xFFu,
            g_mtl.cull_enabled ? 1 : 0, g_mtl.cull_mode, g_mtl.front_face,
            g_mtl.framebuffer_srgb ? 1 : 0);
    for (const auto& s : prog->samplers) {
        uint32_t unit = (s.tex_unit >= 0 && s.tex_unit < static_cast<int32_t>(kMaxTextureUnits))
                            ? static_cast<uint32_t>(s.tex_unit) : 0u;
        uint32_t tid = 0;
        if (s.dim == BS_GFX_SAMPLER_CUBE)          tid = tl_bind().bound_tex_cube[unit];
        else if (s.dim == BS_GFX_SAMPLER_3D)       tid = tl_bind().bound_tex_3d[unit];
        else if (s.dim == BS_GFX_SAMPLER_2D_ARRAY) tid = tl_bind().bound_tex_2d_array[unit];
        else if (s.dim == BS_GFX_SAMPLER_2D_MS)    tid = tl_bind().bound_tex_2d_ms[unit];
        else if (s.dim == BS_GFX_SAMPLER_BUFFER)   tid = tl_bind().bound_tex_buf[unit];
        else                                       tid = tl_bind().bound_tex_2d[unit];
        std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
        auto tit = (tid != 0) ? g_mtl.textures.find(tid) : g_mtl.textures.end();
        if (tit != g_mtl.textures.end() && tit->second) {
            const MetalTextureObj* t = tit->second;
            uint32_t min_up = 0u, max_up = 0u;
            if (t->uploaded_mip_mask != 0u) {
                min_up = static_cast<uint32_t>(__builtin_ctz(t->uploaded_mip_mask));
                uint32_t m = min_up;
                while (m + 1u < t->mip_levels && (t->uploaded_mip_mask & (1u << (m + 1u))) != 0u) m++;
                max_up = m;
            } else {
                max_up = t->max_uploaded_mip;
            }
            const bool is_fb = (!t->tex || (t->uploaded_mip_mask == 0u && !t->is_render_target && t->tex_type != MTLTextureTypeTextureBuffer));
            fprintf(g_mtl.capture_fp,
                    "  tex[u=%u %s] id=%u %ux%u fmt=%lu rt=%d mips=%u mask=0x%x lod=[%u..%u]%s\n",
                    unit, s.name.c_str(), tid, t->width, t->height,
                    static_cast<unsigned long>(t->format),
                    t->is_render_target ? 1 : 0, t->mip_levels,
                    t->uploaded_mip_mask, min_up, max_up,
                    is_fb ? " FALLBACK" : "");
        } else {
            fprintf(g_mtl.capture_fp, "  tex[u=%u %s] id=%u (unbound)\n", unit, s.name.c_str(), tid);
        }
    }
}

static float decode_ufloat_n(uint32_t bits, uint32_t mant_bits) {
    const uint32_t exp  = bits >> mant_bits;
    const uint32_t mant = bits & ((1u << mant_bits) - 1u);
    if (exp == 0u) {
        return ldexpf(static_cast<float>(mant), -14 - static_cast<int>(mant_bits));
    }
    if (exp == 31u) {
        return (mant == 0u) ? INFINITY : NAN;
    }
    return ldexpf(1.0f + ldexpf(static_cast<float>(mant), -static_cast<int>(mant_bits)),
                  static_cast<int>(exp) - 15);
}

static void decode_rg11b10f_pixel(uint32_t raw, float out[3]) {
    out[0] = decode_ufloat_n( raw        & 0x7FFu, 6u);
    out[1] = decode_ufloat_n((raw >> 11) & 0x7FFu, 6u);
    out[2] = decode_ufloat_n((raw >> 22) & 0x3FFu, 5u);
}

static void capture_probe_center_pixel(uint32_t draw_idx, const MetalProgramObj* prog,
                                       const MetalVaoObj* vao) {
    if (!g_mtl.capture_fp || !prog || g_mtl.cur_draw_fbo == 0u) return;
    if (g_mtl.enc_color_fmts[0] != MTLPixelFormatRG11B10Float) return;
    if (g_mtl.enc_rt_w < 800u || g_mtl.enc_rt_h < 400u) return;
    if (!g_mtl.cur_cmd || !g_mtl.device) return;

    auto fit = g_mtl.fbos.find(g_mtl.cur_draw_fbo);
    if (fit == g_mtl.fbos.end() || !fit->second) return;
    const MetalFboObj* fbo = fit->second;
    const uint32_t db0 = fbo->draw_bufs[0];
    if (db0 == 0u) return;
    const uint32_t ai = (db0 >= 0x8CE0u && db0 < 0x8CE0u + kMaxColorAttachments) ? (db0 - 0x8CE0u) : 0u;
    const MetalFboAttachment& att = fbo->color[ai];
    if (att.id == 0u) return;

    id<MTLTexture> col_tex = nil;
    if (att.is_rbo) {
        auto rit = g_mtl.rbos.find(att.id);
        if (rit != g_mtl.rbos.end() && rit->second) col_tex = rit->second->tex;
    } else {
        std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
        auto tit = g_mtl.textures.find(att.id);
        if (tit != g_mtl.textures.end() && tit->second) col_tex = tit->second->tex;
    }
    if (!col_tex || col_tex.sampleCount > 1u) return;

    const uint32_t cx = (g_mtl.capture_probe_x > 0u && g_mtl.capture_probe_x < g_mtl.enc_rt_w)
                            ? g_mtl.capture_probe_x : (g_mtl.enc_rt_w / 2u);
    const uint32_t cy = (g_mtl.capture_probe_y > 0u && g_mtl.capture_probe_y < g_mtl.enc_rt_h)
                            ? g_mtl.capture_probe_y : (g_mtl.enc_rt_h / 2u);
    if (cx >= col_tex.width || cy >= col_tex.height) return;

    if (!g_mtl.capture_probe_buf) {
        g_mtl.capture_probe_buf = [g_mtl.device newBufferWithLength:16
                                                            options:MTLResourceStorageModeShared];
        if (!g_mtl.capture_probe_buf) return;
    }

    end_render_encoder();
    id<MTLBlitCommandEncoder> blit = [g_mtl.cur_cmd blitCommandEncoder];
    if (!blit) return;
    [blit copyFromTexture:col_tex
              sourceSlice:att.slice
              sourceLevel:static_cast<NSUInteger>(att.level)
             sourceOrigin:MTLOriginMake(cx, cy, 0)
               sourceSize:MTLSizeMake(1, 1, 1)
                 toBuffer:g_mtl.capture_probe_buf
        destinationOffset:0
   destinationBytesPerRow:4
 destinationBytesPerImage:4];
    [blit endEncoding];

    [g_mtl.cur_cmd commit];
    [g_mtl.cur_cmd waitUntilCompleted];
    g_mtl.cur_cmd = [g_mtl.queue commandBuffer];

    const uint32_t raw = *reinterpret_cast<const uint32_t*>(g_mtl.capture_probe_buf.contents);
    float rgb[3] = {0.0f, 0.0f, 0.0f};
    decode_rg11b10f_pixel(raw, rgb);

    auto pit = g_mtl.capture_probe_rgb.find(att.id);
    float prev_r = -1.0f, prev_g = -1.0f, prev_b = -1.0f;
    bool changed = false;
    if (pit == g_mtl.capture_probe_rgb.end()) {
        changed = true;
    } else {
        prev_r = pit->second.r;
        prev_g = pit->second.g;
        prev_b = pit->second.b;
        if (raw != pit->second.raw) {
            const bool special = std::isnan(rgb[0]) || std::isnan(rgb[1]) || std::isnan(rgb[2]) ||
                                 std::isinf(rgb[0]) || std::isinf(rgb[1]) || std::isinf(rgb[2]) ||
                                 std::isnan(prev_r) || std::isnan(prev_g) || std::isnan(prev_b) ||
                                 std::isinf(prev_r) || std::isinf(prev_g) || std::isinf(prev_b);
            if (special ||
                fabsf(rgb[0] - prev_r) > 1e-4f ||
                fabsf(rgb[1] - prev_g) > 1e-4f ||
                fabsf(rgb[2] - prev_b) > 1e-4f) {
                changed = true;
            }
        }
    }
    if (!changed) return;

    g_mtl.capture_probe_rgb[att.id] = {rgb[0], rgb[1], rgb[2], raw};
    g_mtl.capture_probe_hits++;

    fprintf(g_mtl.capture_fp,
            "  PROBE_HIT #%04u att0=%u (%u,%u) prev=(%.4f,%.4f,%.4f) -> new=(%.4f,%.4f,%.4f) raw=0x%08x\n",
            draw_idx, att.id, cx, cy, prev_r, prev_g, prev_b, rgb[0], rgb[1], rgb[2], raw);

    /* Dump bound UBOs (up to first 64 floats each) */
    for (const auto& u : prog->ubos) {
        if (u.gl_bind >= kMaxUboBindings) continue;
        const uint32_t bid = g_mtl.ubo_bindings[u.gl_bind];
        std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
        auto bit = g_mtl.buffers.find(bid);
        if (bit == g_mtl.buffers.end() || !bit->second) {
            fprintf(g_mtl.capture_fp, "  PROBE_UBO name=%s bind=%u v=%d f=%d buf=%u (unbound)\n",
                    u.name.c_str(), u.gl_bind, u.vert_slot, u.frag_slot, bid);
            continue;
        }
        const MetalBufferObj* b = bit->second;
        const uint8_t* ptr = nullptr;
        size_t sz = 0;
        if (b->shared_mtl_buf && b->shared_size > 0) {
            ptr = reinterpret_cast<const uint8_t*>(b->shared_mtl_buf.contents);
            sz  = b->shared_size;
        } else if (!b->data.empty()) {
            ptr = b->data.data();
            sz  = b->data.size();
        }
        const size_t nfloats = std::min<size_t>(sz / 4u, 256u);
        fprintf(g_mtl.capture_fp, "  PROBE_UBO name=%s bind=%u v=%d f=%d buf=%u sz=%zu floats=%zu\n",
                u.name.c_str(), u.gl_bind, u.vert_slot, u.frag_slot, bid, sz, nfloats);
        if (ptr && nfloats > 0) {
            const float* fp = reinterpret_cast<const float*>(ptr);
            for (size_t i = 0; i < nfloats; i += 4u) {
                fprintf(g_mtl.capture_fp, "    [%02zu]", i);
                for (size_t j = 0; j < 4u && (i + j) < nfloats; j++) {
                    fprintf(g_mtl.capture_fp, " %.5g", fp[i + j]);
                }
                fprintf(g_mtl.capture_fp, "\n");
            }
        }
    }

    /* Dump mip0 sample bytes (origin & center block) for bound non-RT shared 2D textures */
    for (const auto& s : prog->samplers) {
        if (s.dim != BS_GFX_SAMPLER_2D) continue;
        const uint32_t unit = (s.tex_unit >= 0 && s.tex_unit < static_cast<int32_t>(kMaxTextureUnits))
                                  ? static_cast<uint32_t>(s.tex_unit) : 0u;
        const uint32_t tid = tl_bind().bound_tex_2d[unit];
        std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
        auto tit = (tid != 0u) ? g_mtl.textures.find(tid) : g_mtl.textures.end();
        if (tit == g_mtl.textures.end() || !tit->second) continue;
        const MetalTextureObj* t = tit->second;
        if (t->is_render_target || !t->tex || t->tex.storageMode != MTLStorageModeShared ||
            t->tex.textureType != MTLTextureType2D || t->width < 4u || t->height < 4u) continue;
        const bool comp = is_compressed_format(t->format);
        const size_t bpb = bytes_per_pixel_or_block(t->format);
        if (bpb == 0u || bpb > 16u) continue;
        uint8_t b0[16] = {}, bm[16] = {};
        const NSUInteger rw = comp ? 4u : 1u;
        const NSUInteger rh = comp ? 4u : 1u;
        const NSUInteger mx = comp ? ((t->width / 2u) & ~3u) : (t->width / 2u);
        const NSUInteger my = comp ? ((t->height / 2u) & ~3u) : (t->height / 2u);
        [t->tex getBytes:b0 bytesPerRow:bpb fromRegion:MTLRegionMake2D(0, 0, rw, rh) mipmapLevel:0];
        [t->tex getBytes:bm bytesPerRow:bpb fromRegion:MTLRegionMake2D(mx, my, rw, rh) mipmapLevel:0];
        fprintf(g_mtl.capture_fp, "  PROBE_TEX %s id=%u fmt=%lu b0=",
                s.name.c_str(), tid, static_cast<unsigned long>(t->format));
        for (size_t k = 0; k < bpb; k++) fprintf(g_mtl.capture_fp, "%02x", b0[k]);
        fprintf(g_mtl.capture_fp, " bm=");
        for (size_t k = 0; k < bpb; k++) fprintf(g_mtl.capture_fp, "%02x", bm[k]);
        fprintf(g_mtl.capture_fp, "\n");
    }

    /* Dump active vertex attributes */
    if (vao) {
        for (uint32_t i = 0; i < prog->vert_trans.attrib_count; i++) {
            const uint32_t loc = prog->vert_trans.attribs[i].binding;
            if (loc >= kMaxVertexAttribs) continue;
            const MetalVertexAttrib& a = vao->attribs[loc];
            fprintf(g_mtl.capture_fp,
                    "  PROBE_ATTR loc=%u name=%s act=%d buf=%u sz=%d type=0x%x norm=%d int=%d stride=%d off=%zu div=%u\n",
                    loc, prog->vert_trans.attribs[i].name, is_attrib_active(a) ? 1 : 0,
                    a.buffer_id, a.size, a.type, a.normalized ? 1 : 0, a.is_int ? 1 : 0,
                    a.stride, static_cast<size_t>(a.offset), a.divisor);
        }
    }

    /* Dump translated MSL source once per program ID in this capture frame */
    if (g_mtl.capture_dumped_progs.insert(g_mtl.cur_program).second) {
        fprintf(g_mtl.capture_fp, "  --- PROBE_MSL_VERT prog=%u hash=%016llx_%016llx ---\n",
                g_mtl.cur_program,
                static_cast<unsigned long long>(prog->cache_h1),
                static_cast<unsigned long long>(prog->cache_h2));
        if (prog->vert_trans.msl_source) {
            fputs(prog->vert_trans.msl_source, g_mtl.capture_fp);
            fputc('\n', g_mtl.capture_fp);
        }
        fprintf(g_mtl.capture_fp, "  --- END_PROBE_MSL_VERT prog=%u ---\n", g_mtl.cur_program);
        fprintf(g_mtl.capture_fp, "  --- PROBE_MSL_FRAG prog=%u hash=%016llx_%016llx ---\n",
                g_mtl.cur_program,
                static_cast<unsigned long long>(prog->cache_h1),
                static_cast<unsigned long long>(prog->cache_h2));
        if (prog->frag_trans.msl_source) {
            fputs(prog->frag_trans.msl_source, g_mtl.capture_fp);
            fputc('\n', g_mtl.capture_fp);
        }
        fprintf(g_mtl.capture_fp, "  --- END_PROBE_MSL_FRAG prog=%u ---\n", g_mtl.cur_program);
    }
}

static void mtl_glDrawArraysInstanced(uint32_t mode, int32_t first, int32_t count, int32_t inst_count) {
    if (count <= 0 || inst_count <= 0) return;
    MetalProgramObj* prog = nullptr;
    MetalVaoObj* vao = nullptr;
    if (!prepare_draw(prog, vao)) return;
    uint32_t cap_idx = 0u;
    if (g_mtl.capture_fp) {
        capture_log_draw("DrawArrays", mode, count, inst_count, 0, prog);
        cap_idx = g_mtl.capture_draw_idx - 1u;
    }
    [g_mtl.cur_enc drawPrimitives:gl_to_mtl_primitive(mode)
                      vertexStart:static_cast<NSUInteger>(first)
                      vertexCount:static_cast<NSUInteger>(count)
                    instanceCount:static_cast<NSUInteger>(inst_count)];
    if (g_mtl.auto_trap && g_mtl.enc_color_fmts[0] == MTLPixelFormatRG11B10Float &&
        g_mtl.enc_rt_w >= 800u && g_mtl.enc_rt_h >= 400u && g_mtl.cur_draw_fbo != 0u) {
        auto fit = g_mtl.fbos.find(g_mtl.cur_draw_fbo);
        if (fit != g_mtl.fbos.end() && fit->second) {
            const uint32_t db0 = fit->second->draw_bufs[0];
            if (db0 != 0u) {
                const uint32_t ai = (db0 >= 0x8CE0u && db0 < 0x8CE0u + kMaxColorAttachments) ? (db0 - 0x8CE0u) : 0u;
                const auto& att = fit->second->color[ai];
                if (!att.is_rbo && att.id != 0u && att.id != g_mtl.last_hdr_tex_id) {
                    auto tit = g_mtl.textures.find(att.id);
                    if (tit != g_mtl.textures.end() && tit->second && tit->second->tex && tit->second->tex.sampleCount == 1u) {
                        g_mtl.last_hdr_tex = tit->second->tex;
                        g_mtl.last_hdr_tex_id = att.id;
                    }
                }
            }
        }
    }
    if (g_mtl.capture_fp) capture_probe_center_pixel(cap_idx, prog, vao);
}

static void mtl_glDrawArrays(uint32_t mode, int32_t first, int32_t count) {
    mtl_glDrawArraysInstanced(mode, first, count, 1);
}

static void mtl_glDrawElementsInstancedBaseVertex(uint32_t mode, int32_t count, uint32_t type,
                                                  const void* indices, int32_t inst_count, int32_t base_vertex) {
    if (count <= 0 || inst_count <= 0) return;
    MetalProgramObj* prog = nullptr;
    MetalVaoObj* vao = nullptr;
    if (!prepare_draw(prog, vao)) return;
    uint32_t cap_idx = 0u;
    if (g_mtl.capture_fp) {
        capture_log_draw("DrawElements", mode, count, inst_count, base_vertex, prog);
        cap_idx = g_mtl.capture_draw_idx - 1u;
    }

    uint32_t ebo_id = vao->element_array_buf ? vao->element_array_buf : tl_bind().cur_elem_buf;
    std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
    auto bit = g_mtl.buffers.find(ebo_id);
    if (bit == g_mtl.buffers.end()) return;
    id<MTLBuffer> ib = nil;
    NSUInteger ib_off = 0;
    if (!ring_upload(bit->second, ib, ib_off)) return;

    MTLIndexType itype = (type == 0x1405u /* GL_UNSIGNED_INT */) ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
    NSUInteger idx_byte_off = ib_off + reinterpret_cast<uintptr_t>(indices);
    if (mtl_diag_enabled() && g_mtl.frame_seq == 120u) {
        static int s_draw_n = 0;
        if (s_draw_n < 12) {
            s_draw_n++;
            fprintf(stderr,
                    "[gfx-metal-diag] f=%llu fbo=%u rt=%ux%u win=%dx%d vp=(%d,%d,%d,%d) prog=%u mode=0x%x cnt=%d type=0x%x bv=%d idxOff=%zu attribs=%u\n",
                    static_cast<unsigned long long>(g_mtl.frame_seq), g_mtl.cur_draw_fbo,
                    g_mtl.enc_rt_w, g_mtl.enc_rt_h, g_mtl.width, g_mtl.height,
                    g_mtl.vp_x, g_mtl.vp_y, g_mtl.vp_w, g_mtl.vp_h,
                    g_mtl.cur_program, mode, count, type, base_vertex,
                    static_cast<size_t>(idx_byte_off), prog->vert_trans.attrib_count);
            for (uint32_t i = 0; i < prog->vert_trans.attrib_count; i++) {
                uint32_t loc = prog->vert_trans.attribs[i].binding;
                if (loc >= kMaxVertexAttribs) continue;
                const MetalVertexAttrib& a = vao->attribs[loc];
                fprintf(stderr,
                        "  attr[%u] name=%s act=%d sz=%d type=0x%x norm=%d int=%d stride=%d off=%zu buf=%u\n",
                        loc, prog->vert_trans.attribs[i].name, is_attrib_active(a) ? 1 : 0,
                        a.size, a.type, a.normalized ? 1 : 0, a.is_int ? 1 : 0, a.stride, a.offset, a.buffer_id);
            }
        }
    }
    [g_mtl.cur_enc drawIndexedPrimitives:gl_to_mtl_primitive(mode)
                              indexCount:static_cast<NSUInteger>(count)
                               indexType:itype
                             indexBuffer:ib
                       indexBufferOffset:idx_byte_off
                           instanceCount:static_cast<NSUInteger>(inst_count)
                              baseVertex:static_cast<NSInteger>(base_vertex)
                            baseInstance:0];
    if (g_mtl.auto_trap && g_mtl.enc_color_fmts[0] == MTLPixelFormatRG11B10Float &&
        g_mtl.enc_rt_w >= 800u && g_mtl.enc_rt_h >= 400u && g_mtl.cur_draw_fbo != 0u) {
        auto fit = g_mtl.fbos.find(g_mtl.cur_draw_fbo);
        if (fit != g_mtl.fbos.end() && fit->second) {
            const uint32_t db0 = fit->second->draw_bufs[0];
            if (db0 != 0u) {
                const uint32_t ai = (db0 >= 0x8CE0u && db0 < 0x8CE0u + kMaxColorAttachments) ? (db0 - 0x8CE0u) : 0u;
                const auto& att = fit->second->color[ai];
                if (!att.is_rbo && att.id != 0u && att.id != g_mtl.last_hdr_tex_id) {
                    auto tit = g_mtl.textures.find(att.id);
                    if (tit != g_mtl.textures.end() && tit->second && tit->second->tex && tit->second->tex.sampleCount == 1u) {
                        g_mtl.last_hdr_tex = tit->second->tex;
                        g_mtl.last_hdr_tex_id = att.id;
                    }
                }
            }
        }
    }
    if (g_mtl.capture_fp) capture_probe_center_pixel(cap_idx, prog, vao);
}

static void mtl_glDrawElementsInstanced(uint32_t mode, int32_t count, uint32_t type,
                                        const void* indices, int32_t inst_count) {
    mtl_glDrawElementsInstancedBaseVertex(mode, count, type, indices, inst_count, 0);
}

static void mtl_glDrawElementsBaseVertex(uint32_t mode, int32_t count, uint32_t type,
                                         const void* indices, int32_t base_vertex) {
    mtl_glDrawElementsInstancedBaseVertex(mode, count, type, indices, 1, base_vertex);
}

static void mtl_glDrawElements(uint32_t mode, int32_t count, uint32_t type, const void* indices) {
    mtl_glDrawElementsInstancedBaseVertex(mode, count, type, indices, 1, 0);
}

static void mtl_glDrawRangeElements(uint32_t mode, uint32_t start, uint32_t end,
                                    int32_t count, uint32_t type, const void* indices) {
    (void)start; (void)end;
    mtl_glDrawElementsInstancedBaseVertex(mode, count, type, indices, 1, 0);
}

static void mtl_glDrawRangeElementsBaseVertex(uint32_t mode, uint32_t start, uint32_t end,
                                              int32_t count, uint32_t type,
                                              const void* indices, int32_t base_vertex) {
    (void)start; (void)end;
    mtl_glDrawElementsInstancedBaseVertex(mode, count, type, indices, 1, base_vertex);
}

/* ---- Queries & Sync ------------------------------------------------------ */

static void mtl_glGenQueries(int32_t n, uint32_t* out) {
    if (!out || n <= 0) return;
    for (int32_t i = 0; i < n; i++) out[i] = g_mtl.next_id++;
}
static void mtl_glDeleteQueries(int32_t n, const uint32_t* ids) { (void)n; (void)ids; }
static void mtl_glBeginQuery(uint32_t target, uint32_t id) { (void)target; (void)id; }
static void mtl_glEndQuery(uint32_t target) { (void)target; }
static void mtl_glGetQueryObjectuiv(uint32_t id, uint32_t pname, uint32_t* params) {
    (void)id;
    if (!params) return;
    *params = (pname == 0x8867u /* GL_QUERY_RESULT_AVAILABLE */) ? 1u : 1u;
}
static void mtl_glGetQueryObjectui64v(uint32_t id, uint32_t pname, uint64_t* params) {
    (void)id;
    if (!params) return;
    *params = (pname == 0x8867u) ? 1ull : 1ull;
}

static void* mtl_glFenceSync(uint32_t cond, uint32_t flags) {
    (void)cond; (void)flags;
    auto* s = new MetalSyncObj();
    if (g_mtl.cur_cmd) {
        s->cmd = g_mtl.cur_cmd;
        s->seq = g_mtl.frame_seq;
    } else {
        s->cmd = g_mtl.last_committed_cmd;
        s->seq = (g_mtl.frame_seq > 1u) ? (g_mtl.frame_seq - 1u) : 0u;
    }
    g_mtl.sync_objs.insert(s);
    return s;
}
static uint32_t mtl_glClientWaitSync(void* sync, uint32_t flags, uint64_t timeout) {
    (void)flags;
    auto* s = static_cast<MetalSyncObj*>(sync);
    if (!s || g_mtl.sync_objs.find(s) == g_mtl.sync_objs.end() || !s->cmd) {
        return kGLAlreadySignaled;
    }
    if (s->seq > 0u && s->seq <= g_mtl.completed_frame_seq.load(std::memory_order_acquire)) {
        return kGLAlreadySignaled;
    }
    /* Non-blocking poll: never split cur_cmd mid-frame (breaks TBDR batching
     * and forces extra IOKit command-buffer submissions). */
    if (timeout == 0u) {
        if (s->cmd == g_mtl.cur_cmd) return kGLTimeoutExpired;
        MTLCommandBufferStatus st = s->cmd.status;
        return (st == MTLCommandBufferStatusCompleted || st == MTLCommandBufferStatusError)
                   ? kGLAlreadySignaled
                   : kGLTimeoutExpired;
    }
    MTLCommandBufferStatus st = s->cmd.status;
    if (st == MTLCommandBufferStatusCompleted || st == MTLCommandBufferStatusError) {
        return kGLAlreadySignaled;
    }
    if (s->cmd == g_mtl.cur_cmd) {
        end_render_encoder();
        g_mtl.last_committed_cmd = g_mtl.cur_cmd;
        [g_mtl.cur_cmd commit];
        g_mtl.cur_cmd = g_mtl.queue ? [g_mtl.queue commandBuffer] : nil;
    }
    [s->cmd waitUntilCompleted];
    return kGLConditionSatisfied;
}
static void mtl_glDeleteSync(void* sync) {
    auto* s = static_cast<MetalSyncObj*>(sync);
    if (!s) return;
    auto it = g_mtl.sync_objs.find(s);
    if (it != g_mtl.sync_objs.end()) {
        g_mtl.sync_objs.erase(it);
        delete s;
    }
}

/* ---- Dispatch Table (~100 active GL 4.1 Core entry points) --------------- */

struct ProcEntry {
    const char* name;
    void*       fn;
};

static const ProcEntry kMetalProcs[] = {
    {"glGetError",                        (void*)mtl_glGetError},
    {"glFlush",                           (void*)mtl_glFlush},
    {"glFinish",                          (void*)mtl_glFinish},
    {"glViewport",                        (void*)mtl_glViewport},
    {"glScissor",                         (void*)mtl_glScissor},
    {"glClearColor",                      (void*)mtl_glClearColor},
    {"glClearDepth",                      (void*)mtl_glClearDepth},
    {"glClearStencil",                    (void*)mtl_glClearStencil},
    {"glClear",                           (void*)mtl_glClear},
    {"glClearBufferfv",                   (void*)mtl_glClearBufferfv},
    {"glClearBufferiv",                   (void*)mtl_glClearBufferiv},
    {"glClearBufferfi",                   (void*)mtl_glClearBufferfi},
    {"glEnable",                          (void*)mtl_glEnable},
    {"glDisable",                         (void*)mtl_glDisable},
    {"glEnablei",                         (void*)mtl_glEnablei},
    {"glDisablei",                        (void*)mtl_glDisablei},
    {"glCullFace",                        (void*)mtl_glCullFace},
    {"glFrontFace",                       (void*)mtl_glFrontFace},
    {"glDepthFunc",                       (void*)mtl_glDepthFunc},
    {"glDepthMask",                       (void*)mtl_glDepthMask},
    {"glDepthRange",                      (void*)mtl_glDepthRange},
    {"glPolygonMode",                     (void*)mtl_glPolygonMode},
    {"glPolygonOffset",                   (void*)mtl_glPolygonOffset},
    {"glStencilMask",                     (void*)mtl_glStencilMask},
    {"glStencilFunc",                     (void*)mtl_glStencilFunc},
    {"glStencilFuncSeparate",             (void*)mtl_glStencilFuncSeparate},
    {"glStencilOp",                       (void*)mtl_glStencilOp},
    {"glStencilOpSeparate",               (void*)mtl_glStencilOpSeparate},
    {"glBlendFunc",                       (void*)mtl_glBlendFunc},
    {"glBlendFuncSeparate",               (void*)mtl_glBlendFuncSeparate},
    {"glBlendFunci",                      (void*)mtl_glBlendFunci},
    {"glBlendFunciARB",                   (void*)mtl_glBlendFunci},
    {"glBlendFuncSeparatei",              (void*)mtl_glBlendFuncSeparatei},
    {"glBlendFuncSeparateiARB",           (void*)mtl_glBlendFuncSeparatei},
    {"glBlendEquation",                   (void*)mtl_glBlendEquation},
    {"glBlendEquationSeparate",           (void*)mtl_glBlendEquationSeparate},
    {"glBlendEquationi",                  (void*)mtl_glBlendEquationi},
    {"glBlendEquationiARB",               (void*)mtl_glBlendEquationi},
    {"glBlendEquationSeparatei",          (void*)mtl_glBlendEquationSeparatei},
    {"glBlendEquationSeparateiARB",       (void*)mtl_glBlendEquationSeparatei},
    {"glBlendColor",                      (void*)mtl_glBlendColor},
    {"glColorMask",                       (void*)mtl_glColorMask},
    {"glColorMaski",                      (void*)mtl_glColorMaski},
    {"glIsEnabled",                       (void*)mtl_glIsEnabled},
    {"glGetString",                       (void*)mtl_glGetString},
    {"glGetStringi",                      (void*)mtl_glGetStringi},
    {"glGetIntegerv",                     (void*)mtl_glGetIntegerv},
    {"glGetIntegeri_v",                   (void*)mtl_glGetIntegeri_v},
    {"glGetBooleanv",                     (void*)mtl_glGetBooleanv},
    {"glGetFloatv",                       (void*)mtl_glGetFloatv},
    {"glGetTexLevelParameteriv",          (void*)mtl_glGetTexLevelParameteriv},
    {"glGenBuffers",                      (void*)mtl_glGenBuffers},
    {"glDeleteBuffers",                   (void*)mtl_glDeleteBuffers},
    {"glDeleteBuffersARB",                (void*)mtl_glDeleteBuffers},
    {"glBindBuffer",                      (void*)mtl_glBindBuffer},
    {"glBindBufferBase",                  (void*)mtl_glBindBufferBase},
    {"glBufferData",                      (void*)mtl_glBufferData},
    {"glBufferSubData",                   (void*)mtl_glBufferSubData},
    {"glMapBufferRange",                  (void*)mtl_glMapBufferRange},
    {"glUnmapBuffer",                     (void*)mtl_glUnmapBuffer},
    {"glFlushMappedBufferRange",          (void*)mtl_glFlushMappedBufferRange},
    {"glGenVertexArrays",                 (void*)mtl_glGenVertexArrays},
    {"glDeleteVertexArrays",              (void*)mtl_glDeleteVertexArrays},
    {"glBindVertexArray",                 (void*)mtl_glBindVertexArray},
    {"glEnableVertexAttribArray",         (void*)mtl_glEnableVertexAttribArray},
    {"glDisableVertexAttribArray",        (void*)mtl_glDisableVertexAttribArray},
    {"glVertexAttribPointer",             (void*)mtl_glVertexAttribPointer},
    {"glVertexAttribIPointer",            (void*)mtl_glVertexAttribIPointer},
    {"glVertexAttribDivisor",             (void*)mtl_glVertexAttribDivisor},
    {"glGenTextures",                     (void*)mtl_glGenTextures},
    {"glDeleteTextures",                  (void*)mtl_glDeleteTextures},
    {"glActiveTexture",                   (void*)mtl_glActiveTexture},
    {"glBindTexture",                     (void*)mtl_glBindTexture},
    {"glPixelStorei",                     (void*)mtl_glPixelStorei},
    {"glTexParameteri",                   (void*)mtl_glTexParameteri},
    {"glTexParameterf",                   (void*)mtl_glTexParameterf},
    {"glTexParameterfv",                  (void*)mtl_glTexParameterfv},
    {"glTexParameteriv",                  (void*)mtl_glTexParameteriv},
    {"glGenSamplers",                     (void*)mtl_glGenSamplers},
    {"glDeleteSamplers",                  (void*)mtl_glDeleteSamplers},
    {"glBindSampler",                     (void*)mtl_glBindSampler},
    {"glSamplerParameteri",               (void*)mtl_glSamplerParameteri},
    {"glSamplerParameterf",               (void*)mtl_glSamplerParameterf},
    {"glSamplerParameterfv",              (void*)mtl_glSamplerParameterfv},
    {"glSamplerParameteriv",              (void*)mtl_glSamplerParameteriv},
    {"glGetTexParameteriv",               (void*)mtl_glGetTexParameteriv},
    {"glGetTexParameterfv",               (void*)mtl_glGetTexParameterfv},
    {"glSampleMaski",                     (void*)mtl_glSampleMaski},
    {"glTexImage2D",                      (void*)mtl_glTexImage2D},
    {"glTexSubImage2D",                   (void*)mtl_glTexSubImage2D},
    {"glTexImage2DMultisample",           (void*)mtl_glTexImage2DMultisample},
    {"glTexBuffer",                       (void*)mtl_glTexBuffer},
    {"glCompressedTexImage2D",            (void*)mtl_glCompressedTexImage2D},
    {"glCompressedTexSubImage2D",         (void*)mtl_glCompressedTexSubImage2D},
    {"glTexImage3D",                      (void*)mtl_glTexImage3D},
    {"glTexSubImage3D",                   (void*)mtl_glTexSubImage3D},
    {"glCompressedTexImage3D",            (void*)mtl_glCompressedTexImage3D},
    {"glCompressedTexSubImage3D",         (void*)mtl_glCompressedTexSubImage3D},
    {"glGenerateMipmap",                  (void*)mtl_glGenerateMipmap},
    {"glGenerateMipmapEXT",               (void*)mtl_glGenerateMipmap},
    {"glGenRenderbuffers",                (void*)mtl_glGenRenderbuffers},
    {"glDeleteRenderbuffers",             (void*)mtl_glDeleteRenderbuffers},
    {"glDeleteRenderbuffersEXT",          (void*)mtl_glDeleteRenderbuffers},
    {"glBindRenderbuffer",                (void*)mtl_glBindRenderbuffer},
    {"glRenderbufferStorage",             (void*)mtl_glRenderbufferStorage},
    {"glRenderbufferStorageEXT",          (void*)mtl_glRenderbufferStorage},
    {"glRenderbufferStorageMultisample",  (void*)mtl_glRenderbufferStorageMultisample},
    {"glRenderbufferStorageMultisampleEXT",(void*)mtl_glRenderbufferStorageMultisample},
    {"glGenFramebuffers",                 (void*)mtl_glGenFramebuffers},
    {"glDeleteFramebuffers",              (void*)mtl_glDeleteFramebuffers},
    {"glBindFramebuffer",                 (void*)mtl_glBindFramebuffer},
    {"glFramebufferTexture2D",            (void*)mtl_glFramebufferTexture2D},
    {"glFramebufferTextureLayer",         (void*)mtl_glFramebufferTextureLayer},
    {"glFramebufferTextureLayerEXT",      (void*)mtl_glFramebufferTextureLayer},
    {"glFramebufferTextureLayerARB",      (void*)mtl_glFramebufferTextureLayer},
    {"glFramebufferRenderbuffer",         (void*)mtl_glFramebufferRenderbuffer},
    {"glCheckFramebufferStatus",          (void*)mtl_glCheckFramebufferStatus},
    {"glDrawBuffers",                     (void*)mtl_glDrawBuffers},
    {"glDrawBuffer",                      (void*)mtl_glDrawBuffer},
    {"glReadBuffer",                      (void*)mtl_glReadBuffer},
    {"glBlitFramebuffer",                 (void*)mtl_glBlitFramebuffer},
    {"glBlitFramebufferEXT",              (void*)mtl_glBlitFramebuffer},
    {"glReadPixels",                      (void*)mtl_glReadPixels},
    {"glCreateShader",                    (void*)mtl_glCreateShader},
    {"glShaderSource",                    (void*)mtl_glShaderSource},
    {"glCompileShader",                   (void*)mtl_glCompileShader},
    {"glGetShaderiv",                     (void*)mtl_glGetShaderiv},
    {"glGetShaderInfoLog",                (void*)mtl_glGetShaderInfoLog},
    {"glDeleteShader",                    (void*)mtl_glDeleteShader},
    {"glCreateProgram",                   (void*)mtl_glCreateProgram},
    {"glAttachShader",                    (void*)mtl_glAttachShader},
    {"glBindAttribLocation",              (void*)mtl_glBindAttribLocation},
    {"glBindFragDataLocation",            (void*)mtl_glBindFragDataLocation},
    {"glLinkProgram",                     (void*)mtl_glLinkProgram},
    {"glValidateProgram",                 (void*)mtl_glValidateProgram},
    {"glGetProgramiv",                    (void*)mtl_glGetProgramiv},
    {"glGetProgramInfoLog",               (void*)mtl_glGetProgramInfoLog},
    {"glDeleteProgram",                   (void*)mtl_glDeleteProgram},
    {"glUseProgram",                      (void*)mtl_glUseProgram},
    {"glGetAttribLocation",               (void*)mtl_glGetAttribLocation},
    {"glGetUniformLocation",              (void*)mtl_glGetUniformLocation},
    {"glGetUniformBlockIndex",            (void*)mtl_glGetUniformBlockIndex},
    {"glUniformBlockBinding",             (void*)mtl_glUniformBlockBinding},
    {"glUniform1i",                       (void*)mtl_glUniform1i},
    {"glDrawArrays",                      (void*)mtl_glDrawArrays},
    {"glDrawArraysInstanced",             (void*)mtl_glDrawArraysInstanced},
    {"glDrawElements",                    (void*)mtl_glDrawElements},
    {"glDrawElementsInstanced",           (void*)mtl_glDrawElementsInstanced},
    {"glDrawElementsBaseVertex",          (void*)mtl_glDrawElementsBaseVertex},
    {"glDrawElementsInstancedBaseVertex", (void*)mtl_glDrawElementsInstancedBaseVertex},
    {"glDrawRangeElements",               (void*)mtl_glDrawRangeElements},
    {"glDrawRangeElementsBaseVertex",     (void*)mtl_glDrawRangeElementsBaseVertex},
    {"glGenQueries",                      (void*)mtl_glGenQueries},
    {"glDeleteQueries",                   (void*)mtl_glDeleteQueries},
    {"glDeleteQueriesARB",                (void*)mtl_glDeleteQueries},
    {"glBeginQuery",                      (void*)mtl_glBeginQuery},
    {"glEndQuery",                        (void*)mtl_glEndQuery},
    {"glGetQueryObjectuiv",               (void*)mtl_glGetQueryObjectuiv},
    {"glGetQueryObjectui64v",             (void*)mtl_glGetQueryObjectui64v},
    {"glFenceSync",                       (void*)mtl_glFenceSync},
    {"glClientWaitSync",                  (void*)mtl_glClientWaitSync},
    {"glDeleteSync",                      (void*)mtl_glDeleteSync},
    /* 11 actively dispatched GL query/introspection calls */
    {"glGetActiveUniformBlockName",       (void*)mtl_glGetActiveUniformBlockName},
    {"glGetActiveUniformBlockiv",         (void*)mtl_glGetActiveUniformBlockiv},
    {"glGetAttachedShaders",              (void*)mtl_glGetAttachedShaders},
    {"glGetBufferSubData",                (void*)mtl_glGetBufferSubData},
    {"glGetDoublev",                      (void*)mtl_glGetDoublev},
    {"glGetFramebufferAttachmentParameteriv", (void*)mtl_glGetFramebufferAttachmentParameteriv},
    {"glGetPointerv",                     (void*)mtl_glGetPointerv},
    {"glGetShaderSource",                 (void*)mtl_glGetShaderSource},
    {"glGetVertexAttribPointerv",         (void*)mtl_glGetVertexAttribPointerv},
    {"glGetVertexAttribiv",               (void*)mtl_glGetVertexAttribiv},
    {"glTransformFeedbackVaryings",       (void*)mtl_glTransformFeedbackVaryings},
    /* Core GL imports: glMapBuffer + glUniform*v / Matrix*fv */
    {"glMapBuffer",                       (void*)mtl_glMapBuffer},
    {"glUniform1fv",                      (void*)mtl_glUniform1fv},
    {"glUniform1iv",                      (void*)mtl_glUniform1iv},
    {"glUniform2fv",                      (void*)mtl_glUniform2fv},
    {"glUniform2iv",                      (void*)mtl_glUniform2iv},
    {"glUniform3fv",                      (void*)mtl_glUniform3fv},
    {"glUniform3iv",                      (void*)mtl_glUniform3iv},
    {"glUniform4fv",                      (void*)mtl_glUniform4fv},
    {"glUniform4iv",                      (void*)mtl_glUniform4iv},
    {"glUniformMatrix2fv",                (void*)mtl_glUniformMatrix2fv},
    {"glUniformMatrix3fv",                (void*)mtl_glUniformMatrix3fv},
    {"glUniformMatrix4fv",                (void*)mtl_glUniformMatrix4fv},
    /* Legacy fixed-function GL 1.x binary imports */
    {"glAlphaFunc",                       (void*)mtl_glLegacyNoop1u1f},
    {"glBegin",                           (void*)mtl_glLegacyNoop1u},
    {"glClipPlane",                       (void*)mtl_glLegacyNoop1u1p},
    {"glColorMaterial",                   (void*)mtl_glLegacyNoop2u},
    {"glEnd",                             (void*)mtl_glLegacyNoop0},
    {"glFogf",                            (void*)mtl_glLegacyNoop1u1f},
    {"glHint",                            (void*)mtl_glLegacyNoop2u},
    {"glLightModelfv",                    (void*)mtl_glLegacyNoop1u1p},
    {"glLightModeli",                     (void*)mtl_glLegacyNoop1u1i},
    {"glLightf",                          (void*)mtl_glLegacyNoop2u1f},
    {"glLightfv",                         (void*)mtl_glLegacyNoop2u1p},
    {"glLoadIdentity",                    (void*)mtl_glLegacyNoop0},
    {"glLoadMatrixf",                     (void*)mtl_glLegacyNoop1p},
    {"glMaterialf",                       (void*)mtl_glLegacyNoop2u1f},
    {"glMaterialfv",                      (void*)mtl_glLegacyNoop2u1p},
    {"glMatrixMode",                      (void*)mtl_glLegacyNoop1u},
    {"glPopMatrix",                       (void*)mtl_glLegacyNoop0},
    {"glPushMatrix",                      (void*)mtl_glLegacyNoop0},
    {"glShadeModel",                      (void*)mtl_glLegacyNoop1u},
    {"glTexCoord2f",                      (void*)mtl_glLegacyNoop2f},
    {"glTexEnvf",                         (void*)mtl_glLegacyNoop2u1f},
    {"glVertex2f",                        (void*)mtl_glLegacyNoop2f},
};

} // namespace

extern "C" {

static uint64_t mtl_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_UPTIME_RAW, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

static void heal_relative_mouse(bool warp_center) {
    if (!g_mtl.window) return;
    if (SDL_GetRelativeMouseMode() != SDL_TRUE) return;
    if ((SDL_GetWindowFlags(g_mtl.window) & SDL_WINDOW_INPUT_FOCUS) == 0u) return;
    if (warp_center) {
        int wx = 0, wy = 0, ww = 0, wh = 0;
        SDL_GetWindowPosition(g_mtl.window, &wx, &wy);
        SDL_GetWindowSize(g_mtl.window, &ww, &wh);
        if (ww > 0 && wh > 0) {
            CGWarpMouseCursorPosition(CGPointMake(static_cast<double>(wx) + static_cast<double>(ww) * 0.5,
                                                  static_cast<double>(wy) + static_cast<double>(wh) * 0.5));
        }
    }
    CGAssociateMouseAndMouseCursorPosition(false);
}

int bs_gfx_metal_init(const BioShockGLConfig* config) {
    if (g_mtl.window && g_mtl.device) return 0;
    @autoreleasepool {
        BioShockGLConfig cfg = {
            .title        = "BioShock Infinite (ARM64 - Metal)",
            .width        = 1280,
            .height       = 720,
            .fullscreen   = false,
            .core_profile = true,
            .vsync        = 0
        };
        if (config) {
            if (config->title)      cfg.title      = config->title;
            if (config->width  > 0) cfg.width      = config->width;
            if (config->height > 0) cfg.height     = config->height;
            cfg.fullscreen = config->fullscreen;
            cfg.vsync      = config->vsync;
        }
        const char* vs_env = getenv("BS_VSYNC");
        if (vs_env && vs_env[0] == '1') cfg.vsync = 1;
        else if (vs_env && vs_env[0] == '0') cfg.vsync = 0;

        g_mtl.width          = cfg.width;
        g_mtl.height         = cfg.height;
        g_mtl.vsync          = cfg.vsync ? 1 : 0;
        g_mtl.target_fps     = 0;
        g_mtl.last_swap_ns   = 0;
        g_mtl.prev_win_focus = false;
        if (const char* tf_env = getenv("BS_TARGET_FPS")) {
            int v = atoi(tf_env);
            if (v >= 0 && v <= 240) g_mtl.target_fps = v;
        }

        if (!g_mtl.device) {
            g_mtl.device = MTLCreateSystemDefaultDevice();
            if (!g_mtl.device) {
                fprintf(stderr, "[gfx-metal] MTLCreateSystemDefaultDevice() returned nil\n");
                return -1;
            }
            g_mtl.queue = [g_mtl.device newCommandQueue];
            init_binary_archive();
            init_builtin_resources();
        }

        if (!g_mtl.window) {
            CFPreferencesSetAppValue(CFSTR("ApplePressAndHoldEnabled"),
                                     kCFBooleanFalse,
                                     kCFPreferencesCurrentApplication);
            uint32_t flags = SDL_WINDOW_METAL | SDL_WINDOW_RESIZABLE;
            if (cfg.fullscreen) flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;

            g_mtl.window = SDL_CreateWindow(cfg.title,
                                            SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                            cfg.width, cfg.height, flags);
            if (!g_mtl.window) {
                fprintf(stderr, "[gfx-metal] SDL_CreateWindow failed: %s\n", SDL_GetError());
                return -1;
            }
            apply_window_shadow(g_mtl.window, cfg.fullscreen);

            g_mtl.metal_view = SDL_Metal_CreateView(g_mtl.window);
            if (!g_mtl.metal_view) {
                fprintf(stderr, "[gfx-metal] SDL_Metal_CreateView failed: %s\n", SDL_GetError());
                SDL_DestroyWindow(g_mtl.window);
                g_mtl.window = nullptr;
                return -1;
            }
            g_mtl.layer = (__bridge CAMetalLayer*)SDL_Metal_GetLayer(g_mtl.metal_view);
            g_mtl.layer.device = g_mtl.device;
            g_mtl.layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            g_mtl.layer.framebufferOnly = YES;
            g_mtl.layer.displaySyncEnabled = (g_mtl.vsync != 0);

            bs_set_main_window(g_mtl.window);
            SDL_StopTextInput();
            SDL_ShowCursor(SDL_DISABLE);
        }

        int dw = 0, dh = 0;
        SDL_Metal_GetDrawableSize(g_mtl.window, &dw, &dh);
        if (dw > 0 && dh > 0) {
            g_mtl.width  = dw;
            g_mtl.height = dh;
            g_mtl.vp_w   = dw;
            g_mtl.vp_h   = dh;
        }
        if (g_mtl.layer) {
            g_mtl.layer.drawableSize = CGSizeMake(g_mtl.width, g_mtl.height);
        }

        if (const char* cf = getenv("BS_MTL_CAPTURE_FRAME")) {
            g_mtl.capture_target_frame = strtoull(cf, nullptr, 10);
        }
        if (const char* gf = getenv("BS_MTL_GPUTRACE_FRAME")) {
            g_mtl.gputrace_target_frame = strtoull(gf, nullptr, 10);
        }
        if (const char* sa = getenv("BS_MTL_SYNC_ALL")) {
            g_mtl.sync_all = (atoi(sa) != 0);
            if (g_mtl.sync_all) fprintf(stderr, "[metal] BS_MTL_SYNC_ALL=1 active (synchronous uploads + frame drain)\n");
        }
        g_mtl.render_tid.store(0u, std::memory_order_release);
        tl_bind() = MetalThreadBindings();
        if (const char* nhc = getenv("BS_MTL_NO_HDR_FRAME_CLEAR")) {
            g_mtl.no_hdr_frame_clear = (atoi(nhc) != 0);
            if (g_mtl.no_hdr_frame_clear) fprintf(stderr, "[metal] BS_MTL_NO_HDR_FRAME_CLEAR=1 active\n");
        }
        if (const char* dt = getenv("BS_MTL_DIRECT_TEX")) {
            g_mtl.direct_tex_upload = (atoi(dt) != 0);
            if (g_mtl.direct_tex_upload) fprintf(stderr, "[metal] BS_MTL_DIRECT_TEX=1 active (direct CPU replaceRegion)\n");
        }
        if (const char* at = getenv("BS_MTL_AUTO_TRAP")) {
            g_mtl.auto_trap = (atoi(at) != 0);
            if (g_mtl.auto_trap) fprintf(stderr, "[metal] BS_MTL_AUTO_TRAP=1 active (auto HDR neon detector)\n");
        }

        fprintf(stderr, "[gfx-metal] device=%s drawable=%dx%d vsync=%d target_fps=%d shader_tools=%d archive=%d procs=%zu\n",
                g_mtl.device.name.UTF8String, g_mtl.width, g_mtl.height, g_mtl.vsync, g_mtl.target_fps,
                bs_gfx_shader_translator_available() ? 1 : 0,
                g_mtl.binary_archive ? 1 : 0,
                sizeof(kMetalProcs) / sizeof(kMetalProcs[0]));
        return 0;
    }
}

void bs_gfx_metal_shutdown(void) {
    if (!g_mtl.device && !g_mtl.window) return;
    g_mtl.shutting_down.store(true, std::memory_order_release);
    @autoreleasepool {
        if (g_mtl.capture_fp) {
            fclose(g_mtl.capture_fp);
            g_mtl.capture_fp = nullptr;
        }
        g_mtl.capture_probe_rgb.clear();
        g_mtl.capture_dumped_progs.clear();
        g_mtl.capture_probe_buf = nil;
        g_mtl.auto_trap_buf = nil;
        g_mtl.last_hdr_tex = nil;
        g_mtl.last_hdr_tex_id = 0u;
        if (g_mtl.gputrace_active) {
            [[MTLCaptureManager sharedCaptureManager] stopCapture];
            g_mtl.gputrace_active = false;
        }
        end_render_encoder();
        if (g_mtl.cur_cmd) {
            [g_mtl.cur_cmd commit];
            [g_mtl.cur_cmd waitUntilCompleted];
            g_mtl.cur_cmd = nil;
        }
        if (g_mtl.last_committed_cmd) {
            [g_mtl.last_committed_cmd waitUntilCompleted];
            g_mtl.last_committed_cmd = nil;
        }
        if (g_mtl.in_flight_sem) {
            if (g_mtl.frame_started) {
                dispatch_semaphore_signal(g_mtl.in_flight_sem);
                g_mtl.frame_started = false;
            }
            for (uint32_t i = 0; i < kMaxFramesInFlight; i++) {
                dispatch_semaphore_wait(g_mtl.in_flight_sem, DISPATCH_TIME_FOREVER);
            }
            for (uint32_t i = 0; i < kMaxFramesInFlight; i++) {
                dispatch_semaphore_signal(g_mtl.in_flight_sem);
            }
            g_mtl.in_flight_sem = nil;
        }
        if (g_mtl.prewarm_group) {
            dispatch_group_wait(g_mtl.prewarm_group, DISPATCH_TIME_FOREVER);
            g_mtl.prewarm_group = nil;
        }
        if (g_mtl.msl_cache_hits > 0 || g_mtl.msl_cache_misses > 0 || g_mtl.msl_cache_loaded > 0) {
            fprintf(stderr, "[metal] msl-cache: loaded=%u hits=%u misses=%u prewarmed=%u pso_arch_hits=%u pso_arch_misses=%u\n",
                    g_mtl.msl_cache_loaded, g_mtl.msl_cache_hits, g_mtl.msl_cache_misses,
                    g_mtl.lib_prewarmed.load(std::memory_order_relaxed),
                    g_mtl.archive_pso_hits, g_mtl.archive_pso_misses);
        }
        const uint64_t staged_uploads = g_mtl.staged_tex_uploads.load(std::memory_order_relaxed);
        const uint64_t off_tex        = g_mtl.off_thread_tex_uploads.load(std::memory_order_relaxed);
        const uint64_t off_buf        = g_mtl.off_thread_buf_uploads.load(std::memory_order_relaxed);
        if (g_mtl.shader_trans_fails > 0 || g_mtl.msl_compile_fails > 0 ||
            g_mtl.draw_skip_unlinked > 0 || g_mtl.draw_skip_no_enc > 0 || g_mtl.draw_skip_no_pso > 0 ||
            g_mtl.fb_depth_flushes > 0 || g_mtl.fb_color_copies > 0 ||
            staged_uploads > 0 || g_mtl.rt_zero_inits > 0 ||
            off_tex > 0 || off_buf > 0 || g_mtl.hdr_frame_clears > 0) {
            fprintf(stderr,
                    "[metal] shader-diag: trans_fail=%u msl_fail=%u skip_unlinked=%llu skip_no_enc=%llu skip_no_pso=%llu fb_depth_flushes=%llu fb_color_copies=%llu staged_tex_uploads=%llu rt_zero_inits=%llu off_thread_tex=%llu off_thread_buf=%llu hdr_clears=%llu\n",
                    g_mtl.shader_trans_fails, g_mtl.msl_compile_fails,
                    static_cast<unsigned long long>(g_mtl.draw_skip_unlinked),
                    static_cast<unsigned long long>(g_mtl.draw_skip_no_enc),
                    static_cast<unsigned long long>(g_mtl.draw_skip_no_pso),
                    static_cast<unsigned long long>(g_mtl.fb_depth_flushes),
                    static_cast<unsigned long long>(g_mtl.fb_color_copies),
                    static_cast<unsigned long long>(staged_uploads),
                    static_cast<unsigned long long>(g_mtl.rt_zero_inits),
                    static_cast<unsigned long long>(off_tex),
                    static_cast<unsigned long long>(off_buf),
                    static_cast<unsigned long long>(g_mtl.hdr_frame_clears));
        }
        save_binary_archive();
        g_mtl.cache_io_queue = nil;
        g_mtl.msl_cache.clear();

        for (auto& kv : g_mtl.programs) delete kv.second; g_mtl.programs.clear();
        for (auto& kv : g_mtl.shaders)  delete kv.second; g_mtl.shaders.clear();
        {
            std::lock_guard<std::recursive_mutex> rlk(g_mtl.res_mtx);
            for (auto& kv : g_mtl.buffers)  delete kv.second; g_mtl.buffers.clear();
            for (auto& kv : g_mtl.textures) delete kv.second; g_mtl.textures.clear();
        }
        tl_bind() = MetalThreadBindings();
        for (auto& kv : g_mtl.samplers) delete kv.second; g_mtl.samplers.clear();
        for (auto& kv : g_mtl.rbos)     delete kv.second; g_mtl.rbos.clear();
        for (auto& kv : g_mtl.fbos)     delete kv.second; g_mtl.fbos.clear();
        for (auto& kv : g_mtl.vaos)     delete kv.second; g_mtl.vaos.clear();
        for (auto* s  : g_mtl.sync_objs) delete s;        g_mtl.sync_objs.clear();
        {
            std::lock_guard<std::mutex> tlk(g_mtl.transient_mtx);
            for (uint32_t i = 0; i < kMaxFramesInFlight; i++) g_mtl.transient_bufs[i].clear();
        }
        {
            std::lock_guard<std::mutex> lk(g_mtl.lib_cache_mtx);
            g_mtl.lib_cache.clear();
        }
        g_mtl.pso_cache.clear();
        g_mtl.blit_pso_cache.clear();
        g_mtl.blit_ms_pso_cache.clear();
        g_mtl.present_pso_cache.clear();
        g_mtl.clear_pso_cache.clear();
        g_mtl.clear_dss_cache.clear();
        g_mtl.dss_cache.clear();
        g_mtl.smp_cache.clear();
        g_mtl.fb_scratch_tex.clear();
        g_mtl.backbuffer_tex     = nil;
        g_mtl.dummy_tex_2d_array = nil;
        g_mtl.dummy_tex_2d_ms    = nil;
        g_mtl.dummy_tex_buf      = nil;
        g_mtl.dummy_vbo          = nil;
        g_mtl.blit_ms_frag_fn    = nil;
        g_mtl.present_vert_fn    = nil;
        g_mtl.clear_vert_fn      = nil;
        g_mtl.clear_frag_fn      = nil;

        SDL_ShowCursor(SDL_ENABLE);
        if (g_mtl.metal_view) {
            SDL_Metal_DestroyView(g_mtl.metal_view);
            g_mtl.metal_view = nullptr;
        }
        if (g_mtl.window) {
            bs_set_main_window(nullptr);
            SDL_DestroyWindow(g_mtl.window);
            g_mtl.window = nullptr;
        }
        g_mtl.layer          = nil;
        g_mtl.binary_archive = nil;
        g_mtl.queue          = nil;
        g_mtl.device         = nil;
    }
}

void bs_gfx_metal_swap_buffers(void) {
    g_mtl.render_tid.store(reinterpret_cast<uintptr_t>(pthread_self()), std::memory_order_release);
    @autoreleasepool {
        if (!g_mtl.layer || !g_mtl.queue) return;
        flush_pending_clears();
        end_render_encoder();
        ensure_frame_started();
        if (!g_mtl.cur_cmd) return;

        id<CAMetalDrawable> drw = ensure_drawable();
        if (drw) {
            if (g_mtl.backbuffer_tex && g_mtl.present_vert_fn && g_mtl.blit_frag_fn) {
                id<MTLRenderPipelineState> pso = get_present_pso(drw.texture.pixelFormat);
                if (pso) {
                    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture     = drw.texture;
                    rpd.colorAttachments[0].loadAction  = MTLLoadActionDontCare;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> enc = [g_mtl.cur_cmd renderCommandEncoderWithDescriptor:rpd];
                    if (enc) {
                        float rect[4] = {0.0f, 0.0f, 1.0f, 1.0f};
                        [enc setViewport:(MTLViewport){0.0, 0.0,
                                                       static_cast<double>(drw.texture.width),
                                                       static_cast<double>(drw.texture.height),
                                                       0.0, 1.0}];
                        [enc setRenderPipelineState:pso];
                        [enc setVertexBytes:rect length:sizeof(rect) atIndex:0];
                        [enc setFragmentTexture:g_mtl.backbuffer_tex atIndex:0];
                        [enc setFragmentSamplerState:g_mtl.blit_sampler atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                        [enc endEncoding];
                    }
                }
            }
            [g_mtl.cur_cmd presentDrawable:drw];
        }
        dispatch_semaphore_t sem = g_mtl.in_flight_sem;
        const uint64_t finished_seq = g_mtl.frame_seq;
        [g_mtl.cur_cmd addCompletedHandler:^(id<MTLCommandBuffer> _Nonnull) {
            uint64_t cur = g_mtl.completed_frame_seq.load(std::memory_order_relaxed);
            while (cur < finished_seq &&
                   !g_mtl.completed_frame_seq.compare_exchange_weak(cur, finished_seq, std::memory_order_release)) {}
            dispatch_semaphore_signal(sem);
        }];
        g_mtl.last_committed_cmd = g_mtl.cur_cmd;
        [g_mtl.cur_cmd commit];
        if (g_mtl.sync_all) {
            [g_mtl.cur_cmd waitUntilCompleted];
        }

        if (g_mtl.auto_trap && g_mtl.auto_trap_count < 3u && !g_mtl.capture_fp &&
            g_mtl.capture_target_frame == 0u && g_mtl.frame_seq >= 240u &&
            (g_mtl.frame_seq % 60u) == 0u && g_mtl.last_hdr_tex &&
            g_mtl.last_hdr_tex.width >= 128u && g_mtl.last_hdr_tex.height >= 64u) {
            constexpr uint32_t kPatchW = 128u;
            constexpr uint32_t kPatchH = 64u;
            if (!g_mtl.auto_trap_buf) {
                g_mtl.auto_trap_buf = [g_mtl.device newBufferWithLength:(kPatchW * kPatchH * 4u)
                                                                options:MTLResourceStorageModeShared];
            }
            if (g_mtl.auto_trap_buf) {
                const uint32_t ox = static_cast<uint32_t>(g_mtl.last_hdr_tex.width) / 2u - kPatchW / 2u;
                const uint32_t oy = static_cast<uint32_t>(g_mtl.last_hdr_tex.height) / 2u - kPatchH / 2u;
                id<MTLCommandBuffer> tcmd = [g_mtl.queue commandBuffer];
                id<MTLBlitCommandEncoder> tblit = [tcmd blitCommandEncoder];
                if (tblit) {
                    [tblit copyFromTexture:g_mtl.last_hdr_tex
                               sourceSlice:0
                               sourceLevel:0
                              sourceOrigin:MTLOriginMake(ox, oy, 0)
                                sourceSize:MTLSizeMake(kPatchW, kPatchH, 1)
                                  toBuffer:g_mtl.auto_trap_buf
                         destinationOffset:0
                    destinationBytesPerRow:(kPatchW * 4u)
                  destinationBytesPerImage:(kPatchW * kPatchH * 4u)];
                    [tblit endEncoding];
                    [tcmd commit];
                    [tcmd waitUntilCompleted];
                    const uint32_t* px = reinterpret_cast<const uint32_t*>(g_mtl.auto_trap_buf.contents);
                    uint32_t bad_cnt = 0u;
                    uint32_t spike_cnt = 0u;
                    uint32_t first_x = 0u, first_y = 0u;
                    float first_rgb[3] = {0.0f, 0.0f, 0.0f};
                    for (uint32_t py = 0u; py < kPatchH; py++) {
                        for (uint32_t pxx = 0u; pxx < kPatchW; pxx++) {
                            float rgb[3];
                            decode_rg11b10f_pixel(px[py * kPatchW + pxx], rgb);
                            const bool non_finite = !std::isfinite(rgb[0]) || !std::isfinite(rgb[1]) || !std::isfinite(rgb[2]);
                            const float mx = non_finite ? 1e9f : std::max(rgb[0], std::max(rgb[1], rgb[2]));
                            const float mn = non_finite ? 0.0f : std::min(rgb[0], std::min(rgb[1], rgb[2]));
                            const bool is_spike = non_finite || (mx >= 50.0f);
                            const bool is_neon = !is_spike &&
                                ((mx >= 0.35f && mn <= 0.005f && (mx / (mn + 1e-4f)) > 80.0f) ||
                                 (mx >= 3.0f && (mx - mn) > 2.5f));
                            if (is_spike || is_neon) {
                                if (is_spike) spike_cnt++;
                                if (bad_cnt == 0u || (is_spike && spike_cnt == 1u)) {
                                    first_x = ox + pxx;
                                    first_y = oy + py;
                                    first_rgb[0] = rgb[0];
                                    first_rgb[1] = rgb[1];
                                    first_rgb[2] = rgb[2];
                                }
                                bad_cnt++;
                            }
                        }
                    }
                    if (spike_cnt >= 1u || bad_cnt >= 16u) {
                        g_mtl.capture_probe_x = first_x;
                        g_mtl.capture_probe_y = first_y;
                        g_mtl.capture_target_frame = g_mtl.frame_seq + 1u;
                        g_mtl.auto_trap_count++;
                        fprintf(stderr,
                                "[metal] AUTO_TRAP triggered: frame=%llu hdr_tex=%u bad_px=%u spike_px=%u "
                                "first=(%u,%u) rgb=(%.4f,%.4f,%.4f) -> arming capture for frame %llu\n",
                                static_cast<unsigned long long>(g_mtl.frame_seq),
                                g_mtl.last_hdr_tex_id, bad_cnt, spike_cnt,
                                first_x, first_y, first_rgb[0], first_rgb[1], first_rgb[2],
                                static_cast<unsigned long long>(g_mtl.frame_seq + 1u));
                    }
                }
            }
        }
        g_mtl.last_hdr_tex = nil;
        g_mtl.last_hdr_tex_id = 0u;

        if (g_mtl.capture_fp) {
            fflush(g_mtl.capture_fp);
            fclose(g_mtl.capture_fp);
            g_mtl.capture_fp = nullptr;
            fprintf(stderr, "[metal] frame-dump written: %s (frame=%llu draws=%u probe_hits=%u)\n",
                    g_mtl.capture_path.c_str(),
                    static_cast<unsigned long long>(g_mtl.frame_seq),
                    g_mtl.capture_draw_idx, g_mtl.capture_probe_hits);
            g_mtl.capture_probe_rgb.clear();
            g_mtl.capture_dumped_progs.clear();
        }
        if (g_mtl.gputrace_active) {
            [[MTLCaptureManager sharedCaptureManager] stopCapture];
            g_mtl.gputrace_active = false;
            fprintf(stderr, "[metal] gputrace saved: %s (frame=%llu)\n",
                    g_mtl.gputrace_path.c_str(),
                    static_cast<unsigned long long>(g_mtl.frame_seq));
        }

        g_mtl.cur_cmd       = nil;
        g_mtl.cur_drawable  = nil;
        g_mtl.frame_started = false;
        g_mtl.frame_idx     = (g_mtl.frame_idx + 1u) % kMaxFramesInFlight;
        g_mtl.frame_seq++;

        int num_keys = 0;
        const Uint8* keys = SDL_GetKeyboardState(&num_keys);
        const bool f9 = (keys && num_keys > SDL_SCANCODE_F9 && keys[SDL_SCANCODE_F9] != 0);
        if (f9 && !g_mtl.capture_f9_prev) {
            g_mtl.capture_probe_x = 0u;
            g_mtl.capture_probe_y = 0u;
            g_mtl.capture_target_frame = g_mtl.frame_seq;
            fprintf(stderr, "[metal] frame-dump armed for frame %llu (F9)\n",
                    static_cast<unsigned long long>(g_mtl.frame_seq));
        }
        g_mtl.capture_f9_prev = f9;
        const bool f10 = (keys && num_keys > SDL_SCANCODE_F10 && keys[SDL_SCANCODE_F10] != 0);
        if (f10 && !g_mtl.capture_f10_prev) {
            g_mtl.gputrace_target_frame = g_mtl.frame_seq;
            fprintf(stderr, "[metal] gputrace armed for frame %llu (F10)\n",
                    static_cast<unsigned long long>(g_mtl.frame_seq));
        }
        g_mtl.capture_f10_prev = f10;

        if (g_mtl.capture_target_frame != 0u && g_mtl.capture_target_frame == g_mtl.frame_seq) {
            g_mtl.capture_target_frame = 0u;
            g_mtl.capture_draw_idx = 0u;
            g_mtl.capture_probe_hits = 0u;
            g_mtl.capture_probe_rgb.clear();
            g_mtl.capture_dumped_progs.clear();
            char path_buf[128];
            snprintf(path_buf, sizeof(path_buf), "/tmp/bs_metal_frame_dump_%llu.log",
                     static_cast<unsigned long long>(g_mtl.frame_seq));
            g_mtl.capture_path = path_buf;
            g_mtl.capture_fp = fopen(path_buf, "w");
            if (g_mtl.capture_fp) {
                fprintf(g_mtl.capture_fp, "=== BioShock Infinite Metal Frame Dump: frame=%llu drawable=%dx%d ===\n",
                        static_cast<unsigned long long>(g_mtl.frame_seq), g_mtl.width, g_mtl.height);
            }
        }
        if (g_mtl.gputrace_target_frame != 0u && g_mtl.gputrace_target_frame == g_mtl.frame_seq) {
            g_mtl.gputrace_target_frame = 0u;
            MTLCaptureManager* mgr = [MTLCaptureManager sharedCaptureManager];
            if (![mgr supportsDestination:MTLCaptureDestinationGPUTraceDocument]) {
                fprintf(stderr, "[metal] gputrace unavailable: launch with MTL_CAPTURE_ENABLED=1\n");
            } else {
                char gp_buf[128];
                snprintf(gp_buf, sizeof(gp_buf), "/tmp/bs_metal_capture_%llu.gputrace",
                         static_cast<unsigned long long>(g_mtl.frame_seq));
                g_mtl.gputrace_path = gp_buf;
                NSString* out_path = [NSString stringWithUTF8String:gp_buf];
                [[NSFileManager defaultManager] removeItemAtPath:out_path error:nil];
                MTLCaptureDescriptor* desc = [[MTLCaptureDescriptor alloc] init];
                desc.captureObject = g_mtl.device;
                desc.destination   = MTLCaptureDestinationGPUTraceDocument;
                desc.outputURL     = [NSURL fileURLWithPath:out_path];
                NSError* cap_err = nil;
                if ([mgr startCaptureWithDescriptor:desc error:&cap_err]) {
                    g_mtl.gputrace_active = true;
                    fprintf(stderr, "[metal] gputrace started for frame %llu\n",
                            static_cast<unsigned long long>(g_mtl.frame_seq));
                } else {
                    fprintf(stderr, "[metal] gputrace start failed: %s\n",
                            cap_err ? cap_err.localizedDescription.UTF8String : "unknown");
                }
            }
        }
        if (g_mtl.msl_cache_dirty && g_mtl.msl_cache_unsaved >= 16u &&
            (g_mtl.frame_seq - g_mtl.msl_cache_last_flush_seq) >= 120u) {
            save_msl_cache_async();
        }
        if (g_mtl.window) {
            const bool focused = (SDL_GetWindowFlags(g_mtl.window) & SDL_WINDOW_INPUT_FOCUS) != 0u;
            if (focused && (!g_mtl.prev_win_focus || (g_mtl.frame_seq % 60u) == 0u)) {
                heal_relative_mouse(!g_mtl.prev_win_focus);
            }
            g_mtl.prev_win_focus = focused;
        }
        if (g_mtl.target_fps > 0) {
            const uint64_t period_ns = 1000000000ull / static_cast<uint64_t>(g_mtl.target_fps);
            uint64_t now = mtl_now_ns();
            if (g_mtl.last_swap_ns != 0u) {
                const uint64_t deadline = g_mtl.last_swap_ns + period_ns;
                if (now < deadline) {
                    uint64_t rem = deadline - now;
                    if (rem > 1500000ull) {
                        usleep(static_cast<useconds_t>((rem - 1000000ull) / 1000ull));
                    }
                    while ((now = mtl_now_ns()) < deadline) {
                        sched_yield();
                    }
                }
                g_mtl.last_swap_ns = (now > deadline) ? now : deadline;
            } else {
                g_mtl.last_swap_ns = now;
            }
        }
    }
}

int bs_gfx_metal_set_swap_interval(int interval) {
    g_mtl.vsync = interval ? 1 : 0;
    if (g_mtl.layer) {
        g_mtl.layer.displaySyncEnabled = (g_mtl.vsync != 0);
    }
    return 0;
}

void bs_gfx_metal_get_drawable_size(int* out_width, int* out_height) {
    if (g_mtl.window) {
        SDL_Metal_GetDrawableSize(g_mtl.window, out_width, out_height);
        return;
    }
    if (out_width)  *out_width  = g_mtl.width;
    if (out_height) *out_height = g_mtl.height;
}

void bs_gfx_metal_resize_window(int width, int height, bool fullscreen) {
    if (!g_mtl.window) {
        if (width > 0)  g_mtl.width  = width;
        if (height > 0) g_mtl.height = height;
        return;
    }
    uint32_t cur_flags = SDL_GetWindowFlags(g_mtl.window);
    bool was_fs = (cur_flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) != 0u;
    int cur_win_w = 0, cur_win_h = 0;
    SDL_GetWindowSize(g_mtl.window, &cur_win_w, &cur_win_h);
    int cur_draw_w = 0, cur_draw_h = 0;
    SDL_Metal_GetDrawableSize(g_mtl.window, &cur_draw_w, &cur_draw_h);
    bool size_same = fullscreen || (width <= 0 || height <= 0) ||
                     (cur_win_w == width && cur_win_h == height);
    bool layer_same = (!g_mtl.layer) ||
                      (static_cast<int>(g_mtl.layer.drawableSize.width) == cur_draw_w &&
                       static_cast<int>(g_mtl.layer.drawableSize.height) == cur_draw_h);
    if (was_fs == fullscreen && size_same && layer_same &&
        g_mtl.width == cur_draw_w && g_mtl.height == cur_draw_h) {
        return;
    }
    if (was_fs != fullscreen) {
        SDL_SetWindowFullscreen(g_mtl.window, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
        apply_window_shadow(g_mtl.window, fullscreen);
    }
    if (!fullscreen && width > 0 && height > 0 && (cur_win_w != width || cur_win_h != height)) {
        SDL_SetWindowSize(g_mtl.window, width, height);
    }
    SDL_Metal_GetDrawableSize(g_mtl.window, &g_mtl.width, &g_mtl.height);
    if (g_mtl.layer && g_mtl.width > 0 && g_mtl.height > 0) {
        CGSize cur_sz = g_mtl.layer.drawableSize;
        if (static_cast<int>(cur_sz.width) != g_mtl.width ||
            static_cast<int>(cur_sz.height) != g_mtl.height) {
            g_mtl.layer.drawableSize = CGSizeMake(g_mtl.width, g_mtl.height);
        }
    }
    heal_relative_mouse(true);
}

void* bs_gfx_metal_get_proc(const char* name) {
    if (!name) return nullptr;
    for (const auto& e : kMetalProcs) {
        if (strcmp(e.name, name) == 0) return e.fn;
    }
    static std::mutex s_miss_mtx;
    static std::unordered_set<std::string> s_miss_seen;
    {
        std::lock_guard<std::mutex> lk(s_miss_mtx);
        if (s_miss_seen.insert(name).second) {
            fprintf(stderr, "[metal-UNIMPL-PROC] %s\n", name);
        }
    }
    return nullptr;
}

} // extern "C"

/**
 * gfx_shader_trans.cpp — In-process GLSL -> SPIR-V -> MSL 2.4 translator
 */
#include "gfx_shader_trans.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef BS_HAVE_METAL_SHADER_TOOLS
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>
#include <spirv_msl.hpp>
#endif

namespace {

void set_err(BsGfxTranslatedShader* out, const char* msg) {
    if (!out) return;
    out->ok = false;
    snprintf(out->error_log, sizeof(out->error_log), "%s", msg ? msg : "unknown error");
}

void copy_name(char dst[64], const std::string& src) {
    snprintf(dst, 64, "%s", src.c_str());
}

#ifdef BS_HAVE_METAL_SHADER_TOOLS
/* Line-by-line preprocessor: rewrites `#version 150 core` -> `#version 410 core`
 * and inserts `invariant gl_Position;` after the final `#extension` (or `#version`). */
std::string preprocess_aspyr_glsl(const char* glsl_source,
                                  BsGfxShaderStage stage,
                                  bool inject_invariant) {
    std::string src(glsl_source ? glsl_source : "");
    const bool need_invariant = (stage == BS_GFX_STAGE_VERT && inject_invariant &&
                                 src.find("invariant gl_Position;") == std::string::npos);

    std::string out;
    out.reserve(src.size() + 64);

    size_t pos = 0;
    size_t insert_after_pos = 0;
    bool found_header = false;

    while (pos < src.size()) {
        size_t nl = src.find('\n', pos);
        size_t line_end = (nl == std::string::npos) ? src.size() : (nl + 1);
        std::string line = src.substr(pos, line_end - pos);

        /* Trim leading whitespace for directive detection. */
        size_t first_nw = line.find_first_not_of(" \t\r");
        if (first_nw != std::string::npos && line[first_nw] == '#') {
            if (line.compare(first_nw, 8, "#version") == 0 &&
                line.find("150") != std::string::npos) {
                line = "#version 410 core\n";
                out.append(line);
                insert_after_pos = out.size();
                found_header = true;
                pos = line_end;
                continue;
            }
            if (line.compare(first_nw, 10, "#extension") == 0) {
                out.append(line);
                insert_after_pos = out.size();
                found_header = true;
                pos = line_end;
                continue;
            }
        }
        out.append(line);
        pos = line_end;
    }

    if (need_invariant && found_header) {
        out.insert(insert_after_pos, "invariant gl_Position;\n");
    }
    return out;
}

void ensure_glslang_init() {
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        glslang_initialize_process();
    });
}

glslang_shader_t* compile_glsl_stage(const std::string& pre_src,
                                     glslang_stage_t gstage,
                                     BsGfxTranslatedShader* err_out) {
    glslang_input_t input = {};
    input.language                          = GLSLANG_SOURCE_GLSL;
    input.stage                             = gstage;
    input.client                            = GLSLANG_CLIENT_OPENGL;
    input.client_version                    = GLSLANG_TARGET_OPENGL_450;
    input.target_language                   = GLSLANG_TARGET_SPV;
    input.target_language_version           = GLSLANG_TARGET_SPV_1_0;
    input.code                              = pre_src.c_str();
    input.default_version                   = 410;
    input.default_profile                   = GLSLANG_CORE_PROFILE;
    input.force_default_version_and_profile = 0;
    input.forward_compatible                = 0;
    input.messages                          = GLSLANG_MSG_DEFAULT_BIT;
    input.resource                          = glslang_default_resource();

    glslang_shader_t* shader = glslang_shader_create(&input);
    if (!shader) {
        set_err(err_out, "glslang_shader_create failed");
        return nullptr;
    }
    glslang_shader_set_options(
        shader, GLSLANG_SHADER_AUTO_MAP_BINDINGS | GLSLANG_SHADER_AUTO_MAP_LOCATIONS);

    if (!glslang_shader_preprocess(shader, &input)) {
        set_err(err_out, glslang_shader_get_info_log(shader));
        glslang_shader_delete(shader);
        return nullptr;
    }
    if (!glslang_shader_parse(shader, &input)) {
        set_err(err_out, glslang_shader_get_info_log(shader));
        glslang_shader_delete(shader);
        return nullptr;
    }
    return shader;
}

bool translate_spv_to_msl(std::vector<uint32_t>                     spv,
                          BsGfxShaderStage                          stage,
                          bool                                      fixup_clipspace,
                          bool                                      flip_vert_y,
                          const BsGfxLocationOverride*              loc_overrides,
                          uint32_t                                  loc_override_count,
                          const std::vector<BsGfxLocationOverride>* varying_overrides,
                          BsGfxTranslatedShader*                    out) {
    try {
        spirv_cross::CompilerMSL msl(std::move(spv));
        spirv_cross::CompilerMSL::Options msl_opts;
        msl_opts.set_msl_version(2, 4);
        msl_opts.platform = spirv_cross::CompilerMSL::Options::macOS;
        msl_opts.enable_decoration_binding = true;
        msl.set_msl_options(msl_opts);

        spirv_cross::CompilerGLSL::Options common_opts = msl.get_common_options();
        common_opts.vertex.fixup_clipspace = fixup_clipspace;
        common_opts.vertex.flip_vert_y     = flip_vert_y;
        msl.set_common_options(common_opts);

        const spirv_cross::ShaderResources res = msl.get_shader_resources();

        /* Apply explicit glBindAttribLocation / glBindFragDataLocation overrides before compile. */
        if (loc_overrides && loc_override_count > 0) {
            const auto& targets =
                (stage == BS_GFX_STAGE_VERT) ? res.stage_inputs : res.stage_outputs;
            for (const auto& t : targets) {
                const std::string tname = msl.get_name(t.id);
                for (uint32_t i = 0; i < loc_override_count; i++) {
                    if (loc_overrides[i].name && tname == loc_overrides[i].name) {
                        msl.set_decoration(t.id, spv::DecorationLocation, loc_overrides[i].location);
                        break;
                    }
                }
            }
        }

        /* Apply synchronized inter-stage varying locations (VS stage_outputs <-> FS stage_inputs)
         * matched by GLSL variable name so Aspyr's unlocated varyingTEXCOORD* always align. */
        if (varying_overrides && !varying_overrides->empty()) {
            const auto& varyings =
                (stage == BS_GFX_STAGE_VERT) ? res.stage_outputs : res.stage_inputs;
            for (const auto& v : varyings) {
                const std::string vname = msl.get_name(v.id);
                for (const auto& ov : *varying_overrides) {
                    if (ov.name && vname == ov.name) {
                        msl.set_decoration(v.id, spv::DecorationLocation, ov.location);
                        break;
                    }
                }
            }
        }

        /* Remap UBOs to sequential [[buffer(0..N-1)]] and samplers to [[texture(0..M-1)]]/[[sampler(0..M-1)]]
         * so vertex attribute buffers safely occupy [[buffer(16..30)]] with zero overlap. */
        uint32_t ubo_slot = 0;
        for (const auto& u : res.uniform_buffers) {
            msl.set_decoration(u.id, spv::DecorationBinding, ubo_slot++);
        }
        uint32_t smp_slot = 0;
        for (const auto& s : res.sampled_images) {
            msl.set_decoration(s.id, spv::DecorationBinding, smp_slot++);
        }
        for (const auto& s : res.separate_images) {
            msl.set_decoration(s.id, spv::DecorationBinding, smp_slot++);
        }

        std::string msl_code = msl.compile();
        /* SPIRV-Cross emits explicit fast::clamp / fast::max / fast::min even when
         * MTLCompileOptions.fastMathEnabled = NO, which opts into NaN-unsafe fast-math
         * instructions on Apple GPUs (propagating NaN through saturate/clamp/max/min).
         * Rewrite them to IEEE precise:: equivalents so NaNs are suppressed to the finite bound. */
        {
            static const struct { const char* from; const char* to; } kFastToPrecise[] = {
                {"fast::clamp(", "precise::clamp("},
                {"fast::max(",   "precise::max("},
                {"fast::min(",   "precise::min("},
            };
            for (const auto& rule : kFastToPrecise) {
                const size_t flen = strlen(rule.from);
                const size_t tlen = strlen(rule.to);
                size_t p = 0;
                while ((p = msl_code.find(rule.from, p)) != std::string::npos) {
                    msl_code.replace(p, flen, rule.to, tlen);
                    p += tlen;
                }
            }
        }
        if (stage == BS_GFX_STAGE_FRAG) {
            /* Sanitize float color outputs in fragment shaders so NaN / +-Inf / FP16-overflowing
             * values (> 65504) cannot poison RGBA16F/RG11B10F HDR bloom targets. */
            const size_t st_pos = msl_code.find("struct main0_out");
            if (st_pos != std::string::npos) {
                const size_t ob = msl_code.find('{', st_pos);
                const size_t cb = (ob != std::string::npos) ? msl_code.find("};", ob) : std::string::npos;
                if (ob != std::string::npos && cb != std::string::npos) {
                    std::string sanitize_stmts;
                    size_t line_start = ob + 1;
                    while (line_start < cb) {
                        size_t line_end = msl_code.find('\n', line_start);
                        if (line_end == std::string::npos || line_end > cb) line_end = cb;
                        std::string line = msl_code.substr(line_start, line_end - line_start);
                        if (line.find("[[color(") != std::string::npos) {
                            size_t p = line.find_first_not_of(" \t\r");
                            if (p != std::string::npos) {
                                size_t sp = line.find_first_of(" \t", p);
                                if (sp != std::string::npos) {
                                    std::string ty = line.substr(p, sp - p);
                                    size_t np = line.find_first_not_of(" \t", sp);
                                    size_t ne = (np != std::string::npos) ? line.find_first_of(" \t[;", np) : std::string::npos;
                                    if (np != std::string::npos && ne != std::string::npos) {
                                        /* Skip array members (e.g. `float4 m[2] [[color(0)]]`) so we never emit invalid assignment. */
                                        if (line[ne] == '[' && line.compare(ne, 2, "[[") != 0) {
                                            line_start = (line_end < cb) ? (line_end + 1) : cb;
                                            continue;
                                        }
                                        std::string field = line.substr(np, ne - np);
                                        /* Clamp uniformly to [-64000, 64000] (strictly below RG11B10Float fp10
                                         * blue max 64512 and RGBA16F max 65504) so neither format overflows to
                                         * +Inf, while preserving UE3 linear SceneDepth written to .x (red) of
                                         * fragdata0 up to 64,000 Unreal Units without clipping distant sky/fog. */
                                        if (ty == "float4") {
                                            sanitize_stmts += "out." + field + " = select(precise::clamp(out." + field +
                                                ", float4(-64000.0f), float4(64000.0f)), "
                                                "float4(0.0f), !isfinite(out." + field + ")); ";
                                        } else if (ty == "float3") {
                                            sanitize_stmts += "out." + field + " = select(precise::clamp(out." + field +
                                                ", float3(-64000.0f), float3(64000.0f)), "
                                                "float3(0.0f), !isfinite(out." + field + ")); ";
                                        } else if (ty == "float2") {
                                            sanitize_stmts += "out." + field + " = select(precise::clamp(out." + field +
                                                ", float2(-64000.0f), float2(64000.0f)), "
                                                "float2(0.0f), !isfinite(out." + field + ")); ";
                                        } else if (ty == "float") {
                                            sanitize_stmts += "out." + field + " = isfinite(out." + field +
                                                ") ? precise::clamp(out." + field + ", -64000.0f, 64000.0f) : 0.0f; ";
                                        } else if (ty == "half4") {
                                            sanitize_stmts += "out." + field + " = select(precise::clamp(out." + field +
                                                ", half4(-64000.0h), half4(64000.0h)), "
                                                "half4(0.0h), !isfinite(out." + field + ")); ";
                                        } else if (ty == "half3") {
                                            sanitize_stmts += "out." + field + " = select(precise::clamp(out." + field +
                                                ", half3(-64000.0h), half3(64000.0h)), "
                                                "half3(0.0h), !isfinite(out." + field + ")); ";
                                        } else if (ty == "half2") {
                                            sanitize_stmts += "out." + field + " = select(precise::clamp(out." + field +
                                                ", half2(-64000.0h), half2(64000.0h)), "
                                                "half2(0.0h), !isfinite(out." + field + ")); ";
                                        } else if (ty == "half") {
                                            sanitize_stmts += "out." + field + " = isfinite(out." + field +
                                                ") ? precise::clamp(out." + field + ", -64000.0h, 64000.0h) : 0.0h; ";
                                        }
                                    }
                                }
                            }
                        }
                        line_start = (line_end < cb) ? (line_end + 1) : cb;
                    }
                    if (!sanitize_stmts.empty()) {
                        const std::string needle = "return out;";
                        const std::string repl = "{ " + sanitize_stmts + "return out; }";
                        size_t fn_pos = msl_code.find("fragment main0_out main0", cb);
                        if (fn_pos != std::string::npos) {
                            size_t pos = fn_pos;
                            while ((pos = msl_code.find(needle, pos)) != std::string::npos) {
                                msl_code.replace(pos, needle.size(), repl);
                                pos += repl.size();
                            }
                        }
                    }
                }
            }
        }
        out->msl_source = static_cast<char*>(malloc(msl_code.size() + 1));
        if (!out->msl_source) {
            set_err(out, "OOM allocating MSL source");
            return false;
        }
        memcpy(out->msl_source, msl_code.c_str(), msl_code.size() + 1);

        if (stage == BS_GFX_STAGE_VERT) {
            for (const auto& a : res.stage_inputs) {
                if (out->attrib_count >= BS_GFX_MAX_REFLECT_ATTRIBS) break;
                BsGfxShaderBinding& b = out->attribs[out->attrib_count++];
                copy_name(b.name, msl.get_name(a.id));
                b.binding = msl.get_decoration(a.id, spv::DecorationLocation);
                b.aux = 0;
                const auto& atype = msl.get_type(a.base_type_id);
                if (atype.basetype == spirv_cross::SPIRType::UInt)      b.dim = BS_GFX_ATTR_UINT;
                else if (atype.basetype == spirv_cross::SPIRType::Int)  b.dim = BS_GFX_ATTR_INT;
                else                                                    b.dim = BS_GFX_ATTR_FLOAT;
            }
        } else {
            for (const auto& o : res.stage_outputs) {
                if (out->output_count >= BS_GFX_MAX_REFLECT_OUTPUTS) break;
                BsGfxShaderBinding& b = out->outputs[out->output_count++];
                copy_name(b.name, msl.get_name(o.id));
                b.binding = msl.get_decoration(o.id, spv::DecorationLocation);
                b.aux = 0;
                b.dim = 0;
            }
        }

        for (const auto& u : res.uniform_buffers) {
            if (out->ubo_count >= BS_GFX_MAX_REFLECT_UBOS) break;
            BsGfxShaderBinding& b = out->ubos[out->ubo_count++];
            std::string bname = msl.get_name(u.base_type_id);
            if (bname.empty()) bname = msl.get_name(u.id);
            copy_name(b.name, bname);
            b.binding = msl.get_decoration(u.id, spv::DecorationBinding);
            const auto& type = msl.get_type(u.base_type_id);
            b.aux = static_cast<uint32_t>(msl.get_declared_struct_size(type));
            b.dim = 0;
        }

        auto reflect_image = [&](const spirv_cross::Resource& s) {
            if (out->sampler_count >= BS_GFX_MAX_REFLECT_SAMPLERS) return;
            BsGfxShaderBinding& b = out->samplers[out->sampler_count++];
            copy_name(b.name, msl.get_name(s.id));
            uint32_t slot = msl.get_decoration(s.id, spv::DecorationBinding);
            b.binding = slot;
            b.aux     = slot;
            const auto& stype = msl.get_type(s.type_id);
            if (stype.image.dim == spv::DimBuffer)                         b.dim = BS_GFX_SAMPLER_BUFFER;
            else if (stype.image.dim == spv::DimCube)                      b.dim = BS_GFX_SAMPLER_CUBE;
            else if (stype.image.dim == spv::Dim3D)                        b.dim = BS_GFX_SAMPLER_3D;
            else if (stype.image.dim == spv::Dim2D && stype.image.ms)      b.dim = BS_GFX_SAMPLER_2D_MS;
            else if (stype.image.dim == spv::Dim2D && stype.image.arrayed) b.dim = BS_GFX_SAMPLER_2D_ARRAY;
            else                                                           b.dim = BS_GFX_SAMPLER_2D;
        };
        for (const auto& s : res.sampled_images)  reflect_image(s);
        for (const auto& s : res.separate_images) reflect_image(s);

        out->ok = true;
        return true;
    } catch (const std::exception& e) {
        set_err(out, e.what());
        return false;
    }
}
#endif

} // namespace

extern "C" {

bool bs_gfx_shader_translator_available(void) {
#ifdef BS_HAVE_METAL_SHADER_TOOLS
    return true;
#else
    return false;
#endif
}

void bs_gfx_translated_shader_free(BsGfxTranslatedShader* s) {
    if (!s) return;
    free(s->msl_source);
    s->msl_source = nullptr;
}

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
                                          BsGfxTranslatedShader*       out_frag) {
    if (!out_vert || !out_frag) return false;
    memset(out_vert, 0, sizeof(*out_vert));
    memset(out_frag, 0, sizeof(*out_frag));
    if (!vert_glsl || !vert_glsl[0] || !frag_glsl || !frag_glsl[0]) {
        set_err(out_vert, "empty GLSL source");
        return false;
    }

#ifndef BS_HAVE_METAL_SHADER_TOOLS
    (void)fixup_clipspace; (void)flip_vert_y; (void)inject_invariant;
    (void)vert_overrides; (void)vert_override_count;
    (void)frag_overrides; (void)frag_override_count;
    set_err(out_vert, "built without glslang/spirv-cross");
    return false;
#else
    ensure_glslang_init();
    const std::string pre_v = preprocess_aspyr_glsl(vert_glsl, BS_GFX_STAGE_VERT, inject_invariant);
    const std::string pre_f = preprocess_aspyr_glsl(frag_glsl, BS_GFX_STAGE_FRAG, false);

    glslang_shader_t* vsh = compile_glsl_stage(pre_v, GLSLANG_STAGE_VERTEX, out_vert);
    if (!vsh) return false;
    glslang_shader_t* fsh = compile_glsl_stage(pre_f, GLSLANG_STAGE_FRAGMENT, out_frag);
    if (!fsh) {
        glslang_shader_delete(vsh);
        return false;
    }

    glslang_program_t* program = glslang_program_create();
    if (!program) {
        glslang_shader_delete(vsh);
        glslang_shader_delete(fsh);
        set_err(out_vert, "glslang_program_create failed");
        return false;
    }
    glslang_program_add_shader(program, vsh);
    glslang_program_add_shader(program, fsh);

    if (!glslang_program_link(program, GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_DEFAULT_BIT)) {
        set_err(out_vert, glslang_program_get_info_log(program));
        glslang_program_delete(program);
        glslang_shader_delete(vsh);
        glslang_shader_delete(fsh);
        return false;
    }
    (void)glslang_program_map_io(program);

    glslang_program_SPIRV_generate(program, GLSLANG_STAGE_VERTEX);
    const size_t v_words = glslang_program_SPIRV_get_size(program);
    std::vector<uint32_t> v_spv(v_words);
    if (v_words > 0) glslang_program_SPIRV_get(program, v_spv.data());

    glslang_program_SPIRV_generate(program, GLSLANG_STAGE_FRAGMENT);
    const size_t f_words = glslang_program_SPIRV_get_size(program);
    std::vector<uint32_t> f_spv(f_words);
    if (f_words > 0) glslang_program_SPIRV_get(program, f_spv.data());

    const char* spv_msgs = glslang_program_SPIRV_get_messages(program);
    if (v_words == 0 || f_words == 0) {
        set_err(out_vert, spv_msgs ? spv_msgs : "SPIR-V generation returned 0 words");
        glslang_program_delete(program);
        glslang_shader_delete(vsh);
        glslang_shader_delete(fsh);
        return false;
    }
    glslang_program_delete(program);
    glslang_shader_delete(vsh);
    glslang_shader_delete(fsh);

    /* Deterministically map every inter-stage varying name to a single shared location
     * across VS stage_outputs and FS stage_inputs (handles Aspyr shaders that declare
     * varyingTEXCOORD* in different orders between vertex and fragment stages). */
    std::vector<std::string> varying_names;
    std::vector<BsGfxLocationOverride> varying_ov;
    try {
        spirv_cross::Compiler v_ref(v_spv);
        const auto v_res = v_ref.get_shader_resources();
        for (const auto& o : v_res.stage_outputs) {
            std::string name = v_ref.get_name(o.id);
            if (!name.empty()) varying_names.push_back(std::move(name));
        }
        spirv_cross::Compiler f_ref(f_spv);
        const auto f_res = f_ref.get_shader_resources();
        for (const auto& in : f_res.stage_inputs) {
            std::string name = f_ref.get_name(in.id);
            if (name.empty()) continue;
            bool exists = false;
            for (const auto& vn : varying_names) {
                if (vn == name) { exists = true; break; }
            }
            if (!exists) varying_names.push_back(std::move(name));
        }
    } catch (const std::exception& e) {
        set_err(out_vert, e.what());
        return false;
    }
    varying_ov.reserve(varying_names.size());
    for (uint32_t i = 0; i < varying_names.size(); i++) {
        varying_ov.push_back({varying_names[i].c_str(), i});
    }

    if (!translate_spv_to_msl(std::move(v_spv), BS_GFX_STAGE_VERT, fixup_clipspace, flip_vert_y,
                              vert_overrides, vert_override_count, &varying_ov, out_vert)) {
        return false;
    }
    if (!translate_spv_to_msl(std::move(f_spv), BS_GFX_STAGE_FRAG, fixup_clipspace, false,
                              frag_overrides, frag_override_count, &varying_ov, out_frag)) {
        bs_gfx_translated_shader_free(out_vert);
        return false;
    }
    return true;
#endif
}

bool bs_gfx_translate_glsl_to_msl(const char*            glsl_source,
                                  BsGfxShaderStage       stage,
                                  bool                   fixup_clipspace,
                                  bool                   inject_invariant,
                                  BsGfxTranslatedShader* out) {
    return bs_gfx_translate_glsl_to_msl_ex(
        glsl_source, stage, fixup_clipspace, inject_invariant, nullptr, 0, out);
}

bool bs_gfx_translate_glsl_to_msl_ex(const char*                  glsl_source,
                                     BsGfxShaderStage             stage,
                                     bool                         fixup_clipspace,
                                     bool                         inject_invariant,
                                     const BsGfxLocationOverride* loc_overrides,
                                     uint32_t                     loc_override_count,
                                     BsGfxTranslatedShader*       out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!glsl_source || !glsl_source[0]) {
        set_err(out, "empty GLSL source");
        return false;
    }

#ifndef BS_HAVE_METAL_SHADER_TOOLS
    (void)stage; (void)fixup_clipspace; (void)inject_invariant;
    (void)loc_overrides; (void)loc_override_count;
    set_err(out, "built without glslang/spirv-cross (install via brew install glslang spirv-cross)");
    return false;
#else
    ensure_glslang_init();
    const std::string pre = preprocess_aspyr_glsl(glsl_source, stage, inject_invariant);
    const glslang_stage_t gstage =
        (stage == BS_GFX_STAGE_VERT) ? GLSLANG_STAGE_VERTEX : GLSLANG_STAGE_FRAGMENT;

    glslang_shader_t* shader = compile_glsl_stage(pre, gstage, out);
    if (!shader) return false;

    glslang_program_t* program = glslang_program_create();
    if (!program) {
        glslang_shader_delete(shader);
        set_err(out, "glslang_program_create failed");
        return false;
    }
    glslang_program_add_shader(program, shader);

    if (!glslang_program_link(program, GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_DEFAULT_BIT)) {
        set_err(out, glslang_program_get_info_log(program));
        glslang_program_delete(program);
        glslang_shader_delete(shader);
        return false;
    }
    (void)glslang_program_map_io(program);
    glslang_program_SPIRV_generate(program, gstage);

    const size_t word_count = glslang_program_SPIRV_get_size(program);
    if (word_count == 0) {
        set_err(out, glslang_program_SPIRV_get_messages(program));
        glslang_program_delete(program);
        glslang_shader_delete(shader);
        return false;
    }

    std::vector<uint32_t> spv(word_count);
    glslang_program_SPIRV_get(program, spv.data());
    glslang_program_delete(program);
    glslang_shader_delete(shader);

    return translate_spv_to_msl(std::move(spv), stage, fixup_clipspace, false,
                                loc_overrides, loc_override_count, nullptr, out);
#endif
}

} // extern "C"

// Shader-cache loader test: compile a vertex/fragment pair with shaderc at test
// time, write it in dmsh_build's output shape (<key>_b.spv + <key>_b.json), then
// load it through the same code the NVN replay uses.
#include "nvn_spv.h"
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

typedef void *shaderc_compiler_t;
typedef void *shaderc_compile_options_t;
typedef void *shaderc_compilation_result_t;
typedef struct { void *p; } shaderc_shim;

// Add unused translator-style capabilities to an otherwise valid shader. A
// second fixture declares a 64-bit type to check that its capability remains.
static uint32_t *shader_with_extra_caps(const uint32_t *src, size_t words, int float_type, int interlock_mode, size_t *out_words) {
    static const char ext[] = "SPV_EXT_fragment_shader_interlock";
    const size_t ext_words = (sizeof ext + 3) / 4;
    uint32_t *dst = calloc(words + 5 + ext_words + (float_type ? 3 : 0) + (interlock_mode ? 3 : 0), sizeof *dst);
    if (!dst) return NULL;
    memcpy(dst, src, 5 * sizeof *dst);
    if (float_type) dst[3]++;
    size_t i = 5, n = 5;
    while (i < words && (src[i] & 0xffff) == 17) {
        size_t wc = src[i] >> 16;
        memcpy(dst + n, src + i, wc * sizeof *dst); n += wc; i += wc;
    }
    dst[n++] = (2u << 16) | 17u; dst[n++] = 10;    // Float64
    dst[n++] = (2u << 16) | 17u; dst[n++] = 5378;  // PixelInterlockEXT
    dst[n++] = ((uint32_t)(1 + ext_words) << 16) | 10u;
    memcpy(dst + n, ext, sizeof ext); n += ext_words;
    int inserted = 0;
    while (i < words) {
        size_t wc = src[i] >> 16;
        if (float_type && !inserted && (src[i] & 0xffff) == 54) {
            dst[n++] = (3u << 16) | 22u; dst[n++] = src[3]; dst[n++] = 64;
            inserted = 1;
        }
        memcpy(dst + n, src + i, wc * sizeof *dst); n += wc;
        if (interlock_mode && (src[i] & 0xffff) == 15) {
            dst[n++] = (3u << 16) | 16u; dst[n++] = src[i + 2]; dst[n++] = 5366;
            interlock_mode = 0;
        }
        i += wc;
    }
    if ((float_type && !inserted) || interlock_mode) { free(dst); return NULL; }
    *out_words = n;
    return dst;
}

static int has_capability(const nvn_shader *shader, uint32_t capability) {
    for (size_t i = 5; i < shader->spv_words; i += shader->spv[i] >> 16)
        if ((shader->spv[i] & 0xffff) == 17 && shader->spv[i + 1] == capability) return 1;
    return 0;
}

static int has_nonwritable(const nvn_shader *shader, uint32_t variable) {
    for (size_t i = 5; i < shader->spv_words; i += shader->spv[i] >> 16)
        if ((shader->spv[i] & 0xffff) == 71 && (shader->spv[i] >> 16) >= 3 &&
            shader->spv[i + 1] == variable && shader->spv[i + 2] == 24) return 1;
    return 0;
}

static int has_interlock_extension(const nvn_shader *shader) {
    static const char name[] = "SPV_EXT_fragment_shader_interlock";
    for (size_t i = 5; i < shader->spv_words; i += shader->spv[i] >> 16) {
        uint32_t wc = shader->spv[i] >> 16;
        if ((shader->spv[i] & 0xffff) == 10 && wc > 1 &&
            (wc - 1) * sizeof(uint32_t) >= sizeof name &&
            memcmp(&shader->spv[i + 1], name, sizeof name) == 0) return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    void *lib = dlopen("libshaderc_shared.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { printf("SKIP: libshaderc is not installed\n"); return 0; }
    shaderc_compiler_t (*compiler_init)(void) = (void *)dlsym(lib, "shaderc_compiler_initialize");
    shaderc_compile_options_t (*opts_init)(void) = (void *)dlsym(lib, "shaderc_compile_options_initialize");
    shaderc_compilation_result_t (*compile)(shaderc_compiler_t, const char *, size_t, int, const char *, const char *, shaderc_compile_options_t) = (void *)dlsym(lib, "shaderc_compile_into_spv");
    const uint32_t *(*bytes)(shaderc_compilation_result_t) = (void *)dlsym(lib, "shaderc_result_get_bytes");
    size_t (*length)(shaderc_compilation_result_t) = (void *)dlsym(lib, "shaderc_result_get_length");
    int (*status)(shaderc_compilation_result_t) = (void *)dlsym(lib, "shaderc_result_get_compilation_status");
    const char *(*errmsg)(shaderc_compilation_result_t) = (void *)dlsym(lib, "shaderc_result_get_error_message");
    if (!compiler_init || !opts_init || !compile || !bytes || !length || !status) { printf("SKIP: shaderc API incomplete\n"); return 0; }
    shaderc_compiler_t c = compiler_init();
    shaderc_compile_options_t o = opts_init();
    const char *vs_src =
        "#version 450\n"
        "layout(location=0) in vec2 pos;\n"
        "layout(set=0,binding=1) uniform UBO { vec4 tint; } ubo;\n"
        "layout(location=0) out vec2 uv;\n"
        "void main(){ uv=pos; gl_Position=vec4(pos,0,1); }\n";
    const char *fs_src =
        "#version 450\n"
        "layout(location=0) in vec2 uv;\n"
        "layout(set=0,binding=2) uniform sampler2D tex;\n"
        "layout(set=0,binding=3) uniform CB { vec4 color; } cb;\n"
        "layout(location=0) out vec4 outColor;\n"
        "void main(){ outColor=texture(tex,uv)*cb.color; }\n";
    shaderc_compilation_result_t rv = compile(c, vs_src, strlen(vs_src), 0, "t.vert", "main", o);   // shaderc_vertex_shader
    shaderc_compilation_result_t rf = compile(c, fs_src, strlen(fs_src), 1, "t.frag", "main", o);   // shaderc_fragment_shader
    if (!rv || status(rv) != 0 || !rf || status(rf) != 0) {
        printf("FAIL: shaderc: %s\n", (rf && status(rf)) ? errmsg(rf) : (rv ? errmsg(rv) : "no result"));
        return 1;
    }
    char dir[] = "/tmp/nvn-shader-XXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    const char *key = "0123456789abcdef";
    char path[512];
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, key);
    FILE *f = fopen(path, "wb");
    size_t fixture_words = 0;
    uint32_t *fixture = shader_with_extra_caps(bytes(rv), length(rv) / 4, 0, 0, &fixture_words);
    if (!f || !fixture || fwrite(fixture, sizeof *fixture, fixture_words, f) != fixture_words) { printf("FAIL: write vertex SPIR-V\n"); return 1; }
    fclose(f);
    free(fixture);
    snprintf(path, sizeof path, "%s/%s_b.json", dir, key);
    f = fopen(path, "w");
    if (!f) { printf("FAIL: write json\n"); return 1; }
    fprintf(f, "{\"stage\":\"vertex\",\"entry\":\"main0\",\"c1\":\"0102ff\",\"bindings\":["
               "{\"arg_id\":1,\"kind\":\"cbuf\",\"reg\":7,\"msl_type\":\"constant cb7*\"},"
               "{\"arg_id\":2,\"kind\":\"tex\",\"reg\":3,\"msl_type\":\"texture2d<float>\"},"
               "{\"arg_id\":3,\"kind\":\"cbuf\",\"reg\":8}],"
               "\"vertex_inputs\":[{\"location\":0,\"msl_type\":\"float2\"}],"
               "\"raster\":{\"colors\":[0]}}\n");
    fclose(f);
    nvn_shader vs;
    if (nvn_shader_load(dir, key, &vs) != 0) { printf("FAIL: load vertex shader: %s\n", vs.load_error); return 1; }
    if (has_capability(&vs, 10) || has_capability(&vs, 5378) || has_interlock_extension(&vs)) {
        printf("FAIL: unused Float64 or interlock capability retained\n"); return 1;
    }
    if (strcmp(vs.entry, "main")) { printf("FAIL: the pipeline entry is '%s', not the SPIR-V entry 'main'\n", vs.entry); return 1; }
    if (strcmp(vs.stage, "vertex") || vs.ndesc != 1 || vs.desc[0].type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
        printf("FAIL: vertex reflection: stage '%s', %d descriptors, first type %d\n", vs.stage, vs.ndesc, vs.ndesc ? (int)vs.desc[0].type : -1);
        return 1;
    }
    const nvn_refl_bind *b = nvn_shader_bind(&vs, 1);
    if (!b || strcmp(b->kind, "cbuf") || b->reg != 7) { printf("FAIL: vertex binding 1 is not cbuf 7\n"); return 1; }
    if (vs.c1_len != 3 || vs.c1[0] != 1 || vs.c1[1] != 2 || vs.c1[2] != 0xff) { printf("FAIL: c1 is not 0102ff\n"); return 1; }
    if (vs.nvin != 1 || vs.vin[0].location != 0 || strcmp(vs.vin[0].type, "float2")) { printf("FAIL: vertex input reflection\n"); return 1; }
    if (vs.color_mask != 1) { printf("FAIL: color mask %d\n", vs.color_mask); return 1; }
    nvn_shader_free(&vs);

    const char *float_key = "4444444444444444";
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, float_key);
    f = fopen(path, "wb");
    fixture = shader_with_extra_caps(bytes(rv), length(rv) / 4, 1, 0, &fixture_words);
    if (!f || !fixture || fwrite(fixture, sizeof *fixture, fixture_words, f) != fixture_words) {
        printf("FAIL: write Float64 fixture\n"); return 1;
    }
    fclose(f);
    free(fixture);
    if (nvn_shader_load(dir, float_key, &vs) != 0 || !has_capability(&vs, 10) || has_capability(&vs, 5378) || has_interlock_extension(&vs)) {
        printf("FAIL: used Float64 capability was not preserved\n"); return 1;
    }
    nvn_shader_free(&vs);

    const char *interlock_key = "5555555555555555";
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, interlock_key);
    f = fopen(path, "wb");
    fixture = shader_with_extra_caps(bytes(rf), length(rf) / 4, 0, 1, &fixture_words);
    if (!f || !fixture || fwrite(fixture, sizeof *fixture, fixture_words, f) != fixture_words) {
        printf("FAIL: write interlock fixture\n"); return 1;
    }
    fclose(f);
    free(fixture);
    if (nvn_shader_load(dir, interlock_key, &vs) != 0 || !has_capability(&vs, 5378) || has_capability(&vs, 10) || !has_interlock_extension(&vs)) {
        printf("FAIL: used interlock capability was not preserved\n"); return 1;
    }
    nvn_shader_free(&vs);

    const char *buffer_sources[2] = {
        "#version 450\nlayout(set=0,binding=6) buffer B { vec4 v; } buf;\n"
        "void main(){ gl_Position=buf.v; }\n",
        "#version 450\nlayout(set=0,binding=6) buffer B { vec4 v; } buf;\n"
        "void main(){ buf.v=vec4(1); gl_Position=buf.v; }\n"
    };
    const char *buffer_keys[2] = {"6666666666666666", "7777777777777777"};
    for (int i = 0; i < 2; i++) {
        shaderc_compilation_result_t r = compile(c, buffer_sources[i], strlen(buffer_sources[i]), 0,
                                                 "buffer.vert", "main", o);
        if (!r || status(r) != 0) { printf("FAIL: storage-buffer shader compile\n"); return 1; }
        snprintf(path, sizeof path, "%s/%s_b.spv", dir, buffer_keys[i]);
        f = fopen(path, "wb");
        if (!f || fwrite(bytes(r), 1, length(r), f) != length(r)) { printf("FAIL: write storage shader\n"); return 1; }
        fclose(f);
        if (nvn_shader_load(dir, buffer_keys[i], &vs) != 0 || vs.ndesc != 1 ||
            vs.desc[0].type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
            has_nonwritable(&vs, vs.desc[0].variable_id) != (i == 0)) {
            printf("FAIL: storage-buffer read-only proof for fixture %d\n", i); return 1;
        }
        nvn_shader_free(&vs);
    }

    char archive[sizeof dir + sizeof ".img"];
    snprintf(archive, sizeof archive, "%s.img", dir);
    pid_t packer = fork();
    if (packer == 0) {
        execlp("python3", "python3", argv[1], dir, archive, (char *)NULL);
        _exit(127);
    }
    int pack_status;
    if (packer < 0 || waitpid(packer, &pack_status, 0) != packer ||
        !WIFEXITED(pack_status) || WEXITSTATUS(pack_status)) {
        printf("FAIL: pack shader image\n");
        return 1;
    }
    if (nvn_shader_load(archive, key, &vs) != 0 || strcmp(vs.stage, "vertex") ||
        vs.ndesc != 1 || vs.c1_len != 3 || vs.c1[2] != 0xff) {
        printf("FAIL: load SPIR-V and metadata from shader image: %s\n", vs.load_error);
        unlink(archive);
        return 1;
    }
    nvn_shader_free(&vs);
    unlink(archive);

    snprintf(path, sizeof path, "%s/%s_b.spv", dir, key);
    f = fopen(path, "wb");
    if (!f || fwrite(bytes(rf), 1, length(rf), f) != length(rf)) { printf("FAIL: write fragment SPIR-V\n"); return 1; }
    fclose(f);
    snprintf(path, sizeof path, "%s/%s_b.json", dir, key);
    f = fopen(path, "w");
    fprintf(f, "{\"stage\":\"pixel\",\"bindings\":["
               "{\"arg_id\":2,\"kind\":\"tex\",\"reg\":4},"
               "{\"arg_id\":3,\"kind\":\"cbuf\",\"reg\":2}],\"vertex_inputs\":[]}\n");
    fclose(f);
    nvn_shader fs;
    if (nvn_shader_load(dir, key, &fs) != 0) { printf("FAIL: load fragment shader: %s\n", fs.load_error); return 1; }
    if (strcmp(fs.stage, "pixel") || fs.ndesc != 2) { printf("FAIL: fragment reflection: stage '%s', %d descriptors\n", fs.stage, fs.ndesc); return 1; }
    int saw_tex = 0, saw_cb = 0;
    for (int i = 0; i < fs.ndesc; i++) {
        if (fs.desc[i].binding == 2 && fs.desc[i].type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER &&
            fs.desc[i].view_type == VK_IMAGE_VIEW_TYPE_2D) saw_tex = 1;
        if (fs.desc[i].binding == 3 && fs.desc[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) saw_cb = 1;
    }
    if (!saw_tex || !saw_cb) { printf("FAIL: fragment descriptor types (tex %d, cb %d)\n", saw_tex, saw_cb); return 1; }
    nvn_shader_free(&fs);

    // Depth-reference sampling marks only the binding the shader samples with
    // a Dref instruction; a plain sampler in the same module stays unmarked
    // (the replay binds it a compare-free sampler twin).
    const char *shadow_src =
        "#version 450\n"
        "layout(set=0,binding=2) uniform sampler2DShadow shad;\n"
        "layout(set=0,binding=3) uniform sampler2D plain;\n"
        "layout(location=0) in vec2 uv;\n"
        "layout(location=0) out vec4 outColor;\n"
        "void main(){ outColor=vec4(texture(shad,vec3(uv,0.5)).x+texture(plain,uv).x); }\n";
    shaderc_compilation_result_t rsh = compile(c, shadow_src, strlen(shadow_src), 1, "t.shadow.frag", "main", o);
    if (!rsh || status(rsh) != 0) { printf("FAIL: shaderc shadow compile: %s\n", rsh ? errmsg(rsh) : "no result"); return 1; }
    const char *shadow_key = "8888888888888888";
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, shadow_key);
    f = fopen(path, "wb");
    if (!f || fwrite(bytes(rsh), 1, length(rsh), f) != length(rsh)) { printf("FAIL: write shadow SPIR-V\n"); return 1; }
    fclose(f);
    nvn_shader sh2;
    if (nvn_shader_load(dir, shadow_key, &sh2) != 0) { printf("FAIL: load shadow shader: %s\n", sh2.load_error); return 1; }
    int saw_dref = 0, saw_plain = 0;
    for (int i = 0; i < sh2.ndesc; i++) {
        if (sh2.desc[i].binding == 2 && sh2.desc[i].dref) saw_dref = 1;
        if (sh2.desc[i].binding == 3 && !sh2.desc[i].dref) saw_plain = 1;
    }
    if (!saw_dref || !saw_plain) { printf("FAIL: Dref marking (shadow %d, plain %d)\n", saw_dref, saw_plain); return 1; }
    nvn_shader_free(&sh2);

    // Keep the distinction between a fixed descriptor array and an unsized
    // runtime array. The fixed binding has two descriptors, each holding an
    // array image. Runtime descriptor arrays retain their zero count.
    const char *array_src =
        "#version 450\n"
        "layout(set=0,binding=4) uniform sampler2DArray tex[2];\n"
        "layout(location=0) out vec4 outColor;\n"
        "void main(){ outColor=texture(tex[1],vec3(0.5)); }\n";
    const char *runtime_src =
        "#version 450\n"
        "#extension GL_EXT_nonuniform_qualifier : require\n"
        "layout(set=0,binding=5) uniform sampler2D tex[];\n"
        "layout(location=0) out vec4 outColor;\n"
        "void main(){ outColor=texture(tex[nonuniformEXT(0)],vec2(0.5)); }\n";
    const char *cube_array_src =
        "#version 450\n"
        "layout(set=0,binding=1) uniform samplerCubeArray tex;\n"
        "layout(location=0) out vec4 outColor;\n"
        "void main(){ outColor=texture(tex,vec4(0,0,1,0)); }\n";
    shaderc_compilation_result_t fc = compile(c, cube_array_src, strlen(cube_array_src), 1, "t.cubearray.frag", "main", o);
    shaderc_compilation_result_t fa = compile(c, array_src, strlen(array_src), 1, "t.array.frag", "main", o);
    shaderc_compilation_result_t fr = compile(c, runtime_src, strlen(runtime_src), 1, "t.runtime.frag", "main", o);
    if (!fa || status(fa) != 0 || !fr || status(fr) != 0 || !fc || status(fc) != 0) {
        printf("FAIL: shaderc descriptor-array compile: %s\n", (fr && status(fr)) ? errmsg(fr) : (fa ? errmsg(fa) : "no result"));
        return 1;
    }
    const char *array_key = "1111111111111111", *runtime_key = "2222222222222222";
    const char *cube_array_key = "3333333333333333";
    const char *keys[] = {array_key, runtime_key, cube_array_key};
    shaderc_compilation_result_t results[] = {fa, fr, fc};
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof path, "%s/%s_b.spv", dir, keys[i]);
        f = fopen(path, "wb");
        if (!f || fwrite(bytes(results[i]), 1, length(results[i]), f) != length(results[i])) { printf("FAIL: write descriptor-array SPIR-V\n"); return 1; }
        fclose(f);
        snprintf(path, sizeof path, "%s/%s_b.json", dir, keys[i]);
        f = fopen(path, "w");
        if (!f) { printf("FAIL: write descriptor-array JSON\n"); return 1; }
        fprintf(f, "{\"stage\":\"pixel\",\"bindings\":[{\"arg_id\":1,\"kind\":\"tex\",\"reg\":4}]}\n");
        fclose(f);
    }
    nvn_shader arr;
    if (nvn_shader_load(dir, array_key, &arr) != 0 || arr.ndesc != 1 || arr.desc[0].count != 2 ||
        arr.desc[0].view_type != VK_IMAGE_VIEW_TYPE_2D_ARRAY) {
        printf("FAIL: fixed descriptor array reflection (count %u)\n", arr.ndesc ? arr.desc[0].count : 0);
        return 1;
    }
    nvn_shader_free(&arr);
    nvn_shader cube_array;
    if (nvn_shader_load(dir, cube_array_key, &cube_array) != 0 || cube_array.ndesc != 1 ||
        cube_array.desc[0].view_type != VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) {
        printf("FAIL: cube-array image view reflection\n");
        return 1;
    }
    nvn_shader_free(&cube_array);
    nvn_shader runtime;
    if (nvn_shader_load(dir, runtime_key, &runtime) != 0 || runtime.ndesc != 1 || runtime.desc[0].count != 0) {
        printf("FAIL: runtime descriptor array reflection (count %u)\n", runtime.ndesc ? runtime.desc[0].count : 1);
        return 1;
    }
    nvn_shader_free(&runtime);

    // Cache files can be interrupted or damaged. Reject malformed instruction
    // streams and IDs outside the module's declared bound before reflection
    // indexes any parser tables.
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, key);
    size_t spv_size = length(rv);
    uint32_t *bad_spv = malloc(spv_size + sizeof(uint32_t));
    if (!bad_spv) { printf("FAIL: allocate malformed SPIR-V fixture\n"); return 1; }
    memcpy(bad_spv, bytes(rv), spv_size);
    bad_spv[3] = 1; // The module contains IDs outside this declared bound.
    f = fopen(path, "wb");
    int wrote = f && fwrite(bad_spv, 1, spv_size, f) == spv_size;
    if (f) fclose(f);
    nvn_shader malformed;
    if (!wrote || nvn_shader_load(dir, key, &malformed) == 0) {
        free(bad_spv);
        printf("FAIL: out-of-bound SPIR-V IDs were accepted\n");
        return 1;
    }
    memcpy(bad_spv, bytes(rv), spv_size);
    bad_spv[spv_size / sizeof(uint32_t)] = 1; // zero-word-count trailing instruction
    f = fopen(path, "wb");
    wrote = f && fwrite(bad_spv, 1, spv_size + sizeof(uint32_t), f) == spv_size + sizeof(uint32_t);
    if (f) fclose(f);
    free(bad_spv);
    if (!wrote || nvn_shader_load(dir, key, &malformed) == 0) {
        printf("FAIL: malformed SPIR-V instruction stream was accepted\n");
        return 1;
    }

    // The Vulkan layout has a fixed descriptor table. A cache shader with one
    // more binding must fail with a useful error rather than being accepted
    // with its final binding silently dropped.
    enum { TOO_MANY_BINDINGS = 65 };
    size_t source_cap = 32768, source_len = 0;
    char *many_bindings_src = malloc(source_cap);
    if (!many_bindings_src) { printf("FAIL: allocate oversized descriptor shader\n"); return 1; }
    source_len += (size_t)snprintf(many_bindings_src + source_len, source_cap - source_len,
                                   "#version 450\nlayout(location=0) out vec4 outColor;\n");
    for (int i = 0; i < TOO_MANY_BINDINGS; i++) {
        int nwrite = snprintf(many_bindings_src + source_len, source_cap - source_len,
                              "layout(set=0,binding=%d) uniform sampler2D tex%d;\n", i, i);
        if (nwrite < 0 || (size_t)nwrite >= source_cap - source_len) {
            free(many_bindings_src);
            printf("FAIL: build oversized descriptor shader declarations\n");
            return 1;
        }
        source_len += (size_t)nwrite;
    }
    int nwrite = snprintf(many_bindings_src + source_len, source_cap - source_len, "void main(){");
    if (nwrite < 0 || (size_t)nwrite >= source_cap - source_len) {
        free(many_bindings_src);
        printf("FAIL: build oversized descriptor shader body\n");
        return 1;
    }
    source_len += (size_t)nwrite;
    for (int i = 0; i < TOO_MANY_BINDINGS; i++) {
        nwrite = snprintf(many_bindings_src + source_len, source_cap - source_len,
                          "outColor %s texture(tex%d,vec2(0.5));", i ? "+=" : "=", i);
        if (nwrite < 0 || (size_t)nwrite >= source_cap - source_len) {
            free(many_bindings_src);
            printf("FAIL: build oversized descriptor shader uses\n");
            return 1;
        }
        source_len += (size_t)nwrite;
    }
    nwrite = snprintf(many_bindings_src + source_len, source_cap - source_len, "}\n");
    if (nwrite < 0 || (size_t)nwrite >= source_cap - source_len) {
        free(many_bindings_src);
        printf("FAIL: finish oversized descriptor shader\n");
        return 1;
    }
    source_len += (size_t)nwrite;
    shaderc_compilation_result_t fm = compile(c, many_bindings_src, source_len, 1, "t.too_many.frag", "main", o);
    free(many_bindings_src);
    if (!fm || status(fm) != 0) {
        printf("FAIL: shaderc oversized descriptor compile: %s\n", fm ? errmsg(fm) : "no result");
        return 1;
    }
    const char *many_key = "3333333333333333";
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, many_key);
    f = fopen(path, "wb");
    if (!f || fwrite(bytes(fm), 1, length(fm), f) != length(fm)) {
        if (f) fclose(f);
        printf("FAIL: write oversized descriptor SPIR-V\n");
        return 1;
    }
    fclose(f);
    nvn_shader excessive;
    if (nvn_shader_load(dir, many_key, &excessive) == 0 ||
        !strstr(excessive.load_error, "unsupported or excessive descriptor bindings")) {
        printf("FAIL: shader with %d bindings was accepted or lost its rejection diagnostic: %s\n",
               TOO_MANY_BINDINGS, excessive.load_error);
        return 1;
    }
    printf("SHADER CACHE TEST PASSED\n");
    return 0;
}

// NVN -> Vulkan texture/UBO draw test: the fragment shader samples a registered
// NVN texture and reads a bound uniform buffer, proving the descriptor path
// (combined texture+sampler, UBO data, semantic slots) end to end.
#include "dm.h"
#include "nvn.h"
#include "nvn_protos.h"
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern void *dm_nvn_test_lookup(const char *name);
extern void mtl_stats(uint64_t *passes, uint64_t *draws);
void mtl_read_texels(const void *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img);
#define NVNF(name) ((NVNT_##name)dm_nvn_test_lookup(#name))
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); g_fail++; } else { printf("ok: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int compile_shader(void *lib, const char *src, int kind, const char *name, uint8_t **out, size_t *n) {
    void *(*ci)(void) = (void *)dlsym(lib, "shaderc_compiler_initialize");
    void *(*oi)(void) = (void *)dlsym(lib, "shaderc_compile_options_initialize");
    void *(*co)(void *, const char *, size_t, int, const char *, const char *, void *) = (void *)dlsym(lib, "shaderc_compile_into_spv");
    const uint32_t *(*by)(void *) = (void *)dlsym(lib, "shaderc_result_get_bytes");
    size_t (*le)(void *) = (void *)dlsym(lib, "shaderc_result_get_length");
    int (*st)(void *) = (void *)dlsym(lib, "shaderc_result_get_compilation_status");
    if (!ci || !oi || !co || !by || !le || !st) return -1;
    void *r = co(ci(), src, strlen(src), kind, name, "main", oi());
    if (!r || st(r) != 0) return -1;
    *n = le(r); *out = malloc(*n);
    if (!*out) return -1;
    memcpy(*out, by(r), *n);
    return 0;
}
static int put(const char *path, const void *p, size_t n) {
    FILE *f = fopen(path, "wb"); if (!f) return -1;
    int ok = fwrite(p, 1, n, f) == n; fclose(f); return ok ? 0 : -1;
}

int main(void) {
    void *lib = dlopen("libshaderc_shared.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { printf("SKIP: libshaderc is not installed\n"); return 0; }
    char dir[] = "/tmp/nvn-draw-XXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    setenv("NX_NVN_SHADER_CACHE", dir, 1);
    const char *vs_src =
        "#version 450\n"
        "layout(location=0) in vec2 pos;\n"
        "void main(){ gl_Position=vec4(pos,0,1); }\n";
    const char *fs_src =
        "#version 450\n"
        "layout(set=0,binding=1) uniform CB { vec4 tint; int index; } cb;\n"
        "layout(set=0,binding=2) uniform sampler2D tex[17];\n"
        "layout(location=0) out vec4 outColor;\n"
        "void main(){ outColor=vec4((texture(tex[0],vec2(0.5)).rgb + texture(tex[cb.index],vec2(0.5)).rgb)*0.25 + cb.tint.rgb*0.5, 1); }\n";
    uint8_t *vsp = NULL, *fsp = NULL; size_t vsn = 0, fsn = 0;
    if (compile_shader(lib, vs_src, 0, "t.vert", &vsp, &vsn) || compile_shader(lib, fs_src, 1, "t.frag", &fsp, &fsn)) {
        printf("FAIL: shaderc compile\n"); return 1;
    }
    // SHA-256 of 0x880 zero bytes, and of the same with byte 0 = 1: the keys
    // prog_key gives two zeroed control sections that differ in that byte.
    const char *vkey = "5626d9a8f1d7364b", *fkey = "b92a56c3b25472de";
    char path[512];
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, vkey);
    if (put(path, vsp, vsn)) { printf("FAIL: write vs\n"); return 1; }
    snprintf(path, sizeof path, "%s/%s_b.json", dir, vkey);
    const char *vsjson = "{\"stage\":\"vs\",\"entry\":\"main\",\"bindings\":[],\"vertex_inputs\":[{\"location\":0,\"msl_type\":\"float2\"}],\"raster\":{\"colors\":[0]}}\n";
    if (put(path, vsjson, strlen(vsjson))) { printf("FAIL: write vs json\n"); return 1; }
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, fkey);
    if (put(path, fsp, fsn)) { printf("FAIL: write fs\n"); return 1; }
    snprintf(path, sizeof path, "%s/%s_b.json", dir, fkey);
    const char *fsjson = "{\"stage\":\"ps\",\"entry\":\"main\",\"bindings\":["
        "{\"arg_id\":1,\"kind\":\"cbuf\",\"reg\":1},"
        "{\"arg_id\":2,\"kind\":\"tex\",\"reg\":0}],\"vertex_inputs\":[],\"raster\":{\"colors\":[0]}}\n";
    if (put(path, fsjson, strlen(fsjson))) { printf("FAIL: write fs json\n"); return 1; }

    int g_fail = 0;
    NVNdeviceBuilder db; NVNdevice dev;
    NVNF(nvnDeviceBuilderSetDefaults)(&db); NVNF(nvnDeviceBuilderSetFlags)(&db, 0);
    CHECK(NVNF(nvnDeviceInitialize)(&dev, &db) == 1, "device initializes");
    NVNmemoryPoolBuilder pb; NVNmemoryPool pool;
    static uint8_t storage[1 << 20] __attribute__((aligned(4096)));
    NVNF(nvnMemoryPoolBuilderSetDefaults)(&pb); NVNF(nvnMemoryPoolBuilderSetDevice)(&pb, &dev);
    NVNF(nvnMemoryPoolBuilderSetStorage)(&pb, storage, sizeof storage);
    CHECK(NVNF(nvnMemoryPoolInitialize)(&pool, &pb) == 1, "memory pool initializes");
    NVNtexturePool tpool; NVNsamplerPool spool;
    CHECK(NVNF(nvnTexturePoolInitialize)(&tpool, &pool, 0x20000, 32) == 1, "texture pool initializes");
    CHECK(NVNF(nvnSamplerPoolInitialize)(&spool, &pool, 0x30000, 8) == 1, "sampler pool initializes");
    NVNqueueBuilder qb; NVNqueue q;
    static uint8_t qmem[1 << 20] __attribute__((aligned(4096)));
    NVNF(nvnQueueBuilderSetDefaults)(&qb); NVNF(nvnQueueBuilderSetDevice)(&qb, &dev);
    size_t qsz = NVNF(nvnQueueBuilderGetQueueMemorySize)(&qb);
    NVNF(nvnQueueBuilderSetQueueMemory)(&qb, qmem, qsz);
    CHECK(NVNF(nvnQueueInitialize)(&q, &qb) == 1, "queue initializes");

    NVNtextureBuilder tb; NVNtexture tex;
    NVNF(nvnTextureBuilderSetDefaults)(&tb); NVNF(nvnTextureBuilderSetDevice)(&tb, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&tb, NVN_TEXTURE_TARGET_2D);
    NVNF(nvnTextureBuilderSetSize2D)(&tb, 64, 64);
    NVNF(nvnTextureBuilderSetFormat)(&tb, NVN_FORMAT_RGBA8);
    NVNF(nvnTextureBuilderSetFlags)(&tb, NVN_TEXTURE_FLAGS_LINEAR);
    NVNF(nvnTextureBuilderSetStorage)(&tb, &pool, 0);
    CHECK(NVNF(nvnTextureInitialize)(&tex, &tb) == 1, "render target texture initializes");

    // Seventeen 1x1 source textures, registered at consecutive IDs and NVN
    // slots. The shader dynamically indexes element 16 to exercise the array
    // path above its former 16-element scratch limit.
    enum { ARRAY_TEX_COUNT = 17 };
    NVNtextureBuilder stb; NVNtexture src[ARRAY_TEX_COUNT];
    NVNF(nvnTextureBuilderSetDefaults)(&stb); NVNF(nvnTextureBuilderSetDevice)(&stb, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&stb, NVN_TEXTURE_TARGET_2D_ARRAY);
    NVNF(nvnTextureBuilderSetSize3D)(&stb, 1, 1, 1);
    NVNF(nvnTextureBuilderSetFormat)(&stb, NVN_FORMAT_RGBA8);
    NVNF(nvnTextureBuilderSetFlags)(&stb, NVN_TEXTURE_FLAGS_LINEAR);
    for (int i = 0; i < ARRAY_TEX_COUNT; i++) {
        uint64_t off = 0x40000 + (uint64_t)i * 0x1000;
        NVNF(nvnTextureBuilderSetStorage)(&stb, &pool, off);
        CHECK(NVNF(nvnTextureInitialize)(&src[i], &stb) == 1, "array source texture %d initializes", i);
        uint8_t *spx = storage + off;
        spx[0] = i == 16 ? 0 : 255; spx[1] = i == 16 ? 255 : 0; spx[2] = 0; spx[3] = 255;
        NVNF(nvnTexturePoolRegisterTexture)(&tpool, i + 1, &src[i], NULL);
    }
    NVNsamplerBuilder sb; NVNsampler smp;
    NVNF(nvnSamplerBuilderSetDefaults)(&sb); NVNF(nvnSamplerBuilderSetDevice)(&sb, &dev);
    CHECK(NVNF(nvnSamplerInitialize)(&smp, &sb) == 1, "sampler initializes");
    NVNF(nvnSamplerPoolRegisterSampler)(&spool, 1, &smp);

    // Uniform slot 1 for the fragment stage (the shader's c[4], cbuf reg 1;
    // the reflection's reg is the slot, not the c-bank number).
    float *tint = (float *)(storage + 0x60000);
    tint[0] = 0; tint[1] = 0; tint[2] = 1; tint[3] = 1;
    *(uint32_t *)(storage + 0x60010) = 16;
    float *second_tint = (float *)(storage + 0x60020);
    second_tint[0] = 1; second_tint[1] = 0; second_tint[2] = 0; second_tint[3] = 1;
    *(uint32_t *)(storage + 0x60030) = 16;

    static uint8_t ctl_vs[0x880], ctl_ps[0x880];
    ctl_ps[0] = 1;
    NVNprogram prog;
    CHECK(NVNF(nvnProgramInitialize)(&prog, &dev) == 1, "program initializes");
    NVNshaderData sd[2] = {{0, ctl_vs}, {0, ctl_ps}};
    CHECK(NVNF(nvnProgramSetShaders)(&prog, 2, sd) == 1, "program takes the two stages");

    float *verts = (float *)(storage + 0x8000);
    verts[0] = -0.5f; verts[1] = -0.5f;
    verts[2] =  0.5f; verts[3] = -0.5f;
    verts[4] =  0.0f; verts[5] =  0.5f;

    NVNcommandBuffer cb;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb, &dev) == 1, "command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb, &pool, 0x10000, 0x10000);
    NVNF(nvnCommandBufferSetTexturePool)(&cb, &tpool);
    NVNF(nvnCommandBufferSetSamplerPool)(&cb, &spool);
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    const NVNtexture *color[2] = {&tex, &tex};
    NVNchannelMaskState color_mask;
    NVNF(nvnChannelMaskStateSetDefaults)(&color_mask);
    NVNF(nvnChannelMaskStateSetChannelMask)(&color_mask, 1, 0, 0, 0, 0);
    NVNF(nvnCommandBufferBindChannelMaskState)(&cb, &color_mask);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb, 2, color, NULL, NULL, NULL);
    float blue[4] = {0, 0, 1, 1};
    NVNF(nvnCommandBufferClearColor)(&cb, 0, blue, 0xf);
    NVNcolorState blend_color;
    NVNF(nvnColorStateSetDefaults)(&blend_color);
    NVNF(nvnColorStateSetBlendEnable)(&blend_color, 0, 1);
    NVNF(nvnCommandBufferBindColorState)(&cb, &blend_color);
    NVNblendState blend;
    NVNF(nvnBlendStateSetDefaults)(&blend);
    NVNF(nvnCommandBufferBindBlendState)(&cb, &blend);
    NVNF(nvnBlendStateSetBlendTarget)(&blend, 1);
    NVNF(nvnBlendStateSetBlendFunc)(&blend, NVN_BLEND_FUNC_ZERO, NVN_BLEND_FUNC_ONE,
                                   NVN_BLEND_FUNC_ZERO, NVN_BLEND_FUNC_ONE);
    NVNF(nvnCommandBufferBindBlendState)(&cb, &blend);
    NVNF(nvnCommandBufferBindProgram)(&cb, &prog, 3);
    NVNF(nvnCommandBufferBindUniformBuffer)(&cb, NVN_SHADER_STAGE_FRAGMENT, 1, (NVNbufferAddress)(uintptr_t)tint, 32);
    typedef void (*bind_deferred_fn)(NVNcommandBuffer *, NVNshaderStage, int, int, const NVNtextureHandle *);
    bind_deferred_fn bind_deferred = (bind_deferred_fn)dm_nvn_test_lookup("nvnCommandBufferBindTexturesDeferred");
    NVNtextureHandle deferred = (NVNtextureHandle)(17 | (1 << 20));
    bind_deferred(&cb, NVN_SHADER_STAGE_FRAGMENT, 0, 1, &deferred);
    for (int i = 1; i < ARRAY_TEX_COUNT; i++)
        NVNF(nvnCommandBufferBindTexture)(&cb, NVN_SHADER_STAGE_FRAGMENT, i, (NVNtextureHandle)((i + 1) | (1 << 20)));
    NVNvertexAttribState va;
    NVNF(nvnVertexAttribStateSetDefaults)(&va);
    NVNF(nvnVertexAttribStateSetFormat)(&va, NVN_FORMAT_RG32F, 0);
    NVNF(nvnVertexAttribStateSetStreamIndex)(&va, 0);
    NVNF(nvnCommandBufferBindVertexAttribState)(&cb, 1, &va);
    NVNvertexStreamState vs;
    NVNF(nvnVertexStreamStateSetDefaults)(&vs);
    NVNF(nvnVertexStreamStateSetStride)(&vs, 8);
    NVNF(nvnVertexStreamStateSetDivisor)(&vs, 0);
    NVNF(nvnCommandBufferBindVertexStreamState)(&cb, 1, &vs);
    NVNF(nvnCommandBufferBindVertexBuffer)(&cb, 0, (NVNbufferAddress)(uintptr_t)(storage + 0x8000), 24);
    NVNF(nvnCommandBufferSetScissor)(&cb, 0, 0, 32, 64);
    NVNF(nvnCommandBufferDrawArrays)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNF(nvnCommandBufferSetScissor)(&cb, 32, 0, 32, 64);
    NVNF(nvnCommandBufferBindUniformBuffer)(&cb, NVN_SHADER_STAGE_FRAGMENT, 1, (NVNbufferAddress)(uintptr_t)second_tint, 32);
    NVNF(nvnCommandBufferDrawArrays)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNcommandHandle h = NVNF(nvnCommandBufferEndRecording)(&cb);
    deferred = (NVNtextureHandle)(1 | (1 << 20));
    NVNF(nvnQueueSubmitCommands)(&q, 1, &h);
    NVNF(nvnQueueFinish)(&q);

    uint8_t px[64 * 64 * 4];
    NVNcopyRegion all = {0, 0, 0, 64, 64, 1};
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    const uint8_t *corner = px;
    const uint8_t *left = px + (32 * 64 + 28) * 4;
    const uint8_t *right = px + (32 * 64 + 36) * 4;
    CHECK(corner[2] > 200 && corner[0] < 40, "clear reached the target corner: %u %u %u", corner[0], corner[1], corner[2]);
    CHECK(left[0] > 40 && left[0] < 100 && left[1] > 40 && left[1] < 100 && left[2] > 100 && left[2] < 180,
          "the first draw samples both array textures with blue tint: %u %u %u", left[0], left[1], left[2]);
    CHECK(right[0] > 170 && right[0] < 210 && right[1] > 40 && right[1] < 100 && right[2] < 20,
          "the second draw uses its own uniform offset and red tint: %u %u %u", right[0], right[1], right[2]);
    // Rendering into a sampled target uses one snapshot until the next
    // barrier. The shader halves blue each time it gets fresh source pixels.
    NVNF(nvnTexturePoolRegisterTexture)(&tpool, 18, &tex, NULL);
    memset(tint, 0, 4 * sizeof *tint);
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferSetTexturePool)(&cb, &tpool);
    NVNF(nvnCommandBufferSetSamplerPool)(&cb, &spool);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb, 1, color, NULL, NULL, NULL);
    NVNF(nvnCommandBufferSetScissor)(&cb, 0, 0, 64, 64);
    NVNF(nvnCommandBufferClearColor)(&cb, 0, blue, 0xf);
    NVNF(nvnCommandBufferBindUniformBuffer)(&cb, NVN_SHADER_STAGE_FRAGMENT, 1, (NVNbufferAddress)(uintptr_t)tint, 32);
    NVNtextureHandle feedback = (NVNtextureHandle)(18 | (1 << 20));
    NVNF(nvnCommandBufferBindTexture)(&cb, NVN_SHADER_STAGE_FRAGMENT, 0, feedback);
    NVNF(nvnCommandBufferBindTexture)(&cb, NVN_SHADER_STAGE_FRAGMENT, 16, feedback);
    NVNF(nvnCommandBufferDrawArrays)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNF(nvnCommandBufferDrawArrays)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNF(nvnCommandBufferBarrier)(&cb, NVN_BARRIER_ORDER_FRAGMENTS_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
    NVNF(nvnCommandBufferDrawArrays)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNcommandHandle feedback_h = NVNF(nvnCommandBufferEndRecording)(&cb);
    uint64_t feedback_before, feedback_after;
    mtl_stats(&feedback_before, NULL);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &feedback_h);
    NVNF(nvnQueueFinish)(&q);
    mtl_stats(&feedback_after, NULL);
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    const uint8_t *center = px + (32 * 64 + 32) * 4;
    CHECK(center[0] == 0 && center[1] == 0 && center[2] == 64 && center[3] == 255,
          "feedback reads the cleared color and refreshes only at the barrier: %u %u %u %u",
          center[0], center[1], center[2], center[3]);
    CHECK(feedback_after == feedback_before + 2, "same-barrier feedback draws share a render pass");

    const char *split_source =
        "#version 450\n"
        "layout(set=0,binding=1) uniform texture2DArray img;\n"
        "layout(set=0,binding=2) uniform sampler smp;\n"
        "layout(location=0) out vec4 color;\n"
        "void main(){ color=texture(sampler2DArray(img,smp),vec3(0.5,0.5,0.0)); }\n";
    const char *split_key = "0f825ad6733bf669";
    uint8_t *split_spv = NULL;
    size_t split_size = 0;
    if (compile_shader(lib, split_source, 1, "split.frag", &split_spv, &split_size)) return 1;
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, split_key);
    if (put(path, split_spv, split_size)) return 1;
    free(split_spv);
    snprintf(path, sizeof path, "%s/%s_b.json", dir, split_key);
    const char *split_json = "{\"stage\":\"ps\",\"entry\":\"main\",\"bindings\":["
        "{\"arg_id\":1,\"kind\":\"tex\",\"reg\":0},"
        "{\"arg_id\":2,\"kind\":\"samp_tex\",\"reg\":1}],\"raster\":{\"colors\":[0]}}";
    if (put(path, split_json, strlen(split_json))) return 1;
    static uint8_t split_ctl[0x880] = {4};
    NVNprogram split_prog;
    NVNshaderData split_sd[2] = {{0, ctl_vs}, {0, split_ctl}};
    CHECK(NVNF(nvnProgramInitialize)(&split_prog, &dev) == 1, "split descriptor program initializes");
    CHECK(NVNF(nvnProgramSetShaders)(&split_prog, 2, split_sd) == 1, "split descriptor program loads");
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferClearColor)(&cb, 0, blue, 0xf);
    NVNF(nvnCommandBufferBindProgram)(&cb, &split_prog, 3);
    // Slot 1 supplies the sampler. Its texture ID has never been registered.
    NVNF(nvnCommandBufferBindTexture)(&cb, NVN_SHADER_STAGE_FRAGMENT, 0, 1);
    NVNF(nvnCommandBufferBindTexture)(&cb, NVN_SHADER_STAGE_FRAGMENT, 1, 31 | (1 << 20));
    NVNF(nvnCommandBufferDrawArrays)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNcommandHandle split_h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &split_h);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    CHECK(center[0] == 255 && center[1] == 0 && center[2] == 0 && center[3] == 255,
          "a split sampler uses only its own handle component: %u %u %u %u",
          center[0], center[1], center[2], center[3]);

    // Terrain-style updates render into a selected mip and layer of an R16
    // array. Other subresources must retain their contents across the pass.
    NVNtexture height_array = {0};
    NVNF(nvnTextureBuilderSetDefaults)(&tb);
    NVNF(nvnTextureBuilderSetDevice)(&tb, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&tb, NVN_TEXTURE_TARGET_2D_ARRAY);
    NVNF(nvnTextureBuilderSetSize3D)(&tb, 8, 8, 2);
    NVNF(nvnTextureBuilderSetLevels)(&tb, 2);
    NVNF(nvnTextureBuilderSetFormat)(&tb, NVN_FORMAT_R16);
    NVNF(nvnTextureBuilderSetStorage)(&tb, &pool, 0xb0000);
    CHECK(NVNF(nvnTextureInitialize)(&height_array, &tb) == 1, "height array initializes");
    NVNtextureView height_views[4];
    for (int i = 0; i < 4; i++) {
        NVNF(nvnTextureViewSetDefaults)(&height_views[i]);
        NVNF(nvnTextureViewSetLevels)(&height_views[i], i / 2, 1);
        NVNF(nvnTextureViewSetLayers)(&height_views[i], i % 2, 1);
    }
    const NVNtexture *height_target[] = {&height_array};
    const NVNtextureView *height_view[] = {&height_views[0]};
    float zero[4] = {0, 0, 0, 0};
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    for (int i = 0; i < 4; i++) {
        height_view[0] = &height_views[i];
        NVNF(nvnCommandBufferSetRenderTargets)(&cb, 1, height_target, height_view, NULL, NULL);
        NVNF(nvnCommandBufferClearColor)(&cb, 0, zero, 0xf);
    }
    NVNF(nvnCommandBufferSetViewport)(&cb, 0, 0, 4, 4);
    NVNF(nvnCommandBufferSetScissor)(&cb, 0, 0, 4, 4);
    NVNF(nvnCommandBufferDrawArrays)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNcommandHandle height_h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &height_h);
    NVNF(nvnQueueFinish)(&q);
    uint16_t height_base[2][8 * 8], height_mip[2][4 * 4];
    NVNcopyRegion base_region = {0, 0, 0, 8, 8, 1};
    NVNcopyRegion mip_region = {0, 0, 0, 4, 4, 1};
    for (int layer = 0; layer < 2; layer++) {
        mtl_read_texels(&height_array, 0, layer, &base_region, (uint8_t *)height_base[layer], 16, sizeof height_base[layer]);
        mtl_read_texels(&height_array, 1, layer, &mip_region, (uint8_t *)height_mip[layer], 8, sizeof height_mip[layer]);
    }
    CHECK(height_base[0][4 * 8 + 4] == 0 && height_base[1][4 * 8 + 4] == 0 &&
          height_mip[0][1 * 4 + 1] == 0 && height_mip[1][1 * 4 + 1] == 65535,
          "drawing to mip 1 layer 1 preserves the other subresources: %u %u %u %u",
          height_base[0][4 * 8 + 4], height_base[1][4 * 8 + 4], height_mip[0][1 * 4 + 1], height_mip[1][1 * 4 + 1]);

    // The program reads location 0. Changing its offset and stream stride
    // must select a new pipeline even after an earlier draw used this shader.
    float *interleaved = (float *)(storage + 0xd0000);
    const float positions[6] = {-0.5f, -0.5f, 0.5f, -0.5f, 0.0f, 0.5f};
    for (int i = 0; i < 3; i++) {
        interleaved[i * 4] = -5.0f;
        interleaved[i * 4 + 1] = -5.0f;
        interleaved[i * 4 + 2] = positions[i * 2];
        interleaved[i * 4 + 3] = positions[i * 2 + 1];
    }
    NVNvertexAttribState shifted_va;
    NVNF(nvnVertexAttribStateSetDefaults)(&shifted_va);
    NVNF(nvnVertexAttribStateSetFormat)(&shifted_va, NVN_FORMAT_RG32F, 8);
    NVNF(nvnVertexAttribStateSetStreamIndex)(&shifted_va, 0);
    NVNvertexStreamState shifted_vs;
    NVNF(nvnVertexStreamStateSetDefaults)(&shifted_vs);
    NVNF(nvnVertexStreamStateSetStride)(&shifted_vs, 16);
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb, 1, color, NULL, NULL, NULL);
    NVNF(nvnCommandBufferSetViewport)(&cb, 0, 0, 64, 64);
    NVNF(nvnCommandBufferSetScissor)(&cb, 0, 0, 64, 64);
    NVNF(nvnCommandBufferClearColor)(&cb, 0, blue, 0xf);
    NVNF(nvnCommandBufferBindVertexAttribState)(&cb, 1, &shifted_va);
    NVNF(nvnCommandBufferBindVertexStreamState)(&cb, 1, &shifted_vs);
    NVNF(nvnCommandBufferBindVertexBuffer)(&cb, 0, (NVNbufferAddress)(uintptr_t)interleaved, 48);
    NVNF(nvnCommandBufferDrawArrays)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNF(nvnCommandBufferBindVertexAttribState)(&cb, 1, &va);
    NVNF(nvnCommandBufferBindVertexStreamState)(&cb, 1, &vs);
    NVNF(nvnCommandBufferBindVertexBuffer)(&cb, 0, (NVNbufferAddress)(uintptr_t)(storage + 0x8000), 24);
    NVNcommandHandle shifted_h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &shifted_h);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    CHECK(center[0] == 255 && center[1] == 0 && center[2] == 0,
          "a changed active attribute offset and stream stride move the triangle: %u %u %u",
          center[0], center[1], center[2]);

    // A compute-style block encoder writes 64-bit BC4 blocks as RGBA16UI
    // texels through a 2D view of one slice of a 3D texture.
    const char *blocks_source =
        "#version 450\n"
        "layout(location=0) out uvec4 block;\n"
        "void main(){ block=uvec4(0x2222,0x4444,0x6666,0x8888); }\n";
    const char *blocks_key = "4764cc257d24a328";
    uint8_t *blocks_spv = NULL;
    size_t blocks_size = 0;
    if (compile_shader(lib, blocks_source, 1, "blocks.frag", &blocks_spv, &blocks_size)) return 1;
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, blocks_key);
    if (put(path, blocks_spv, blocks_size)) return 1;
    free(blocks_spv);
    snprintf(path, sizeof path, "%s/%s_b.json", dir, blocks_key);
    const char *blocks_json = "{\"stage\":\"ps\",\"entry\":\"main\",\"bindings\":[],\"raster\":{\"colors\":[0]}}\n";
    if (put(path, blocks_json, strlen(blocks_json))) return 1;

    NVNtexture volume = {0};
    NVNF(nvnTextureBuilderSetDefaults)(&tb);
    NVNF(nvnTextureBuilderSetDevice)(&tb, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&tb, NVN_TEXTURE_TARGET_3D);
    NVNF(nvnTextureBuilderSetSize3D)(&tb, 8, 8, 2);
    NVNF(nvnTextureBuilderSetFormat)(&tb, NVN_FORMAT_RGTC1_UNORM);
    NVNF(nvnTextureBuilderSetStorage)(&tb, &pool, 0x90000);
    CHECK(NVNF(nvnTextureInitialize)(&volume, &tb) == 1, "BC4 volume initializes");
    NVNtextureView block_view;
    NVNF(nvnTextureViewSetDefaults)(&block_view);
    NVNF(nvnTextureViewSetFormat)(&block_view, NVN_FORMAT_RGBA16UI);
    NVNF(nvnTextureViewSetTarget)(&block_view, NVN_TEXTURE_TARGET_2D);
    NVNF(nvnTextureViewSetLevels)(&block_view, 0, 1);
    NVNF(nvnTextureViewSetLayers)(&block_view, 1, 1);

    static uint8_t ctl_blocks[0x880] = {2};
    NVNprogram blocks_prog;
    NVNshaderData blocks_sd[2] = {{0, ctl_vs}, {0, ctl_blocks}};
    CHECK(NVNF(nvnProgramInitialize)(&blocks_prog, &dev) == 1, "block encoder program initializes");
    CHECK(NVNF(nvnProgramSetShaders)(&blocks_prog, 2, blocks_sd) == 1, "block encoder loads both stages");
    const float full_triangle[] = {-1, -1, 3, -1, -1, 3};
    float *generated_vertices = (float *)(storage + 0x9000);
    memset(generated_vertices, 0, sizeof full_triangle);
    const char *vertex_writer_source =
        "#version 450\nlayout(local_size_x=1) in;\n"
        "layout(set=0,binding=1,std430) buffer Vertices { float v[]; };\n"
        "void main(){ v[0]=-1; v[1]=-1; v[2]=3; v[3]=-1; v[4]=-1; v[5]=3; }\n";
    static uint8_t vertex_writer_ctl[0x880] = {3};
    char vertex_writer_key[17] = "f38e17e3ce81e218";
    uint8_t *vertex_writer_spv = NULL;
    size_t vertex_writer_size = 0;
    if (compile_shader(lib, vertex_writer_source, 2, "vertices.comp", &vertex_writer_spv, &vertex_writer_size)) return 1;
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, vertex_writer_key);
    if (put(path, vertex_writer_spv, vertex_writer_size)) return 1;
    free(vertex_writer_spv);
    snprintf(path, sizeof path, "%s/%s_b.json", dir, vertex_writer_key);
    const char *vertex_writer_json =
        "{\"stage\":\"cs\",\"entry\":\"main\",\"bindings\":[{\"arg_id\":1,\"kind\":\"sbuf\",\"reg\":0,\"rw\":true}]}\n";
    if (put(path, vertex_writer_json, strlen(vertex_writer_json))) return 1;
    NVNprogram vertex_writer;
    NVNshaderData vertex_writer_data = {0, vertex_writer_ctl};
    CHECK(NVNF(nvnProgramInitialize)(&vertex_writer, &dev) == 1, "vertex producer initializes");
    CHECK(NVNF(nvnProgramSetShaders)(&vertex_writer, 1, &vertex_writer_data) == 1, "vertex producer loads");
    NVNcommandBuffer block_cb;
    CHECK(NVNF(nvnCommandBufferInitialize)(&block_cb, &dev) == 1, "block encoder command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&block_cb, &pool, 0x70000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&block_cb);
    NVNF(nvnCommandBufferBindProgram)(&block_cb, &vertex_writer, NVN_SHADER_STAGE_COMPUTE_BIT);
    NVNF(nvnCommandBufferBindStorageBuffer)(&block_cb, NVN_SHADER_STAGE_COMPUTE, 0,
                                            (NVNbufferAddress)(uintptr_t)generated_vertices, sizeof full_triangle);
    NVNF(nvnCommandBufferDispatchCompute)(&block_cb, 1, 1, 1);
    const NVNtexture *volume_color[] = {&volume};
    const NVNtextureView *volume_view[] = {&block_view};
    NVNF(nvnCommandBufferSetRenderTargets)(&block_cb, 1, volume_color, volume_view, NULL, NULL);
    NVNF(nvnCommandBufferBindProgram)(&block_cb, &blocks_prog, 3);
    NVNF(nvnCommandBufferBindVertexAttribState)(&block_cb, 1, &va);
    NVNF(nvnCommandBufferBindVertexStreamState)(&block_cb, 1, &vs);
    NVNF(nvnCommandBufferBindVertexBuffer)(&block_cb, 0, (NVNbufferAddress)(uintptr_t)(storage + 0x9000), sizeof full_triangle);
    NVNF(nvnCommandBufferSetViewport)(&block_cb, 0, 0, 2, 2);
    NVNF(nvnCommandBufferSetScissor)(&block_cb, 0, 0, 2, 2);
    NVNF(nvnCommandBufferDrawArrays)(&block_cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNF(nvnCommandBufferBarrier)(&block_cb, NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
    NVNF(nvnCommandBufferDrawArrays)(&block_cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNcommandHandle block_h = NVNF(nvnCommandBufferEndRecording)(&block_cb);
    uint64_t passes_before, passes_after;
    mtl_stats(&passes_before, NULL);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &block_h);
    NVNF(nvnQueueFinish)(&q);
    mtl_stats(&passes_after, NULL);
    CHECK(passes_after == passes_before + 1, "a barrier after attachment-only draws keeps their Vulkan render pass open");
    CHECK(memcmp(generated_vertices, full_triangle, sizeof full_triangle) == 0,
          "queue completion publishes generated vertices to guest memory");
    NVNcopyRegion written_slice = {0, 0, 1, 8, 8, 1};
    uint16_t written_blocks[4][4] = {0};
    const uint16_t expected_block[] = {0x2222, 0x4444, 0x6666, 0x8888};
    NVNF(nvnTextureReadTexels)(&volume, NULL, &written_slice, written_blocks);
    int blocks_ok = 1;
    for (int i = 0; i < 4; i++) blocks_ok &= memcmp(written_blocks[i], expected_block, sizeof expected_block) == 0;
    CHECK(blocks_ok, "the integer attachment writes every block in the selected compressed slice (%#x)", written_blocks[0][0]);

    // The compute output starts inside an active texture's address bucket.
    // Its bytes must reach guest memory before the first sampled upload.
    NVNtexture compute_alias = {0};
    const uint64_t alias_offset = 0xa0000;
    NVNF(nvnTextureBuilderSetStorage)(&stb, &pool, alias_offset);
    CHECK(NVNF(nvnTextureInitialize)(&compute_alias, &stb) == 1, "compute output texture initializes");
    NVNF(nvnTexturePoolRegisterTexture)(&tpool, 19, &compute_alias, NULL);
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferBindProgram)(&cb, &vertex_writer, NVN_SHADER_STAGE_COMPUTE_BIT);
    NVNF(nvnCommandBufferBindStorageBuffer)(&cb, NVN_SHADER_STAGE_COMPUTE, 0,
                                          (NVNbufferAddress)(uintptr_t)(storage + alias_offset), sizeof full_triangle);
    NVNF(nvnCommandBufferDispatchCompute)(&cb, 1, 1, 1);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb, 1, color, NULL, NULL, NULL);
    NVNF(nvnCommandBufferSetScissor)(&cb, 0, 0, 64, 64);
    NVNF(nvnCommandBufferSetViewport)(&cb, 0, 0, 64, 64);
    NVNF(nvnCommandBufferClearColor)(&cb, 0, blue, 0xf);
    NVNF(nvnCommandBufferBindProgram)(&cb, &split_prog, 3);
    NVNF(nvnCommandBufferBindTexture)(&cb, NVN_SHADER_STAGE_FRAGMENT, 0, 19);
    NVNF(nvnCommandBufferDrawArrays)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNcommandHandle alias_h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &alias_h);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    CHECK(center[0] == 0 && center[1] == 0 && center[2] == 128 && center[3] == 191,
          "texture sampling observes the compute write through its storage alias: %u %u %u %u",
          center[0], center[1], center[2], center[3]);

    printf("\n%s (%d failure%s)\n", g_fail ? "NVN TEXTURE TEST FAILED" : "NVN TEXTURE TEST PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}

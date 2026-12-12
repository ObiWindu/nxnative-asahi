// NVN -> Vulkan depth-convention test: the vertex shader writes clip z=-0.5 in
// NVN's near=0 convention. NVN's default near=-w mode must transform it to
// z'=0.25; the fragment shader returns gl_FragCoord.z, so the centre pixel is
// 0.25 (red ~64) only when the rewrite ran.
// The shaders are compiled with the system's shaderc at test time and written
// under the keys the zeroed control sections hash to.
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
        "void main(){ gl_Position=vec4(pos,-0.5,1.0); }\n";
    const char *fs_src =
        "#version 450\n"
        "layout(location=0) out vec4 outColor;\n"
        "void main(){ outColor=vec4(gl_FragCoord.z,0,0,1); }\n";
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
    const char *fsjson = "{\"stage\":\"ps\",\"entry\":\"main\",\"bindings\":[],\"vertex_inputs\":[],\"raster\":{\"colors\":[0]}}\n";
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
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    const NVNtexture *color[1] = {&tex};
    NVNF(nvnCommandBufferSetRenderTargets)(&cb, 1, color, NULL, NULL, NULL);
    float blue[4] = {0, 0, 1, 1};
    NVNF(nvnCommandBufferClearColor)(&cb, 0, blue, 0xf);
    NVNF(nvnCommandBufferBindProgram)(&cb, &prog, 3);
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
    NVNF(nvnCommandBufferDrawArrays)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNcommandHandle h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &h);
    NVNF(nvnQueueFinish)(&q);

    uint8_t px[64 * 64 * 4];
    NVNcopyRegion all = {0, 0, 0, 64, 64, 1};
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    const uint8_t *corner = px;
    const uint8_t *mid = px + (32 * 64 + 32) * 4;
    CHECK(corner[2] > 200 && corner[0] < 40, "clear reached the target corner: %u %u %u", corner[0], corner[1], corner[2]);
    CHECK(mid[0] >= 55 && mid[0] <= 72 && mid[1] < 20 && mid[2] < 20,
          "near=-w rewrite put the centre at z=0.25: %u %u %u", mid[0], mid[1], mid[2]);

    // A depth-only pass derives its default viewport and framebuffer size from
    // the selected mip, not the size of the underlying level-zero image.
    NVNtexture mip_depth;
    NVNtextureBuilder mip_builder;
    NVNF(nvnTextureBuilderSetDefaults)(&mip_builder);
    NVNF(nvnTextureBuilderSetDevice)(&mip_builder, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&mip_builder, NVN_TEXTURE_TARGET_2D);
    NVNF(nvnTextureBuilderSetSize2D)(&mip_builder, 64, 64);
    NVNF(nvnTextureBuilderSetLevels)(&mip_builder, 2);
    NVNF(nvnTextureBuilderSetFormat)(&mip_builder, NVN_FORMAT_DEPTH32F);
    NVNF(nvnTextureBuilderSetStorage)(&mip_builder, &pool, 0xe0000);
    CHECK(NVNF(nvnTextureInitialize)(&mip_depth, &mip_builder) == 1, "mipmapped depth texture initializes");
    NVNtextureView mip_view;
    NVNF(nvnTextureViewSetDefaults)(&mip_view);
    // An attachment selects its base mip even when its view count is zero.
    NVNF(nvnTextureViewSetLevels)(&mip_view, 1, 0);
    NVNdepthStencilState mip_ds;
    NVNF(nvnDepthStencilStateSetDefaults)(&mip_ds);
    NVNF(nvnDepthStencilStateSetDepthTestEnable)(&mip_ds, 1);
    NVNF(nvnDepthStencilStateSetDepthWriteEnable)(&mip_ds, 1);
    NVNF(nvnDepthStencilStateSetDepthFunc)(&mip_ds, NVN_DEPTH_FUNC_LESS);
    NVNcommandBuffer mip_cb;
    CHECK(NVNF(nvnCommandBufferInitialize)(&mip_cb, &dev) == 1, "depth-only mip command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&mip_cb, &pool, 0xd0000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&mip_cb);
    NVNF(nvnCommandBufferSetRenderTargets)(&mip_cb, 0, NULL, NULL, &mip_depth, &mip_view);
    NVNF(nvnCommandBufferClearDepthStencil)(&mip_cb, 1.0f, 1, 0, 0);
    NVNF(nvnCommandBufferBindDepthStencilState)(&mip_cb, &mip_ds);
    NVNF(nvnCommandBufferBindProgram)(&mip_cb, &prog, 3);
    NVNF(nvnCommandBufferBindVertexAttribState)(&mip_cb, 1, &va);
    NVNF(nvnCommandBufferBindVertexStreamState)(&mip_cb, 1, &vs);
    NVNF(nvnCommandBufferBindVertexBuffer)(&mip_cb, 0, (NVNbufferAddress)(uintptr_t)verts, 24);
    NVNF(nvnCommandBufferDrawArrays)(&mip_cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNcommandHandle mip_h = NVNF(nvnCommandBufferEndRecording)(&mip_cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &mip_h);
    NVNF(nvnQueueFinish)(&q);
    float mip_pixels[32 * 32];
    NVNcopyRegion mip_region = {0, 0, 0, 32, 32, 1};
    mtl_read_texels(&mip_depth, 1, 0, &mip_region, (uint8_t *)mip_pixels, 32 * sizeof(float), sizeof mip_pixels);
    CHECK(mip_pixels[20 * 32 + 16] > 0.24f && mip_pixels[20 * 32 + 16] < 0.26f && mip_pixels[0] > 0.99f,
          "depth-only draw uses the selected mip dimensions: inside %.3f corner %.3f",
          mip_pixels[20 * 32 + 16], mip_pixels[0]);

    // With no explicit view, a mipmapped attachment uses level zero only.
    NVNF(nvnCommandBufferBeginRecording)(&mip_cb);
    NVNF(nvnCommandBufferSetRenderTargets)(&mip_cb, 0, NULL, NULL, &mip_depth, NULL);
    NVNF(nvnCommandBufferClearDepthStencil)(&mip_cb, 1.0f, 1, 0, 0);
    NVNF(nvnCommandBufferDrawArrays)(&mip_cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    mip_h = NVNF(nvnCommandBufferEndRecording)(&mip_cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &mip_h);
    NVNF(nvnQueueFinish)(&q);
    float level0_pixels[64 * 64];
    NVNcopyRegion level0_region = {0, 0, 0, 64, 64, 1};
    mtl_read_texels(&mip_depth, 0, 0, &level0_region, (uint8_t *)level0_pixels,
                    64 * sizeof(float), sizeof level0_pixels);
    CHECK(level0_pixels[40 * 64 + 32] > 0.24f && level0_pixels[40 * 64 + 32] < 0.26f &&
          level0_pixels[0] > 0.99f, "default depth attachment selects mip zero: inside %.3f corner %.3f",
          level0_pixels[40 * 64 + 32], level0_pixels[0]);

    NVNcommandBuffer cb_zero_color_mask;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_zero_color_mask, &dev) == 1, "zero color-mask command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_zero_color_mask, &pool, 0x28000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_zero_color_mask);
    const NVNtexture *only_color[1] = {&tex};
    NVNF(nvnCommandBufferSetRenderTargets)(&cb_zero_color_mask, 1, only_color, NULL, NULL, NULL);
    float green[4] = {0, 1, 0, 1};
    NVNF(nvnCommandBufferClearColor)(&cb_zero_color_mask, 0, green, 0);
    NVNcommandHandle hzm = NVNF(nvnCommandBufferEndRecording)(&cb_zero_color_mask);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hzm);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    mid = px + (32 * 64 + 32) * 4;
    CHECK(mid[0] >= 55 && mid[0] <= 72 && mid[1] < 20 && mid[2] < 20,
          "zero color write mask leaves the attachment unchanged");

    NVNcommandBuffer cb_scissor_color_clear;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_scissor_color_clear, &dev) == 1, "scissored color-clear command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_scissor_color_clear, &pool, 0x29000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_scissor_color_clear);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb_scissor_color_clear, 1, only_color, NULL, NULL, NULL);
    NVNF(nvnCommandBufferSetScissor)(&cb_scissor_color_clear, 24, 24, 16, 16);
    NVNF(nvnCommandBufferClearColor)(&cb_scissor_color_clear, 0, green, 0xf);
    NVNcommandHandle hscc = NVNF(nvnCommandBufferEndRecording)(&cb_scissor_color_clear);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hscc);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    mid = px + (32 * 64 + 32) * 4;
    corner = px;
    CHECK(mid[1] > 250 && mid[0] < 5 && corner[2] > 200,
          "scissored color clear changes its rectangle and preserves outside pixels");

    // A channel mask writes only the named channels: a red+green clear leaves
    // blue and alpha as the prior draw left them (center was green, corner
    // blue). The replay draws this as a full-target triangle with the mask.
    NVNcommandBuffer cb_channel_mask;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_channel_mask, &dev) == 1, "channel-mask clear command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_channel_mask, &pool, 0x50000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_channel_mask);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb_channel_mask, 1, only_color, NULL, NULL, NULL);
    NVNF(nvnCommandBufferSetScissor)(&cb_channel_mask, 0, 0, 64, 64);
    float red[4] = {1, 0, 0, 1};
    NVNF(nvnCommandBufferClearColor)(&cb_channel_mask, 0, red, 0x3);
    NVNcommandHandle hcm = NVNF(nvnCommandBufferEndRecording)(&cb_channel_mask);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hcm);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    mid = px + (32 * 64 + 32) * 4;
    corner = px;
    CHECK(mid[0] > 250 && mid[1] < 5 && mid[2] < 5 && mid[3] > 250,
          "mask 0x3 writes red and green and keeps blue/alpha: centre %u %u %u %u", mid[0], mid[1], mid[2], mid[3]);
    CHECK(corner[0] > 250 && corner[1] < 5 && corner[2] > 200 && corner[3] > 250,
          "masked clear preserved the corner's blue and alpha: %u %u %u %u", corner[0], corner[1], corner[2], corner[3]);

    NVNcommandBuffer cb_mask_scissor;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_mask_scissor, &dev) == 1, "scissored channel-mask command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_mask_scissor, &pool, 0x58000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_mask_scissor);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb_mask_scissor, 1, only_color, NULL, NULL, NULL);
    NVNF(nvnCommandBufferSetScissor)(&cb_mask_scissor, 24, 24, 16, 16);
    NVNF(nvnCommandBufferClearColor)(&cb_mask_scissor, 0, green, 0x2);
    NVNcommandHandle hms = NVNF(nvnCommandBufferEndRecording)(&cb_mask_scissor);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hms);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    mid = px + (32 * 64 + 32) * 4;
    corner = px;
    CHECK(mid[0] > 250 && mid[1] > 250 && mid[2] < 5 && mid[3] > 250,
          "scissored green-only clear applies inside its rectangle: %u %u %u %u", mid[0], mid[1], mid[2], mid[3]);
    CHECK(corner[0] > 250 && corner[1] < 5 && corner[2] > 200 && corner[3] > 250,
          "scissored masked clear preserved outside pixels: %u %u %u %u", corner[0], corner[1], corner[2], corner[3]);

    // A depth clear with depthMask=0 must leave the existing depth value
    // intact. If replay clears unconditionally, the z=0.25 draw below passes
    // against the incorrectly replaced value 1.0 and paints the blue target red.
    NVNtexture depth_tex;
    NVNtextureBuilder depth_tb;
    NVNF(nvnTextureBuilderSetDefaults)(&depth_tb); NVNF(nvnTextureBuilderSetDevice)(&depth_tb, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&depth_tb, NVN_TEXTURE_TARGET_2D);
    NVNF(nvnTextureBuilderSetSize2D)(&depth_tb, 64, 64);
    NVNF(nvnTextureBuilderSetFormat)(&depth_tb, NVN_FORMAT_DEPTH32F);
    NVNF(nvnTextureBuilderSetFlags)(&depth_tb, NVN_TEXTURE_FLAGS_LINEAR);
    NVNF(nvnTextureBuilderSetStorage)(&depth_tb, &pool, 0x20000);
    CHECK(NVNF(nvnTextureInitialize)(&depth_tex, &depth_tb) == 1, "depth-mask test attachment initializes");
    NVNdepthStencilState ds;
    NVNF(nvnDepthStencilStateSetDefaults)(&ds);
    NVNF(nvnDepthStencilStateSetDepthTestEnable)(&ds, 1);
    NVNF(nvnDepthStencilStateSetDepthWriteEnable)(&ds, 0);
    NVNF(nvnDepthStencilStateSetDepthFunc)(&ds, NVN_DEPTH_FUNC_LESS);
    NVNcommandBuffer cb_depth_mask;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_depth_mask, &dev) == 1, "depth-mask command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_depth_mask, &pool, 0x30000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_depth_mask);
    const NVNtexture *depth_color[1] = {&tex};
    NVNF(nvnCommandBufferSetRenderTargets)(&cb_depth_mask, 1, depth_color, NULL, &depth_tex, NULL);
    NVNF(nvnCommandBufferClearColor)(&cb_depth_mask, 0, blue, 0xf);
    NVNF(nvnCommandBufferClearDepthStencil)(&cb_depth_mask, 0.1f, 1, 0, 0);
    NVNF(nvnCommandBufferBindDepthStencilState)(&cb_depth_mask, &ds);
    NVNF(nvnCommandBufferSetScissor)(&cb_depth_mask, 24, 24, 16, 16);
    NVNF(nvnCommandBufferClearDepthStencil)(&cb_depth_mask, 0.8f, 1, 0, 0);
    NVNF(nvnCommandBufferSetScissor)(&cb_depth_mask, 0, 0, 64, 64);
    NVNF(nvnCommandBufferBindProgram)(&cb_depth_mask, &prog, 3);
    NVNF(nvnCommandBufferBindVertexAttribState)(&cb_depth_mask, 1, &va);
    NVNF(nvnCommandBufferBindVertexStreamState)(&cb_depth_mask, 1, &vs);
    NVNF(nvnCommandBufferBindVertexBuffer)(&cb_depth_mask, 0, (NVNbufferAddress)(uintptr_t)(storage + 0x8000), 24);
    NVNF(nvnCommandBufferDrawArrays)(&cb_depth_mask, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNcommandHandle hdm = NVNF(nvnCommandBufferEndRecording)(&cb_depth_mask);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hdm);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    mid = px + (32 * 64 + 32) * 4;
    corner = px;
    CHECK(mid[0] >= 55 && mid[0] <= 72 && mid[2] < 20 && corner[2] > 200,
          "scissored depth clear changes only depth inside its rectangle: centre %u %u %u corner %u %u %u",
          mid[0], mid[1], mid[2], corner[0], corner[1], corner[2]);

    NVNcommandBuffer cb_depth_mask_off;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_depth_mask_off, &dev) == 1, "depth-mask-off command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_depth_mask_off, &pool, 0x40000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_depth_mask_off);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb_depth_mask_off, 1, depth_color, NULL, &depth_tex, NULL);
    NVNF(nvnCommandBufferClearColor)(&cb_depth_mask_off, 0, blue, 0xf);
    NVNF(nvnCommandBufferClearDepthStencil)(&cb_depth_mask_off, 0.1f, 1, 0, 0);
    NVNF(nvnCommandBufferBindDepthStencilState)(&cb_depth_mask_off, &ds);
    NVNF(nvnCommandBufferSetScissor)(&cb_depth_mask_off, 0, 0, 64, 64);
    NVNF(nvnCommandBufferClearDepthStencil)(&cb_depth_mask_off, 1.0f, 0, 0, 0);
    NVNF(nvnCommandBufferBindProgram)(&cb_depth_mask_off, &prog, 3);
    NVNF(nvnCommandBufferBindVertexAttribState)(&cb_depth_mask_off, 1, &va);
    NVNF(nvnCommandBufferBindVertexStreamState)(&cb_depth_mask_off, 1, &vs);
    NVNF(nvnCommandBufferBindVertexBuffer)(&cb_depth_mask_off, 0, (NVNbufferAddress)(uintptr_t)(storage + 0x8000), 24);
    NVNF(nvnCommandBufferDrawArrays)(&cb_depth_mask_off, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNcommandHandle hdm_off = NVNF(nvnCommandBufferEndRecording)(&cb_depth_mask_off);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hdm_off);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    mid = px + (32 * 64 + 32) * 4;
    CHECK(mid[2] > 200 && mid[0] < 40,
          "depthMask=0 preserves the prior depth attachment value: %u %u %u", mid[0], mid[1], mid[2]);

    // Setting offset values must not enable the bias. Toggle the fill enable
    // between two equal-depth draws in the same pass, exercising pipeline
    // selection as well as the rasterization state.
    NVNpolygonState poly;
    NVNF(nvnPolygonStateSetDefaults)(&poly);
    NVNdepthStencilState bias_ds;
    NVNF(nvnDepthStencilStateSetDefaults)(&bias_ds);
    NVNF(nvnDepthStencilStateSetDepthTestEnable)(&bias_ds, 1);
    NVNF(nvnDepthStencilStateSetDepthWriteEnable)(&bias_ds, 0);
    NVNF(nvnDepthStencilStateSetDepthFunc)(&bias_ds, NVN_DEPTH_FUNC_EQUAL);
    NVNcommandBuffer cb_bias;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_bias, &dev) == 1, "polygon offset command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_bias, &pool, 0x48000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_bias);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb_bias, 1, depth_color, NULL, &depth_tex, NULL);
    NVNF(nvnCommandBufferSetScissor)(&cb_bias, 0, 0, 64, 64);
    NVNF(nvnCommandBufferClearColor)(&cb_bias, 0, blue, 0xf);
    NVNF(nvnCommandBufferClearDepthStencil)(&cb_bias, 0.25f, 1, 0, 0);
    NVNF(nvnCommandBufferBindDepthStencilState)(&cb_bias, &bias_ds);
    NVNF(nvnCommandBufferBindProgram)(&cb_bias, &prog, 3);
    NVNF(nvnCommandBufferBindVertexAttribState)(&cb_bias, 1, &va);
    NVNF(nvnCommandBufferBindVertexStreamState)(&cb_bias, 1, &vs);
    NVNF(nvnCommandBufferBindVertexBuffer)(&cb_bias, 0, (NVNbufferAddress)(uintptr_t)(storage + 0x8000), 24);
    NVNF(nvnCommandBufferSetPolygonOffsetClamp)(&cb_bias, 0.0f, -1024.0f, 0.0f);
    NVNF(nvnCommandBufferBindPolygonState)(&cb_bias, &poly);
    NVNF(nvnCommandBufferSetScissor)(&cb_bias, 0, 0, 32, 64);
    NVNF(nvnCommandBufferDrawArrays)(&cb_bias, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNF(nvnPolygonStateSetPolygonOffsetEnables)(&poly, NVN_POLYGON_OFFSET_ENABLE_FILL);
    NVNF(nvnCommandBufferBindPolygonState)(&cb_bias, &poly);
    NVNF(nvnCommandBufferSetScissor)(&cb_bias, 32, 0, 32, 64);
    NVNF(nvnCommandBufferDrawArrays)(&cb_bias, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNF(nvnCommandBufferSetScissor)(&cb_bias, 0, 0, 64, 64);
    NVNcommandHandle hbias = NVNF(nvnCommandBufferEndRecording)(&cb_bias);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hbias);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels(&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    const uint8_t *unbiased = px + (32 * 64 + 28) * 4;
    const uint8_t *biased = px + (32 * 64 + 36) * 4;
    CHECK(unbiased[0] >= 55 && unbiased[0] <= 72 && unbiased[2] < 20 && biased[2] > 200 && biased[0] < 40,
          "polygon offset applies only when fill is enabled: disabled %u %u %u, enabled %u %u %u",
          unbiased[0], unbiased[1], unbiased[2], biased[0], biased[1], biased[2]);

    // A stencil write mask clears only the bits it names. Use an S8 attachment
    // so the test can read the plane back; partial-bit clears are drawn as the
    // clear triangle with a REPLACE stencil op through the mask.
    NVNtexture stencil_tex;
    NVNtextureBuilder stencil_tb;
    NVNF(nvnTextureBuilderSetDefaults)(&stencil_tb); NVNF(nvnTextureBuilderSetDevice)(&stencil_tb, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&stencil_tb, NVN_TEXTURE_TARGET_2D);
    NVNF(nvnTextureBuilderSetSize2D)(&stencil_tb, 64, 64);
    NVNF(nvnTextureBuilderSetFormat)(&stencil_tb, NVN_FORMAT_STENCIL8);
    NVNF(nvnTextureBuilderSetFlags)(&stencil_tb, NVN_TEXTURE_FLAGS_LINEAR);
    NVNF(nvnTextureBuilderSetStorage)(&stencil_tb, &pool, 0x90000);
    CHECK(NVNF(nvnTextureInitialize)(&stencil_tex, &stencil_tb) == 1, "stencil test attachment initializes");

    NVNcommandBuffer cb_stencil_bits;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_stencil_bits, &dev) == 1, "stencil-bit command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_stencil_bits, &pool, 0x60000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_stencil_bits);
    const NVNtexture *stencil_color[1] = {&tex};
    NVNF(nvnCommandBufferSetRenderTargets)(&cb_stencil_bits, 1, stencil_color, NULL, &stencil_tex, NULL);
    NVNF(nvnCommandBufferClearDepthStencil)(&cb_stencil_bits, 1.0f, 0, 0x00, 0xff);
    NVNF(nvnCommandBufferClearDepthStencil)(&cb_stencil_bits, 1.0f, 0, 0x0f, 0x0f);
    NVNF(nvnCommandBufferClearDepthStencil)(&cb_stencil_bits, 1.0f, 0, 0xf0, 0xf0);
    NVNcommandHandle hsb = NVNF(nvnCommandBufferEndRecording)(&cb_stencil_bits);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hsb);
    NVNF(nvnQueueFinish)(&q);
    uint8_t spx[64 * 64];
    mtl_read_texels(&stencil_tex, 0, 0, &all, spx, 64, 64 * 64);
    int bits_ok = 1;
    for (int i = 0; i < 64 * 64; i++) bits_ok &= spx[i] == 0xff;
    CHECK(bits_ok, "successive low- and high-nibble stencil clears write all eight bits: centre %#x", spx[32 * 64 + 32]);

    NVNcommandBuffer cb_stencil_scissor;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_stencil_scissor, &dev) == 1, "scissored stencil-bit command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_stencil_scissor, &pool, 0x68000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_stencil_scissor);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb_stencil_scissor, 1, stencil_color, NULL, &stencil_tex, NULL);
    NVNF(nvnCommandBufferSetScissor)(&cb_stencil_scissor, 24, 24, 16, 16);
    NVNF(nvnCommandBufferClearDepthStencil)(&cb_stencil_scissor, 1.0f, 0, 0x00, 0x0f);
    NVNcommandHandle hss = NVNF(nvnCommandBufferEndRecording)(&cb_stencil_scissor);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hss);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels(&stencil_tex, 0, 0, &all, spx, 64, 64 * 64);
    CHECK(spx[32 * 64 + 32] == 0xf0 && spx[0] == 0xff,
          "scissored partial stencil clear clears its bits inside the rectangle only: centre %#x corner %#x",
          spx[32 * 64 + 32], spx[0]);
    // Front and back stencil references are independent dynamic state. Draw
    // two oppositely wound triangles twice, changing only the back reference
    // between draws; the second draw must not reuse the previous back value.
    float *faces = (float *)(storage + 0xa0000);
    const float xy[] = {-0.9f,-0.8f, -0.1f,-0.8f, -0.5f,0.8f,
                         0.1f,-0.8f,  0.5f,0.8f,  0.9f,-0.8f};
    memcpy(faces, xy, sizeof xy);
    NVNcommandBuffer cb_faces;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_faces, &dev) == 1, "two-sided stencil command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_faces, &pool, 0xb0000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_faces);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb_faces, 1, stencil_color, NULL, &stencil_tex, NULL);
    NVNF(nvnCommandBufferSetScissor)(&cb_faces, 0, 0, 64, 64);
    NVNF(nvnCommandBufferClearDepthStencil)(&cb_faces, 1.0f, 0, 0, 0xff);
    NVNF(nvnCommandBufferBindProgram)(&cb_faces, &prog, 3);
    NVNF(nvnCommandBufferBindVertexAttribState)(&cb_faces, 1, &va);
    NVNF(nvnCommandBufferBindVertexStreamState)(&cb_faces, 1, &vs);
    NVNF(nvnCommandBufferBindVertexBuffer)(&cb_faces, 0, (NVNbufferAddress)(uintptr_t)faces, sizeof xy);
    NVNdepthStencilState face_ds;
    NVNF(nvnDepthStencilStateSetDefaults)(&face_ds);
    NVNF(nvnDepthStencilStateSetStencilTestEnable)(&face_ds, 1);
    NVNF(nvnDepthStencilStateSetStencilFunc)(&face_ds, NVN_FACE_FRONT_AND_BACK, NVN_STENCIL_FUNC_ALWAYS);
    NVNF(nvnDepthStencilStateSetStencilOp)(&face_ds, NVN_FACE_FRONT_AND_BACK, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_REPLACE);
    NVNF(nvnCommandBufferBindDepthStencilState)(&cb_faces, &face_ds);
    NVNF(nvnCommandBufferSetStencilMask)(&cb_faces, NVN_FACE_FRONT_AND_BACK, 0xff);
    NVNF(nvnCommandBufferSetStencilRef)(&cb_faces, NVN_FACE_FRONT, 0x11);
    NVNF(nvnCommandBufferSetStencilRef)(&cb_faces, NVN_FACE_BACK, 0x22);
    NVNF(nvnCommandBufferDrawArrays)(&cb_faces, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 6);
    NVNF(nvnCommandBufferSetStencilRef)(&cb_faces, NVN_FACE_BACK, 0x33);
    NVNF(nvnCommandBufferDrawArrays)(&cb_faces, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 6);
    NVNcommandHandle hfaces = NVNF(nvnCommandBufferEndRecording)(&cb_faces);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hfaces);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels(&stencil_tex, 0, 0, &all, spx, 64, 64 * 64);
    uint8_t left = spx[32 * 64 + 16], right = spx[32 * 64 + 48];
    CHECK((left == 0x11 && right == 0x33) || (left == 0x33 && right == 0x11),
          "opposite faces use independent and updated stencil references: left %#x right %#x", left, right);
    extern uint64_t mtl_present(const void *, double, const int *, uint64_t *);
    uint64_t copy = 0;
    uint64_t ticket = mtl_present(&tex, 1.0 / 60.0, NULL, &copy);
    CHECK(ticket > 0, "presenting without a window reports a frame ticket %llu instead of crashing", (unsigned long long)ticket);
    printf("\n%s (%d failure%s)\n", g_fail ? "NVN DEPTH TEST FAILED" : "NVN DEPTH TEST PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}

// NVN copy records: buffer→texture, texture→texture and texture→buffer. The
// round trip through the Vulkan replay must preserve every byte.
#include "dm.h"
#include "nvn.h"
#include "nvn_protos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void *dm_nvn_test_lookup(const char *name);
extern void nvn_queue_test_hold(int on);
extern void mtl_read_texels(const void *texture, unsigned level, unsigned layer,
                            const NVNcopyRegion *region, uint8_t *dst,
                            size_t row_stride, size_t image_stride);
#define NVNF(name) ((NVNT_##name)dm_nvn_test_lookup(#name))
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); g_fail++; } else { printf("ok: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void) {
    int g_fail = 0;
    NVNdeviceBuilder db; NVNdevice dev;
    NVNF(nvnDeviceBuilderSetDefaults)(&db); NVNF(nvnDeviceBuilderSetFlags)(&db, 0);
    CHECK(NVNF(nvnDeviceInitialize)(&dev, &db) == 1, "device initializes");
    NVNmemoryPoolBuilder pb; NVNmemoryPool pool;
    static uint8_t storage[1 << 20] __attribute__((aligned(4096)));
    memset(storage, 0, sizeof storage);
    NVNF(nvnMemoryPoolBuilderSetDefaults)(&pb); NVNF(nvnMemoryPoolBuilderSetDevice)(&pb, &dev);
    NVNF(nvnMemoryPoolBuilderSetStorage)(&pb, storage, sizeof storage);
    CHECK(NVNF(nvnMemoryPoolInitialize)(&pool, &pb) == 1, "memory pool initializes");
    NVNqueueBuilder qb; NVNqueue q;
    static uint8_t qmem[1 << 20] __attribute__((aligned(4096)));
    NVNF(nvnQueueBuilderSetDefaults)(&qb); NVNF(nvnQueueBuilderSetDevice)(&qb, &dev);
    size_t qsz = NVNF(nvnQueueBuilderGetQueueMemorySize)(&qb);
    NVNF(nvnQueueBuilderSetQueueMemory)(&qb, qmem, qsz);
    CHECK(NVNF(nvnQueueInitialize)(&q, &qb) == 1, "queue initializes");
    NVNtextureBuilder tb;
    NVNtexture a, b;
    NVNF(nvnTextureBuilderSetDefaults)(&tb); NVNF(nvnTextureBuilderSetDevice)(&tb, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&tb, NVN_TEXTURE_TARGET_2D);
    NVNF(nvnTextureBuilderSetSize2D)(&tb, 8, 8);
    NVNF(nvnTextureBuilderSetFormat)(&tb, NVN_FORMAT_RGBA8);
    NVNF(nvnTextureBuilderSetFlags)(&tb, NVN_TEXTURE_FLAGS_LINEAR);
    NVNF(nvnTextureBuilderSetStorage)(&tb, &pool, 0);
    CHECK(NVNF(nvnTextureInitialize)(&a, &tb) == 1, "source texture initializes");
    NVNF(nvnTextureBuilderSetStorage)(&tb, &pool, 0x1000);
    CHECK(NVNF(nvnTextureInitialize)(&b, &tb) == 1, "destination texture initializes");
    uint8_t *in = storage + 0x8000;
    uint8_t *out = storage + 0x9000;
    for (int i = 0; i < 8 * 8 * 4; i++) in[i] = (uint8_t)(i * 7 + 3);
    NVNcopyRegion r = {0, 0, 0, 8, 8, 1};
    NVNcommandBuffer cb;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb, &dev) == 1, "command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb, &pool, 0x10000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferCopyBufferToTexture)(&cb, (NVNbufferAddress)(uintptr_t)in, &a, NULL, &r, 0);
    NVNF(nvnCommandBufferCopyTextureToTexture)(&cb, &a, NULL, &r, &b, NULL, &r, 0);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb, &b, NULL, &r, (NVNbufferAddress)(uintptr_t)out, 0);
    NVNcommandHandle h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &h);
    NVNF(nvnQueueFinish)(&q);
    CHECK(memcmp(in, out, 8 * 8 * 4) == 0, "buffer→texture→texture→buffer round trip (%u %u %u ...)", out[0], out[1], out[2]);

    NVNcommandBuffer cb_mirror;
    NVNF(nvnCommandBufferInitialize)(&cb_mirror, &dev);
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_mirror, &pool, 0x11000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_mirror);
    NVNF(nvnCommandBufferCopyTextureToTexture)(&cb_mirror, &a, NULL, &r, &b, NULL, &r, NVN_COPY_FLAGS_MIRROR_X_BIT);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_mirror, &b, NULL, &r, (NVNbufferAddress)(uintptr_t)out, 0);
    NVNcommandHandle hm = NVNF(nvnCommandBufferEndRecording)(&cb_mirror);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hm);
    NVNF(nvnQueueFinish)(&q);
    int mirror_match = 1;
    for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++)
        mirror_match &= memcmp(out + (y * 8 + x) * 4, in + (y * 8 + (7 - x)) * 4, 4) == 0;
    CHECK(mirror_match, "texture copy mirror-X reverses each row");

    NVNcommandBuffer cb_mirror_y;
    NVNF(nvnCommandBufferInitialize)(&cb_mirror_y, &dev);
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_mirror_y, &pool, 0x1a000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_mirror_y);
    NVNF(nvnCommandBufferCopyTextureToTexture)(&cb_mirror_y, &a, NULL, &r, &b, NULL, &r, NVN_COPY_FLAGS_MIRROR_Y_BIT);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_mirror_y, &b, NULL, &r, (NVNbufferAddress)(uintptr_t)out, 0);
    NVNcommandHandle hmy = NVNF(nvnCommandBufferEndRecording)(&cb_mirror_y);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hmy);
    NVNF(nvnQueueFinish)(&q);
    int mirror_y_match = 1;
    for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++)
        mirror_y_match &= memcmp(out + (y * 8 + x) * 4, in + ((7 - y) * 8 + x) * 4, 4) == 0;
    CHECK(mirror_y_match, "texture copy mirror-Y reverses row order");

    // An in-place copy whose regions overlap (a scroll) must read the whole
    // source before it writes the destination. Vulkan copy commands forbid
    // overlapping regions, so the replay snapshots the source.
    NVNcopyRegion scroll_src = {0, 0, 0, 6, 8, 1}, scroll_dst = {2, 0, 0, 6, 8, 1};
    uint8_t *scroll_out = storage + 0xb000;
    NVNcommandBuffer cb_scroll;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_scroll, &dev) == 1, "in-place copy command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_scroll, &pool, 0x1d000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_scroll);
    NVNF(nvnCommandBufferCopyTextureToTexture)(&cb_scroll, &a, NULL, &scroll_src,
                                               &a, NULL, &scroll_dst, 0);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_scroll, &a, NULL, &r,
                                              (NVNbufferAddress)(uintptr_t)scroll_out, 0);
    NVNcommandHandle hscroll = NVNF(nvnCommandBufferEndRecording)(&cb_scroll);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hscroll);
    NVNF(nvnQueueFinish)(&q);
    int scroll_ok = 1;
    for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) {
        const uint8_t *want = (x >= 2 && x < 8) ? in + (y * 8 + (x - 2)) * 4 : in + (y * 8 + x) * 4;
        scroll_ok &= memcmp(scroll_out + (y * 8 + x) * 4, want, 4) == 0;
    }
    CHECK(scroll_ok, "an in-place overlapping copy reads its source before writing");

    // A texture clear over a subregion must preserve the pixels on either
    // side. The prior copy left b as a known vertical mirror of a.
    NVNcopyRegion clear_region = {2, 3, 0, 3, 2, 1};
    const float clear_green[4] = {0, 1, 0, 1};
    NVNcommandBuffer cb_clear;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_clear, &dev) == 1, "partial-clear command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_clear, &pool, 0x17000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_clear);
    NVNF(nvnCommandBufferClearTexture)(&cb_clear, &b, NULL, &clear_region, clear_green, 0xf);
    NVNcommandHandle hclear = NVNF(nvnCommandBufferEndRecording)(&cb_clear);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hclear);
    NVNF(nvnQueueFinish)(&q);
    uint8_t cleared[8 * 8 * 4];
    NVNcopyRegion full8 = {0, 0, 0, 8, 8, 1};
    mtl_read_texels(&b, 0, 0, &full8, cleared, 8 * 4, 8 * 8 * 4);
    int clear_region_ok = 1;
    for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) {
        const uint8_t *actual = cleared + (y * 8 + x) * 4;
        const uint8_t *before = in + ((7 - y) * 8 + x) * 4;
        int inside = x >= 2 && x < 5 && y >= 3 && y < 5;
        if (inside) clear_region_ok &= actual[0] < 5 && actual[1] > 250 && actual[2] < 5 && actual[3] > 250;
        else clear_region_ok &= memcmp(actual, before, 4) == 0;
    }
    CHECK(clear_region_ok, "partial texture clear changes only its requested rectangle");

    // ClearTexture's channel mask: an alpha-only clear over part of b leaves
    // every RGB texel and the alpha outside the rectangle as they were. The
    // replay draws it as a triangle because vkCmdClearColorImage writes all
    // four components.
    NVNcopyRegion alpha_region = {2, 2, 0, 2, 2, 1};
    const float half_alpha[4] = {0, 0, 0, 0.5f};
    NVNcommandBuffer cb_alpha_mask;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_alpha_mask, &dev) == 1, "alpha-mask clear command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_alpha_mask, &pool, 0x1c000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_alpha_mask);
    NVNF(nvnCommandBufferClearTexture)(&cb_alpha_mask, &b, NULL, &alpha_region, half_alpha, 0x8);
    NVNcommandHandle ham = NVNF(nvnCommandBufferEndRecording)(&cb_alpha_mask);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &ham);
    NVNF(nvnQueueFinish)(&q);
    uint8_t masked[8 * 8 * 4];
    mtl_read_texels(&b, 0, 0, &full8, masked, 8 * 4, 8 * 8 * 4);
    int alpha_mask_ok = 1;
    for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) {
        const uint8_t *actual = masked + (y * 8 + x) * 4;
        const uint8_t *before = cleared + (y * 8 + x) * 4;
        int inside = x >= 2 && x < 4 && y >= 2 && y < 4;
        alpha_mask_ok &= memcmp(actual, before, 3) == 0;
        alpha_mask_ok &= inside ? (actual[3] >= 126 && actual[3] <= 129) : actual[3] == before[3];
    }
    CHECK(alpha_mask_ok, "texture clear mask 0x8 writes alpha only inside its rectangle");

    // Exercise every selection field used by image copies: mip 1, array layer
    // 1, two-layer regions, row padding and per-image padding.
    NVNtexture aa, ab;
    NVNtextureBuilder array_builder;
    NVNF(nvnTextureBuilderSetDefaults)(&array_builder); NVNF(nvnTextureBuilderSetDevice)(&array_builder, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&array_builder, NVN_TEXTURE_TARGET_2D_ARRAY);
    NVNF(nvnTextureBuilderSetSize2D)(&array_builder, 4, 4);
    NVNF(nvnTextureBuilderSetDepth)(&array_builder, 2);
    NVNF(nvnTextureBuilderSetLevels)(&array_builder, 2);
    NVNF(nvnTextureBuilderSetFormat)(&array_builder, NVN_FORMAT_RGBA8);
    NVNF(nvnTextureBuilderSetFlags)(&array_builder, NVN_TEXTURE_FLAGS_LINEAR);
    NVNF(nvnTextureBuilderSetStorage)(&array_builder, &pool, 0x20000);
    CHECK(NVNF(nvnTextureInitialize)(&aa, &array_builder) == 1, "array source texture initializes");
    NVNF(nvnTextureBuilderSetStorage)(&array_builder, &pool, 0x40000);
    CHECK(NVNF(nvnTextureInitialize)(&ab, &array_builder) == 1, "array destination texture initializes");
    uint8_t *layered_in = storage + 0xa000;
    uint8_t *layered_out = storage + 0xa100;
    memset(layered_in, 0xee, 64); memset(layered_out, 0, 64);
    for (int z = 0; z < 2; z++) for (int y = 0; y < 2; y++)
        for (int x = 0; x < 8; x++) layered_in[z * 32 + y * 12 + x] = (uint8_t)(1 + z * 80 + y * 24 + x);
    NVNcopyRegion two_layers = {0, 0, 0, 2, 2, 2};
    NVNcommandBuffer cb_array;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_array, &dev) == 1, "array copy command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_array, &pool, 0x12000, 0x10000);
    NVNF(nvnCommandBufferSetCopyRowStride)(&cb_array, 12);
    NVNF(nvnCommandBufferSetCopyImageStride)(&cb_array, 32);
    NVNF(nvnCommandBufferBeginRecording)(&cb_array);
    NVNF(nvnCommandBufferCopyBufferToTexture)(&cb_array, (NVNbufferAddress)(uintptr_t)layered_in, &aa, NULL, &two_layers, 0);
    NVNF(nvnCommandBufferCopyTextureToTexture)(&cb_array, &aa, NULL, &two_layers, &ab, NULL, &two_layers, 0);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_array, &ab, NULL, &two_layers, (NVNbufferAddress)(uintptr_t)layered_out, 0);
    NVNcommandHandle ha = NVNF(nvnCommandBufferEndRecording)(&cb_array);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &ha);
    NVNF(nvnQueueFinish)(&q);
    int rows_match = 1;
    for (int z = 0; z < 2; z++) for (int y = 0; y < 2; y++)
        rows_match &= memcmp(layered_in + z * 32 + y * 12, layered_out + z * 32 + y * 12, 8) == 0;
    CHECK(rows_match, "two array layers copy with row and image strides");
    NVNcommandBuffer cb_mirror_array_z;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_mirror_array_z, &dev) == 1, "array mirror-Z command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_mirror_array_z, &pool, 0x1b000, 0x10000);
    NVNF(nvnCommandBufferSetCopyRowStride)(&cb_mirror_array_z, 12);
    NVNF(nvnCommandBufferSetCopyImageStride)(&cb_mirror_array_z, 32);
    NVNF(nvnCommandBufferBeginRecording)(&cb_mirror_array_z);
    NVNF(nvnCommandBufferCopyTextureToTexture)(&cb_mirror_array_z, &aa, NULL, &two_layers,
        &ab, NULL, &two_layers, NVN_COPY_FLAGS_MIRROR_Z_BIT);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_mirror_array_z, &ab, NULL, &two_layers,
        (NVNbufferAddress)(uintptr_t)layered_out, 0);
    NVNcommandHandle hmaz = NVNF(nvnCommandBufferEndRecording)(&cb_mirror_array_z);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hmaz);
    NVNF(nvnQueueFinish)(&q);
    int mirror_array_z_match = 1;
    for (int z = 0; z < 2; z++) for (int y = 0; y < 2; y++)
        mirror_array_z_match &= memcmp(layered_out + z * 32 + y * 12,
            layered_in + (1 - z) * 32 + y * 12, 8) == 0;
    CHECK(mirror_array_z_match, "array texture copy mirror-Z reverses selected layers");
    uint8_t untouched[4] = {0xff, 0xff, 0xff, 0xff};
    NVNcopyRegion corner = {3, 3, 0, 1, 1, 1};
    mtl_read_texels(&aa, 0, 0, &corner, untouched, 4, 4);
    CHECK(untouched[0] == 0 && untouched[1] == 0 && untouched[2] == 0 && untouched[3] == 0,
          "partial buffer-to-texture copy preserves untouched texels");
    memset(untouched, 0xff, sizeof untouched);
    mtl_read_texels(&ab, 0, 0, &corner, untouched, 4, 4);
    CHECK(untouched[0] == 0 && untouched[1] == 0 && untouched[2] == 0 && untouched[3] == 0,
          "partial texture-to-texture copy preserves destination texels");

    NVNtextureView av, bv;
    NVNF(nvnTextureViewSetDefaults)(&av); NVNF(nvnTextureViewSetLevels)(&av, 1, 1); NVNF(nvnTextureViewSetLayers)(&av, 1, 1);
    NVNF(nvnTextureViewSetDefaults)(&bv); NVNF(nvnTextureViewSetLevels)(&bv, 1, 1); NVNF(nvnTextureViewSetLayers)(&bv, 0, 1);
    uint8_t *mip_in = storage + 0xa200, *mip_out = storage + 0xa300;
    for (int i = 0; i < 16; i++) mip_in[i] = (uint8_t)(0xb0 + i);
    memset(mip_out, 0, 16);
    NVNcopyRegion mip_layer = {0, 0, 0, 2, 2, 1};
    NVNcommandBuffer cb_view;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_view, &dev) == 1, "view copy command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_view, &pool, 0x13000, 0x10000);
    NVNF(nvnCommandBufferSetCopyRowStride)(&cb_view, 0);
    NVNF(nvnCommandBufferSetCopyImageStride)(&cb_view, 0);
    NVNF(nvnCommandBufferBeginRecording)(&cb_view);
    NVNF(nvnCommandBufferCopyBufferToTexture)(&cb_view, (NVNbufferAddress)(uintptr_t)mip_in, &aa, &av, &mip_layer, 0);
    NVNF(nvnCommandBufferCopyTextureToTexture)(&cb_view, &aa, &av, &mip_layer, &ab, &bv, &mip_layer, 0);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_view, &ab, &bv, &mip_layer, (NVNbufferAddress)(uintptr_t)mip_out, 0);
    NVNcommandHandle hv = NVNF(nvnCommandBufferEndRecording)(&cb_view);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hv);
    NVNF(nvnQueueFinish)(&q);
    CHECK(memcmp(mip_in, mip_out, 16) == 0, "selected mip 1 and array layer 1 copy through texture views");

    NVNtextureView bv0;
    NVNF(nvnTextureViewSetDefaults)(&bv0); NVNF(nvnTextureViewSetLevels)(&bv0, 0, 1); NVNF(nvnTextureViewSetLayers)(&bv0, 0, 1);
    uint8_t scaled_out[64] = {0};
    NVNcopyRegion src_small = {0, 0, 0, 2, 2, 1}, dst_large = {0, 0, 0, 4, 4, 1};
    NVNcommandBuffer cb_scale;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_scale, &dev) == 1, "scale copy command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_scale, &pool, 0x15000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_scale);
    NVNF(nvnCommandBufferCopyTextureToTexture)(&cb_scale, &aa, &av, &src_small, &ab, &bv0, &dst_large, 0);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_scale, &ab, &bv0, &dst_large, (NVNbufferAddress)(uintptr_t)scaled_out, 0);
    NVNcommandHandle hs = NVNF(nvnCommandBufferEndRecording)(&cb_scale);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hs);
    NVNF(nvnQueueFinish)(&q);
    int scale_match = 1;
    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++)
        scale_match &= memcmp(scaled_out + (y * 4 + x) * 4,
                              mip_in + ((y / 2) * 2 + x / 2) * 4, 4) == 0;
    CHECK(scale_match, "nearest texture blit scales a selected 2x2 mip region to 4x4");
    uint8_t nearest_scaled[64];
    memcpy(nearest_scaled, scaled_out, sizeof nearest_scaled);
    NVNcommandBuffer cb_linear;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_linear, &dev) == 1, "linear-filter copy command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_linear, &pool, 0x1c000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_linear);
    NVNF(nvnCommandBufferCopyTextureToTexture)(&cb_linear, &aa, &av, &src_small,
        &ab, &bv0, &dst_large, NVN_COPY_FLAGS_LINEAR_FILTER_BIT);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_linear, &ab, &bv0, &dst_large,
        (NVNbufferAddress)(uintptr_t)scaled_out, 0);
    NVNcommandHandle hlinear = NVNF(nvnCommandBufferEndRecording)(&cb_linear);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hlinear);
    NVNF(nvnQueueFinish)(&q);
    const uint8_t *linear_center = scaled_out + (1 * 4 + 1) * 4;
    int linear_ok = memcmp(linear_center, nearest_scaled + (1 * 4 + 1) * 4, 4) != 0;
    for (int i = 0; i < 4; i++) linear_ok &= linear_center[i] >= 0xb0 && linear_center[i] <= 0xbf;
    CHECK(linear_ok, "linear texture blit interpolates between source texels");

    NVNtexture packed_float, rgba_float;
    NVNtextureBuilder convert_builder;
    NVNF(nvnTextureBuilderSetDefaults)(&convert_builder); NVNF(nvnTextureBuilderSetDevice)(&convert_builder, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&convert_builder, NVN_TEXTURE_TARGET_2D);
    NVNF(nvnTextureBuilderSetSize2D)(&convert_builder, 1, 1);
    NVNF(nvnTextureBuilderSetFormat)(&convert_builder, NVN_FORMAT_R11G11B10F);
    NVNF(nvnTextureBuilderSetFlags)(&convert_builder, NVN_TEXTURE_FLAGS_LINEAR);
    NVNF(nvnTextureBuilderSetStorage)(&convert_builder, &pool, 0x80000);
    CHECK(NVNF(nvnTextureInitialize)(&packed_float, &convert_builder) == 1, "packed float source texture initializes");
    NVNF(nvnTextureBuilderSetFormat)(&convert_builder, NVN_FORMAT_RGBA16F);
    NVNF(nvnTextureBuilderSetStorage)(&convert_builder, &pool, 0x90000);
    CHECK(NVNF(nvnTextureInitialize)(&rgba_float, &convert_builder) == 1, "RGBA16F conversion target initializes");
    uint32_t one_rgb11 = 0x781e03c0;
    uint16_t rgba16_out[4] = {0};
    NVNcopyRegion one_pixel = {0, 0, 0, 1, 1, 1};
    NVNcommandBuffer cb_convert;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_convert, &dev) == 1, "format conversion command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_convert, &pool, 0x16000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_convert);
    NVNF(nvnCommandBufferCopyBufferToTexture)(&cb_convert, (NVNbufferAddress)(uintptr_t)&one_rgb11, &packed_float, NULL, &one_pixel, 0);
    NVNF(nvnCommandBufferCopyTextureToTexture)(&cb_convert, &packed_float, NULL, &one_pixel, &rgba_float, NULL, &one_pixel, 0);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_convert, &rgba_float, NULL, &one_pixel, (NVNbufferAddress)(uintptr_t)rgba16_out, 0);
    NVNcommandHandle hc = NVNF(nvnCommandBufferEndRecording)(&cb_convert);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hc);
    NVNF(nvnQueueFinish)(&q);
    CHECK(rgba16_out[0] == 0x3c00 && rgba16_out[1] == 0x3c00 && rgba16_out[2] == 0x3c00 && rgba16_out[3] == 0x3c00,
          "packed R11G11B10 float blit converts 1.0 RGB to RGBA16F");

    NVNtexture volume;
    NVNtextureBuilder volume_builder;
    NVNF(nvnTextureBuilderSetDefaults)(&volume_builder); NVNF(nvnTextureBuilderSetDevice)(&volume_builder, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&volume_builder, NVN_TEXTURE_TARGET_3D);
    NVNF(nvnTextureBuilderSetSize3D)(&volume_builder, 4, 4, 4);
    NVNF(nvnTextureBuilderSetFormat)(&volume_builder, NVN_FORMAT_RGBA8);
    NVNF(nvnTextureBuilderSetFlags)(&volume_builder, NVN_TEXTURE_FLAGS_LINEAR);
    NVNF(nvnTextureBuilderSetStorage)(&volume_builder, &pool, 0x60000);
    CHECK(NVNF(nvnTextureInitialize)(&volume, &volume_builder) == 1, "3D texture initializes");
    uint8_t *volume_in = storage + 0xa400, *volume_out = storage + 0xa500;
    memset(volume_in, 0xdd, 64); memset(volume_out, 0, 64);
    for (int z = 0; z < 2; z++) for (int y = 0; y < 2; y++)
        for (int x = 0; x < 8; x++) volume_in[z * 32 + y * 12 + x] = (uint8_t)(0x30 + z * 60 + y * 20 + x);
    NVNcopyRegion volume_region = {0, 0, 1, 2, 2, 2};
    NVNcommandBuffer cb_volume;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_volume, &dev) == 1, "3D copy command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_volume, &pool, 0x14000, 0x10000);
    NVNF(nvnCommandBufferSetCopyRowStride)(&cb_volume, 12);
    NVNF(nvnCommandBufferSetCopyImageStride)(&cb_volume, 32);
    NVNF(nvnCommandBufferBeginRecording)(&cb_volume);
    NVNF(nvnCommandBufferCopyBufferToTexture)(&cb_volume, (NVNbufferAddress)(uintptr_t)volume_in, &volume, NULL, &volume_region, 0);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_volume, &volume, NULL, &volume_region, (NVNbufferAddress)(uintptr_t)volume_out, 0);
    NVNcommandHandle hz = NVNF(nvnCommandBufferEndRecording)(&cb_volume);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hz);
    NVNF(nvnQueueFinish)(&q);
    int volume_match = 1;
    for (int z = 0; z < 2; z++) for (int y = 0; y < 2; y++)
        volume_match &= memcmp(volume_in + z * 32 + y * 12, volume_out + z * 32 + y * 12, 8) == 0;
    CHECK(volume_match, "3D buffer copy preserves selected depth slices and strides");
    NVNtexture volume_mirror;
    NVNtextureBuilder mirror_builder;
    NVNF(nvnTextureBuilderSetDefaults)(&mirror_builder); NVNF(nvnTextureBuilderSetDevice)(&mirror_builder, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&mirror_builder, NVN_TEXTURE_TARGET_3D);
    NVNF(nvnTextureBuilderSetSize3D)(&mirror_builder, 4, 4, 4);
    NVNF(nvnTextureBuilderSetFormat)(&mirror_builder, NVN_FORMAT_RGBA8);
    NVNF(nvnTextureBuilderSetFlags)(&mirror_builder, NVN_TEXTURE_FLAGS_LINEAR);
    NVNF(nvnTextureBuilderSetStorage)(&mirror_builder, &pool, 0x70000);
    CHECK(NVNF(nvnTextureInitialize)(&volume_mirror, &mirror_builder) == 1, "3D mirror destination initializes");
    uint8_t volume_mirror_out[64] = {0};
    NVNcommandBuffer cb_volume_mirror;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_volume_mirror, &dev) == 1, "3D mirror-Z command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_volume_mirror, &pool, 0x1d000, 0x10000);
    NVNF(nvnCommandBufferSetCopyRowStride)(&cb_volume_mirror, 12);
    NVNF(nvnCommandBufferSetCopyImageStride)(&cb_volume_mirror, 32);
    NVNF(nvnCommandBufferBeginRecording)(&cb_volume_mirror);
    NVNF(nvnCommandBufferCopyTextureToTexture)(&cb_volume_mirror, &volume, NULL, &volume_region,
        &volume_mirror, NULL, &volume_region, NVN_COPY_FLAGS_MIRROR_Z_BIT);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_volume_mirror, &volume_mirror, NULL, &volume_region,
        (NVNbufferAddress)(uintptr_t)volume_mirror_out, 0);
    NVNcommandHandle hvm = NVNF(nvnCommandBufferEndRecording)(&cb_volume_mirror);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hvm);
    NVNF(nvnQueueFinish)(&q);
    int mirror_3d_z_match = 1;
    for (int z = 0; z < 2; z++) for (int y = 0; y < 2; y++)
        mirror_3d_z_match &= memcmp(volume_mirror_out + z * 32 + y * 12,
            volume_in + (1 - z) * 32 + y * 12, 8) == 0;
    CHECK(mirror_3d_z_match, "3D texture mirror-Z reverses selected depth slices");

    NVNcopyRegion partial_volume_clear = {1, 1, 1, 1, 1, 1};
    const float volume_green[4] = {0, 1, 0, 1};
    NVNcommandBuffer cb_partial_volume_clear;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_partial_volume_clear, &dev) == 1,
          "3D partial-clear command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_partial_volume_clear, &pool, 0x1e000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_partial_volume_clear);
    NVNF(nvnCommandBufferClearTexture)(&cb_partial_volume_clear, &volume, NULL,
        &partial_volume_clear, volume_green, 0xf);
    NVNcommandHandle hpvc = NVNF(nvnCommandBufferEndRecording)(&cb_partial_volume_clear);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hpvc);
    NVNF(nvnQueueFinish)(&q);
    uint8_t cleared_volume_slice[4 * 4 * 4] = {0};
    NVNcopyRegion volume_slice = {0, 0, 1, 4, 4, 1};
    NVNcommandBuffer cb_read_volume_slice;
    NVNF(nvnCommandBufferInitialize)(&cb_read_volume_slice, &dev);
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_read_volume_slice, &pool, 0x1f000, 0x10000);
    NVNF(nvnCommandBufferSetCopyRowStride)(&cb_read_volume_slice, 16);
    NVNF(nvnCommandBufferSetCopyImageStride)(&cb_read_volume_slice, 64);
    NVNF(nvnCommandBufferBeginRecording)(&cb_read_volume_slice);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_read_volume_slice, &volume, NULL, &volume_slice,
        (NVNbufferAddress)(uintptr_t)cleared_volume_slice, 0);
    NVNcommandHandle hrv = NVNF(nvnCommandBufferEndRecording)(&cb_read_volume_slice);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hrv);
    NVNF(nvnQueueFinish)(&q);
    const uint8_t *inside_volume = cleared_volume_slice + (1 * 4 + 1) * 4;
    const uint8_t *outside_volume = cleared_volume_slice + (1 * 4) * 4;
    int partial_volume_clear_ok = inside_volume[0] < 5 && inside_volume[1] > 250 &&
        inside_volume[2] < 5 && inside_volume[3] > 250 &&
        memcmp(outside_volume, volume_in + 12, 4) == 0;
    CHECK(partial_volume_clear_ok,
          "3D partial clear updates the requested voxel and preserves its neighboring voxel");

    NVNtextureView volume_attachment;
    NVNF(nvnTextureViewSetDefaults)(&volume_attachment);
    NVNF(nvnTextureViewSetLayers)(&volume_attachment, 1, 1);
    const NVNtexture *volume_targets[] = {&volume};
    const NVNtextureView *volume_views[] = {&volume_attachment};
    const float volume_red[4] = {1, 0, 0, 1}, volume_blue[4] = {0, 0, 1, 1};
    uint8_t volume_result[2 * 4 * 4 * 4] = {0};
    NVNcopyRegion first_two_slices = {0, 0, 0, 4, 4, 2};
    NVNcopyRegion full_volume = {0, 0, 0, 4, 4, 4};
    NVNF(nvnCommandBufferBeginRecording)(&cb_read_volume_slice);
    NVNF(nvnCommandBufferClearTexture)(&cb_read_volume_slice, &volume, NULL, &full_volume, volume_red, 0xf);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb_read_volume_slice, 1, volume_targets,
                                          volume_views, NULL, NULL);
    NVNF(nvnCommandBufferSetScissor)(&cb_read_volume_slice, 0, 0, 4, 4);
    NVNF(nvnCommandBufferClearColor)(&cb_read_volume_slice, 0, volume_blue, 0xf);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_read_volume_slice, &volume, NULL,
        &first_two_slices, (NVNbufferAddress)(uintptr_t)volume_result, 0);
    hrv = NVNF(nvnCommandBufferEndRecording)(&cb_read_volume_slice);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hrv);
    NVNF(nvnQueueFinish)(&q);
    int slice_clear_ok = 1;
    for (unsigned i = 0; i < 16; i++) {
        slice_clear_ok &= memcmp(volume_result + i * 4, (const uint8_t[]){255, 0, 0, 255}, 4) == 0;
        slice_clear_ok &= memcmp(volume_result + 64 + i * 4, (const uint8_t[]){0, 0, 255, 255}, 4) == 0;
    }
    CHECK(slice_clear_ok, "clearing a 3D framebuffer view affects only its selected slice");

    // A full clear through a texture view affects only the selected mip and
    // array layer; it must not broaden to the backing image's other subresources.
    const float view_clear[4] = {0, 0, 1, 1};
    NVNcopyRegion view_clear_region = {0, 0, 0, 2, 2, 1};
    NVNcommandBuffer cb_view_clear;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb_view_clear, &dev) == 1, "view-clear command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb_view_clear, &pool, 0x18000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb_view_clear);
    NVNF(nvnCommandBufferClearTexture)(&cb_view_clear, &aa, &av, &view_clear_region, view_clear, 0xf);
    NVNcommandHandle hvclear = NVNF(nvnCommandBufferEndRecording)(&cb_view_clear);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hvclear);
    NVNF(nvnQueueFinish)(&q);
    uint8_t selected[16], unselected[16];
    NVNcopyRegion selected_all = {0, 0, 0, 2, 2, 1};
    mtl_read_texels(&aa, 1, 1, &selected_all, selected, 8, 16);
    mtl_read_texels(&aa, 1, 0, &selected_all, unselected, 8, 16);
    int selected_blue = 1, other_zero = 1;
    for (int i = 0; i < 4; i++) {
        selected_blue &= selected[i * 4] < 5 && selected[i * 4 + 1] < 5 &&
                         selected[i * 4 + 2] > 250 && selected[i * 4 + 3] > 250;
        other_zero &= unselected[i * 4] == 0 && unselected[i * 4 + 1] == 0 &&
                      unselected[i * 4 + 2] == 0 && unselected[i * 4 + 3] == 0;
    }
    CHECK(selected_blue && other_zero, "texture-view clear touches only mip 1, array layer 1");
    // Hold replay until the guest has finalized the texture used by the
    // queued readback. Its GPU-only result must survive the finalization.
    uint8_t retired[16] = {0};
    NVNF(nvnCommandBufferBeginRecording)(&cb_view_clear);
    NVNF(nvnCommandBufferCopyTextureToBuffer)(&cb_view_clear, &aa, &av, &view_clear_region,
        (NVNbufferAddress)(uintptr_t)retired, 0);
    hvclear = NVNF(nvnCommandBufferEndRecording)(&cb_view_clear);
    nvn_queue_test_hold(1);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &hvclear);
    NVNF(nvnTextureFinalize)(&aa);
    nvn_queue_test_hold(0);
    NVNF(nvnQueueFinish)(&q);
    CHECK(memcmp(retired, selected, sizeof retired) == 0,
          "queued readback preserves the finalized texture's GPU contents");
    printf("\n%s (%d failure%s)\n", g_fail ? "NVN COPY TEST FAILED" : "NVN COPY TEST PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}

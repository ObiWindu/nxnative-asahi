---
name: tegra-texture-layout
description: Preserve Tegra/NVN texture tiling, block-linear layout, formats, swizzles, uploads and render-target compatibility when porting NXNative textures to Vulkan.
---

# Tegra texture layout and Vulkan image handling

## Mission

Keep the game's texture bytes semantically identical while changing the host API from Metal to Vulkan. Treat texture layout, format interpretation and synchronization as separate concerns.

## Audit

- Enumerate Tegra block-linear layout parameters: dimensions, mip levels, array layers, samples, bytes per block, tile/block height and alignment.
- Trace `dm/gfx/tex` sizing, per-level offsets, deswizzle, BC decompression and format conversion.
- Identify BOTW's texture formats, depth/stencil formats, image writes, storage images, sRGB/linear aliases and compressed formats from local profile/captures.
- Check whether CPU uploads, GPU compute conversions or direct image copies are used for each format.

## Vulkan mapping

- Check `vkGetPhysicalDeviceFormatProperties2` and format-feature bits before selecting an image format/path.
- Match image type, tiling, usage, sample count, mip count, layer count and view format to use.
- Respect `VkMemoryRequirements` and optimal-tiling constraints.
- For unsupported native formats, use a correctness-preserving transcode or buffer-backed path with explicit test evidence.
- Distinguish guest block-linear texture layout from Vulkan optimal image tiling. They are not interchangeable.
- Track image layout and access transitions per subresource.

## Upload/deswizzle strategies

Benchmark three candidate paths where valid: CPU deswizzle into linear staging, GPU compute deswizzle, and supported direct transfer. Measure CPU time, GPU time, bandwidth, allocations and synchronization cost. Select per-format based on repeated measurements, not assumption.

For compute paths, validate thread-group size, storage image/buffer format, barriers and edge handling. For CPU paths, test all mip/array offsets, alignment, partial tiles and dimensions smaller than a tile.

## BOTW-specific watchpoints

The public NXNative BOTW profile notes AGL BC4 block-encoder compute shaders and explicit output-type facts, plus GPU timestamp use for dynamic resolution/frame control. Confirm these facts against the current profile and local shader corpus. Do not assume a desktop PC build can supply the missing facts.

## Correctness tests

- Golden byte tests for tile address calculations and mip offsets.
- GPU/CPU round-trip texture tests.
- Format-by-format render samples with known patterns: checkerboard, gradients, alpha, normal maps, BC blocks and depth.
- Compare captures at 1:1 resolution using image diff and report max/mean error.
- Exercise alias views, sRGB conversions and texture mutation during in-flight frames.

## Performance tests

Track bytes uploaded per frame, number of uploads, staging allocation churn, deswizzle CPU/GPU time, texture cache hit rate and stalls. Avoid unnecessary CPU readback and queue-idle waits.

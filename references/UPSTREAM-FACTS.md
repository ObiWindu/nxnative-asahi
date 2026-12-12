# Upstream facts and source map

**Checked:** 2026-12-07. Recheck at the exact repository commit before implementation.

## NXNative graphics architecture

The upstream `dm/gfx/README.md` documents:

- NVN entry interception through `nvnBootstrapLoader`, a generated name/thunk/prototype surface and call counters.
- An interface/record layer and a Metal replay layer.
- NVN object layouts and command records held in guest-allocated memory.
- Memory-pool/resource ownership, aliases/views, pins, generation tracking and delayed resource retirement after GPU completion.
- Pipeline caches and warmup manifests.
- Tegra block-linear texture deswizzling.
- An offline shader chain: Switch/Maxwell shader → `dmsh_xlate` with Ryujinx translation library → SPIR-V → SPIRV-Cross → MSL → `xcrun metal`/metallib.
- Shader keys, reflection JSON, shader facts/pair tables, translation-chain lock and per-game output namespaces.
- A separate `vk/hle_vk.m` path described as Vulkan-on-Metal for games that use Vulkan. This is not a native Linux Vulkan backend and must be inspected before any reuse.

Sources:
- https://github.com/seedds/nxnative/blob/main/dm/gfx/README.md
- https://github.com/seedds/nxnative/blob/main/dm/gfx/tools/dmsh_build.py
- https://nx-native.com/docs/development

## BOTW profile facts

The public NXNative BOTW game page currently documents:

- Title ID `01007EF00011E000`, tested build 1.9.0, SDK 20.5.22, Nintendo EPD engine and NVN API.
- A 60 FPS host frame-step configuration on supported Apple targets, not a test of Asahi Linux.
- Game-specific frame-step, VFR and render-scale handling; GPU timestamps used by the dynamic-resolution / timing path.
- Shader facts for AGL BC4 block-encoder compute shaders and integer outputs.
- Gamepad layout, memory-layout and other profile configuration details.
- The page reports 60 FPS on iPhone and an M4 Pro Mac test from title into a save scene. This is not evidence that an M2 AGX Vulkan port will reach 40 FPS.

Source: https://nx-native.com/games/the-legend-of-zelda-breath-of-the-wild

Do not blindly copy binary offsets or settings from a web page. Verify exact local executable hashes and current profile source.

## Asahi / Fedora platform facts

- Asahi's M2 support page lists GPU support as available in its Linux-Asahi stack for M2 and M2 Pro/Max families; that does not prove each Vulkan optional feature used by this renderer.
- The support page distinguishes base M2 and M2 Pro/Max device groups and documents model-specific support differences.
- Fedora Asahi Remix 45 was announced on 2026-11-02 and supports M1/M2 devices. The actual host may still be on an earlier release.
- Mesa Asahi documentation is a driver/hardware reference; runtime Vulkan capabilities must be queried from the installed driver, not inferred from documentation alone.

Sources:
- https://asahilinux.org/docs/platform/feature-support/m2/
- https://asahilinux.org/fedora/
- https://fedoramagazine.org/fedora-asahi-remix-45-is-now-available/
- https://docs.mesa3d.org/drivers/asahi.html

## Critical unknowns to resolve locally

1. Actual chip (base M2 vs M2 Pro/Max), model, GPU cores and RAM.
2. Fedora release, kernel and Mesa/AGX driver version.
3. Vulkan device/extensions/features/limits/formats/present modes.
4. BOTW's actual shader feature usage versus AGX capabilities.
5. Whether shader SPIR-V generated for the Metal path can be used directly or after controlled Vulkan legalization.
6. Whether all BOTW NVN mesh/geometry/compute paths have a correct fallback if optional hardware features are absent.
7. Whether the 1080p >40 FPS goal is attainable within the actual power/thermal envelope.

---
name: maxwell-spv-to-vulkan
description: Adapt NXNative's offline Tegra Maxwell shader pipeline to emit and validate Vulkan-consumable SPIR-V on Fedora Asahi without replacing its shader translator unnecessarily.
---

# Maxwell → SPIR-V → Vulkan shader pipeline

## Core strategy

NXNative documents an offline chain from Switch/Tegra Maxwell shader packages through `dmsh_xlate` (Ryujinx-derived translator) to SPIR-V, then SPIRV-Cross to MSL and Apple's Metal compiler. On Linux, first test whether the same translator output can be used as Vulkan SPIR-V directly. Keep the source translation semantics and per-game facts unchanged unless a concrete incompatibility is demonstrated.

Do **not** make MSL, `xcrun`, `metallib` or Apple SDKs build prerequisites for the Linux target.

## Inspect and preserve

- Maxwell shader extraction and package parsing.
- Shader key derivation and control/code segment inputs.
- `shader_map.tsv`, `shader_facts.tsv`, shader pair tables and geometry pairs.
- Reflection metadata and its ABI contract with the runtime.
- Binding layout for uniform/storage buffers, textures, samplers and images.
- Translator revision, SPIRV-Cross revision, flags, compiler identity and chain lock.
- Shader cache keys, per-game output isolation and invalidation logic.
- BOTW-specific facts, notably typed storage/image outputs and BC4 encoder compute shaders.

## Port stages

1. Add a source-only or SPIR-V-only build mode around the existing translator. Confirm exact artifact and deterministic hashes.
2. Validate every generated module with a pinned `spirv-val` target environment matching the Vulkan path selected after device discovery.
3. Create a minimal Vulkan shader module from representative vertex, fragment and compute outputs. Build tiny pipelines and dispatches on the actual AGX device.
4. Inspect capabilities/extensions used by each shader: storage image formats, subgroup ops, float16/int16, atomics, descriptor indexing, buffer device address, workgroup memory and built-ins.
5. If unsupported features appear, prefer a targeted translator option or SPIR-V legalization pass. Keep each transformation versioned and regression tested.
6. Generate/retain reflection consumed by the Vulkan backend. Keep the shader ABI in one source of truth and test agreement between translator, build scripts and runtime.
7. Add shader-level reference tests and a regression diff for previously successful shaders.

## Do not do these things

- Do not translate the same shader twice through an unnecessary GLSL/MSL detour.
- Do not assume SPIR-V produced for the Metal converter is valid for every Vulkan target; prove it with validation and driver pipeline creation.
- Do not hand-edit compiled shader binaries.
- Do not silently substitute precision, resource layouts, image formats or subgroup behavior.
- Do not mix shader cache entries between games, profile versions or toolchain fingerprints.
- Do not change cache keys without invalidating old compiled outputs.

## Cache and warmup

Preserve NXNative's content-addressed shader identity and pipeline warmup concept. Build a platform-specific cache namespace keyed by game profile digest, translator sources, SPIR-V legalization pass, tool versions, Vulkan target environment and device/driver pipeline cache UUID. Keep portable SPIR-V separate from vendor/driver-specific `VkPipelineCache` blobs. Treat driver cache blobs as disposable and invalid across incompatible driver changes.

Warm shaders and pipelines before gameplay where possible. Record all required pipelines by manifest, deduplicate concurrent requests by key, and cache permanent compile failures with enough metadata to diagnose them.

## Deliverables and tests

- Shader chain architecture and locked tool versions.
- Vulkan shader ABI document.
- Shader feature/capability inventory.
- SPIR-V corpus validator and regression report.
- Deterministic cache invalidation test.
- Representative pipeline-creation test on AGX.
- BOTW shader cold/warm compile-time and hitch measurements.

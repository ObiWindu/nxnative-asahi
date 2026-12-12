---
name: nxnative-regression-qa
description: Design automated and manual regression tests for the NXNative Linux Vulkan port, covering command replay, shaders, textures, rendering, BOTW gameplay and performance.
---

# NXNative Asahi regression and quality assurance

## Test pyramid

### Unit tests
- NVN prototypes/thunks and ABI probes.
- Object layouts and command record serialization.
- Shader keys, facts, reflection and chain digests.
- Maxwell texture layout and mip offsets.
- Resource owner, alias/view tables and generation invariants.
- Frame pacer math and clock synchronization.

### Vulkan component tests
- Device/queue/swapchain creation.
- Buffer/image allocation and mapping.
- Image layout transitions and queue ownership.
- Descriptor lifetime and update safety.
- Fence/timeline retirement.
- Shader module validation and pipeline creation.
- Draw, compute, depth, blending, BC formats and readback comparisons.

### Game integration tests
Use the user's local BOTW data. Exercise boot, menu, loading, gameplay route, camera, particles/effects, combat, map, cutscene/movie, audio, pause/resume and shutdown. Record unimplemented NVN calls and compare with known coverage.

### Performance/regression tests
Run the fixed 1080p route using `fps1080p-performance`. Compare per-stage CPU/GPU times and frame-time distributions. Treat a faster run with rendering errors, skipped work or clock drift as a failure.

## Image correctness

Capture representative render targets locally. Compare reference and candidate using exact format-aware conversion. Report maximum error, mean absolute error, changed pixel ratio and a diff image saved locally. Allow tolerances only when format precision or nondeterminism is understood and documented.

## Validation discipline

- Keep a known-good baseline and one-change-at-a-time experiments.
- Run Vulkan validation and synchronization validation during correctness testing.
- Use ASan/UBSan and TSAN where compatible; isolate driver-specific sanitizer failures.
- Record test environment, commit, shader-chain id and device/driver.
- Fail CI/tests if the shader chain lock/header is stale or generated ABI metadata disagrees.
- Keep private user game data out of CI; run game integration and performance tests locally.

## Bug report template

Every defect must include minimal steps, exact build/profile hashes, device/driver, expected/actual result, relevant log excerpt, whether it reproduces in the Metal backend, and a reduced non-game test if possible.

## Release gate

No release candidate until: all existing upstream tests pass or deviations are explained; Vulkan validation findings are resolved or narrowly waived; BOTW core route is stable; no known data races/use-after-free; and performance claims are backed by the complete 1080p acceptance report.

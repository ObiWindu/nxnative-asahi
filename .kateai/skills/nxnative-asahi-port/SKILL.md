---
name: nxnative-asahi-port
description: Coordinate a native AArch64 Linux port of NXNative to Fedora Asahi Remix on Apple M2, replacing Metal with Vulkan/AGX and validating Zelda BOTW at 1080p with a sustained >40 FPS target.
---

# NXNative → Asahi Linux: Lead porting skill

## Mission

Port NXNative's NVN/NVN2 compatibility runtime to a **native AArch64 Linux ELF** on Fedora Asahi Remix. Replace the Apple Metal replay backend with a native Vulkan backend targeting Mesa's Asahi/AGX driver. Preserve NXNative's proven offline shader translation, profile facts, command recording/replay, resource ownership, texture handling and frame pacing where those concepts transfer.

The named performance objective is **more than 40 unique frames per second at 1920×1080** in a reproducible Zelda: Breath of the Wild (BOTW) gameplay workload. This is a target, not a guarantee. Never report it as achieved until the acceptance protocol in `fps1080p-performance` has passed on the actual device.

## Non-negotiable constraints

1. Native execution means AArch64 Linux process, native Linux libraries, native Vulkan on AGX. No x86-64 emulation, Rosetta, macOS, Metal, MoltenVK-as-a-Metal-bridge, remote rendering or cloud GPU.
2. Do not equate Vulkan API version with extension/feature support. Query the actual physical device, extensions, feature structs, limits, formats, memory heaps and queue families.
3. Do not assume the user's “M2 MacBook Pro” is a base M2. Distinguish 13-inch base M2 from 14/16-inch M2 Pro/Max and record GPU core count and unified memory from the machine.
4. Do not weaken visual correctness, game timing, synchronization or resolution to make an FPS number. Record every quality-affecting option.
5. Keep game dumps, keys, extracted assets, lifted/translated game code, shader caches containing game-derived data, saves, captures and build artifacts local to the user's machine. Never upload them to hosted agents, CI, issues, pull requests, chat, logs or shared artifacts.
6. Use only game data the user is legally entitled to use. Do not source or distribute game files, keys or copyrighted game assets. Respect NXNative's license and each dependency's license.
7. Read the checked-out repository's `AGENTS.md`, contribution rules, workflow and build documentation before edits. Treat the current source checkout as authoritative over this skill pack.
8. Audit first. No production code edits before the read-only architecture audit, baseline test run and written implementation plan.

## Architecture model

NXNative's documented NVN path has two broad parts:

- **Host interface / record layer**: intercepts the game's NVN bootstrap loader, resolves named functions, implements NVN semantics, stores host-side object state and records a compact command stream.
- **Replay backend**: currently replays the stream through Metal. The portable target must replay the same semantic commands through Vulkan.

The documented shader chain is:

`Tegra Maxwell shader package → dmsh_xlate (Ryujinx-derived translator) → SPIR-V → SPIRV-Cross → MSL → Metal library`.

The first Linux experiment should preserve the translator and SPIR-V intermediate, then validate whether the generated SPIR-V can be consumed directly by Vulkan. Do not add a new guest shader translator unless a minimized failing shader proves it necessary. The current `vk/hle_vk.m` is documented as Vulkan-on-Metal for games whose guest API is Vulkan; it is not automatically a reusable native Linux NVN backend.

## Required skill loading

Before each phase, load the relevant specialist skill(s):

- repository reconnaissance: `nxnative-repo-audit`
- NVN surface/ABI: `nvn2-api-compatibility`
- shader toolchain: `maxwell-spv-to-vulkan`
- renderer implementation: `vulkan-agx-backend`
- resource correctness: `gpu-resource-lifetime-sync`
- Tegra texture formats: `tegra-texture-layout`
- BOTW profile/timing: `botw-profile-fidelity`
- build and platform: `fedora-asahi-arm64`
- measurement: `fps1080p-performance`
- integration and regression: `nxnative-regression-qa`

## Phased plan and gates

### Phase 0 — Read-only audit

- Record exact NXNative commit, dirty state, submodules, build instructions and all agent/project instructions.
- Run existing tests and document failures before changes.
- Inventory macOS/iOS-only files, Objective-C/Metal types, system APIs, build scripts and generated files.
- Map all NVN calls required by BOTW and trace current record → Metal replay paths.
- Create `NXNATIVE_ASAHI_AUDIT.md` and source-to-target mapping tables.

**Gate 0:** no unexplained baseline test failures; repository map and build reproduction documented.

### Phase 1 — Device and Vulkan capability proof

Run `scripts/asahi-preflight.sh`. Capture device tree model, SoC, CPU topology, GPU name, memory, kernel, Mesa versions, Vulkan loader/ICD, queue families, extensions, features, limits, formats and present modes. Preserve raw local `vulkaninfo` output.

Create a per-feature matrix for every Vulkan feature required by BOTW's renderer. Test shader-module creation and minimal pipelines for features actually used. Do not infer mesh shader, buffer device address, descriptor indexing, timeline semaphore, subgroup, storage image or format support from Vulkan 1.3.

**Gate 1:** native Vulkan device, queue and swapchain path are demonstrated. All required features are either supported or have a tested fallback. Otherwise stop and write a blocker report.

### Phase 2 — Build a native AArch64 host shell

- Remove macOS frameworks and Metal linkage from the Linux target.
- Keep shared NVN interface and portable logic isolated from backend-specific code.
- Produce an AArch64 ELF; verify `file`, `readelf -h`, `ldd` and runtime architecture.
- Build with Fedora's supported toolchain and Mesa stack; do not replace platform packages casually.

**Gate 2:** native host starts, discovers local game/profile inputs, initializes Vulkan, creates/presents a clear-only frame and exits cleanly.

### Phase 3 — NVN API and command replay

Port incrementally, using call counters and explicit BOTW-required coverage. Keep the existing command record format initially where practical. Implement missing NVN functions only as real semantics or justified game-specific no-ops; never silently no-op stateful functions. Add compile-time signature checks and ABI probes.

**Gate 3:** NVN interface tests and command-stream replay tests pass without the game; then BOTW reaches deterministic menus/scenes with a documented missing-call log.

### Phase 4 — Shader pipeline and graphics correctness

- Validate current `dmsh_xlate` SPIR-V output independent of Metal.
- Generate Vulkan-targeted SPIR-V or transform SPIR-V with pinned SPIRV-Tools only when required.
- Preserve shader keys, reflection, facts, pair tables, ABI definitions and chain/tool fingerprints.
- Implement the Vulkan shader/pipeline and descriptor mapping.
- Build per-shader and per-pipeline regression fixtures.

**Gate 4:** representative BOTW shader corpus passes validation and Vulkan compilation; image comparisons and render-pass correctness are acceptable.

### Phase 5 — Resources, textures and synchronization

Implement pools/heaps, buffer and image allocations, Tegra block-linear deswizzling, image views, format conversions, descriptor lifetimes, memory visibility and deferred retirement. Use Vulkan fences/timeline semaphores and barriers according to actual producer/consumer hazards. Never assume CPU pointer equals GPU virtual address.

**Gate 5:** validation-layer runs are clean for exercised paths; no use-after-free, stale descriptor, race, undefined-layout or corruption in soak tests.

### Phase 6 — BOTW profile and frame pacing

Use the supported BOTW profile as a starting reference, but fingerprint game version, update and profile inputs. Validate every binary patch against the exact local build; never reuse an offset based only on title ID. Separate simulation time, game frame-step and presentation cadence. Do not change game speed to inflate FPS.

**Gate 6:** reproducible gameplay route, correct physics/audio/movie behavior, 1920×1080 render target and frame-pacing report.

### Phase 7 — Performance campaign

Follow `fps1080p-performance`. Start with correctness and frame-time instrumentation, then optimize one bottleneck at a time: shader warmup/cache, CPU command overhead, descriptor/pipeline churn, render-pass load/store traffic, texture upload, GPU occupancy, sync stalls and presentation. Use PGO/LTO only after a stable representative profile exists.

**Final acceptance:** >40 average FPS in three repeated 15-minute warmed gameplay runs at native 1920×1080 render resolution, with p95 frame time ≤25 ms, 1% low reported, no timing/physics corruption, and a separate cold-cache result. Record device variant, power state, temperature/clock telemetry where available, exact build and settings. If any criterion fails, report it honestly and identify the limiting stage.

## Integration policy

- Keep the Metal backend compiling while the Vulkan backend is developed, unless the user explicitly authorizes dropping it.
- Prefer a backend interface with explicit capabilities over broad `#ifdef` scattering.
- Use small vertical slices: clear-only → triangle → shader reflection → buffer upload → texture sample → depth/stencil → compute → full draw → BOTW scene.
- Each change must include tests, logs and a rollback path.
- No agent may edit files owned by another subagent without coordinating through the lead.
- Do not merge a performance optimization without before/after correctness and frame-time evidence.

## Required deliverables

1. `NXNATIVE_ASAHI_AUDIT.md`
2. `ASAHI_VULKAN_CAPABILITY_MATRIX.md`
3. `NVN_TO_VULKAN_MAPPING.md`
4. `SHADER_PIPELINE_PORT.md`
5. `BOTW_COMPATIBILITY_REPORT.md`
6. `BOTW_1080P_PERFORMANCE_REPORT.md`
7. Reproducible build/test/benchmark commands
8. Native AArch64 Linux build and packaging instructions

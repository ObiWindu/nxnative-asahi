---
name: nxnative-repo-audit
description: Perform a read-only architecture and dependency audit of the NXNative repository before porting it from Apple Metal to native Linux Vulkan.
---

# NXNative repository audit

## Objective
Create an accurate source map of NXNative at the checked-out commit. Do not rely on stale notes or memory. Do not edit production files during this skill.

## Required reconnaissance

1. `git status --short --branch`, `git rev-parse HEAD`, `git submodule status`, tags and remotes.
2. Read `AGENTS.md`, README, license, contribution guide, development/build docs and test docs.
3. Identify language/build graph: Objective-C/Objective-C++, C/C++, Swift/SwiftUI, Python, C#, assembler, generated files, Xcode projects, Makefiles and scripts.
4. Search Metal dependencies: `Metal`, `MTL`, `CAMetalLayer`, `MTL4`, `xcrun`, `metallib`, Objective-C runtime and Apple-only frameworks.
5. Map NVN interface interception, symbol list, thunks, signatures, object layout, command serialization, submit/replay, synchronization, memory pools, textures, shader/pipeline cache and present path.
6. Map existing Vulkan path (`dm/gfx/vk` / `hle_vk.m`) and OpenGL path. Determine exactly which layer is API translation and which is the platform backend. Do not assume Vulkan-on-Metal is native Vulkan.
7. Map shader tooling and generated outputs. Identify translator source, pinned revisions, SPIR-V generation, SPIRV-Cross flags, reflection format, shader facts, pair tables, chain lock and cache key.
8. Identify BOTW profile files, update/version fingerprints, patch tables, shader map/facts/pairs, pipeline warmup seed and runtime config.
9. Run baseline tests according to upstream docs. Save concise logs locally. Do not upload game-derived data.

## Required artifacts

- Dependency table: component, language, host APIs, portability, replacement strategy, tests.
- File ownership map: interface, backend, shader tools, game profile, build, tests.
- NVN call coverage map for the BOTW profile.
- Build graph and required toolchain matrix.
- Baseline test report, including unmodified failures.
- Ordered risk register with evidence and unknowns.

## Rules

- Use `rg`/`git grep` and build-file inspection before speculative edits.
- Distinguish compile-time dependency from runtime requirement.
- Distinguish a no-op that is proven safe for BOTW from an unimplemented path.
- Preserve licenses and notices when moving code or dependencies.
- Never copy game data or keys into reports; hash and describe local files only.
- Report exact file paths and symbols, not broad guesses.

## Exit criteria

The lead agent can explain, with source references, where NVN calls enter, how commands are recorded, how Metal objects are created/released, how shaders move from Maxwell to MSL, and which modules must change for native Linux Vulkan.

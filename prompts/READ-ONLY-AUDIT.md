# Initial read-only task for the NXNative porting agent

Load `nxnative-asahi-port`, `nxnative-repo-audit`, `nvn2-api-compatibility`, `maxwell-spv-to-vulkan`, `vulkan-agx-backend`, `gpu-resource-lifetime-sync`, `tegra-texture-layout`, `botw-profile-fidelity` and `fedora-asahi-arm64`.

Do a complete read-only audit of the current NXNative checkout for a native Fedora Asahi Linux port on an M2 MacBook Pro. Do not modify production code, game data, system packages or boot settings.

Answer with source file paths and symbols:
1. How NVN bootstrap interception, thunks, command recording and Metal replay work.
2. Which code is portable and which depends on Apple APIs/Objective-C/Metal.
3. How the Maxwell → SPIR-V → MSL shader chain works, including facts, reflection, cache identity and tool pins.
4. Whether `vk/hle_vk.m` is reusable or only Vulkan-on-Metal glue.
5. The resource-owner invariants, delayed GPU destruction and texture alias rules.
6. BOTW 1.9.0 profile requirements and all game-specific patches/facts that must be revalidated against local hashes.
7. Exact host build/test baseline and dependencies.

Produce `NXNATIVE_ASAHI_AUDIT.md`, `NVN_TO_VULKAN_MAPPING.md` and a risk register. List unresolved questions. Do not claim >40 FPS. Do not include game files, keys, extracted assets or shader contents in the report.

# Implementation plan task

Using the approved read-only audit and capability matrix, design the smallest vertical-slice plan to port NXNative to native AArch64 Linux + Vulkan/AGX.

Prioritize:
1. Linux AArch64 ELF host and clear-only swapchain.
2. Portable NVN interface and command recording.
3. direct Vulkan use of existing translated SPIR-V (validate before adding legalization).
4. one triangle, one buffer, one sampled texture, depth/stencil and a compute dispatch.
5. resource ownership and GPU deferred retirement.
6. full BOTW profile/gameplay smoke route.
7. frame pacing correctness and measured 1080p target.

For every milestone, specify files, owner, tests, acceptance gate, rollback and known risks. Keep the existing Metal backend as reference during bring-up. No changes to the user's OS graphics stack without explicit approval.

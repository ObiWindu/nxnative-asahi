---
name: gpu-resource-lifetime-sync
description: Port NXNative's resource owner, aliasing, residency, deferred release and GPU synchronization to Vulkan without use-after-free or visibility hazards.
---

# GPU resource ownership and synchronization

## Why this skill matters

NXNative documents a non-trivial resource owner: live and ghost serials, texture views, parent-held counts, alias/sharing tables, pins, generations and delayed retirement. The Metal replay layer delays destruction until the in-flight command buffer completes. This is a correctness contract, not an implementation detail.

## Preserve ownership invariants

For each resource type (pool, buffer, texture, view, sampler, program/shader, pipeline, descriptor, packaged texture): document:

- creation identity and serial;
- aliases and shared views;
- owner references and pins;
- command-buffer references;
- last GPU use and completion token;
- retirement eligibility;
- final Vulkan destroy/free operation.

Keep two independent conditions:

1. **Eligibility:** no NVN owner entry, view, pin, alias or pending reference requires the resource.
2. **Completion:** every Vulkan submission that can reference the resource has completed.

Only after both are true may the resource be removed from descriptor/residency bookkeeping and destroyed. A C++ reference count reaching zero does not prove the GPU is finished.

## Vulkan completion model

- Use fences or timeline semaphores to represent submission completion.
- Associate each deferred release with the last submission value/fence that may reference it.
- Recycle command buffers and transient allocations only after completion.
- Preserve queue ordering and use semaphores for cross-queue dependencies.
- Use pipeline barriers or event dependencies for memory visibility and layout transitions; fences alone do not make device writes visible to later GPU stages.
- If using synchronization2, check and enable the feature before calling its API.
- Track image layout per subresource, not merely per image, whenever subresources diverge.

## CPU synchronization

Document the lock hierarchy, ownership of shared maps, publication rules, atomic generation updates and callback context. Avoid locks in high-frequency draw paths when possible, but never trade correctness for speed. Use TSAN-compatible test harnesses where feasible.

A C++ `std::barrier` synchronizes participating CPU threads only. It is not a Vulkan pipeline barrier, memory barrier, semaphore or fence.

## Descriptor and resource lifetime

- Descriptor sets and referenced resources must remain valid while a submitted command buffer may access them.
- Do not update descriptors in-use unless the relevant Vulkan feature and update-after-bind rules are explicitly met.
- Use descriptor pools with clear per-frame/per-thread ownership and safe reset points.
- Handle aliased NVN textures as shared backing memory plus correctly keyed Vulkan views; do not duplicate physical content needlessly.
- Validate sRGB/linear view pairs, format compatibility and alias invalidation.

## Tests

- Property tests for owner maps, ghost entries, alias sharing, pins and generation changes.
- GPU delayed-completion test that retires a resource while commands are in flight.
- Cross-queue transfer and graphics/compute producer-consumer tests.
- Descriptor reuse and pool reset tests.
- Image layout transition tests including mip and array subresources.
- Stress tests with random create/finalize/alias/submit sequences and Vulkan validation enabled.

## Required output

`RESOURCE_LIFETIME_DESIGN.md` with invariants, lock order, completion-token model, data structures, tests and a list of the Metal-specific assumptions removed.

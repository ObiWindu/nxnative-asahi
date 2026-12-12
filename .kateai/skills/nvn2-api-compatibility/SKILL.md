---
name: nvn2-api-compatibility
description: Port NXNative's NVN/NVN2 loader interception, ABI surface, command recording and API semantics to a native AArch64 Linux host.
---

# NVN/NVN2 API compatibility and runtime

## Goal
Preserve guest-visible NVN semantics while replacing host-side Apple-specific implementation details. The NVN compatibility layer must not leak Metal objects or Objective-C types into portable code.

## Audit before implementation

- Trace `nvnBootstrapLoader` interception and every symbol resolved by the game's loader.
- Inventory the generated NVN name list, thunks, prototype header, call counters and unimplemented stubs.
- Determine which symbols BOTW actually calls across boot, menus, gameplay, cutscenes, suspend/resume and shutdown.
- Inspect command-buffer memory layout, object storage sizes, static assertions and serialization format.
- Identify host callback/thread assumptions, error reporting and timing semantics.

## AArch64 ABI rules

- Verify Linux AArch64 AAPCS64 at the call boundary; do not assume Apple arm64 and Linux AArch64 are interchangeable merely because both are AArch64.
- Confirm integer width, signedness, narrow scalar promotion, floating-point/vector argument registers, structure returns, stack alignment, variadic calls and callback signatures.
- Use explicit fixed-width types (`uint8_t`, `uint32_t`, `uint64_t`) where the NVN ABI requires them.
- For every imported/exported function, create a signature conformance test or assembly-level probe where ambiguity exists.
- Do not change guest-visible struct packing/alignment to match the host; model guest ABI explicitly and use static assertions.

## Implementation approach

1. Keep generated declarations and thunks generated from one source of truth.
2. Keep the loader and dispatch table independent of renderer backend.
3. Give each function one of: implemented semantics, documented BOTW-safe no-op, or loud unimplemented failure.
4. Make no-op decisions with call-site evidence and state analysis. A function that mutates state, changes ordering, synchronization, resource lifetime or query results cannot be stubbed just because one scene appears to work.
5. Keep command records deterministic, bounds-checked and versioned. Reject malformed or stale records.
6. Preserve host object-size assertions against the guest-reserved object area.
7. Keep API call counts and first-call traces; include function name, thread and phase without exposing game data.

## Required NVN-to-Vulkan mapping

For each implemented call record: NVN semantics, existing Metal operation, Vulkan operation, required Vulkan feature, state translation, error behavior, test, BOTW evidence, fallback. Cover device/queue, memory pools, buffers, textures, samplers, views, shaders, programs, pipeline state, command buffers, render passes, compute, events, counters, sync objects, window/swapchain and presentation.

## Threading and ordering

- Document which thread may record, submit and present.
- Preserve per-command-buffer order.
- Use atomics/mutexes/condition variables on CPU only for CPU-thread synchronization.
- Use Vulkan fences/semaphores/barriers for GPU execution and memory dependencies; a C++ `std::barrier` is not a GPU barrier.
- Never signal guest-visible GPU completion before the corresponding Vulkan work has completed.

## Tests

- Loader resolves known functions and detects unknown functions.
- Prototype checks catch signature drift.
- Command serialization/replay round-trip tests.
- Object-size and alignment assertions.
- Call-counter coverage tests for BOTW smoke route.
- Multi-threaded submission, callback and teardown tests under sanitizers.

## Completion standard

The interface layer has no Apple framework dependency, all BOTW-required NVN calls are accounted for, and guest-visible completion/state behavior is tested against Vulkan execution.

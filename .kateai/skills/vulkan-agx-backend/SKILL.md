---
name: vulkan-agx-backend
description: Replace NXNative's Metal replay layer with a native Vulkan backend for Mesa Asahi AGX on Fedora Linux, preserving NVN semantics and validating actual device support.
---

# Native Vulkan backend for Asahi AGX

## Purpose
Port the NVN command replay layer from Metal to Vulkan. Target Mesa's Asahi/AGX driver on Apple M2. No Metal, Objective-C Metal objects, MoltenVK bridge or macOS system APIs in the Linux executable.

## Capability discovery first

Run `scripts/asahi-preflight.sh` and retain the full local output. Enumerate:

- physical device identity, driver/Mesa version and Vulkan API version;
- queue families, graphics/compute/transfer capability and queue timestamps;
- extensions and feature structs, including mesh/task shaders, buffer device address, descriptor indexing, timeline semaphores, synchronization2, dynamic rendering, shader storage features and robustness where relevant;
- device limits, subgroup properties, push constants, descriptors, workgroup sizes and alignment limits;
- format features for all color/depth/stencil/compressed formats used by BOTW;
- memory heaps/types, host-visible/coherent/cached/device-local flags and budget where exposed;
- surface formats, present modes, transforms, image counts and refresh behavior.

Build a runtime feature gate. Vulkan API 1.3 does not imply every optional extension or feature bit is present. Every use of an optional feature must be guarded by both extension/feature enablement and a tested fallback or explicit blocker.

## Renderer architecture

Define a backend boundary around portable NVN semantics. Keep the Metal backend available during bring-up. The Vulkan backend should own:

- instance/device/queue and surface/swapchain;
- pools/heaps and buffer/image allocation;
- buffer/image views, samplers and descriptor management;
- shader modules and reflected binding layouts;
- graphics/compute pipelines and render state;
- command buffers, render passes or dynamic rendering path;
- fences/semaphores and synchronization;
- deferred resource retirement and optional pipeline cache;
- presentation and frame pacing.

Use a small vertical slice. Start with clear-only swapchain presentation, then triangle, shader, uniform/storage buffer, texture sampling, depth/stencil, compute and finally a BOTW scene.

## NVN semantic mapping

For each NVN call, map state and behavior—not merely function names. Record differences in coordinate conventions, clip/depth range, viewport/scissor, primitive restart, vertex formats, texture swizzles, sampler state, render-target load/store, multisampling, blend/depth/stencil, barriers, events and counters.

Preserve the guest command order. Explicitly translate implicit NVN hazards into Vulkan barriers/dependencies. Never issue a global barrier as a correctness shortcut without profiling and a dependency explanation.

## Memory model

Apple Silicon uses unified physical memory, but do not assume a host pointer is a Vulkan device address. Allocate according to `VkMemoryRequirements`, select a memory type, bind resources and map only host-visible allocations. Flush/invalidate non-coherent mapped ranges using required alignment. Use buffer-device-address only when the feature is present, allocation flags are valid and the address is obtained through Vulkan APIs.

Test zero-copy only through Vulkan's actual memory flags and mapping model. Do not reuse Metal's CPU-address-equals-GPU-address shortcut.

## Pipeline features

Start with a conservative pipeline path supported by the device. Query mesh shader availability separately; if unavailable, implement a compute/vertex path only where the guest draw semantics are representable. NXNative's existing fallback notes are not proof that all BOTW draws are covered. In particular, inventory buffer-driven mesh draw counts and any feature paths the fallback cannot express.

Use specialization constants and pipeline derivatives only where supported and measured. Pipeline warmup must not block first-frame rendering indefinitely; expose a preparing state and maintain a usable fallback only when it is semantically correct.

## Validation and diagnostics

- Enable `VK_LAYER_KHRONOS_validation` when installed and compatible.
- Run synchronization validation on correctness builds.
- Label objects and command regions when debug utils are available.
- Log device, pipeline key, shader key, NVN call, command-buffer id and frame id for failures.
- Use GPU timestamps only if the queue supports them; account for valid-bit width and timestamp period.
- Keep a reduced repro for every Vulkan validation or image-corruption failure.

## Completion standard

The backend can render BOTW scenes correctly on the detected AGX device, required features are explicitly proven, no silent fallback changes semantics, and the Metal-free AArch64 binary starts and presents natively.

---
name: fps1080p-performance
description: Measure and optimize NXNative BOTW on Fedora Asahi for native 1920x1080 rendering and a sustained >40 FPS target on M2 hardware without hiding frame-time or correctness problems.
---

# BOTW 1080p performance engineering

## Target definition

The requested target is **strictly greater than 40 unique presented frames per second at 1920×1080**. Treat it as an engineering objective, not a predicted outcome. No result is valid unless the report identifies exact hardware variant, memory, Fedora/Mesa/driver versions, NXNative commit, BOTW profile version, settings, route and capture method.

Use two separate resolution values:

- **Output resolution:** 1920×1080 swapchain/present surface.
- **Internal render resolution:** 1920×1080 at scale 1.0 for the primary acceptance run.

If internal scaling or upscaling is used, label it as a different quality tier and never call it native 1080p rendering.

## Acceptance protocol

1. Use one fixed, repeatable 15-minute gameplay route with gameplay rather than menus dominating the capture.
2. Warm shader and pipeline caches before the primary run. Report a separate cold-start/cold-cache run.
3. Run three repeated warm-cache tests under the same AC/battery mode, display refresh rate, desktop session and ambient conditions.
4. Measure actual present times or a trusted host frame-time source. Do not rely only on an overlay or game FPS counter.
5. Primary pass requires **average FPS >40**, **p95 frame time ≤25 ms**, and no game-time drift, visual corruption or persistent shader-compilation stutter. Report 1% low, p50/p90/p95/p99 frame times, maximum frame time, dropped/missed presents and GPU/CPU frame time.
6. Complete a separate 20-minute soak to detect thermal/performance decay. Report first 2 minutes and final 5 minutes separately.
7. Repeat after any shader-cache, synchronization, frame-pacer, or renderer change.

The p95 criterion is a stability requirement in addition to the >40 average. It should not be hidden if the average passes but p95 fails.

## Frame-pacing correctness

A frame rate is not the same as simulation rate. The game may run at a particular update interval while the host presents at another cadence. Maintain real-time game clock, input cadence, audio and movie timing. Implement a fractional/deadline-based pacer if required; do not force only integer multiples of display refresh if that caps the achievable rate. Measure on the actual display refresh (60 Hz vs ProMotion/120 Hz where available) and use timestamped present feedback when supported.

Do not use frame interpolation, repeated frames, frame skipping, speed hacks or dynamic resolution in the primary native-1080p acceptance run unless the report explicitly labels a secondary experiment. A frame repeated twice is not two unique frames.

## Optimization order

1. Instrument first: CPU per-frame phases, command recording, submit, GPU timestamps, present queue wait, shader/pipeline compile, upload bytes and synchronization waits.
2. Eliminate correctness/debug overhead only after validation runs pass; retain a validation build.
3. Precompile known shaders/pipelines and deduplicate concurrent warmup requests.
4. Reduce CPU command overhead, allocations, locks and redundant state transitions.
5. Reduce GPU bubbles: unnecessary queue-idle waits, global barriers, pipeline changes and resource hazards.
6. Profile render-pass load/store traffic, bandwidth, texture deswizzling/uploads, shader occupancy and overdraw.
7. Test descriptor/buffer strategies and memory pooling under correctness validation.
8. Build representative PGO data; compare LTO/PGO and compiler versions on repeatable routes.
9. Only then consider game-specific rendering changes, reduced settings or internal scale—and report each as a different quality tier.

## Required reports

Use `scripts/frame_time_analyzer.py` on a CSV containing `frame_time_ms` values. Include raw CSV kept locally, summary metrics and benchmark settings. Report CPU/GPU bound classification with evidence, not guesses. Record M2 vs M2 Pro/Max explicitly; do not combine results from different machines.

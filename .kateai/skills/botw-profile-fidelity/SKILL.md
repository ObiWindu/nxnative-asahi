---
name: botw-profile-fidelity
description: Validate NXNative's Breath of the Wild game profile, version-specific patches, runtime timing, shader facts, input and rendering behavior on the Linux Vulkan port.
---

# Zelda: Breath of the Wild profile fidelity

## Scope

Use NXNative's public BOTW profile as a reference for the user's own legally obtained game data. Public project notes describe BOTW 1.9.0, Nintendo SDK 20.5.22, NVN rendering, game-specific shader facts and a host frame-step path that can run at 60 FPS on supported Apple platforms. This is a reference baseline, not proof of Linux compatibility or M2 performance.

## Profile identity

Before any patch or build, fingerprint:

- title/profile identifier;
- base game and update version;
- executable/module hashes;
- SDK/profile metadata;
- shader package and shader table digests;
- game-specific patch set version and toolchain chain ID.

Never apply offsets or binary patches to a different executable solely because its title ID matches. Each patch must include expected original bytes or a stronger signature, a version/hash precondition, a reason, and a regression test. Fail closed on mismatch.

## Preserve required behavior

Audit and validate all BOTW-specific features that NXNative documents:

- host-controlled frame step and game's own VFR controller;
- dynamic render scale and GPU timestamp feedback;
- 3D controller layout/right-stick camera behavior;
- memory reservation/heap layout expected by the game;
- shader facts for BC4 encode/decode and integer outputs;
- movie playback cadence, audio synchronization and scene transitions;
- any SDK compatibility patches and memory pool sizing.

Check the current upstream profile before implementing; do not blindly copy literal offsets, memory sizes or patches from a web page.

## Timing correctness

Separate these clocks:

1. guest/game simulation time;
2. game update/frame-step interval;
3. host render submission interval;
4. display presentation cadence;
5. audio/movie clock.

The objective is >40 presented, unique frames per second without speeding up or slowing down game time. Do not simply increase a counter, skip simulation updates or falsify GPU timestamps. If the game uses a fixed/variable frame-step hook, document how it interacts with the new Vulkan presentation scheduler. Test 30/40/60 targets, pause/resume, menus, cutscenes, loading transitions and frame drops.

## 1080p test route

Define a repeatable local route and save state covering:

- title/menu to loaded save;
- a visually busy outdoor traversal;
- camera rotation and effects/particles;
- combat or another CPU/GPU-heavy sequence;
- indoor/transition scene;
- at least one cutscene/movie path.

Do not use menu FPS as gameplay evidence. Keep route, save, settings and duration identical between baseline and candidate builds. Do not upload game-derived screenshots, save files or data.

## Acceptance checks

- exact profile hash/version reported;
- no patch precondition mismatch;
- no game-speed drift over a 15-minute run;
- no audio/movie desynchronization;
- physics/input behavior acceptable at tested frame rates;
- output and internal render resolution both recorded;
- frame pacing and 40+ FPS verified by presentation timestamps, not only an on-screen counter.

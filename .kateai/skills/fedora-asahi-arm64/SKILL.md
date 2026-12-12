---
name: fedora-asahi-arm64
description: Build, package and diagnose NXNative as a native AArch64 Linux application on Fedora Asahi Remix for Apple M2 MacBook Pro hardware.
---

# Fedora Asahi native build and platform

## Identify exact hardware first

“M2 MacBook Pro” may mean a 13-inch base M2 model or a 14/16-inch M2 Pro/Max model. Read device-tree model, CPU topology, GPU name, core counts where exposed and installed unified memory. Never infer the SKU from marketing name alone.

Record Fedora release, kernel, Mesa RPM versions, firmware, Vulkan loader and ICD, compiler/linker and desktop session. Fedora Asahi Remix 45 was announced for M1/M2 devices in November 2026; the user's installed system may be an earlier supported release. Detect rather than upgrade automatically.

## Native build policy

- Build AArch64 Linux binaries natively on the Mac whenever practical.
- Verify ELF machine is AArch64 (`readelf -h`), runtime linker is Linux AArch64 and all dynamic dependencies resolve.
- Separate Linux source lists from Apple Objective-C/Metal targets in build files.
- Do not use `xcrun`, Xcode, Apple SDKs, Metal frameworks or `metallib` for the native target.
- Keep the current Asahi kernel/Mesa packages unless a tested, reversible development branch is required. Do not replace the system graphics stack to chase a feature without a rollback plan.
- Build debug and release profiles separately. Use symbols and assertions for correctness; strip only release artifacts.
- Pin tool versions and produce a local build manifest.

## Likely toolchain components

Discover package names available in the user's release before installing anything. Potential components include GCC or Clang/LLVM, CMake/Ninja or Make (based on upstream), C#/.NET SDK for `dmsh_xlate`, Python, SPIRV-Tools, SPIRV-Cross, Vulkan headers/loader, Vulkan tools, Mesa Vulkan driver, validation layers and SDL/Wayland/X11 libraries as required by the actual source.

Do not blindly install all candidates or convert build systems before reproducing upstream's supported workflow.

## Portability checks

Search for Apple-only frameworks, Objective-C runtime assumptions, Mach APIs, Grand Central Dispatch, `os_unfair_lock`, Apple VM calls, `CAMetalLayer`, Metal shared events and platform-specific file APIs. Replace each behind a small portability interface. Do not mechanically replace APIs with similarly named Linux functions if semantics differ.

Use POSIX/Linux APIs only where appropriate. Audit `mmap`, `mprotect`, large reservations, `memfd`, eventfd, futex assumptions, thread priorities, affinity and file descriptor lifetime.

## Safe system operations

The preflight script is read-only. Package installation, kernel/mesa changes, GPU overclocking, firmware changes, boot config changes and system service modifications require explicit user approval and rollback steps. Do not change CPU governor or power policy silently.

## Deliverables

- host/environment report;
- supported package/install commands for the detected release;
- reproducible build instructions;
- dependency and ABI manifest;
- ELF/dependency verification output;
- clean uninstall/rollback instructions.

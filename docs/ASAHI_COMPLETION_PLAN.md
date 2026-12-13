# Asahi completion plan

This audit records the checked-in implementation on `main` and the baseline
run in the current workspace. The repository's Linux status and compatibility
documents are the source for prior claims; this audit marks a capability
verified only when the checked-in test or a current local run exercises it.

## Baseline

- Branch: `main`. The worktree was already dirty at first inspection. Existing
  tracked edits included `docs/ASAHI_STATUS.md`, `docs/BUILDING.md`,
  `docs/COMPATIBILITY.md`, `scripts/build_asahi_from_nsp.py`,
  `src/graphics/nvn/nvn_vk_draw.inc` and `tests/t_shader_cache.c`; untracked
  files included `dm/tools/tests/test_asahi_import.py`. These were preserved.
- Host: AArch64 Fedora Asahi, Linux 7.2.12, 16 KiB pages; Apple M2 Pro
  (G14S B1), Honeykrisp Mesa 26.2.6, Vulkan 1.4.354. `vk-info` reports one
  queue and a 7.6 GiB device-local/host-visible heap. The desktop session is
  not available to this process.
- `GAME=010015100B514000 scripts/build_asahi.sh` could not reuse the existing
  ignored `build-asahi` directory because its CMake cache points to a different
  checkout. Reconfiguring and building in `/tmp/nxasahi-audit-build` avoided
  touching that cache; the build succeeded and all 38 CTest tests passed. The
  fixed descriptor-array draw was added afterward and its `nvn_texture` test
  also passed on the local Vulkan device.
- `python3 -m pytest dm/tools/tests -q`: 1,412 passed, 57 skipped, 1,232
  subtests passed. Seven upstream/deprecation warnings were reported.
- Follow-up: runtime Vulkan capture now records descriptor layout bindings,
  layout flags, immutable-sampler presence, push-constant ranges and a stable
  pipeline-layout reference per stage. `vkapi_smoke` passed with Khronos
  validation enabled; offline validation/package of the emitted capture passed.
  Full current run: CTest 38/38; Python tools 1,416 passed, 57 skipped, 1,232
  subtests; docs 6/6; `git diff --check` clean.
- Follow-up: NVN direct texture/sampler arrays now use reflected-size descriptor
  scratch buffers and per-binding Vulkan descriptor-limit checks. The
  `nvn_texture` Honeykrisp test dynamically samples element 16 of a 17-element
  array; all 38 CTests passed with Khronos validation enabled, and the full
  Python/docs suites passed again.
- Follow-up: indirect compute dispatch now reads the guest's three group counts
  at replay time and uses them for `vkCmdDispatch`, after prior synchronous work
  completes. `nvn_compute` verifies one GPU dispatch writes the argument record
  consumed by the next dispatch; full validation-enabled CTest and Python/docs
  runs passed.
- Follow-up: direct fixed storage-image arrays now resolve every NVN image slot
  and track GPU ownership through compute and graphics submissions. Image layout
  transitions now cover every mip and array layer, matching the texture-wide
  layout tracker. The compute test writes a dynamically indexed pair of
  mipmapped 2D array images at layer 1, reads those writes in a second compute
  dispatch and verifies SSBO results; the draw test also writes and reads a
  fragment-stage storage image. Validation passes; graphics storage-image
  arrays, compute-to-graphics visibility and real-game coverage remain.
- Follow-up: replay no longer drops `OP_BARRIER`. All defined NVN primitive,
  fragment, tiled-fragment, indirect-data and invalidate bits produce a
  conservative Vulkan all-commands memory dependency; unknown bits are reported
  and still receive the conservative dependency. The compute-image test places
  all defined bits between its storage-image write and read dispatches and
  verifies both output visibility and one recorded barrier. Full validation
  suite passed on M2 Pro Honeykrisp.
- Follow-up: graphics storage-image descriptor arrays now have a fragment
  shader readback regression that binds two independent NVN image slots and
  verifies both writes after submission. A compute R32UI `imageAtomicAdd`
  regression verifies four invocations atomically accumulate into one texel;
  both pass Vulkan validation on M2 Pro Honeykrisp. Follow-up tests also verify
  signed R32I `imageAtomicAdd`/`imageAtomicOr` results and compute-to-graphics
  visibility: a later fragment-stage `imageLoad` observes the preceding
  compute-stage image store in command-stream order, with Vulkan validation.
- Follow-up: buffer↔texture copies now honor selected view mip/layer ranges,
  3D z offsets/depth, and recorded row/image strides; partial buffer uploads
  first preserve untouched texels. Exact same-format texture↔texture copy and
  resolve paths use the selected source/destination subresources and preserve
  untouched destination data. Vulkan blits now handle scaled regions and
  X/Y/3D-Z mirroring when the format advertises the required blit features;
  array-layer Z mirroring is rejected. `nvn_copy` verifies padded two-layer
  copies, mip-1/layer-1 views, a 3D slice range, nearest 2× scaling and X
  mirroring on M2 Pro Honeykrisp. Compatible packed-float color conversion is
  implemented through Vulkan blit and verified from R11G11B10F to RGBA16F.
  Block-compressed formats now copy as whole blocks (buffer↔texture,
  texture↔texture and CPU readback) and a copy onto itself snapshots the
  source, each with a regression. Depth/stencil copies, linear-filter and Y/Z
  mirror coverage, format-twin copy views and real-game copy traces remain
  open.
- Follow-up: `nvnTextureReadTexels` returns 2D, array and 3D levels at the
  guest's image stride, block-compressed blocks unchanged, and a resolved
  multisampled colour target. Texture views replay their channel swizzle (view
  or builder) through the sampled view's component mapping, and every image is
  created mutable so a view may reinterpret its format (an sRGB twin). Each has
  a regression: `nvn_readback`, `nvn_view_swizzle`, `nvn_msaa` and
  `nvn_copy`'s in-place copy. Format mapping also gained the ASTC sRGB
  variants, RGB9E5F, the RGBX formats as their RGBA equivalents (alpha reads
  1), BGR565, A1BGR5 and BGRX8. Images now take only the uses their format
  reports, and a format the device cannot sample or attach is refused with a
  red line, so a driver-dependent packed format fails visibly instead of
  sampling undefined memory.
- Follow-up: Vulkan replay evaluates `SetRenderEnable` and fixed-address
  conditional predicates in queue order. Timestamp and timestamp-top reports
  write `{counter=0, timestamp=guest-clock ticks}`; known-false conditions skip
  attachment clears, direct draws and multi-draws. Results of unsupported
  queries stay unknown and take the conservative draw path. The indexed test
  verifies both condition modes, timestamp report contents and suppression of
  clears/draws on M2 Pro Honeykrisp with validation.
- Follow-up: the first real game is brought up to a rendered frame. Picross S
  GENESIS & Master System edition (`010089701567A000`, v1.0.0, Unity) is
  prepared locally and runs natively headless: modules load and relocate, the
  SDK, RomFS, HID and audio initialize, the main loop holds 60 fps for more
  than 14,000 frames, and `NX_VK_PRESENT_DUMP` readback shows the rendered
  title screen with its animated background; scripted input then reaches the
  Main Menu, the puzzle list, the confirmation dialog and the puzzle scene
  itself, all rendering correctly. Frame time is p50 16.7 ms there and about
  30-42 ms in the menus and the puzzle with one synchronous submission per
  replay operation; batching a whole NVN submission into one command buffer,
  with one render pass across consecutive draws and hash tables for the
  texture, view and registered-id lookups, brought the encode down to 0.3 ms
  and keeps the puzzle at 60 fps (below). Four root causes were
  fixed on the way, each with a regression or a documented check: `BindProgram`'s per-stage
  stage bits (the replay kept one program and dropped every program without a
  vertex stage; `t_nvn_stage_bind`), the reflection's `reg` being the NVN
  uniform slot (a second -3 read every real shader's cbufs as zero;
  `t_nvn_texture` now uses slot 1), route-B reflection paired by shader
  variable name with the translator's `support_buffer` bound (the JSON's MSL
  `arg_id` shifts when the support buffer is not a member), and D24/D24S8
  substituted with D32 on Apple GPUs, which expose no 24-bit depth format. The
  replay's persistent state also keeps its own copies of render-target and
  program objects, because queue snapshots are freed when their submission
  completes.
- Follow-up: Super Mario Odyssey 1.0.0 is prepared and brought up on the same
  host. Batching, persistent render passes, the lookup tables and upload
  staleness by flush stamp (documented in
  [NVN replay submissions, render passes and texture tables](reference/rendering.md#nvn-replay-submissions-render-passes-and-texture-tables-on-the-vulkan-replay))
  took its first 3D scene from 140 ms a frame to about 18-21 ms, with no crash
  over repeated multi-minute runs. The host's movie library is built on Linux
  now (H.264 and AAC over libavcodec, [The movie library on Linux](reference/movies.md#the-movie-library-on-linux-libavcodec)),
  the game's intro renders and its hint films play. Open: the game stops on
  its loading screen at about 43 s (main thread waiting on a guest key, job
  workers idle) and the present there is a flat picture while the 1600x900
  scene target holds content; 60 fps needs another 1.5-2 ms in that scene.
- Both prepared games were supplied legally and their keys work; no game file
  is part of this repository.
- Follow-up (2026-12-12, kernel 7.3.4): full local re-verification of the port
  — `scripts/build_asahi.sh` 44/44 CTest on Honeykrisp and 43/43 on lavapipe
  (CI mode, `nvn_tbuf` excluded), `python3 -m pytest dm/tools/tests` 1,307
  passed / 56 skipped after regenerating `docs/env_switches.tsv` (new rows
  `DM_GL_CAPTURE`, `DM_VK_CAPTURE` with meanings). A fresh BOTW-profile host
  build ran the headless `resurrection-controls` route at 26.6 fps, 0 red
  lines. Packaging fixed and verified: `build_rpm.sh` now excludes the local
  `games/` folder (37 GiB of NSPs broke the source tar locally) and the
  spec's ffmpeg/libvpx BuildRequires are a `movies` bcond (`--without movies`
  via `RPMBUILD_ARGS`); both the platform and per-profile RPMs build. CI's
  package job installs the movie devel packages. Still open from the matrix
  below: real direct-Vulkan and OpenGL titles, NVN2 mesh/task, bindless/pool
  and runtime descriptor arrays, transform feedback, sparse pools, multi-game
  single binary, signed release packaging, and installed-RPM verification.

## Gap matrix

### Completed and verified

| Area | Relevant source | Current behavior | Required behavior / root cause | Next work | Completion test |
|---|---|---|---|---|---|
| 4 KiB guest pages on 16 KiB Linux pages | `src/memory/nx_mem.c`, `dm/host/hle_svc.c`, `tests/t_memory_16k.c` | Guest permissions, dirty tracking, W^X and generated AArch64 code are covered. The memfd alias utility now maps explicit backing offsets and rejects invalid spans; production Horizon alias paths are separate. | Preserve sub-page semantics on Asahi's larger host page and prove production guest alias behavior. | Keep as a regression gate; trace the production SVC alias path before changing its backing model. | Existing CTest plus real game memory trace and alias-SVC test. |
| Vulkan device and basic rendering | `src/graphics/vulkan/nx_vk.c`, `tests/t_vulkan_smoke.c` | Queries the installed device and renders/readbacks an offscreen triangle; local `vulkan_smoke` passed. | Use real Honeykrisp capabilities and keep unsupported features visible. | Validate the startup report and desktop surface on the user's actual session. | CTest plus a real SDL desktop presentation run. |
| Vulkan pipeline cache persistence | `src/graphics/vulkan/nx_vk.c`, `src/graphics/nvn/nvn_vk.c`, `src/graphics/nvn/nvn_vk_draw.inc`, `tests/t_vulkan_smoke.c` | Runtime graphics/compute pipelines use a persisted Vulkan cache; loader checks header size/version, vendor/device IDs and the full pipeline-cache UUID before loading. Smoke test covers stale UUID, malformed/foreign headers, truncated-file recovery, and save/reload of driver-produced cache data; validated local test passed. | This cache is not a full pipeline-state precompile workflow, and device/driver behavior still needs a real Honeykrisp game session. | Add progress/resume-aware precompilation from captured pipeline state, then measure first-run and warm-run shader stalls on a game. | Cache roundtrip and malformed-file smoke test plus real-game cold/warm frame-time comparison. |
| NVN compute, barriers and storage-image writes | `src/graphics/nvn/nvn_vk.c`, `src/graphics/nvn/nvn_vk_draw.inc`, `tests/t_nvn_compute.c`, `tests/t_nvn_compute_image.c`, `tests/t_nvn_draw.c` | Direct and host-assisted indirect group-count dispatch, SSBO copyback, scalar and fixed-array `imageStore` pass synthetic tests with validation; explicit `OP_BARRIER` maps all defined bits to a Vulkan memory dependency, and a second compute dispatch reads prior image writes. Graphics storage-image arrays and compute R32UI `imageAtomicAdd` plus R32I `imageAtomicAdd`/`imageAtomicOr` pass readback. A later graphics-stage `imageLoad` observes an earlier compute image store in the same command stream. Image layout barriers cover every mip and layer, and sampled/storage images receive same-layout shader dependencies. | Maintain NVN ordering/visibility for real command streams and cover all actual atomic formats/operations; device writes outside current copyback paths and real-game behavior still need verification. | Add representative atomic format/operation cases as shader evidence requires; investigate GPU-native indirect dispatch to avoid host synchronization; obtain a real game workload. | Synthetic direct/indirect dispatch, mipmapped compute array write/read, graphics storage-image array readback, unsigned/signed atomic results and compute-to-graphics visibility with validation, then real game. |
| NVN copies, clears, DrawTexture, texel buffers and texture dimensions | `src/graphics/nvn/nvn_vk_draw.inc`, `src/graphics/nvn/nvn_vk.c`, `src/graphics/vulkan/nx_vk.c`, `dm/gfx/nvn/hle_nvn.c`, `tests/t_nvn_copy.c`, `tests/t_nvn_depth.c`, `tests/t_nvn_drawtex.c`, `tests/t_nvn_readback.c`, `tests/t_nvn_msaa.c`, `tests/t_nvn_tbuf.c`, `tests/t_nvn_array.c`, `tests/t_nvn_cube.c`, `tests/t_nvn_3d.c` | Buffer↔texture copies honor view-selected mip/layer ranges, array and 3D depth regions, row/image strides, and preserve untouched texels; exact compatible texture copies and resolves use selected subresources. Vulkan blits implement nearest/linear scaling, compatible numeric color-format conversion, X/Y/Z mirroring, and reverse layer selection for array mirror-Z. Rectangular `ClearTexture` and scissored `ClearColor` operations use clear-only render passes and preserve texels outside the region; complete color clears use transfer clears. Depth/stencil clears honor depth and stencil aspect masks, selected view mip/layers and scissor rectangles; a partial stencil-bit mask is drawn as the clear triangle with a REPLACE stencil op through the mask, alongside any requested depth write. A zero color write mask leaves the target untouched. Partial 3D color clears use one compatible 2D slice view per requested Z slice when `VK_EXT_image_2d_view_of_3d` is advertised, with 3D mirroring and volume copies covered by readback tests. Block-compressed formats copy as whole blocks from and to guest buffers and between textures of the same format, and a region's z offset and depth select 3D slices or array layers. `nvnTextureReadTexels` returns 2D, array and 3D levels in the texture's own format, blocks unchanged, and resolves a multisampled colour target first. Pixel tests cover padded layers, mip/layer views, 3D slices, nearest/linear scaling, X/Y and array/3D Z mirrors, R11G11B10F→RGBA16F conversion, rectangular 2D and voxel clears, masked colour clears with and without a scissor, a masked `ClearTexture`, a layered masked clear, `nvnCommandBufferDrawTexture` (stretch, scissor, mirror and channel mask), mip/layer-view clears, block-compressed copy and readback, an in-place overlapping copy, and a resolved 4× MSAA read. Depth tests verify depthMask=0, scissored depth and color clears, and partial stencil-bit clears on an S8 target; local Honeykrisp validation tests pass. | Cover aliasing between different texture objects that share storage and real command ordering. Partial 3D clear requires the queried image2DViewOf3D feature. | Add GPU conversion/clear paths where required; reject unsupported formats/flags explicitly; gather real game traces. | Pixel-exact copy/blit/clear tests for formats, strides, views, aliasing and flags, then real-game image comparisons. |
| Memory aliasing | `src/memory/nx_mem.c`, `tests/t_memory_16k.c` | Alias visibility and dirty spans are tested locally. | Keep aliases coherent when GPU work and decommit/reuse overlap. | Extend to multi-alias teardown and in-flight GPU lifetime cases. | Alias race/reuse tests and real game map/unmap traces. |

### Implemented but incompletely tested

| Area | Relevant source | Current behavior | Required behavior / root cause | Proposed work | Test required |
|---|---|---|---|---|---|
| Game import and package assembly | `scripts/build_asahi_from_nsp.py`, `scripts/nsp_build.py`, `dm/games/profile_guess.py`, `dm/gfx/tools/vk_capture.py`, `dm/tools/tests/test_asahi_import.py` | NSP-folder, NUP and dump preparation paths exist. NVN GLSLC outputs can be captured by the Linux host during a `--skip-shaders` run, then header/length-validated and consumed by re-import. Direct-Vulkan games can capture SPIR-V, specialization values, descriptor layouts and push-constant ranges; import validates reflection and packages the inventory. No user game files were present. | Correct extraction, update/DLC selection, build identity, shader collection and standalone package for varied real inputs; pipeline-state precompilation and real title runs remain unverified. | Add full pipeline-state precompilation, then exercise both runtime capture paths with legally obtained titles through import and launch. | Workflow-selection, GLSLC completeness validation, deterministic module/stage/layout capture, offline reflection/package validation; then real title import/build/launch. |
| Guest Vulkan interception | `src/graphics/vkapi/vk_api.c`, `src/graphics/vulkan/nx_vk.c`, `tests/t_vkapi_smoke.c`, `tests/t_synth_vk_guest.c` | Synthetic guest creates real Vulkan instance/device and image operations; importer now accepts detected direct-Vulkan titles with packaged SPIR-V. No retail Vulkan game has been run. | Implement and advertise exactly the guest Vulkan surface required by a real Switch Vulkan title. | Trace the first Vulkan game and add missing entry points/semantics by observed use. | Real Vulkan title from launch through gameplay and clean shutdown. |
| Linux Horizon services, filesystem and saves | `dm/host/hle_svc.c`, `dm/host/hle_fs.c`, `dm/host/save_sync.c`, `src/horizon/` | Linux paths compile; save transactions and synthetic memory behavior have isolated tests. | Match guest lifecycle, FS and synchronization under actual SDK/game behavior. | Bring up a legal game, capture unhandled SVC/service results, implement root causes. | Service-specific synthetic tests plus repeated real-game save/reload. |
| Runtime shader cache compatibility | `dm/gfx/tools/dmsh_build.py`, `src/graphics/nvn/nvn_spv.c`, `src/graphics/nvn/nvn_vk_draw.inc`, `tests/t_shader_cache.c` | SPIR-V reflection verifies descriptor-array counts, entry points and metadata on synthetic shaders; parser rejects malformed instruction lengths and IDs outside the module bound. Unsupported descriptor kinds, duplicate set/binding pairs and more than 64 descriptors now fail closed, and load errors survive cleanup; a generated 65-binding shader covers the limit. | Consume real shader metadata and bind resources exactly as their NVN code expects; verify real shader cache compatibility. | Add captured real-game fixtures without committing proprietary assets; record safe metadata-only regressions. | Validated synthetic reflection/rejection and deterministic rendered output; then a validated real shader cache and game trace. |
| Launcher and window presentation | `src/launcher/main.c`, `src/platform/linux/nx_window_sdl.c`, `src/graphics/vulkan/nx_vk.c` | Headless UI and offscreen/window tests passed; desktop session is not attached to this run. | User-visible library launch and swapchain behavior on Wayland/X11. | Run from a logged-in session and validate resize, focus, presentation and shutdown. | Manual desktop run plus automated surface tests. |
| c0/c2 driver-bank values | `src/graphics/nvn/nvn_vk_draw.inc`, `dm/gfx/tools/dmsh_abi.py`, `dm/gfx/nvn/dmsh_abi.h` | Replay fills c0 storage-buffer/compute state and c2 texture/image/sampler tables from current bindings. `NX_VK_DEBUG=1` now emits shader-keyed, stage/register diagnostics for nonzero bank values. No real-game capture has validated every bank offset or shader assumption on this Vulkan path. | Confirm translator ABI, stage selection, offsets and live guest values against shaders that read c0/c2 dynamically; diagnose stale or missing values from traces. | Capture representative shader bank reads and compare trace entries with the guest command state; add synthetic value tests for each supported bank/stage. | c0/c2 shader fixtures read the expected address/size/handle words on Honeykrisp, followed by a real game shader trace. |
| NVN conditional rendering and counter reports | `src/graphics/nvn/nvn_vk.c`, `tests/t_nvn_indexed.c` | Timestamp and precise samples-passed reports are implemented. Sample counts accumulate per queue and complete with Vulkan batches; overlapping reads and conditional rendering wait for pending reports. Unsupported counter kinds remain unknown. Synthetic count, reset, queue isolation and condition tests pass on Honeykrisp. | Verify real-game report values, GPU ordering and conditional visibility across representative workloads and devices. | Trace the report consumers and test devices with and without precise occlusion support. | Synthetic tests plus real-game query values and visible results; BOTW validation runs now use locally built Khronos layers. |
| Audio and input | `dm/host/hle_audio_linux.c`, `dm/host/hle_hid.c`, `src/platform/linux/nx_audio_sdl.c`, `tests/t_audio_out.c` | PCM/AudioOut and keyboard/one gamepad code paths exist; synthetic audio tests passed. | Match game timing and support broader controller/lifecycle behavior. | Validate on a real title; then implement multi-controller, rumble and motion from observed API calls. | Real play session with audio/input and clean exit. |

### Partially implemented

| Area | Relevant source | Current behavior | Required behavior / root cause | Proposed work | Test required |
|---|---|---|---|---|---|
| NVN descriptor arrays and pool arrays | `src/graphics/nvn/nvn_spv.c`, `src/graphics/nvn/nvn_vk_draw.inc`, `dm/gfx/nvn/hle_nvn.c`, `src/graphics/vulkan/nx_vk.c`, `tests/t_shader_cache.c`, `tests/t_nvn_texture.c` | Reflection reports fixed counts and runtime arrays distinctly; layout preserves fixed counts and rejects runtime arrays before layout creation. Replay maps direct texture/sampler arrays element-by-element to NVN slot `reg + element`, validates each binding against queried Vulkan descriptor limits, and sizes descriptor writes, backing buffers, texel views and write-info storage from linked shader reflection. The linked layout supports up to 64 reflected bindings per each of six stages. A Honeykrisp draw samples element 0 and dynamically indexes element 16 of a 17-element texture array with validation enabled. Uniform-buffer/c2 arrays, pool arrays and runtime arrays still fail closed; descriptor-indexing runtime features are queried but not enabled. | Support remaining array kinds from their own index sources and enable runtime descriptor indexing only when the complete required feature set is available. | Keep runtime-array rejection until variable-count layouts and NVN pool mapping are implemented; add high-binding-count and per-kind tests. | 17-element dynamic texture-array draw passes on Honeykrisp; test a multi-stage program above the former 128/160/16 capacities, then validate other array kinds and a real game. |
| NVN primitive lowering | `src/graphics/nvn/nvn_vk_draw.inc`, `tests/t_nvn_draw.c`, `tests/t_nvn_indexed.c` | Quads, quad strips, polygons and line loops expand into triangle/line index lists. Expansion handles indexed and array input and splits indexed restart segments; synthetic Honeykrisp readbacks pass for all four modes, including an indexed quad separated by a restart marker, with validation enabled. The indexed test now also checks an expanded uint8 quad with baseVertex=3 and confirms unrelated pixels stay clear. | Verify winding and degenerate-segment behavior against NVN semantics; broader combinations of index width, restart and base vertex remain untested. | Add table-driven reference readbacks for supported primitive/index-width combinations and degenerate inputs. | Pixel/reference tests for all four modes, indexed and non-indexed draws, restart, positive/negative base vertex and each supported index width. |
| NVN indirect draws | `src/graphics/nvn/nvn_vk_draw.inc`, `src/graphics/nvn/nvn_vk.c`, `tests/t_nvn_draw.c`, `tests/t_nvn_indexed.c` | Arrays and indexed indirect arguments are bounds-checked against mapped guest memory and CPU-expanded into existing direct draw calls. Indirect-count paths read the count after prior synchronous Vulkan work, skip records at or above count, and support both inline batches and large `OP_MULTI_DRAW`; synthetic array/indexed readbacks pass on Honeykrisp with validation enabled. | Preserve semantics while removing CPU readback and per-draw queue-idle overhead; large batches remain CPU-expanded, and mesh/task indirect dispatch is not covered. | Add GPU-native indirect execution when capability and buffer-address translation allow; benchmark a captured GPU-driven game. | Synthetic tests for ordinary, indexed, count-limited and large batches; then test actual GPU-written count/argument records in a game workload. |
| NVN2 mesh/task shaders | `src/graphics/nvn/nvn_vk_draw.inc`, `dm/gfx/nvn/hle_nvn.c`, `dm/gfx/tools/` | Stage detection exists, but replay rejects mesh/task shaders. | Translate NVN2 workgroup payload/mesh output and dispatch semantics to available Vulkan mesh-shader functionality or a semantics-preserving fallback; host features are not yet mapped to that ABI. | Inspect actual NVN2 shader metadata and Honeykrisp mesh-shader capabilities before selecting an execution path. | Synthetic payload/topology tests on supported hardware plus a real NVN2 title. |
| Storage-image atomics, transform feedback and sparse pools | `src/graphics/nvn/nvn_vk_draw.inc`, `src/graphics/nvn/nvn_vk.c`, `src/graphics/vulkan/nx_vk.c`, `tests/t_nvn_compute_image.c` | R32UI `imageAtomicAdd` and R32I `imageAtomicAdd`/`imageAtomicOr` pass synthetic compute readback with validation on local Honeykrisp. Transform feedback and sparse-pool residency remain absent; other atomic formats/operations have not been covered. | Match NVN atomic operation/type/format constraints and implement capture/residency behavior where supported by device capabilities. | Add format/operation atomic cases when supported shader evidence requires them; implement transform feedback or sparse residency only after a workload requires it. | CPU-reference atomic tests across supported types, synthetic capture/residency checks and real workload validation. |
| Advanced blend modes | `src/graphics/nvn/nvn_vk_draw.inc`, `src/graphics/vulkan/nx_vk.c`, `tests/t_nvn_advblend.c` | The renderer queries and enables `VK_EXT_blend_operation_advanced` only when advertised, and checks all-operation, attachment-count, overlap and source-premultiplication limits before building advanced pipelines. NVN modes map to the Vulkan equations; unsupported states retain the fixed-function Porter-Duff fallback or report unsupported modes. Pixel tests with validation cover ZERO, SRC, DST, SRC_OVER (premultiplied and straight), SRC_IN, PLUS, MULTIPLY, SCREEN, OVERLAY and DIFFERENCE on M2 Pro Honeykrisp. | Verify every equation and coverage-overlap behavior against an independent NVN/CPU reference; NVN's free-range normalized-destination setting has no mapped Vulkan state and currently falls back. | Extend reference comparisons across all NVN modes, overlap states, destination alpha and write masks; document the normalized-destination fallback until equivalent semantics are established. | CPU-reference pixel comparisons for each mode and state, plus a real game trace that exercises advanced equations. |
| Game/version compatibility tiers | `scripts/build_asahi_from_nsp.py`, `dm/games/`, `docs/COMPATIBILITY.md` | One retail game (Picross S GENESIS & Master System edition, `010089701567A000`, v1.0.0) is prepared, boots natively, holds 60 fps and renders its title screen headless on M2 Pro Honeykrisp; input, a real window, audio output and gameplay past the title are unverified there. Breath of the Wild (`01007EF00011E000`, Switch 1.5.0+DLC) is also prepared and runs headless: the `resurrection-controls` route holds 30.2 FPS (42-65 s window, 0 red lines) and, with Khronos validation layers, reports no validation errors after the buffer-device-address, compare-sampler (with depth twins for true Dref bindings), unbound-vertex-input and raw-global-memory mirror fixes (2026-12-12; see the game note). | Separate buildable/bootable/renderable/playable/verified evidence by build. | Record one game bring-up end-to-end before expanding status claims. | Import, ELF validation, boot, render, input/audio/save/progression/shutdown. |
| Multi-game runtime and packaging | `CMakeLists.txt`, `scripts/build_asahi_games.sh`, `src/launcher/main.c`, `packaging/` | Profile-specific binaries and local RPM build paths exist; one universal profile binary and released repository/package are not complete. | Installable application must resolve profile/runtime and XDG storage independently of checkout. | Test installed RPM in a clean user environment and quantify whether runtime-profile refactor is needed. | Install/remove/reinstall and launch prepared game outside source tree. |

### Not implemented

| Area | Relevant source | Current behavior | Required behavior / root cause | Proposed work | Test required |
|---|---|---|---|---|---|
| Movie decode, camera and applets | `dm/host/hle_movie*.c`, `dm/host/hle_swkbd.c`, `dm/host/hle_web.c`, `dm/host/hle_haptics.c` | Several guest surfaces report unavailable or are not linked to Linux equivalents; decode dependencies are staged only. | Provide Linux-native decode/input/UI behavior for titles that require these services. | Wait for an actual title/service trace, then implement a redistributable Linux path or report precise incompatibility. | Service-specific synthetic tests and a title that exercises the surface. |
| Full direct Switch Vulkan game support | `src/graphics/vkapi/`, `src/graphics/vulkan/`, `tests/t_synth_vk_guest.c` | Instance/device/memory/image/WSI interception has a synthetic client test; a commercial direct-Vulkan game has not been run. | Cover the guest Vulkan functions/extensions and capability shape used by a real title. | Build a call inventory from the first target title and implement missing translation points. | Real direct-Vulkan title through gameplay and validation. |
| Linux OpenGL title path | `src/graphics/`, `CMakeLists.txt`, `docs/GRAPHICS.md` | The graphics source tree contains NVN, Vulkan and guest Vulkan interception only. `docs/GRAPHICS.md` explicitly says the Linux EGL/Mesa OpenGL path is not in the build. | Provide a native EGL/OpenGL context and guest GL translation/interception with Asahi Mesa semantics. | Audit the upstream guest GL HLE surface and implement Linux context/resource/shader/presentation path as a separate graphics backend after NVN priorities. | Synthetic GL import/context/draw tests and one real OpenGL title. |
| Runtime shader capture and packed shader workflows | `src/graphics/vkapi/vk_api.c`, `dm/host/hle_glslc.c`, `dm/host/hle_oodle.c`, `scripts/build_asahi_from_nsp.py`, `dm/gfx/tools/vk_capture.py`, `dm/gfx/tools/uepak.py`, `dm/gfx/tools/shader_split.py` | Direct Vulkan SPIR-V and NVN GLSLC capture are Linux-native. Asahi import now connects the host's game-owned Oodle decoder to Unreal shader jobs, IoStore, and decoder-backed shader splitting. Decoder command selection and the streaming protocol have synthetic coverage, but no proprietary game package has exercised the end-to-end path here. Pipeline-state precompilation and OpenGL capture remain incomplete. | Validate supported game-owned Oodle/LZ5 pack formats across real builds, retain package/build-specific cache inputs, and capture actual pipeline layouts and runtime coverage. | Add deterministic fixtures from metadata-only/synthetic archives; report formats requiring unavailable decoder code. | Synthetic decoder protocol and archive tests, GLSL/Vulkan capture tests, then a legally supplied Oodle-backed game import and runtime shader coverage. |

### Known hardware or driver limitations

| Area | Relevant source | Current behavior | Required behavior / root cause | Proposed work | Test required |
|---|---|---|---|---|---|
| Vulkan feature availability varies by GPU/driver | `src/graphics/vulkan/nx_vk.c`, `src/frontend/main.c` | Device/extension/format queries and `vk-info` report the current device; current local CTest used this host's device. | Select correct fallbacks and avoid claiming unsupported NVN operations. | Record the exact GPU/driver and per-feature path in test reports; query feature bits before enabling optional operations. | M1/M2 Honeykrisp matrix; validation with unsupported-feature cases. |
| Desktop presentation requires an accessible compositor/session | `src/platform/linux/nx_window_sdl.c`, `src/graphics/vulkan/nx_vk.c` | Offscreen/headless tests pass; this audit did not connect to a user desktop session. | Verify real Wayland/X11 swapchain lifecycle. | Run under the actual launcher session and test resize, focus loss and suspend/resume. | Desktop manual and automated surface coverage. |
| Later Apple GPUs and other AArch64 distributions | `src/graphics/vulkan/nx_vk.c`, `docs/BUILDING.md` | Capability-dependent; not proven by this M2-class run. | Depend on queried capabilities, kernel and driver support rather than CPU family alone. | Publish only measured device/driver combinations. | Actual hardware/driver runs per claimed target. |
| Vertex-stage storage writes on the reference Honeykrisp device | `src/graphics/vulkan/nx_vk.c`, `src/graphics/nvn/nvn_vk_draw.inc`, shader translation tools | The actual M2 Pro report has `vertexStores 0`; the graphics pipeline cannot legally enable the missing Vulkan vertex-stage storage feature. | Preserve shader storage side effects, invocation identity and visibility while using an execution path supported by the GPU. The hardware feature bit is absent; deleting or skipping the writes would change guest behavior. | Inspect representative translated shaders and resource dependencies first; design a general transformation/prepass only when ordering and outputs can be proven equivalent. No per-game disable switch. | Synthetic semantic checks for values/order/visibility, SPIR-V validation, then Wonder and another game on Honeykrisp. |

### Performance limitations

| Area | Relevant source | Current behavior | Required behavior / root cause | Proposed work | Test required |
|---|---|---|---|---|---|
| NVN submission/resource churn | `src/graphics/nvn/nvn_vk_draw.inc`, `src/graphics/nvn/nvn_vk.c` | Per-draw host buffers/descriptors and conservative submissions; status document records no NVN pipeline warm-up or descriptor reuse. | Reduce CPU allocation/driver overhead without changing guest ordering; cause is short-lived Vulkan objects and no workload data yet. | Profile after real-game bring-up, then cache/reuse only measured stable state and track resource lifetime against GPU completion. | Frame-time/CPU/GPU samples and regression image tests on Wonder-class workload. |
| CPU texture deswizzle/upload | `dm/gfx/nvn/hle_nvn.c`, `src/graphics/nvn/nvn_vk_draw.inc` | CPU-written textures can be deswizzled each frame. | Avoid repeated full-level work and upload stalls while preserving dirty/coherency behavior. | Add per-level dirty tracking and asynchronous preparation only after tracing actual writes. | Texture upload timing plus pixel-exact update/readback tests. |
| Shader prewarming | `dm/gfx/tools/dmsh_build.py`, `src/graphics/nvn/nvn_vk_draw.inc` | Offline SPIR-V build exists, but Vulkan pipeline warm-up is not done. | Avoid large first-use pipeline stalls and remain cancellable/resumable. | Measure pipeline creation, then add bounded profile cache warming tied to GPU/driver identity. | Cold/warm timing on a real shader collection. |

## Order of work

1. Harden descriptor reflection/layout handling, validate fixed direct NVN
   texture/sampler arrays, and test the new quad/loop primitive lowerings.
   Implement other array kinds from their own index sources; keep runtime arrays
   and bindless pools fail-closed until their indexing semantics are complete.
2. Bring up at least one legally obtained NVN game on Honeykrisp and turn its
   observed failures into general fixes and metadata-only regression tests.
3. Expand missing NVN2, storage-image atomic, transform-feedback and sparse
   behavior only where a real title requires it and device features permit it.
4. Verify Linux Vulkan title support, applets, media and controller behavior
   from actual guest traces.
5. Profile real workloads before optimizing resource churn, deswizzle/upload or
   pipeline prewarming.

This is a live matrix: promote an item only when its stated test has passed,
and keep synthetic test evidence distinct from real-game and Honeykrisp results.

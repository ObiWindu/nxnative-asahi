# Building on Asahi Linux

## Reference environment

The port is developed and tested on:

| Item | Value |
|---|---|
| Hardware | Apple M2 Pro (12-core CPU, 16-core GPU, 16 GiB unified memory) |
| OS | Fedora Asahi Remix 44 (KDE Plasma) |
| Kernel | `7.2.12-402.asahi.fc44.aarch64+16k` (16 KiB pages) |
| GPU driver | Mesa 26.2.6, Honeykrisp |
| Vulkan | 1.4.354 |
| Compiler | GCC 16.2.1; Clang 22.1.8 also builds and passes the tests |
| Build | CMake 3.31 + Ninja |

The build is native AArch64 Linux. There is no Xcode, Objective-C, Apple SDK or Metal dependency in the Asahi targets.

## Dependencies

System packages:

- `cmake`, `ninja`, `gcc` or `clang`
- `vulkan-loader`, `vulkan-headers`
- `SDL3` runtime (`sdl3` on Fedora). Development headers are not required; the
  front end declares the small ABI subset it uses and loads `libSDL3.so.0` at
  run time.
- `python3` for generating the per-game profile header and the synthetic test
  module.
- Optional: `vulkan-validation-layers` for `NX_VK_VALIDATION=1`.
- Optional: `fontconfig-devel` and an installed TrueType sans-serif font for
  Horizon's shared font on Linux. A set of fonts in `DM_FONT_DIR` or a TTF in
  `DM_SHARED_FONT` takes precedence.
- Optional: the `shaderc` runtime library for the NVN draw tests; they report
  SKIP when `libshaderc_shared.so.1` is absent.
- `pipewire`/`pipewire-alsa` or ALSA for audio (SDL3 opens the default device; without one the sink runs silently at the correct rate).
- Optional: `libavcodec-free-devel` and `libavutil-free-devel` (Fedora; headers under `/usr/include/ffmpeg`) plus the `libvpx` runtime, for the movie library: the host's `movie::Decoder` take-over decodes H.264 and AAC through libavcodec ([Movies](reference/movies.md#the-movie-library-on-linux-libavcodec)). Without them the host builds without movies, as before. `-DNXNATIVE_MOVIES=OFF` turns them off, and `-DNXNATIVE_AVCODEC_INCLUDE_DIR`, `-DNXNATIVE_AVCODEC_LIBRARY`, `-DNXNATIVE_AVUTIL_LIBRARY` and `-DNXNATIVE_VPX_LIBRARY` point the build at a tree that is not installed system-wide.

No proprietary firmware, keys, games or Nintendo SDK files are shipped or
required to build the tests.

## Configure and build

A game profile is required for a host build; there is deliberately no default.

```sh
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DNXNATIVE_GAME=010015100B514000 \
  -DNXNATIVE_BUILD_HOST=ON

cmake --build build -j"$(nproc)"
```

The profile ID is the base game title ID; the profile is read from
`dm/games/<id>/game.tsv`. A profile outside the repository can be selected with
`DM_GAMES_DIR` (the NSP script's provisional profile uses this).

Without a game profile the platform, Vulkan device and Vulkan interception
libraries and tests still build:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

## Prepare a game

The preparation script reads an NSP folder, a Switch 2 `.nup` container, or a
dump folder (`base/`, `updates/`, `dlc/`), rewrites the code modules, builds the
shader SPIR-V for NVN games and compiles the per-profile runtime. Detected
direct-Vulkan games with packaged SPIR-V skip the NVN shader chain and pass
their shader modules to the guest Vulkan path. Runtime-generated Vulkan shader
modules can be captured during a Linux game run; OpenGL game preparation is
not supported yet:

```sh
python3 scripts/build_asahi_from_nsp.py <NSP folder> -k prod.keys
python3 scripts/build_asahi_from_nsp.py <game.nup>          # no keys
python3 scripts/build_asahi_from_nsp.py <dump folder>       # no keys
```

Python 3.12+ with `lz4`, `capstone`, `fonttools`, `zbic` and `zstandard`
(`python3 -m pip install --user lz4 'capstone>=5,<6' fonttools zbic zstandard`).
The NVN runtime saves compiled Vulkan pipelines on normal exit. The generated
run script sets `DM_TEMP`, which holds the cache by default. Set
`NX_VK_PIPELINE_CACHE` to choose another file.

The script prints a direct launch command and a launcher command. The extracted
files, rewritten modules, shader cache and prepared game folder stay in
`<source>/<id>_build/`; delete that folder to start over. A NUP or dump needs
no keys.

Some NVN games compile GLSL at run time and have no packaged copy of their
GLSLC outputs. Capture them on Linux in two passes: first prepare the runtime
without building shaders, launch the generated `run.sh` long enough to reach
the code that compiles them, then import the capture directory to build the
shader cache. The first run script sets `DM_GLSLC_CAPTURE` automatically; the
capture files stay under the game's `_build` folder.

```sh
python3 scripts/build_asahi_from_nsp.py <same source> --skip-shaders
<source>/<title-id>_build/run.sh
python3 scripts/build_asahi_from_nsp.py <same source> --glslc-capture-dir \
  <source>/<title-id>_build/glslc_capture/<package-version>
```

The importer checks each output's GLSLC header and exact byte length. If the
profile names required outputs in `shader_map.tsv`, every named output must be
present and valid before the cache build proceeds. Capture files are
content-addressed and written atomically, so an interrupted run can be
repeated safely.

Detected Unreal and other Oodle-backed shader packs are decoded during the
Linux import with the game build's own decoder in the native host. No separate
Mac decoder is used or bundled. Formats the game does not expose a usable
decoder for still stop with a diagnostic.

## Run

```sh
build/nxnative-asahi sysinfo
build/nxnative-asahi vk-info
build/nxnative-asahi run <prepared-game-folder> [modules...] [-- guest args...]
build/nxnative-asahi profile      # the compiled profile's title ID and name
```

`<prepared-game-folder>` is the output of the preparation script's rewrite
step: it contains `<module>.patched.bin` and `<module>.fixups.tsv` for the
profile's modules. The guest filesystem and save services need `DM_ROMFS` and
`DM_SAVE` (and usually `DM_TEMP`) in the environment, as the preparation script
sets them; the launcher fills them in automatically. Selecting a game and building its host is a profile-time decision, so
the launcher looks for `nxnative-<title id>` beside itself or on `PATH` and
falls back to `nxnative-asahi`:

For a title whose Vulkan shaders are generated at runtime, capture them while
playing by setting `NX_VK_SHADER_CAPTURE_DIR` on the host process:

```sh
NX_VK_SHADER_CAPTURE_DIR="$PWD/vk-capture" <source>/<id>_build/run.sh
```

The directory receives content-addressed SPIR-V modules, stage/specialization
records, descriptor set layouts and push-constant ranges. The driver pipeline cache remains the mechanism that avoids later
pipeline compilation. Re-run preparation with `--vk-capture-dir` to verify
SPIR-V digests, reflect resource bindings/constants and package the capture
inventory beside the prepared game's `game.tsv`:

```sh
python3 scripts/build_asahi_from_nsp.py <same source> --vk-capture-dir "$PWD/vk-capture"
```

Captured modules are inventoried for inspection and future precompilation;
repeat any original import options such as `--keys` or `--package` on this
command. Pipeline-state precompilation from the inventory is still incomplete.

```sh
build/nxnative-launcher              # game library, settings, saves
build/nxnative-launcher --list
build/nxnative-launcher --dry-run <title-id>
```

To give the launcher a runtime for several profiles, build them in one go; each
binary is compiled with its own profile constants and named by title ID:

```sh
scripts/build_asahi_games.sh 010015100B514000 0100A6301214E000
NXNATIVE_RUNTIME_DIR=$PWD/build-asahi/runtimes build/nxnative-launcher
```

The launcher scans `NXNATIVE_GAMES_DIR` (default `dm/games` in the build tree)
and `$XDG_DATA_HOME/nxnative/games`. A game folder may contain `game.tsv`
directly or the profile may sit beside a `<title-id>_build` folder. It writes
settings under `$XDG_CONFIG_HOME/nxnative/launcher`, and launches with
`DM_ROMFS`, `DM_SAVE`, `DM_TEMP`, an optional `NX_NVN_SHADER_CACHE` from
`<folder>/shaders`, the per-game present upscaler settings
(`DM_PRESENT_UPSCALE`, `DM_PRESENT_SHARPNESS`), the game's own NDSR upscaler
replacement settings (`DM_UPSCALER`, `DM_UPSCALER_SHARPNESS`), and any per-game
`nxnative.env` overrides.

NVN shader caches: `dm/gfx/tools/dmsh_build.py` writes `<key>_b.spv` and
`<key>_b.json` (geometry shaders also get `<key>_bg0.spv` ... `_bg4.spv`, one
per input topology). On Asahi it writes SPIR-V only; there is no Metal compile.
`scripts/build_asahi_from_nsp.py` runs the whole build and links the resulting
`b-<chain>.img` into `<game-folder>/shaders`. The runtime reads the shader
library directly from the image. For a manual run, point `NX_NVN_SHADER_CACHE`
at the image or an existing unpacked `b-<chain>` directory. The launcher
uses the current chain version and accepts both forms, with the image taking priority.
The chain version is in `dm/gfx/nvn/dmsh_chain.h`. The translator, extractor
and SPIRV-Cross are native AArch64 Linux binaries built from the in-repo
sources (`dm/tools/native_tools.sh`, `dm/gfx/tools/spirv_cross_bin/build.sh`).

The host's built-in shaders (the clear triangle in
`dm/gfx/glsl/clear*.{vert,frag}` and `nvnCommandBufferDrawTexture`'s textured
rectangle in `dm/gfx/glsl/drawtex.{vert,frag}`) are compiled once and checked in
as `src/graphics/nvn/nvn_spv_builtin.h`, so the host build needs no GLSL
compiler.
`python3 dm/gfx/tools/gen_spv_builtin.py --check` verifies the header; without
`--check` the script regenerates it using the system's `libshaderc`.

The Vulkan path expects a graphical session. On a headless SSH session, force
the headless front end with:

```sh
SDL_VIDEODRIVER=dummy <source>/<id>_build/run.sh
```

In a desktop session, SDL3 creates a Wayland (or X11) window and a Vulkan
surface. Keyboard and gamepad input is read each poll. To see what a headless
run renders, set `NX_VK_PRESENT_DUMP=<dir>[:<count>[:<every>]]`: the first
presented frames (default 3) are written as `frame_<n>.ppm`.

## Tests

```sh
ctest --test-dir build --output-on-failure
```

A profile build runs forty-three tests. A platform-only build (no
`NXNATIVE_GAME`) runs the ten that do not need the guest host: the memory,
Vulkan, Vulkan-interception, shader-cache, PCM and launcher tests. The NVN
replay tests and `AudioOut` need a profile.

Forty-three tests (profile build):

| Test | What it proves |
|---|---|
| `memory_16k` | 4 KiB guest pages on a 16 KiB host page: grouping, faulting, aliases, dirty spans, generated-code execution |
| `vulkan_smoke` | Real Honeykrisp device, real shaders, offscreen triangle and readback |
| `vkapi_smoke` | The guest-facing Vulkan interception layer: instance, device, memory, image clear, queue submit and readback |
| `synth_guest` | Loader, MOD0/dynamic parsing, relocation, pthread TSD slots, `DT_INIT`, native AArch64 entry into `nnMain`, clean exit |
| `synth_vk_guest` | The same, plus a JUMP_SLOT import of `vkCreateInstance` resolved through the host table and a real Mesa instance created from the synthetic guest |
| `shader_cache` | SPIR-V + reflection JSON loading and descriptor/type/vertex-input reflection |
| `nvn_vk` | NVN device/queue/program/command buffer, clear and guest readback |
| `nvn_draw` | General NVN draw with SPIR-V pipeline, vertex attributes, GPU readback and headless-present ticket |
| `nvn_texture` | NVN texture/sampler pools, fragment UBO and combined texture+sampler descriptors |
| `nvn_tex_ubo` | A texture handle stored in the game's uniform buffer is read at draw time |
| `nvn_geometry` | Geometry shader from `<key>_bg3.spv` in a three-stage program |
| `nvn_geometry_topo` | Point and triangle draws select `<key>_bg0` and `<key>_bg3` from one program |
| `nvn_tess` | Hull and domain stages with a tessellated centre triangle |
| `nvn_tbuf` | Buffer texture (`samplerBuffer`) texel fetch |
| `nvn_array` | 2D array texture and `sampler2DArray` layer readback |
| `nvn_cube` | Cubemap faces and `samplerCube` readback |
| `nvn_3d` | 3D texture slices and `sampler3D` readback |
| `nvn_msaa` | 4× MSAA draw and downsample resolve |
| `nvn_indexed` | Indexed draws, primitive expansion, uint8 widening/base vertex, timestamp reports and conditional clear/draw suppression |
| `nvn_viewport` | Viewport origin, `SetViewportSwizzles` NEGATIVE_Y, line width and the queue-origin-aware front face |
| `nvn_drawtex` | `nvnCommandBufferDrawTexture`: source/destination regions, scissor, mirrored destination and the channel mask |
| `nvn_readback` | CPU texture reads of 3D slices, array layers and block-compressed blocks, and block-aware copies |
| `nvn_view_swizzle` | Texture view/builder channel swizzles, an sRGB-format twin and RGBX's alpha-1 read |
| `nvn_stage_bind` | A vertex-only and a fragment-only program bound per stage combine for a draw |
| `nvn_copy` | Buffer/texture and texture/texture copies with byte-exact round trip; masked and rectangular texture clears |
| `nvn_compute` | Compute program, SSBO binding, dispatch and guest-memory copy-back |
| `nvn_compute_image` | Compute storage-image write and readback |
| `nvn_depth` | NVN near=-w depth rewrite and fragment-depth readback |
| `nvn_depth_geometry` | The depth rewrite is applied before a geometry stage's `EmitVertex` |
| `nvn_depth_zero` | NVN near=0 depth mode leaves clip z unchanged |
| `nvn_alpha` | Alpha test across LESS/GREATER/ALWAYS/NEVER with one program, proving the pipeline key carries the alpha state |
| `nvn_logicop` | Logic operations COPY/AND/OR/XOR/INVERT/COPY_INVERTED over a clear |
| `nvn_advblend` | Porter-Duff advanced blend modes through fixed-function factors |
| `vk_present` | Swapchain create/blit/present and the present upscalers (nearest, bicubic, FSR 1 with sharpness) on a headless surface when the driver supports it |
| `upscaler` | Device-free rules for `DM_UPSCALER`: mode parsing, key-list validation, push-constant rectangles, FSR 1 origin/non-shrinking checks and sharpness parsing |
| `nvn_upscaler_linear` / `nvn_upscaler_fsr1` | Synthetic NDSR-like NVN compute dispatch replaced by the linear or FSR 1 compute scaler (RGB9E5 sqrt input to R11G11B10F squared output), offset/equal-size fallbacks to the game network, when `libshaderc` is available |
| `vk_window` | SDL offscreen window and Vulkan surface/device; presentation skips when unsupported |
| `synth_guest_window` | Synthetic guest under an SDL offscreen window and clean frontend exit |
| `synth_vk_guest_window` | Vulkan-importing synthetic guest under an SDL offscreen window |
| `audio_out` | `AudioOut` open/start/append/release/stop/close through the PCM sink |
| `audio_pcm` | PCM sink buffer lifecycle, real device or timed silent sink |
| `launcher_list` | Launcher profile discovery and runtime resolution |
| `launcher_ui` | Launcher window, renderer and two UI frames under the dummy video driver |
| `launcher_saves` | Save backup and delete confined to the game folder |
| `launcher_settings` | Per-game settings become the runtime environment (fps, render scale, mute, present upscaler and FSR 1 sharpness, game's upscaler and Game FSR 1 sharpness) |

The NVN draw tests use shaders compiled by the system's shaderc library at test
time; no game shader data is needed. `libshaderc_shared.so.1` is optional: the
shader-cache test reports SKIP if it is absent.

`synth_guest` uses `tests/make_synth_module.py`, a synthetic NSO-format module
with no Nintendo code or data.

## Install

```sh
cmake --install build --prefix /usr/local
```

The install target installs both executables, the desktop entry and the
documentation. A Fedora Asahi Remix RPM builds with:

```sh
packaging/build_rpm.sh                 # platform + launcher
packaging/build_rpm.sh <title-id>      # a host for that profile too
```

It is a local package, not a signed release repository.

## Environment switches

| Variable | Meaning |
|---|---|
| `NX_LOG=0..3` | Log level (error, warn, info, debug) |
| `NX_VK_DEVICE=<text>` | Select a Vulkan device by name substring |
| `NX_VK_VALIDATION=1` | Enable `VK_LAYER_KHRONOS_validation` when installed |
| `NX_VK_ALLOW_CPU=1` | Allow llvmpipe for diagnostics (not a supported game path) |
| `NX_OSD=0` | Disable the top-right performance overlay (FPS, CPU%, GPU%, memory) in the Linux window |
| `DM_PRESENT_UPSCALE=off\|nearest\|bicubic\|fsr1` | Present-path spatial upscaler in the Linux window (default `off`, bilinear; read live) |
| `DM_PRESENT_SHARPNESS=<stops>` | FSR 1 RCAS sharpness (0 strongest, default 0.25, larger softer; used with `fsr1`) |
| `DM_UPSCALER=game\|linear\|fsr1\|probe` | Replaces a profile-named NDSR tensor-network upscaler stage on the Linux NVN replay with a bilinear scale, AMD FSR 1, or logs the stage and keeps the network (`metalfx` warns and keeps the network) |
| `DM_UPSCALER_SHARPNESS=<stops>` | Game FSR 1 RCAS sharpness for `DM_UPSCALER=fsr1` (0 strongest, default 0.25, up to 8) |
| `DM_UPSCALER_KEYS=<keys>` | Diagnostic comma-separated 16-digit shader keys replacing the profile's `DM_GAME_UPSCALER_KEYS` for `DM_UPSCALER=probe\|linear\|fsr1` |
| `SDL_VIDEODRIVER=dummy` | Headless front end |
| `DM_GAME` / `GAME` | Profile selection for the legacy tools |
| `DM_NVN_*`, `DM_*` | Existing host diagnostic switches, where the corresponding service is linked |

## Apple-only code removed; one helper remains

- `scripts/nsp_build.py` is gone. The shared extraction, rewrite, profile-derivation and shader-split core lives in `scripts/nsp_build.py`, which `scripts/build_asahi_from_nsp.py` imports; the `ios`/`mac`/`mac-app` command paths, the Mac-host capture/heap-check boots and the IPA/app packaging left with the file. `dm/gfx/tools/pso_offline.py` (Metal pipeline archives via `metal-tt`) went with them; the Linux runtime builds Vulkan pipeline caches through `src/graphics/vulkan/nx_vk.c`.
- `dm/gfx/tools/dmsh_pull.metal` remains: it is an MSL vertex-fetch helper that the Linux shader tool reads through `dmsh_pull.py` and converts to SPIR-V with SPIRV-Cross, and it is part of the shader-chain digest (`dmsh_chain.py`). Removing it means rewriting the pulling-vertex-input fetch in another shader dialect and regenerating every profile's shader caches.

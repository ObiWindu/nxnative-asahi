# Performance bottleneck analysis — Asahi Linux

Date: 2026-12-17. Scope: current working tree of `nxnative-asahi` (HEAD
`32194642a` plus the uncommitted NVN/Vulkan changes present at the time of the
analysis), tested with **The Legend of Zelda: Breath of the Wild**
(`01007EF00011E000`) on the reference Apple M2 Pro / Fedora Asahi Remix machine.

This supersedes the earlier static review that was in this file: several items
it listed have since been implemented (hash framebuffer cache, 64 pipeline
variants, push descriptors, generation-stamped staging caches, deferred
clears, the compute-write union/memo and barrier keep), and the numbers and
line references now come from actual BotW runs and profiles.

The analysis itself changed no source code. The fixes implemented afterwards
and their validation are recorded in §9; the baseline measurements and
artifacts remain in
`games/The_Legend_of_Zelda_BotW/01007EF00011E000_build/bench/20261217-analysis/`
and `/tmp/opencode/prof/` (host profile).

---

## 1. Environment and method

| Item | Value |
|---|---|
| Machine | Apple M2 Pro (G14S B1), 12 cores: 8 performance cores (CPUs 4–11, 3.26 GHz max) and 4 efficiency cores (CPUs 0–3, 2.42 GHz max), 16 GiB unified memory |
| OS / kernel | Fedora Asahi Remix 44, `7.3.4-401.asahi.fc44.aarch64+16k` |
| GPU / Vulkan | Honeykrisp Mesa **26.3.2** (`libvulkan_asahi.so`), API 1.4.363 |
| Instrumentation | `dm/tools/prof_report.py` over `NX_PROF_SAMPLE` (`nx_sampler.c`, 1000 Hz CPU-time SIGPROF samples), `NX_VK_PROF=1` per-submission counters, `DM_NVN_TSV` per-frame rows, `scripts/frame_time_analyzer.py` |
| Game build | 1.5.0 (`v720896`), profile copy in `01007EF00011E000_build/game/`, docked 1600×900 internal, 1920×1080 output, `nvn_aniso 8`, `fps_target 60` |
| Route | `zora-pan` from `dm/games/01007EF00011E000/bench.tsv`: Zora's Domain save; 45 s window after load; standing 10 s, camera right + walk, camera left + walk, camera right. 55 s timing window, 102 s run. |
| Front end | headless (`scripts/bench.py --headless`, `SDL_VIDEODRIVER=dummy`, dummy audio). There is no compositor/Vulkan swapchain in these runs. Windowed/present cost is therefore not included; the game's present path itself still submits and waits (`mtl_present_locked`). |

Runs made for this report:

1. **Release, default frame step (unpinned)** — `release-ab/base-1`:
   `bench.py --route zora-pan --runs 1 --headless --variant base:`.
2. **Release, free-run (`DM_FPS_HOLD=off`), unpinned** —
   `release-ab/free-1`.
3. **Release, free-run + `NX_VK_PROF=1`** — `prof-zora/base-1`; 1 run.
   Profiling adds per-submission/per-op timers and log lines (about 10 % FPS
   cost versus unprofiled), so absolute frame times here are inflated; use the
   relative breakdown and hardware counters.
4. **Sampling profile** — built `RelWithDebInfo` (`-O2 -g
   -fno-omit-frame-pointer`) in `/tmp/opencode/prof-build`, run with
   `DM_FPS_HOLD=off`, `NX_PROF_SAMPLE=/tmp/opencode/prof/zora.bin:1000`;
   output `sample-zora/base-1`; 53,405 samples from the single sampled thread
   `NVN queue replay`.
5. **CPU-affinity experiment** — same route with the whole host restricted to
   the 8 performance cores (`taskset -c 4-11`), default and free-run; see §4.
   (No E-core-only run was made; the P-core result was compared against the
   unpinned runs above.) Artifacts: `pinned-ab/`.

The 55 s window is dominated by standing/walking in the first half and the
three camera pans in the second; heavy pan segments draw 4.8–5.9 k draws/frame
against ~3.6 k while standing. Session-to-session variance was several FPS
(see §3.1), so single runs are only indicative and all A/B conclusions below
were checked against the per-frame work counters.

---

## 2. Executive summary

The frame is **replay-thread CPU bound**, not fill bound, in the measured
route:

- On average the replay thread spends **~61 %** of its CPU in the Vulkan
  driver/kernel submit path (`43.9 %` in `ioctl` inside `drmIoctl` +
  `17.2 %` in `libvulkan_asahi.so` user-space), and **~33 %** in host replay
  code (the rest in libc copy/allocation/locks).
- The driver submits **one hardware command per `DRM_IOCTL_ASAHI_SUBMIT`**
  (Honeykrisp's default `max_commands_per_submit() == 1`). A frame records
  ~158 render passes plus ~88 compute/transfer/query streams = **~245 submits
  per frame**; the `vkQueueSubmit` call alone measures **3.8–3.9 ms/frame**
  wall time in the profiled run. This is the single largest cost, and it is
  substantially outside the host's direct control.
- The largest host-side costs are per-draw recording:
  - descriptor resolve/build **1.9 ms/frame** in the profiled run;
  - emit including `vkCmdDrawIndexed`/state/push descriptors **4.2 ms/frame**;
  - the **compute-write overlap machinery** (`compute_prepare_draw`: every
    binding of every draw re-proved disjoint from pending compute writes):
    **~8.5 % inclusive / ~10 % self of sampled replay CPU (~1.2 ms/frame of
    ~14.1 ms)**;
  - `index_extrema` on every indexed draw: **~2.2 % (~0.3 ms/frame)** — even
    though in BotW **0 KB of index or vertex data is staged** because all
    buffers resolve to the zero-copy placed guest heap (`idx_kb = vtx_kb = 0`);
  - per-draw `state_hash` and vertex-input format/stream scans: **~1.5 %** of
    sampled CPU;
  - **2.4 %** in `memcpy`, 78 % of it inside `mtl_exec` replaying state/binding
    records; **~0.8 %** in always-on profiling/instrumentation call overhead and
    hot-path `getenv("NX_VK_PASSLOG")` calls.
- GPU work is close behind: **13.35 ms mean, 12.7 ms p50, 17.66 ms p90,
  19.67 ms p99** of GPU busy time in the profiled run. Optimising replay CPU
  alone will make GPU the wall on the heavy pan frames; both need attention.
  The GPU work includes **21.1 attachment-feedback snapshot copies/frame
  (63.0 MB/frame)** and **157.7 render passes/frame** (pass area 52.9 MP/frame).
- **Frame pacing collapses when replay work misses the 16.7 ms budget.** In
  the unpinned default run the frame step entered hold 2 (33.3 ms frames,
  30 fps) and hold 3 (50 ms), ending at **33.5 FPS** for the window with
  p50 33.18 ms and p95 49.96 ms, although free-run of the same host ran at
  **50.1 FPS** (p50 19.67 ms) later in the same session. Re-running the whole
  host restricted to the 8 performance cores (`taskset -c 4-11`) gave
  **46.8 FPS** default (p50 16.93 ms) and **58.4 FPS** free-run (p50 16.68 ms,
  p95 20.77 ms), with replay CPU per frame dropping from ~14–16 ms to
  ~11.6–12.4 ms at the same draw counts. On Linux
  `pthread_set_qos_class_self_np` is a no-op
  (`src/horizon/compat/pthread/qos.h:4`), the replay thread has no
  priority/affinity, and `schedutil` lowers clock when hold 2 reduces load;
  this is both a direct E-core/frequency penalty and a feedback loop into the
  30 fps hold (§4).
- **Instrumentation gaps hide GPU and pipeline costs on Linux.** `mtl_gpu_ms`,
  `mtl_gpu_span`, `mtl_create_stats`, `mtl_bw`, `mtl_upload_*`,
  `mtl_pkg_stats` and the instruction/cycle counters are stubs returning zero;
  `@gpu_ms` and most `@*` columns are empty in `DM_NVN_TSV`, `[longframe]`
  reports "new pipelines 0" even when `NX_VK_PROF` shows 6–20 Vulkan pipelines
  created, and BotW's timestamp reports are written with CPU `guest_ns()`
  rather than real GPU segment timestamps. This prevents the game's own GPU
  time path/dynamic resolution and the host's GPU-aware frame step from seeing
  real GPU cost on this port.

### Ranked findings

| Rank | Finding | Evidence (profiled run unless stated) | Est. replay saving / impact | Risk / effort |
|---|---|---|---|---|
| 1 | Driver/kernel submit path: one DRM command per submit | 61 % of sampled CPU in driver+ioctl; ~245 streams/frame; `vkQueueSubmit` 3.84 ms/frame | largest; driver/Mesa-side batching, host pass reduction | high / Mesa/kernel |
| 2 | Render-pass/stream count (157.7 passes; 104 target closes, 13 feedback closes, 7.5 layout, 5.8 clear, 6 dispatch) | pass table below; GPU 13.3 ms mean, 17.7 p90 | each removed stream ~25–30 µs kernel + recording; pass coalescing/feedback/snapshot reduction | medium-high / medium |
| 3 | Compute-write overlap checks per draw | 8.5 % inclusive, ~1.2 ms/frame | up to ~0.8–1.1 ms/frame | low-medium |
| 4 | Per-draw descriptor/emit CPU | desc 1.91 ms; emit 4.21 ms; `vkCmdDrawIndexed` 2.09 ms; `state_hash` 0.92 % self | ~1.5–2.5 ms combined from cache/state/descriptor changes | medium |
| 5 | `index_extrema` on placed index buffers | 2.23 % self (~0.31 ms); `vtx_kb = idx_kb = 0` | ~0.3 ms/frame | very low |
| 6 | Frame-step / CPU placement on Linux | unpinned default 33.5 FPS (hold 2/3), free-run 50.1; pinned to P-cores default 46.8 / free-run 58.4 FPS (replay CPU 14–16 → 11.6–12.4 ms) | large: avoids E-core placement and frequency feedback; remaining pan frames still miss 16.7 ms | low for affinity/nice; verify policy |
| 7 | Pipeline creation hitches (cold variants) | 64-variant cache works (evictions 0), but 6–20 creations in a frame: pipeline bucket 48 ms at frame 4247, 5.1 ms at 3120, 4.4 ms at 2988 | eliminates p95/p99 spikes; async/prewarm | medium |
| 8 | Texture/view/framebuffer slow paths | 1,000 fast-path misses/frame (540 no-view, 437 feedback); `texid_image` 1.16 % self; `fb_cache_drop_view` 0.25 %; `tv_hash_of` 0.42 %; slow path takes `g_mu` | ~0.2–0.4 ms/frame | low-medium |
| 9 | Retire/free and allocation churn | `free` bucket 0.83 ms/frame; `_int_malloc` 0.55 %; hitches on 270–390 ms frames in earlier runs | ~0.2–0.4 ms/frame | low-medium |
| 10 | Hot-path instrumentation and env lookups | `prof_start/add` + `getenv` ~0.8–1.2 % self in an unprofiled run | ~0.1–0.2 ms/frame | very low |
| 11 | Lock/serialisation architecture (`g_sub_mu`, `g_replay_mu`, `g_mu`) | replay thread holds `g_sub_mu`/`g_replay_mu` for a whole submission; guest submit/release calls block on them | hidden guest-thread stalls; overlap opportunity | medium-high |
| 12 | General memory write tracking (`nx_mem.c`) | BotW: 0 write-protection faults/unprotected pages (not a BotW cost) | inactive for BotW; relevant to other titles | low priority here |

---

## 3. Measured results for BotW

### 3.1 Frame-time and pacing

`scripts/frame_time_analyzer.py` on the 45–100 s window (exported to CSV):

| Run | Avg FPS | p50 ms | p90 ms | p95 ms | p99 ms | 1 % low FPS | max ms | game speed | `[RED]` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Release default, unpinned (`release-ab/base-1`) | 33.53 | 33.181 | 35.011 | 49.963 | 50.677 | 17.87 | 82.92 | 0.994 | 0 |
| Release default, P-cores pinned (`pinned-ab/pinned-1`) | 46.76 | 16.928 | 33.423 | 33.691 | 34.186 | 28.43 | 41.45 | 1.000 | 0 |
| Release free-run (`DM_FPS_HOLD=off`), unpinned (`release-ab/free-1`) | 50.12 | 19.672 | 23.374 | 24.830 | 27.984 | 29.60 | 65.33 | 0.999 | 0 |
| Release free-run, P-cores pinned (`pinned-ab/pinned-free-1`) | 58.42 | 16.676 | 19.709 | 20.767 | 23.104 | 38.88 | 35.26 | 1.001 | 0 |
| Release free-run, sampling host (`sample-zora/base-1`) | 54.49 | 17.539 | 21.444 | 22.358 | 28.470 | 22.54 | 270.88 | 1.000 | 0 |
| Profiled free-run (`NX_VK_PROF=1`, `prof-zora/base-1`) | 49.3 | 19.57 | 24.45 | 26.32 | 30.81 | — | 69.56 | 0.994 | 0 |
| Earlier same-day release runs (context) | 55.2 / 51.8 / 56.2 | 16.71 / 18.36 / 17.05 | — | 22.7 / 23.96 / 22.11 | 51.94 / 31.15 / 27.33 | — | 385.9 / 234.3 / 164.1 | 1.001 / 1.000 / 0.999 | 0 |

The run-to-run spread in free-run FPS (50–56 FPS) is larger than the effect of
most individual host changes; a 15–20 % difference in background/scheduling or
which CPU core the replay thread gets changes the result by several FPS. The
sampling-run 270.9 ms frame at 62.94 s had only 11.2 ms of submit+present and
10.97 ms of replay CPU, but 293.5 ms of total process CPU; it was not a replay
code path and did not reproduce in the profiled run (max 69.6 ms). Treat it as
a host/guest scheduling or system outlier, not a renderer bottleneck.

Per-frame timing columns from the free-run release and profiled runs
(ms, window mean / p50 / p90 / p95 / p99):

| Metric | Release free-run | Profiled free-run |
|---|---|---|
| `@frame_ms` | 19.95 / 19.67 / 23.37 / 24.83 / 27.98 | 20.30 / 19.57 / 24.45 / 26.31 / 30.80 |
| `@work_ms` | 19.89 / 19.61 / 23.30 / 24.76 / 27.89 | 20.26 / 19.53 / 24.40 / 26.24 / 30.71 |
| `@nvn_ms` (submit+present) | 16.11 / 15.97 / 18.85 / 20.16 / 23.39 | 16.85 / 16.22 / 20.23 / 21.66 / 25.43 |
| `@sub_wall_ms` | 16.11 / 15.97 / 18.85 / 20.15 / 23.39 | 16.85 / 16.21 / 20.23 / 21.66 / 25.42 |
| `@sub_cpu_ms` | 15.73 / 15.66 / 18.43 / 19.58 / 21.73 | 16.48 / 15.93 / 19.76 / 21.03 / 24.43 |
| `@cpu_ms` (present-thread CPU) | 2.16 / 2.26 / 3.16 / 3.32 / 3.49 | 1.36 / 0.71 / 2.68 / 2.86 / 3.18 |
| `@proc_cpu_ms` (all threads) | 34.54 / 33.59 / 43.07 / 47.88 / 60.56 | 31.72 / 30.43 / 41.48 / 45.24 / 55.62 |
| `@wait_ms` (acquire pacing wait) | 0.41 / 0 / 0.33 / 1.58 / 10.97 | 0.01 / 0 / 0 / 0 / 0.35 |
| `@sync_ms` (`nvnSyncWait`) | 0.79 / 0.43 / 2.09 / 2.60 / 3.82 | 0.78 / 0.70 / 1.86 / 2.12 / 2.60 |
| `@draws` | 4686 / 4708 / 5796 / 5861 / 5871 | 4099 / 4006 / 4734 / 4971 / 5413 |
| `@passes` | 159.9 / 147 / 231 / 276 / 282 | 157.7 / 144 / 229 / 275 / 282 |

Interpretation: the replay thread does 14–16 ms of CPU in a typical frame
against a 16.7 ms budget, before counting the game's own threading and waits.
In the free run, pan seconds (55–60 s) have 43–48 FPS and 20–23 ms frames with
3.9–5.1 k draws; standing seconds (48–54 s) run at 53–60 FPS and 16–18 ms
frames with ~3.6 k draws. Every extra draw costs ~2–2.5 µs of replay
CPU (descriptor+emit+driver submission), and each extra render pass costs its
driver stream. This is a per-draw/per-pass CPU limit, not a fill-rate limit:
the earlier render-scale experiment (0.75 / 0.5) did not recover the frame.

Default pacing behaviour: `release-ab/base-1` logged 16 hold transitions in
~100 s (`hold 1 → 2 vsyncs ... 3 late frames`, `hold 1 → 3`, failed probes),
with `held 1/2/3`: mixed across the run; p50 frame 33.18 ms = hold 2.
When free-run work is ~19–21 ms/frame, the first heavy pan raises the hold to
2; the 33 ms period gives the frame slack, then probes back to hold 1 fail,
leaving the game at 30 fps for long stretches. This is the mechanism by which a
1–2 ms replay regression becomes a 30 FPS lock instead of a ~55 vs ~60 FPS
difference. It also means **any host change must be tested at default frame
step and checked for the hold state, not just free-run FPS**.

### 3.2 Where the replay thread's CPU goes (sampling, free-run)

53,405 samples from `NVN queue replay` over the 45–100 s window:

| Owner | Self samples | Share |
|---|---:|---:|
| `libc.so` — total | 26,677 | 49.95 % |
| — of which `ioctl` (inside `drmIoctl`) | 23,428 | **43.87 %** |
| — other libc (`memcpy` 2.44 %, malloc/free/calloc ~0.6 %, `memcmp` 0.44 %, `memset` 0.25 %, `getenv` 0.41 %, mutex/syscall/qsort etc.) | 3,249 | 6.08 % |
| `libvulkan_asahi.so` user-space (inside `vkCmd*`, `vkQueueSubmit`, descriptor/pipeline bookkeeping, etc.) | 9,182 | **17.19 %** |
| Host executable (`nvn_vk.c`, `nvn_vk_draw.inc`, `nvn_tex.c`, `hle_nvn.c`, etc.) | 17,420 | **32.62 %** |
| Vulkan loader / libdrm / vdso / zstd / other | ~126 | 0.24 % |

Top host self functions (percent of all 53,405 samples; a shared function
counts its inlined instructions under its name):

| Self % | Symbol | Notes |
|---:|---|---|
| 43.87 | `ioctl` | `DRM_IOCTL_ASAHI_SUBMIT`, one hardware command per call |
| 7.12 | `nvkd_draw_common` | top-level self of the draw routine |
| 3.72 | `compute_write_overlaps` | per-binding overlap query (incl. memo hash) |
| 2.44 | `__memcpy_generic` | 78 % called from `mtl_exec` (state/binding record replay), rest texture copies/staging |
| 2.23 | `index_extrema` | min/max scan of every indexed draw |
| 1.54 | `compute_bindings_overlap` | 5 stages × 16 UBO/SSBO slot loop per draw |
| 1.44 | `add_write` | descriptor write assembly |
| 1.18 | `mtl_exec` | op dispatch/state copy |
| 1.16 | `texid_image` | texture-id resolve |
| 1.01 | `compute_spans_overlap` | binary search of merged pending-write spans |
| 0.94 | `compute_write_overlaps_slow` | memo miss path |
| 0.92 | `state_hash` | per-draw pipeline key hash |
| 0.89 | `placed_pool_find` | placed-heap address lookup (also 0.16 in `vld1q_u16` / 0.16 NEON) |
| 0.86 | `compute_vertex_source` | compute-written vertex source lookup |
| 0.67 | `sample_write_overlaps` | pending sample report range check |
| 0.57 | `fmt_of` | NVN format table scan |
| 0.55 | `_int_malloc` | allocator |
| 0.49 | `tex_find_locked` | texture serial hash lookup |
| 0.44 | `__memcmpeq` | descriptor/state compares |
| 0.43 / 0.37 | `prof_add` / `prof_start` | always-on profiling helpers even with `NX_VK_PROF=0` |
| 0.42 | `tv_hash_of` | view-cache hash |
| 0.41 | `__GI_getenv` | hot `NX_VK_PASSLOG`/`NX_VK_GPU_TIME` lookups |
| 0.39 | `nvn_sparse_gen` | sparse-pool generation atomic called per overlap query |
| 0.37 | `cached_view` | view cache lookup/create |
| 0.32 | `staging_cache_invalidate_range` | SSBO invalidation |
| 0.31 | `pvk_pipeline` | pipeline lookup/hash |
| 0.30 | `nvn_image_use_add` | duplicate image scan per draw |
| 0.29 | `compute_texture_ranges_changed` | per-draw texture generation early-out |
| 0.25 | `fb_cache_drop_view` | 256-entry scan on view destroy |
| 0.16 | `cw_memo_enabled` | function call + cached static guard per overlap query |
| 0.18 | `nvkd_dispatch` | compute path |

Feature roll-ups from the sample:

- **Driver + kernel submit path**: `ioctl` 43.87 + `libvulkan_asahi` 17.19 =
  **61.06 %** of replay CPU. (The `mtl_exec` call frame is where 20,545 of the
  23,428 ioctl samples return.)
- **Compute-write overlap family**: `compute_write_overlaps` 3.72 +
  `compute_bindings_overlap` 1.54 + `compute_spans_overlap` 1.01 +
  `compute_write_overlaps_slow` 0.94 + `compute_vertex_source` 0.86 +
  `sample_write_overlaps` 0.67 + `nvn_sparse_gen` 0.39 +
  `compute_texture_ranges_changed` 0.29 + `compute_prepare_draw` 0.23 +
  `compute_spans_refresh` 0.19 + `cw_memo_enabled` 0.16 ≈ **10.0 % self**,
  with inclusive `compute_prepare_draw` 8.5 % of samples.
- **Index-extrema**: `index_extrema` 2.23 + NEON inline 0.16 ≈ **2.4 %**.
- **Profile/env instrumentation**: `prof_start` 0.37 + `prof_add` 0.43 +
  `getenv` 0.41 ≈ **1.2 %** self (0.17 ms/frame at 14.1 ms replay CPU).
- **Copy/allocation/locks**: `memcpy` 2.44, malloc/free/calloc ~0.64,
  mutex lock/unlock ~0.27, `memcmp` 0.44, `memset` 0.25.

### 3.3 Per-submission profile breakdown (`NX_VK_PROF=1`)

Window: 2,709 submissions, 55 s, 49.3 FPS (profiled; instrument adds clocks and
log I/O). Values are ms per frame, mean (p50 / p90 / p99) unless noted.

| Bucket | Mean | Distribution |
|---|---:|---|
| Total recorded ops / frame | 27,855 | `op_total` 14.37 ms mean (p50 13.80, p90 17.10, p99 22.20) |
| Draw op (`OP_DRAW_IDX`) | 4,099 calls, **10.06 ms** | includes descriptor, emit and draw driver calls |
| `PROF_DESC` (descriptor resolve/build) | **1.910** | p50 1.80, p90 2.30, p99 3.42 |
| `PROF_EMIT` | **4.207** | p50 4.09, p90 4.94, p99 5.70 |
| — `vkCmdDrawIndexed` (`e_draw`) | **2.093** | 4,099 calls, ~0.51 µs each |
| — pipeline bind (`e_pipe`) | 0.302 | 932 binds |
| — push descriptors (`e_dpush`) | 0.219 | 3,700 pushes (10,575 writes; 32,532 writes skipped by the diff cache) |
| — descriptor diff (`e_diff`) | 0.094 | |
| — bind vertex buffers (`e_vbuf`) | 0.066 | 1,505 binds |
| — bind index buffer (`e_ibuf`) | 0.077 | 2,672 binds |
| — viewport/scissor/blend/depth-bias/line-width/stencil | ~0.33 total | 158 viewport, 158 scissor, 165 blend, 163 depth-bias, 158 line-width calls |
| — image-use barriers (`e_img`) | 0.087 | 10,466 uses |
| `PROF_CMD2` ("tail" incl. emit and idx/vtx) | 5.936 | p50 5.79, p99 7.94 |
| — `PROF_IDX` | 0.582 | |
| — `PROF_VTX` | 0.128 | |
| `PROF_TEX` / `PROF_VIEW` / `PROF_SAMP` | 0.420 / 0.060 / 0.155 | 11,587 texture lookups/frame (10,587 hits) |
| `PROF_PIPELINE` | 0.268 | p99 1.48, max 47.98 (pipeline creation frame) |
| `PROF_STAGES` | 0.187 | p99 3.47, max 19.02 |
| `PROF_HBUF` | 0.106 | |
| `PROF_FB` | 0.231 | |
| `PROF_UPLOAD` | 0.043 | p99 0.93 |
| `PROF_SUBMIT` (includes `vkQueueSubmit`) | **3.928** | p50 3.70, p90 5.37, p99 7.34; `op_queue` alone 3.84 |
| `PROF_FREE` (retire old batch, destroy objects, fences) | 0.830 | p50 0.57, p90 1.64, p99 2.09 |
| Draw op uncounted remainder | ~1.7 | RT state, `compute_prepare_draw`, profiler overhead |

Note: the profiled draw op (`10.06 ms`) is ~70 % of the replay thread's
`op_total` (14.37 ms). The per-draw explicit buckets sum to ~8.2 ms; the
remainder is the overlap check, render-target/pass state, and the profiler's
own 50+ `clock_gettime` calls per draw.

Pass / stream counters:

| Metric | Mean | p50 / p90 / p99 |
|---|---:|---|
| Draws / frame | 4,099 | 4,006 / 4,734 / 5,413 (max 5,791) |
| Dispatches / frame | 29.8 | 29 / 34 / 35 |
| Submissions (`batches`) / frame | 13.43 | 13 / 15 / 17 (max 18) |
| Early submits / frame | 12.43 | 12 / 14 / 16; 3.20 ms wall total |
| Present submit / frame | 1 | 0.64 ms wall; 2.64 fence waits, 1.97 ms |
| GPU busy time / frame (ms) | **13.346** | 12.70 / 17.66 / 19.67 (max 24.86) |
| Render passes / frame | **157.7** | 144 / 229 / 275 (max 302) |
| Pass area / frame | 52.87 MP | 52.37 / 57.80 / 67.72 |
| Barriers (request / open pass) / frame | 245.5 | masks: `0x12` 151.5/147.6, `0xff` 48.2/47.1, `0x20` 29.8/6.1, `0x1` 7.1/0.2 |
| Pass closes by reason | 157.7 total | target **103.8**, submit 13.0, dispatch 6.05, shaderbar 3.77, clear 5.84, feedback **13.15**, upload 1.00, layout **7.48**, readback 1.00, counter 2.60 |
| Draws per pass | — | 0:0, **1–4: 135.4**, 5–16: 6.9, 17–64: 6.2, 65–256: 5.3, 257+: 3.9 |
| Pass sizes | — | 1600×900=20, 800×450=18, 100×56=12, 8×8=9, 16×16=8, 400×225=7, 896×896=7, 200×112=7, 160×90=4, 80×45=4, 40×22=4, 256×256=3 |
| Clears / frame | colour 9.30, depth 9.61 | deferred colour push 8.30 / hit 7.30; depth push 9.61 / hit 0 / flushed 10.61; clear closes 5.84 |
| Attachment-feedback snapshot copies | **21.14 copies, 63.0 MB** | closes passes 13.15 times/frame |
| Staging (all `hbuf` copies) | 1,648 calls, 1,619 KB | 1.5 "large" calls; `ubo` 192.6 KB (184.9 KB extent-limited), `c1` 0 KB, `drv` 2.5 KB, `idx` 0 KB, `vtx` 0 KB |
| Compute output dispatches | 29.8 (all deferred) | 59.7 KB copyback/frame |
| GPU vertex bindings (compute sources) | 217 | |
| Samples-passed reports | 2.40 | 0 unknown render conditions; 2.60 counter pass closes |
| Texture fast path | 10,587 hits / 1,000 misses per frame | misses: no-view 540.1, feedback 436.9, no-entry 19.4, retired 3.0, stale 0.25, epoch 0.14 |
| Images (cumulative live/created) | 1,594 live; 2,872 created / 1,278 freed over run | ~0.5 created / 0.25 freed per frame thanks to `img_pool` |
| Graphics pipelines | 0.256 created/frame; 0 evicted | p99 7, max 39 in a frame; see hitch detail below |
| Flushes (`sub_flush` mid-frame) | 0.004/frame | 0.014 ms/frame mean; rare in this route |

Heavy pan segments (per-second summary from the profiled run):

| Second | FPS | frame p50 | wall p50 | CPU p50 | draws p50 | passes p50 | GPU ms | notes |
|---:|---:|---:|---:|---:|---:|---:|---:|---|
| 45–54 | 53–56 | 18.2–18.8 | 14.8–15.7 | 14.6–15.4 | 3,633–3,708 | 153–156 | 13.0–13.2 | standing / early walk |
| 55 | 41 | 24.4 | 21.2 | 19.4 | 3,988 | 164 | 14.3 | camera pan starts |
| 56 | 38 | 26.3 | 22.8 | 21.4 | 4,799 | 172 | 14.7 | pan, ~4.8 k draws |
| 57 | 39 | 25.4 | 22.1 | 21.2 | 5,006 | 167 | 15.2 | heaviest pan, 5 k draws |
| 58–60 | 41–45 | 22.3–24.0 | 19.1–20.1 | 18.6–19.8 | 4,013–4,777 | 163–167 | 14.2–14.3 | walk/pan |
| 61–65 | 46–49 | 20.5–21.5 | 17.4–18.2 | 17.4–17.7 | 4,235–4,690 | 158–167 | 13.6–14.2 | recovery |
| 66–71 | 35–43 | 23.3–29.0 | 19.6–23.6 | 19.1–22.9 | 4,311–4,874 | 166–189 | 13.7–15.3 | second heavy pan |
| 72–94 | 46–56 | 17.8–21.8 | 14.6–17.9 | 14.4–17.6 | 3,917–4,607 | 143–170 | 12.4–14.1 | lighter traversal |
| 95–99 | 45–50 | 20.2–22.0 | 16.8–18.4 | 16.6–18.1 | ~3,965 | 143–147 | 12.5–12.7 | outro |

Frame-to-frame correlation in this run: `draws`↔`sub_cpu` 0.60,
`passes`↔`submit` 0.83, `emit`↔`draws` 0.95, `desc`↔`draws` 0.71; `gpu`↔
`frame_ms` only 0.17 on average (GPU is largely overlapped by recording until
the pan's extra draws and passes push CPU over budget).

Pipeline creation hitches are visible despite `evicted = 0`: the worst frame
in the profiled window was frame 4247 at 82.95 s: 69.6 ms frame, 63.7 ms
submit CPU, **48.0 ms in `PROF_PIPELINE` with 6 new graphics pipelines**
(`pipe_created = 6`), plus 4.3 ms early submits. Frame 3120 (58.52 s) had
41.8 ms frame, 5.1 ms pipeline, 20 new pipelines; frame 2988 had 19 new
pipelines and 4.4 ms; frame 3625 had 17 and 3.1 ms; frame 3122 had 15 and
3.1 ms. The 64-variant cache prevents eviction churn, but first-use variant
compilation still produces visible 30–70 ms frames in a cold-cache run (these
runs started from a fresh temp pipeline cache each run).

---

## 4. CPU placement, QoS and frame pacing (Linux-specific)

On macOS/iOS, the replay thread and guest threads are marked with QoS classes
(`pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0)` in
`dm/gfx/nvn/nvn_queue.inc:132`, `dm/host/hle_thread.c:431`,
`dm/host/hle_sdk16.c:657`, etc.). On Linux:

- `src/horizon/compat/pthread/qos.h:4` implements
  `pthread_set_qos_class_self_np` as a no-op returning 0; `pthread_get_qos_class_np`
  always returns `QOS_CLASS_DEFAULT`.
- `hle_nvn.c` `rt_on()` returns 0 under `__linux__` (Mach time-constraint
  policies are unavailable); `thread_selfcounts` in
  `src/platform/linux/nx_host_stubs.c:24` returns zeros, so `@sub_instr`,
  cycles and `system_time` are always zero.
- The queue replay thread, guest main/render threads and 40 game worker
  threads all run with default CFS priority and no affinity. The OS is free to
  schedule the single critical replay thread on an E-core (CPUs 0–3,
  2.4 GHz max) instead of a P-core (CPUs 4–11, 3.26 GHz max), and the game's
  spin/poll threads can preempt it.

- The consequence shows in the unpinned default run: with the same scene/draw
  counts, the replay thread's measured CPU time per frame was ~12.7 ms p50 in
  pinned free-run / 14–16 ms in unpinned free-run, but ~20–21 ms while frame
  step was at hold 2 in the unpinned default run. The frame step only raises
  the hold when work exceeds its budget, so a slow core placement or a clock
  drop can cause a feedback loop: slower on E-core / lower MHz → late → hold 2
  → lower load → scheduler/`schedutil` keeps the clock or placement low.

  Result: **pinned free-run 58.4 FPS, p50 16.68 ms, p95 20.77 ms, p99
  23.10 ms, 1 % low 38.88 FPS, max 35.26 ms, game speed 1.001; pinned default
  46.8 FPS, p50 16.93 ms, p90/p95 33.4/33.7 ms, p99 34.18 ms, 1 % low 28.43
  FPS, max 41.45 ms, game speed 1.000; both 0 `[RED]`.** The free-run replay
  thread's mean CPU time per frame (`@sub_cpu_ms`) drops from 15.73 ms
  (sampling host: 14.13 ms) to 12.97 ms, and the pinned default run drops from
  20.06 ms to 14.71 ms; the thread-policy windows show 11.6–12.4 ms replay CPU
  in pinned free-run versus 14.5–16.0 ms unpinned at comparable draw counts.
  The pinned default run now holds 60 fps in standing/light segments (p50 frame
  16.93 ms; e.g. 45–54 s, 64 s, 74–80 s, 90–99 s), but still falls to hold 2
  (~30 fps) during the heavy pans (56–60 s, 66–70 s, 84 s), because the
  remaining pan-time work is still over 16.7 ms and once the frame is held at
  2 vsyncs the lower duty cycle lets `schedutil` reduce frequency, lengthening
  replay CPU time per frame to ~20–21 ms.

Implications:

- A launcher/host policy that keeps the NVN replay thread (and ideally the
  main/acquire thread) on P-cores — or a small helper that sets affinity/nice
  at thread creation for Asahi Linux — is a low-risk, high-value change to
  test; it is not a renderer workaround, it restores the scheduling intent
  that macOS/iOS get from QoS. Do not pin all 40 worker threads to the 8
  P-cores without measurement; pin the critical host threads or use
  `sched_setaffinity` for the replay thread plus a sane nice value.
- Once replay CPU is under budget, the default frame step should hold 1 more
  reliably. The frame step log's `hold 1 held at 0.27` and failed probes are
  useful acceptance signals for any optimization.
- Even with perfect placement, the replay thread's work must fit (14–16 ms
  in typical frames) plus the game's main-thread gap; pan frames with 5 k
  draws reach 17–20 ms in the free run. The remaining host optimizations below
  are still required for sustained 60 fps in pan segments.

---

## 5. Detailed findings and code paths

Line references are to the current tree. Paths are relative to the repository
root.

### 5.1 Driver/kernel submit path (critical, ~61 % of replay CPU)

Source: `src/graphics/nvn/nvn_vk.c` `sub_submit()` at line 1020 (`vkQueueSubmit`
at ~1057), `sub_retire_oldest()` 1150, `sub_flush()` 1225; early submit in
`mtl_exec` `OP_SET_RT` at 4460-4480; `rp_cb()` 979; `nvn_queue.inc` queue
worker at 131-211.

- Honeykrisp/Asahi's submission UAPI path emits one hardware command per DRM
  ioctl (`max_commands_per_submit() == 1` unless `HK_PERFTEST=batch`). Every
  render pass, compute dispatch group, transfer clear/copy/upload, feedback
  snapshot copy, query reset/end and layout transition that ends up as a
  separate driver command costs one ioctl (~21–30 µs CPU each).
- Per frame in this route: 157.7 render passes + 21.1 feedback copies +
  ~9.3 colour/9.6 depth clears + 29.8 compute dispatches + uploads/readbacks/
  queries = **~245.5 driver stream requests** (`bar_total`); `vkQueueSubmit`
  measures **3.84 ms/frame** (mean 3.93 ms in `PROF_SUBMIT`), and `ioctl` is
  43.9 % of sampled replay CPU. `PROF_SUBMIT` is ~27 % of profiled replay time
  and the largest single bucket after the draw op.
- Existing mitigations in the tree work: early submit every 60 recorded ops at
  a render-target change (up to 16/frame, `NX_VK_EARLY_SUBMIT_OPS=60`)
  overlaps GPU work and recording; full passes are kept open across draws and
  across no-write barriers (`barrier_keep_enabled`, `NX_VK_BARRIER_KEEP=0`
  disables); deferred clears fold clear-only streams into the next pass
  (colour 7.3/8.3 hits; depth never rides because Honeykrisp applies zero
  depth on `LOAD_OP_CLEAR`, so depth takes transfer clears).
- Existing measurements in the BOTW note (not re-run here, from the earlier
  session) show that stock `HK_PERFTEST=batch` (up to 64 commands/ioctl)
  regresses 41.3 → 39.05 FPS on `zora-pan` because long ioctls delay the GPU
  while the kernel validates them; a patched driver cap of 2–8 commands was
  neutral (cap 8 42.68 vs 42.52 FPS over six runs; 3-pair A/B median 42.2 vs
  43.0) and caps 16/32/64 lose. Emulating small submits in the host (splitting
  to ~8 commands per `vkQueueSubmit`) made 35 submits/frame and lost (38.9 vs
  42.9 FPS). So host-level splitting is not the fix; the viable levers are
  fewer streams/passes or a driver-side batching + compression-flush fix.
- **Actionable host-side reductions**:
  1. Reduce pass/stream count. 135 of 158 passes contain only 1–4 draws and
     104 closes are target changes. The game's 20 full-res 1600×900 passes plus
     18 half-res 800×450 passes are the bulk of area; the many tiny 8×8–100×56
     passes are shadow/LUT/UI/utility passes. Before removing/merging anything,
     run `NX_VK_PASSLOG=1` or extend `PROF` pass logging for one frame to
     classify the 1–4 draw passes and target-change chains. Coalescing passes
     with the same attachments that are split by our own containers (feedback,
     layout, counter, dispatch, clear) is the first target.
  2. Reduce `cl_feedback` (13.15/frame) and `21.1` snapshot copies/63 MB per
     frame. `feedback_sample()` (`nvn_vk_draw.c:2257`) scans 64 snapshot
     slots per sampled binding and allocates/copies a full view range whenever
     a sampled texture overlaps a current attachment. The direct
     `VK_EXT_attachment_feedback_loop_layout` path was rejected earlier because
     Honeykrisp reads the tile being written this draw and the usage bit
     disables lossless compression; a safe exact-tile snapshot or a bulk
     copy of the affected region (rather than full view range) would be a GPU
     and stream win if semantics can be proven.
  3. Depth clears: 9.6/frame all flush via transfer clears because of the
     Honeykrisp `LOAD_OP_CLEAR` zero-depth bug; fixing/working around that in
     Mesa (or a valid clear path) would remove up to ~10 streams/frame. That is
     a driver-side fix; do not hand-roll a wrong load clear.
  4. Layout closes (7.5/frame) come from attachments not already in GENERAL
     (recycled images, newly created targets, feedback copies). Ensure all
     render-target layouts are transitioned once on allocation/recycle and
     keep feedback/copy paths from flipping the source layout extra times.
  5. Dynamic rendering (`VK_KHR_dynamic_rendering` is in the `wanted` extension
     list in `nx_vk.c:340` but the feature is not enabled and NVN does not use
     it yet) could remove `vkCreateRenderPass`/`vkCreateFramebuffer` objects
     and allow some in-pass operations, but it does not by itself remove the
     driver's per-pass command streams; treat it as secondary to pass/stream
     reduction and measure with `NX_VK_PROF`.

### 5.2 Per-draw descriptor build and emit (large host cost)

`nvkd_draw_common` (`src/graphics/nvn/nvn_vk_draw.inc:3262`) runs once per
draw (~4,099/frame). Profiled buckets:

- **Descriptor build**: `PROF_DESC` 1.91 ms/frame (~1.8 ms p50, 3.4 p99).
  The loop at 3684 walks every shader stage and binding (`sh->ndesc`), resolves
  UBO/SSBO/CBUF/texture/sampler/image bindings, copies uniform bytes into
  uploaded slices, builds `VkWriteDescriptorSet` arrays (`add_write` at 2905)
  and pushes 3,700 descriptor sets/frame (10,575 writes; 32,532 skipped by the
  `g_cur_desc` diff cache for a 75 % skip rate).
  Observed self hotspots: `add_write` 1.44 %, `texid_image` 1.16 %,
  `placed_pool_find` 0.89 %, `nvn_image_use_add` 0.30 %, `cached_view` 0.37 %,
  `tv_hash_of` 0.42 %, `sampler_get_cached` 0.19 %, `fmt_of` 0.57 %.
  `nvn_image_use_add` (2763) linear-scans the image-use list for every sampled
  image (10,466 uses/frame); use a small open-addressed set or a per-draw
  `serial→bit` stamp. `add_write` zeroes an entire `VkWriteDescriptorSet` and
  fills duplicate `VkDescriptorBufferInfo/ImageInfo` entries per write; the
  program's write count/cap is static per `prog_vk`, so pre-size and reuse
  descriptor templates per stage, and hoist `g_vk.caps.props.limits` reads out
  of the loop. Descriptor memoisation was already tried and rejected (5.6 %
  hit rate because BotW changes UBO addresses every draw), so optimise the
  constant factor, not a whole-draw memo.
- **Emit**: `PROF_EMIT` 4.21 ms/frame. Inside it `vkCmdDrawIndexed` alone is
  2.09 ms (~0.51 µs × 4,099) in the driver, plus pipeline binds 0.30 ms,
  push descriptors 0.22 ms, viewport/scissor/blend/depth-bias/line-width
  ~0.33 ms, vertex/index buffer binds 0.14 ms, image-use barriers 0.09 ms.
  The `g_cur_*` caches skip most state setters within a pass, but
  `nvkd_rp_close()` at 1820 resets `g_cur_pipe`, all `g_cur_*_valid` flags,
  `g_cur_vbuf_valid`, `g_cur_ibuf_valid` and the push-descriptor cache at
  **every render pass close**, even though Vulkan dynamic state and push
  descriptors are command-buffer state that persists across render-pass
  boundaries. Resetting them causes redundant first-of-pass binds: 1,505
  vertex-buffer binds, 2,672 index-buffer binds, 158 viewport/scissor/bind-pipe
  calls, 165 blend, 163 depth-bias, 158 line-width calls, and a lost
  push-descriptor diff across pass boundaries. Keep these caches across
  `EndRenderPass`/`BeginRenderPass` (invalidate only on command-buffer change,
  actual state change, or explicit need) and measure; expected ~0.2–0.4 ms.
- **`state_hash`** (906-951) is recomputed for every draw (`self 0.92 %`),
  iterating the vertex shader's input list and all 16 streams every draw, even
  though non-vertex state is cached in `g_cached_state_hash[]` behind
  `g_state_dirty`. Vertex attribute/stream records (`OP_BIND_VATTR`,
  `OP_BIND_VSTREAM` in `mtl_exec` 4493-4494) set `g_state_dirty=1` for *any*
  bind, and `state_hash` still loops `pv->sh[0].nvin` to mix attributes and
  streams on every call. Add a per-program cached hash (or a version counter
  for attribute/stream state increment only when content actually changes) so
  repeated draws with the same program and vertex layout cost one compare.
  Also cache the vertex-input `nvn_fmt_bpb`/stream-end calculation in
  `nvkd_draw_common` (4256), currently redone for every draw (`fmt_of 0.57 %`
  + `nvn_fmt_bpb` inclusive 0.62 %).
- **`index_extrema`** (3219) runs for every non-expanded indexed draw before
  the vertex-stream loop, scanning all indices with NEON to bound vertex
  staging (never reduced when the index cache hits across submissions because
  the index cache is per `g_staging_gen`; and in BotW **all vertex/index
  buffers are in the placed zero-copy heap**: `idx_kb = 0`, `vtx_kb = 0`,
  `placed_pool_find` hits). It costs 2.23 % self + 0.16 % NEON (~0.3 ms/frame)
  for no upload savings in this game. Defer the extrema computation until a
  stream actually misses `placed_pool_find` (compute `first/last` lazily after
  checking the used streams), or skip it entirely when all used streams are
  placed. For games that do stage vertices, keep the vectorised scan and
  consider caching by `(ibuf,count,itype)` with a content/dirty check.
- **`mtl_exec` state replay copies**: `memcpy` is 2.44 % of samples, with
  1,019/1,301 samples returning through `mtl_exec` (state/binding record
  copies: `OP_BIND_VATTR`, `OP_BIND_VSTREAM`, `OP_BIND_TEX/SAMP/IMG`,
  `OP_UPDATE_UB`, `OP_BIND_STATE`, etc.; 27,855 canonical ops/frame, of which
  6,873 are `OP_BIND_UBO_SMALL`). Consider deduplicating repeated identical
  state records on the recording side (or keeping a cheap content stamp) and
  avoiding copying large fixed arrays for unchanged state; `push const` copies
  256 bytes per record. Also check whether `OP_BIND_VATTR/VSTREAM` copies
  identical state every draw for the same mesh; if so, compare and skip.
- **Pipeline bind/state**: `pvk_pipeline` self 0.31 % (inclusive 1.24 %);
  only 932 pipeline binds for 4,099 draws, so the last-pipe fast path works,
  but resetting `g_cur_pipe` per pass adds ~158 binds. Pipeline variant array
  stays at 64 with zero evictions in this route; good.

### 5.3 Compute-write overlap checks (largest host-side item after emit)

`compute_prepare_draw()` (3068) is called for every draw. Because BotW keeps
compute outputs pending through most of a frame and has sample reports
pending, it does not take the early-out; it runs:

1. `compute_texture_ranges_changed()` (nvn_vk.c:660): checks sparse/template
   generations, normally early-outs; 0.29 % self.
2. `compute_bindings_overlap(0,5)` (3057): loops **5 stages × 16 UBO and 16
   SSBO slots = 160 slots per draw**, calling `compute_write_overlaps` for
   each non-zero one; 1.54 % self in the loop plus the overlap calls (3.72 %
   self, 6.5 % inclusive).
3. Index buffer and up to 16 vertex buffers per draw: `sample_write_overlaps`
   + `compute_write_overlaps` + `compute_vertex_source` when overlapping;
   `compute_vertex_source` walks the unsubmitted and submitted write lists and
   is 0.86 % self.
4. `compute_write_overlaps` (`nvn_vk.c:644`) hashes `(address, bytes, epoch,
   sample_gen, sparse_gen)` into a 512-entry `__thread` memo, calling
   `nvn_sparse_gen()` (0.39 % self) and `cw_memo_enabled()` (0.16 %) on every
   call; slow path 0.94 %, `compute_spans_overlap` 1.01 %, refresh 0.19 %.
   Inclusive `compute_prepare_draw` is 8.5 % of samples; actual self across the
   family is ~10 % (~1.4 ms/frame at 14.1 ms/replay thread).

Recommendation (highest host-side priority):

- Maintain a **per-binding overlap bitmap** rather than re-querying every
  bound slot per draw. The pending write set changes only when a dispatch,
  submission or retire changes `g_cw_epoch` (~55 times/frame). On epoch change,
  recompute a 160-bit mask (or per-stage 32-bit masks) for the current UBO/SSBO
  bindings once (160 binary searches × 55 ≈ 8.8 k queries/frame instead of
  ~16 k hashed queries/draw). When a bind op changes a slot, update just that
  slot's flag. If any flag is set, flush; otherwise `compute_bindings_overlap`
  is a few word loads. Keep the per-slot `address/size` cheap to re-query on
  bind.
- Treat index/vertex buffers the same way: compute per-vbuf/index overlap only
  when the vbuf state record or write-set epoch changes; for vertex buffers
  the `compute_vertex_source` result can also be cached by `(address,size,epoch)`.
- Inline `nvn_sparse_gen()` (or read the atomic once per draw epoch) and remove
  the `cw_memo_enabled()` call from the hot path (or make it a `static int` set
  at init). With a bitmap, the 512-entry hash memo is probably unnecessary;
  keep it only for the slow path if measurements need it.
- Cache `sample_write_overlaps`' range test per epoch too; reports are few
  (2.4/frame) but the function is called for every vbuf every draw (0.67 %).

Expected: ~0.8–1.1 ms/frame (roughly 5× reduction of the overlap family),
especially on pan frames where `compute_bindings_overlap` dominates.

### 5.4 Pipeline creation hitches

`pvk_pipeline` (1025) creates variants lazily on state/render-pass miss; 64
variants are retained (`GRAPHICS_PIPELINE_VARIANTS`, L500) and zero evictions
occurred, but cold first use still costs 1.5–48 ms per batch of new variants
in this route (6–20 created in individual frames, §3.3). The on-disk
`VkPipelineCache` is saved on graceful exit (`nvn-pipeline-cache.bin`), so warm
runs avoid most of this; our bench runs copy no cache (`bench.py` starts a
fresh scratch temp unless `--pipeline-cache` is passed), so this is a
first-run/update cost rather than a steady-state one. Still:

- Make pipeline compilation asynchronous (worker thread) or prewarm the
  profile's pipeline cache (like the revised pipeline archive/prewarm work for
  other platforms) so the first encounter of a shader/state pair does not stall
  the replay thread.
- If `VK_EXT_graphics_pipeline_library` or `VK_KHR_dynamic_rendering` is
  exposed by Honeykrisp, consider reducing render-pass-state combinations in
  the key; dynamic blend/cull/primitive state (only viewport, scissor, stencil
  reference, blend constants, depth bias, stencil masks and line width are
  dynamic today; see `dyn[8]` at 1225) would reduce variant count and compile
  time. Measure hit rates/creation counts with `NX_VK_PROF` first.
- Wire `@pso_new`/`@lib_new` and `[longframe]` pipeline attribution to the
  Vulkan path (`mtl_create_stats`/`mtl_create_ns` are Metal stubs on Linux), so
  long-frame logs report the 6–20 pipeline creations instead of 0.

### 5.5 Texture lookup, view and framebuffer caches

- `texid_image` (2625) is 1.16 % self; 1,000 misses/frame go through
  `mu_lock()` (global recursive texture table lock), `tex_find_locked`
  (0.49 % self), possible `tex_ensure`/`upload_guest_texture`, `feedback_sample`
  and `cached_view`. Miss reasons: **540 no-view** and **437 feedback** per
  frame. Feedback misses are expected to miss the fast path because the
  returned snapshot is a different `tex_ent`; no-view misses are textures whose
  cached view is invalid/missing (depth-reference twins, swizzled/format views,
  or generation changes). Profile a sample of no-view IDs or instrument
  `g_sampled_view_generation` bumps to find why 540/frame fail. At minimum:
  - make the fast path check a per-view serial/generation rather than the
    global `g_sampled_view_generation` if view eviction is invalidating
    otherwise-valid cached views;
  - avoid taking `g_mu` for the fast-path no-view cases that only need a cached
    view (most of their data is immutable until texture retire).
- `nvn_views_drop_image` (1882) scans the entire 1,024-entry `g_tviews` array
  and 64-entry memo for every retired image, then rebuilds the whole hash table
  on a hit; `fb_cache_drop_view` (1705) scans all 256 framebuffer entries for
  every view destroy; `tex_gc_drain` (962) is 0.83 % inclusive and
  `fb_cache_drop_view` 0.25 % self. Replace the serial/view linear scans with
  hash buckets (or batch-erase a retired serial's views through a per-serial
  index) and keep an index from view → framebuffer cache entries. `fb_cache_get`
  itself is already a 4-way hash cache; good.
- `cached_view`/`tv_hash_of` (~0.8 % combined including cache effects) is
  called for non-plain views; keep the 64-entry memo and consider widening it
  or hoisting the common plain-view check ahead of key computation.
- `placed_pool_find` is 0.89 % self (last-hit fast path + binary search over
  placed chunks) called for every vertex/index/UBO binding; cache the last
  placement per stream/buffer state or fold into the binding snapshot.
- `tex_stale` calls `nvn_flush_stamp` which takes a mutex (22+ lock samples);
  the fast path already uses `nvn_flush_epoch`; avoid the slow stamp check on
  repeated submissions when the epoch is unchanged.

### 5.6 Memory, allocations, retire path

- `PROF_FREE` is 0.83 ms/frame (`sub_retire_oldest` at 1150), p90 1.64 ms, p99
  2.09 ms. It runs on the replay thread when a batch fence completes:
  copies back compute writes (59 KB/frame), retires sample events/query pools,
  frees command buffers (`vkFreeCommandBuffers`), returns fences, frees posts,
  destroys objects, recycles upload blocks. Reuse command buffers from a small
  pool per submission ring and pool `sub_batch`/`sample_event`/`sample_pool`
  allocations instead of `calloc`/`free` each time; avoid `vkDestroyQueryPool`
  per batch if query pools can be reset/reused (the current sample-pool change
  creates/destroys per batch when samples are present).
- `_int_malloc` 0.55 % self (mostly from `mtl_exec` record paths/overlap slow
  path); `free()`/`calloc` also appear. Add free-lists/slabs for `nq_node`,
  `nq_job`, `nq_receipt`, `sample_event`, `sample_pool`, `tex_gc`, and
  `dref_twin_refresh`'s temporary `regs` array. `tex_retire` allocates a `tex_gc`
  with `calloc` for every retired texture (comment says thousands/frame), and
  `nq_bytes` reallocs command buffers from zero per job; recycling those
  buffers avoids allocator lock contention between the 40 guest threads and
  the replay thread.
- `nq_flatten`/`nq_record_one` (`nvn_queue.inc:227-268`) expands compact records
  and copies every command into `nq_node.bytes` while holding `g_sub_mu` on
  the submitting guest thread (27.8 k ops/frame). `nq_bytes` does `realloc`
  to 4 KB-rounded capacities and `memcpy` per record; a reusable job buffer
  pool or writing directly into a per-job arena would reduce guest-thread CPU.
  This work is not sampled by `NX_PROF_SAMPLE` (only the queue worker thread
  is sampled), but it is included in `@sub_cpu_ms` and gated by `g_sub_mu`.

### 5.7 Locks and serialization

- `g_sub_mu` is held by the queue worker for the entire `mtl_exec` + submit /
  present (`nvn_queue.inc:195-209`) and by `nvn_queue_submit` while flattening
  a job (`line 267-269`). Thus the guest render thread's `nvnQueueSubmitCommands`
  cannot prepare the next frame while the replay thread is recording the
  previous one; the two phases serialize. The host has 12 cores and the game's
  other threads have work to do during this time; overlapping job flattening
  and object snapshots with replay encoding (using the existing `mu_lock`
  table pins or immutable snapshots) is a significant architectural
  opportunity. It is not a quick patch: pin/retire lifetimes and snapshot
  races must be preserved.
- `g_replay_mu` (`nvn_vk.c:833`) is taken in `mtl_sub_begin` (3266) and held
  through the whole recorded submission until `mtl_sub_commit` (3507).
  Guest-thread `mtl_tex_release` (2916, called when textures finalize; the
  code comment notes thousands of retirements/frame), `mtl_tex_unpin`,
  `mtl_wait` and readbacks all take the same lock and block behind the replay
  thread. The `mtl_tex_release` fast path only needs to mark finalized;
  queuing deferred retirements for the replay thread / a lock-free retire
  list would stop guest threads stalling on the replay lock.
- `g_mu` (`nvn_vk.c:166`) is held around texture-id/table operations and
  taken by the slow path of `texid_image` (~1,000/frame) and by guest
  registration/release calls. A read-mostly table + per-shard lock or a
  seqlock/epoch snapshot for lookups would reduce contention; `mu_lock` is
  recursive, so be careful with reentrancy.
- `nq_mu` is briefly taken in the worker; `nq_cost_begin/end` still does
  `now_ns()` + `CLOCK_THREAD_CPUTIME_ID` twice per node plus stub
  `thread_selfcounts`/`thr_sys_ns` calls even when no TSV/profiling output is
  requested; small but easy to gate.

### 5.8 Instrumentation and diagnostic gaps that distort or hide performance

- **`track` overhead in production path**: `prof_start()`/`prof_add()`
  (`nvn_vk.c:821-823`) are called at ~30+ points per draw and dozens of points
  per submission regardless of `NX_VK_PROF`; in the unprofiled sampling run
  they account for ~0.8 % self (plus inline code size/icache effects). Make
  them `static inline` with an early `if (__builtin_expect(g_profile, 0))` or
  compile them out when profiling is off.
- **Hot `getenv`**: `nx_env_bool("NX_VK_PASSLOG", 0)` is evaluated in
  `nvkd_rp_close` (1842), `nvn_image_shader_barrier` (2799), `nvkd_barrier`
  (2852, 2861) and every present (`nvn_vk.c:4341`); `NX_VK_GPU_TIME` every
  present (4351). `getenv` is 0.41 % self, with 148 samples from `nvkd_barrier`,
  50 from `nvkd_rp_close`. Cache these static flags at init (like
  `barrier_keep_enabled` already does).
- **Dead/misleading TSV columns on Linux**: `@gpu_ms`, `@gpu_beg_ms`,
  `@gpu_end_ms` absent; `@rt_load_mb`/`@rt_store_mb`/`@pass_full_rw` zero;
  `@upload_ms`/`@upload_gpu_ms` zero; `@pso_new`/`@lib_new` zero even when
  Vulkan pipelines are created; `@sub_instr` zero (stub `thread_selfcounts`);
  `@mprotect_*`, `@faults`, `@reuploads` zero on BotW. `[longframe]` reports
  "new pipelines 0" for the 48 ms pipeline-compile frame. `mtl_gpu_ms`,
  `mtl_gpu_span`, `mtl_create_stats`, `mtl_bw`, `mtl_upload_*`, `mtl_pkg_stats`
  are stubs at `nvn_vk.c:4824+`. Implementing Vulkan timestamp queries per
  submission (or at least a per-frame query pool like the prof path) and
  feeding `mtl_create_stats`/pipeline counts would make the long-frame log and
  frame-step GPU probes truthful; currently `NX_VK_GPU_TIME=1` forces
  `sub_wait_all()` and serializes, so it is not a usable steady-state metric.
- **Game timestamp reports**: `nvn_report_counter` (`nvn_vk.c:1410-1425`)
  writes `nvn_timestamp_from_ns(guest_ns())` at replay time for
  `TIMESTAMP`/`TIMESTAMP_TOP`. On the Metal host these reports carry the
  GPU start/end of each `sub_cut` segment; on Vulkan replay they are CPU
  recording timestamps. BotW's interval controller is patched to take its GPU
  time path, and its dynamic-resolution logic reads GPU time: with CPU
  record-time deltas it can mistake recording time for GPU time (or, in the
  common case, see ~0 difference / recording cost and never lower resolution).
  Implementing real GPU query timestamps per submission segment (using the
  existing `prof_qp` machinery or timeline/query pools) is needed both for
  fidelity and for GPU-aware pacing/measurement.
- **Profiler caveats**: `NX_PROF_SAMPLE` samples only the `NVN queue replay`
  thread (`nx_sampler_thread` call sites are only in `nvn_queue.inc`); guest
  thread CPU is visible only through `@proc_cpu_ms` and the thread-policy line.
  The sampling binary isolates host stacks; `libvulkan_asahi.so` is stripped,
  so only `library+offset` is known unless debuginfod is used. `NX_VK_PROF`
  itself adds ~10 % FPS cost and per-op timers; don't compare profiled absolute
  FPS to unprofiled runs. `@frame_ms` in the profiled run includes profiler log
  I/O.
- **Pipeline-cache cold start**: bench copies no `VkPipelineCache` unless
  `--pipeline-cache` is passed; prepared run scripts keep one in `DM_TEMP`.
  First-run route numbers include pipeline compiles that a warm launch does not.

### 5.9 Other code areas checked (and not active / fixed)

- **Memory write tracking (`src/memory/nx_mem.c`)** — `nx_mem_protect_tracked`
  (line ~205), `nx_mem_dirty_commit` (229) and `nx_mem_make_executable`/icache
  (312-321) still do one `mprotect` per fault/page and per W^X transition, as
  the old doc said. On BotW this is **not active**: every run logs
  `write-protection faults 0, pages unprotected before host writes 0, opened
  for pool buffers 0` (`packaged textures` line), and `@faults` is 0. It
  matters for other games that use CPU-written tracked textures (e.g. partial
  uploads), where batching fault-around or tracking dirty ranges would help;
  keep the existing design unless such a title is measured.
- **Frontend/input/audio** — earlier static items about 4 ms `nanosleep`
  polling and audio sleep loops are already resolved in this tree:
  `nx_window_wait` uses `SDL_WaitEventTimeout` (`nx_window_sdl.c:528`), the
  main loop waits 16 ms (`nx_front.c:71`), and SDL audio uses a stream callback
  with a condition variable (`nx_audio_sdl.c`); the silent fallback only uses
  `nanosleep` when no audio device exists. Not frame-rate bottlenecks in the
  measured runs (audio log shows ~0.47 ms mean render time, 5 ms budget).
- **Logging** — `nx_log` (`nx_platform.c`) takes `g_log_mu`, but normal play
  logs only periodic 300-frame summaries and long-frame lines, not per frame;
  the `[nvn] the game sets present interval 1 ↔ 2` lines in logs are from
  game state transitions, not every frame continuously. No hot-path logging
  showed up in the profile.
- **Garbage collector/`tex_gc`** — `tex_retire` allocates `tex_gc` nodes and
  `tex_gc_drain` drains them per submission; only ~0.25 image frees/frame are
  visible in `prof` (the image pool recycles), but `tex_gc_drain` still scans
  views/fbs for retired textures and is 0.83 % inclusive; see §5.5/5.6.
- **JIT/ARM32 bridge/HLE service overhead** — `dm/host/hle_thread.c`,
  `hle_svc.c`, `hle_hid.c`, `hle_fs.c` etc. were reviewed statically; the
  per-frame CPU outside the replay thread is ~15–18 ms across all game threads
  (`@proc_cpu_ms` 31–34 ms mean minus replay ~14–16 ms), and `main`/acquire
  thread CPU is only ~1–2 ms/frame. No single HLE service hotspot appears in
  the frame rows; the `40 guest worker threads QoS 0x15` line shows the game's
  own parallel workers are active but not the frame critical path except via
  CPU scheduling contention (see §4). The `thread_policy` line shows all
  "no time-constraint policy, priority 0" on Linux.

---

## 6. Recommendations, priority and validation plan

### P0 — make the frame fit and stop 30 fps hold collapse

1. **Validate and implement CPU placement for the replay thread (and main
   render thread) on Linux** based on §4. Restricting the whole host to the 8
   P-cores raised free-run 50.1 → 58.4 FPS (p50 19.67 → 16.68 ms) and default
   pacing 33.5 → 46.8 FPS (p50 33.18 → 16.93 ms), with replay CPU/frame down
   ~20 % at the same draw counts. That test inherited affinity to every host
   thread via `taskset`; a targeted `pthread_setaffinity_np` for the replay
   worker plus critical main/present threads may do at least as well without
   squeezing the 40 game workers onto 8 cores. Keep it generic (detect the
   fast-core mask from sysfs `cpu_capacity`/frequency, not a BotW-specific
   rule) and measure with `bench.py` and frame-step hold logs. Also consider
   whether `schedutil` frequency drops during hold 2 should be countered
   (e.g. a `performance`/good utilization hint during gameplay), without
   changing power behaviour silently. Do not blindly use `SCHED_RR`; it can
   starve guest threads.
2. **Replace per-draw compute-write overlap queries with per-binding
   epoch-cached flags** (§5.3). Expected ~0.8–1.1 ms/frame, low risk with
   tests for alias/epoch changes; verify with `NX_VK_CW_MEMO=0` A/B and
   `NX_VK_PROF` while checking zero `[RED]` lines and render correctness.
3. **Skip/lazy `index_extrema` when all used vertex streams resolve to placed
   memory, and cache vertex-input state/hash per program** (§5.2). Expected
   ~0.5 ms/frame total, very low risk; validate on a game with staged vertices
   (e.g. a profile with non-placed memory) to preserve the bounded-staging
   optimization.

### P1 — host replay CPU and stream reduction

4. **Keep Vulkan state caches and push-descriptor diff cache alive across
   render-pass boundaries** (only invalidate on actual command-buffer/state
   changes), and avoid resetting `g_cur_pipe` per pass (§5.2). Expected
   ~0.2–0.4 ms; check that NVN state persistence matches Vulkan dynamic state
   rules and that pass boundary never resets a pipeline layout's push state.
5. **Optimise descriptor build constant factors**: per-draw image-use hash
   instead of linear scan (`nvn_image_use_add`), pre-sized templates per
   program, inline fast sampler/tex paths, hoist limits, cache placement of
   bound streams; plus avoid redundant `OP_BIND_*` `memcpy` in `mtl_exec`
   when state content is unchanged. Target ~0.5–1.0 ms/frame.
6. **Fix texture/view/fb cache misses**: instrument why `miss_noview` is
   540/frame (view generation churn vs logic gap), make view lookup
   cache-local for no-view cases, index `g_tviews` and framebuffer cache by
   serial/view instead of scanning 1,024 + 256 entries per retire, and avoid
   taking `g_mu` for read-only cached lookups. Target ~0.2–0.4 ms/frame.
7. **Async/prewarm pipeline compilation** and wiring pipeline creation counts
   into long-frame accounting; reduce pipeline key cardinality with more
   dynamic state if supported. This targets p95/p99 spikes (currently 30–70 ms
   frames on cold variants).
8. **Remove hot-path instrumentation/env overhead** (`prof_start/add` inline
   or compiled out; cache `NX_VK_PASSLOG`/`NX_VK_GPU_TIME` flags; inline
   `nvn_sparse_gen`, `cw_memo_enabled`). Small (~0.1–0.2 ms) but trivial and
   removes noise from every measurement.
9. **Pool replay allocations and command buffers** (`sub_batch`,
   `sample_event/pool`, `nq_node/job/receipt`, `tex_gc`, `nq_bytes` buffers),
   and avoid destroying/recreating per-batch query pools/fences/command
   buffers. Target ~0.2–0.4 ms in `PROF_FREE`/allocator and less contention.

### P2 — architectural / driver collaboration

10. **Reduce stream count at the source**: pass-level profiling
    (`NX_VK_PASSLOG=1` for a frame) to classify 1–4 draw passes and target
    changes; merge/skip redundant passes (e.g. self-copy, clears, utility
    passes); move counter/query ends out of the per-pass path where semantics
    allow; reduce feedback copies where a snaphot is reused; evaluate
    `VK_KHR_dynamic_rendering` if it removes per-pass driver overhead on
    Honeykrisp. This is the only lever comparable to the 3.9 ms submit wall.
11. **Work with Honeykrisp/Mesa on submit grouping** only after fixing the
    lossless-compression flush issue; previous A/B showed tiny caps (2–8 per
    ioctl) are neutral for BotW and stock 64 regresses. A cap per app
    (Aurora's `hk_submit_batch_size` style) is worthwhile only for games that
    benefit; do not regress BotW.
12. **Implement GPU timestamp queries for game counter reports and `@gpu_ms`**
    (segment timestamps per submission, plus frame metric columns) so BotW's
    own dynamic resolution/GPU path and the host frame step can see GPU time;
    this also unlocks reliable GPU-vs-CPU attribution in future work.
13. **Decouple `g_sub_mu` submission flattening from replay encoding** and
    defer `mtl_tex_release` retirements out of guest threads (lock-free queue
    drained by replay), after designing lifetime/order proofs; this is the
    largest remaining concurrency opportunity if CPU remains above budget.

### Validation checklist for any change

- Run `scripts/bench.py <build> --route zora-pan --runs 2 --headless` for
  default frame step and `--variant free:DM_FPS_HOLD=off`, checking:
  FPS, p50/p95/p99/max, `game_speed`, `red_lines`, `@sub_cpu_ms`,
  `@draws`, `@passes`, frame-step hold transitions/probes in `log.txt`, and
  the per-second pan window (55–60 s).
- Always compare like-for-like session state and CPU affinity; record load
  average/other processes. Warm pipeline cache runs (`--pipeline-cache`) and
  cold runs separately.
- For renderer changes, verify `resurrection-controls` (shrine) and a
  windowed run; run `ctest` and `python3 -m pytest dm/tools/tests -q` (current
  tree previously reported 47 CTests and 1,695 tool tests passing; the
  uncommitted changes add sample-pool/deferred-clear/overlap-memo work).
- Use `NX_VK_PROF=1` with `NX_VK_PROF` only for relative buckets (account for
  its ~10 % overhead) and `NX_VK_DRAWAT`/`NX_VK_PASSDUMP` for visual checks
  when touching clears/feedback/barriers.

---

## 7. How to fix each bottleneck — implementation guide

This section gives concrete change plans for every bottleneck in the ranked
table and §5. It is written so each item can be implemented and measured
independently; do not change the order of the queue/submission semantics
without re-running the BotW routes. All sketches are C-level guidance, not
applied patches.

### 7.1 CPU placement, QoS and frame-step collapse (rank 6, P0)

**Goal:** restore the scheduling intent that `pthread_set_qos_class_self_np`
gives on macOS/iOS. On Linux it is a stub
(`src/horizon/compat/pthread/qos.h:4`), so the single NVN replay thread can
run on a 2.4 GHz E-core or be preempted by the 40 game worker threads. The
measured P-core test raised free-run 50.1 → 58.4 FPS and default paced 33.5
→ 46.8 FPS; implement the same policy generically.

1. **Add a topology/affinity helper** in `src/platform/linux/nx_platform.c`
   and declare it in `nx_platform.h` (or `src/horizon/linux_compat.h`):
   - Read `/sys/devices/system/cpu/cpu[0-9]*/cpu_capacity` (fallback:
     `cpufreq/cpuinfo_max_freq`); determine the maximum capacity and build a
     `cpu_set_t` of CPUs with that capacity that are also in the process's
     `sched_getaffinity()` set.
   - Cache the mask in a `pthread_once`/static; if reading fails or all CPUs
     have equal capacity, return "all allowed CPUs" (no-op).
   - Expose:
     ```c
     enum { NX_CPU_FAST, NX_CPU_ALL };
     void nx_thread_affinity_set(enum nx_cpu_class cls, const char *role);
     ```
     which calls `pthread_setaffinity_np(pthread_self(), sizeof(set), &set)`
     and logs once per role. Never abort on failure (containers/cgroups may
     restrict cpuset).
   - Control it with `NX_CPU_PIN=off|critical|all` (default: choose a policy
     after A/B; start with `critical`). In `critical`, pin only the NVN queue
     replay worker and the guest main/acquire/present thread; in `all`, pin
     the whole process (what `taskset -c 4-11` did in §4).
2. **Call it at the critical thread entries:**
   - `dm/gfx/nvn/nvn_queue.inc:132` at the top of `nq_worker`, before the
     loop (role `"NVN queue replay"`).
   - The guest main thread entry in `dm/host/hle_thread.c` (the first guest
     thread / `ThreadEntry` path; role `"guest main"`) and the present caller
     if presenting is done on a different thread. Do **not** pin all 40
     workers initially; test `all` versus `critical` because pinning all
     workers onto 8 P-cores can increase contention.
   - Optional: give the replay thread a small negative nice value with
     `setpriority(PRIO_PROCESS, 0, -5)` only when `getpriority` succeeds
     (requires `CAP_SYS_NICE` or adequate `RLIMIT_NICE`; log the failure once,
     never fatal). Do not use `SCHED_FIFO`/`SCHED_RR` by default; it can starve
     the guest threads and is a security/policy regression.
3. **Do not try to write CPU frequency/governor from the app by default**
   (`scaling_governor` needs root and is a system policy). Understand the
   remaining interaction: after a 30 fps hold reduces duty cycle, `schedutil`
   may down-clock and make the next hold-1 probe fail. Once the replay work is
   below budget and the critical thread stays on a P-core, the hold should
   stop oscillating. If the project later ships an optional power profile,
   make it an explicit launcher setting, not a hidden sysfs write.
4. **Acceptance test:** two `bench.py` runs of `zora-pan` (default and
   `DM_FPS_HOLD=off`), checking:
   - default run: `frame step: game time … (1.000 of real time)` and no
     sustained `hold 1 → 2` periods in standing/walking; target p50
     `16.7 ms`, p95 ≤ 25 ms, no `[RED]`;
   - `@sub_cpu_ms` / thread-policy replay CPU around 11–13 ms typical, not
     19–21 ms at the same `@draws`;
   - compare `NX_CPU_PIN=off|critical|all` in the same session. Do not call
     a single run conclusive: several FPS of session variance exist.

### 7.2 Driver/kernel submit path and stream count (ranks 1–2, P0/P2)

**Goal:** fewer hardware command streams per frame (or a driver that batches
them), because each stream is one `DRM_IOCTL_ASAHI_SUBMIT` (~25–30 µs).

1. **First get the pass/stream inventory for one frame** (do not guess):
   - Run one route with `NX_VK_PASSLOG=1` (extend the existing log to print
     why/dimensions/draws/attachments as it already does in
     `nvkd_rp_close`), and/or add a summary at the end of the 300-frame report
     in `nvn_vk_draw.inc` keyed by `(why, w, h, ncolor, depth, draws)`.
   - For each of `cl_target 103.8`, `cl_feedback 13.2`, `cl_layout 7.5`,
     `cl_clear 5.8`, `cl_dispatch 6.1`, `cl_submit 13.0`, `cl_counter 2.6`,
     `cl_shaderbar 3.8`, classify the top patterns. Target only passes whose
     close is self-inflicted by the host (feedback/layout/clear/counter), not
     the game's real target switches.
2. **Feedback snapshot copies (`feedback_sample`, 2257; `cl_feedback 13.2`,
   21.1 copies/63 MB per frame):**
   - The cache currently keys on `s->fence == g_logical_fence &&
     s->barrier == g_feedback_barrier && s->upload == src->up_flush`.
     `g_feedback_barrier` increments on every active barrier and
     `g_logical_fence` on every commit, so a snapshot is discarded even when
     the source texture was not written.
   - Replace those keys with per-source write state: store `src->serial`,
     `src->img`, `src->wgen`, `src->gpu_dirty`, `src->up_valid`,
     `src->up_flush` and the copied mip/layer range in the snapshot at copy
     time. Reuse the snapshot while all of those still match and the view
     range is covered, across barriers/submissions if the source generation
     did not move. Ensure every writer of a texture bumps `wgen` (graphics
     output path around 4700; `nvkd_dispatch` storage-image writes; copies,
     clears, uploads and feedback copies).
   - Track a `last_use_draw` separately from the creation draw; only reuse an
     incompatible snapshot image once no in-flight command can still sample
     it (the existing `sub_free_*`/retire ordering gives a safe point, but
     barrier the overwrite as `feedback_copy` already does).
   - Instrument copy count/bytes and hit/miss reasons before/after; verify
     `t_nvn_texture` feedback tests, plus a route screenshot or
     `NX_VK_PRESENT_DUMP` comparison, because feedback snapshots are a
     correctness-sensitive path. If barriers are not the main reason for the
     21 copies, use the instrumentation to identify which sources are
     rewritten between uses instead of loosening the key further.
   - A true zero-copy fix is to make Honeykrisp's
     `VK_EXT_attachment_feedback_loop_layout` sample the already-stored tile
     (and keep lossless compression), then enable `NX_VK_FEEDBACK_LOOP`; the
     current driver behavior (`t_nvn_texture` reads 128 where snapshot reads
     64) makes direct sampling wrong. Keep that as a Mesa-dependent item,
     not a host shortcut.
3. **Depth clear streams (`cl_clear 5.8`, 9.6 depth clears/frame):**
   - Host code deliberately flushes depth clears through
     `vkCmdClearDepthStencilImage` because Honeykrisp applies a zero depth
     value on `LOAD_OP_CLEAR` (see `nvkd_draw_common` around 4390 and
     `t_nvn_depth`). Two valid fixes:
     - **Driver fix (preferred):** fix Honeykrisp's classic-pass depth
       `LOAD_OP_CLEAR` value handling; then remove the depth
       `defer_flush_one(di)` special case in `nvkd_draw_common` and include
       the depth attachment in `lmask`. `rp_get()` already encodes depth
       `loadOp` from `lmask`. Verify with `t_nvn_depth` (expects 0.750, not
       0) and a BotW depth screenshot.
     - **Host experiment:** begin the target pass with `LOAD_OP_LOAD` and
       record `vkCmdClearAttachments` for the full depth/stencil area right
       after `vkCmdBeginRenderPass` (before the first draw), if the target
       is next used as the pass attachment. This may avoid the transfer
       stream/aux pass on Honeykrisp, but test whether load+clear costs more
       tile traffic than the transfer; keep whichever measures better and is
       pixel-correct.
4. **Layout/recycled-target closes (`cl_layout 7.5`):**
   - Newly created images start `VK_IMAGE_LAYOUT_UNDEFINED` in
     `tex_ensure_impl` (~2045); the first draw emits a `RP_CLOSE_LAYOUT`
     barrier, and recycled `img_pool` entries need `recycled_dirty` zeroing
     (the `vkCmdClearColorImage`/barrier block in `nvkd_draw_common`
     ~3540–3572) which creates transfer streams.
   - Create NVN images in `VK_IMAGE_LAYOUT_GENERAL` where valid (all NVN
     resources are tracked in GENERAL; verify upload/copy paths still
     barrier correctly from GENERAL), or initialize them to GENERAL at
     allocation. For `recycled_dirty`, route the zero through the existing
     deferred-clear/`LOAD_OP_CLEAR` mechanism instead of an immediate
     transfer clear where the first use is a pass attachment. This removes
     the common "new/recycled render target" layout close; retain explicit
     layout transitions for transfer/copy/readback paths.
5. **Samples-passed/query and counter closes (`cl_counter 2.6`; one query end
   per submission):**
   - Currently `sub_submit()` calls `sample_end_active()` at every batch
     boundary (~13/frame) and `nvn_report_counter`/`RESET_COUNTER` also ends
     and restarts the query. An NVN query is only required to end at a reset,
     report, or queue switch. Extend `g_active_sample` across submissions:
     keep the query pool and active slot owned until an NVN reset/report or
     queue switch; attach completion/result events to the batch that later
     ends the query, and keep the query pool referenced until every batch
     referencing that slot has retired. This removes the per-submission
     POSTGFX query-end stream; validate occlusion query counts and render
     conditions against `t_nvn_indexed`/`t_nvn_texture` and the BotW route.
   - Group consecutive counter reports/resets where their NVN order permits;
     avoid closing the render pass for a report if a following draw/barrier
     already closes it. Do not change report visibility: `nvn_report_counter`
     writes the guest counter address on batch retire, and render conditions
     must observe the same ordering.
6. **Split/merge host-opened passes:** `cl_target` is still 103.8/frame; use
   the pass inventory from step 1. Merge consecutive passes with identical
   attachments/subresource ranges if their only separation is a host copy or
   barrier that can be ordered inside the pass; do not merge draws that write
   shader-visible memory across a barrier without the memory dependency.
   Review `draw_tex_record` (DrawTexture currently creates its own pass) and
   clear-only passes; BotW uses DrawTexture 0 times, so focus on the passes
   present in its log.
7. **Dynamic rendering:** `VK_KHR_dynamic_rendering` is listed in the wanted
   extension list in `nx_vk.c:340`, but the feature is not enabled and no
   code path uses `vkCmdBeginRendering`. If Honeykrisp exposes it, a prototype
   can replace `rp_get` + `fb_cache_get` with dynamic attachments/flags to drop
   render-pass/framebuffer objects and allow some in-pass clears/barriers;
   it does **not** remove the driver's per-pass command streams by itself, so
   measure driver submit counts and CPU before adopting it.
8. **Mesa/Honeykrisp batching:** do not spend time on host-level submit
   splitting (already measured worse: 38.9 vs 42.9 FPS). The only real driver
   fix is to repair the lossless-compression flush/barrier issue that caused
   multi-command submissions to flake, then expose a small cap (2–8 commands
   per ioctl) as an app/drirc option and re-run BOTW. Prior measurements show
   caps 2–8 are neutral for BOTW and 16/32/64 regress, so do not expect a
   large win even after the fix; prioritize host stream reduction first.

### 7.3 Compute-write overlap checks (rank 3, P0)

**Goal:** turn ~1.2 ms/frame of per-binding hash/list queries
(`compute_prepare_draw` 3068, `compute_bindings_overlap` 3057,
`compute_write_overlaps` 644, `compute_vertex_source` 681) into a few bit
tests, while preserving exact flush/vertex-source semantics.

1. **Maintain a versioned overlap cache** in `nvn_vk_draw.inc` /
   `nvn_vk.c`:
   - A global `overlap_version` changes when any input moves: bump it in
     `compute_writes_changed()` (already bumps `g_cw_epoch`), when sample
     report add/remove changes `g_sample_report_generation`, when
     `nvn_sparse_gen()` changes, and when the texture range generation
     changes. A single helper `overlap_state_stamp()` returns
     `(g_cw_epoch, g_sample_report_generation, sparse_gen, g_tex_generation)`.
   - Cache per-slot results in the draw state:
     ```c
     // in the replay translation unit (single replay thread)
     static uint32_t g_ubo_bad[6], g_ssbo_bad[6]; // bit i = slot i overlaps
     static uint16_t g_vbuf_bad;                  // slot i needs flush
     static uint64_t g_bad_stamp[4] = {~0ull, ...};
     ```
     When the stamp changes, refresh only bound slots (once per epoch, ~55
     times/frame instead of once per draw): 5 × 16 UBO + 5 × 16 SSBO
     binary-search checks (~8.8 k/frame). On `OP_BIND_UBO` / `OP_BIND_SSBO`
     (including the `_SMALL` compressed opcode), update that slot's bit with
     one query if the stamp is current; on a changed address/size mark the
     bit dirty.
   - For vertex buffers (`g_st.vbuf[16]`), compute a `vbuf_flush_mask` per
     stamp: `sample_write_overlaps(addr,size) ||
      (compute_write_overlaps(addr,size) && !compute_vertex_source(addr,size))`.
     The draw's stream loop then only calls `compute_vertex_source()` for
     slots where the compute-overlap bit is true (today it calls it for every
     used stream even when there is no overlap); cache the returned source
     per slot for the stamp.
   - Keep the per-draw index check (`di->ibuf`, count bytes) but cache the
     last `(ibuf, bytes, stamp)` result in a small 8–16 entry direct-mapped
     `ibuf_overlap` table; indexed draws often repeat index ranges across
     passes.
   - `compute_prepare_draw` becomes:
     1. if `nvn_sparse_gen()` changed/nonzero, flush (today every query
        returns true for sparse texturing, so check once);
     2. if `compute_texture_ranges_changed()` (already generation-gated)
        flush;
     3. if any cached UBO/SSBO/vbuf bit/index stamp says overlap, `sub_flush()`
        and return.
2. **Remove per-query overhead even before/with the bitmap:** make
   `nvn_sparse_gen()` a cheap inline/atomic read cached once per draw; remove
   `cw_memo_enabled()` from the per-binding call by setting a static flag in
   `vk_ready()` (or keep memo only inside `compute_write_overlaps_slow`).
   The 512-entry `__thread` hash memo can remain behind `NX_VK_CW_MEMO=0` for
   fallback/AB; with the bitmap it should rarely run.
3. **Correctness checks:**
   - `compute_vertex_source` must still return the exact producer buffer when
     overlap is true and valid (`compute_prepare_draw` must not flush in
     that case); the bitmap's vbuf "bad" bit must distinguish sample-report
     overlap (always flush) from compute overlap with a vertex source (no
     flush; bind source buffer). Test both.
   - The cache is per replay thread; `nvn_range_gpu_written`,
     `nvn_report_counter`, `mtl_present_locked` and guest-thread callers use
     `compute_write_overlaps` directly; keep the slow path correct for them.
   - Run `ctest -R 'nvn_(compute|compute_image|draw|stage_bind|texture)'`,
     the tool tests, and a BotW route with `NX_VK_PROF=1`/sampler A/B;
     compare screenshots (`NX_VK_PRESENT_DUMP` or frame dumps) and `[RED]`
     lines. Expected saving from the sampler: ~0.8–1.1 ms/frame of replay CPU
     (the overlap family is ~10 % self).

### 7.4 Per-draw descriptor build and emit (rank 4, P1)

**Goal:** cut constant-factor work in the 4,099-call draw path without
changing NVN state semantics.

1. **Keep state caches across render-pass boundaries:**
   - In `nvkd_rp_close` (`nvn_vk_draw.inc:1860-1863`) delete the resets of
     `g_cur_pipe`, viewport/scissor/stencil/blend-constant/depth-bias/
     line-width valid flags, `g_cur_vbuf_valid`, `g_cur_ibuf_valid`,
     `g_cur_dummy_stream` and `desc_cache_reset()`. Vulkan dynamic state,
     vertex/index buffer bindings and push descriptors are command-buffer
     state and persist across `vkEndRenderPass`/`vkCmdBeginRenderPass` on
     the same command buffer.
   - Add `nvkd_cb_reset_state()` with those resets and call it **when a new
     command buffer is created** in `rp_cb()` (`if (!g_cb) { ... reset ... }`,
     after `nx_vk_oneshot_begin` succeeds), and in `sub_submit()` if the
     command buffer ends, so a fresh command buffer never inherits stale
     cache entries. Keep `g_cur_push_pl` reset at command-buffer start.
   - Audit direct binders that bypass `nvkd_draw_common` and invalidate the
     relevant caches at those sites: `clear_tri_draw` binds a graphics
     pipeline and pushes constants (`line 5678`, sets
     `g_cur_push_pl = VK_NULL_HANDLE`); `draw_tex_record` binds its own
     graphics pipeline/descriptor set/viewport/scissor/push constants
     (`line 6578-6585`) and must invalidate `g_cur_pipe`, viewport/scissor,
     descriptor diff and push-layout state; `nvkd_dispatch` binds at the
     compute bind point (`line 5251`) and must not clobber graphics caches
     (it currently sets `g_cur_push_pl = VK_NULL_HANDLE`; verify compute
     push constants don't affect graphics state). A small helper
     `nvkd_graphics_state_invalidate()` is enough.
   - This should reduce `c_vp`/`c_sc`/`c_blend`/`c_dbias`/`c_lw`/`c_sten`
     first-of-pass emissions (~158 each) and vertex/index/descriptor pushes
     that are currently repeated every pass. Verify all `t_nvn_*` draw tests
     (especially `t_nvn_stage_bind`, `t_nvn_drawtex`, `t_nvn_alpha`,
     `t_nvn_depth`) and a BotW route with screenshots.
2. **Speed up descriptor assembly (`add_write`, 2905; `PROF_DESC` 1.91 ms):**
   - Compute a compact static per-program descriptor plan at `pvk_get_stages`
     / program-link time: for each binding record its kind, descriptor type,
     count, binding number and template fields. In the draw loop, avoid
     re-walking `nvn_refl_bind`/branching `switch` where the plan can hold a
     function/kind code; precompute `write_cap` and per-stage total.
   - In `add_write`, fast-path `descriptorCount == 1`: write the single
     `VkDescriptorBufferInfo`/`VkDescriptorImageInfo` directly instead of
     looping and copying; avoid zeroing the whole `VkWriteDescriptorSet` with
     `memset` by assigning a static template and only overwriting
     `dstSet`/pointers (`dstSet` is the only per-draw set field for the
     non-push path; push path has `dstSet = VK_NULL_HANDLE`). Hoist
     `g_vk.caps.props.limits` (`minUniformBufferOffsetAlignment`,
     `minStorageBufferOffsetAlignment`, `maxUniformBufferRange`) and
     `g_max_push_descriptors` into draw-local consts.
   - Keep the existing per-draw `g_cur_desc[64]` diff cache; with pass
     boundaries no longer resetting it, it may skip more than the current
     32.5 k writes/frame. For programs with `nw > 64`, consider a larger
     diff array or a hash of the write list; do not add whole-draw descriptor
     memoization (previous 5.6 % hit rate).
   - Replace `nvn_image_use_add` (2763) linear scan with a draw-epoch stamp on
     `tex_ent`: add `uint64_t use_epoch` and `uint32_t use_slot` fields; at
     the start of `nvkd_draw_common` increment a 64-bit global epoch; on each
     texture:
     ```c
     if (texture->use_epoch == g_use_epoch) {
         uses[texture->use_slot].writable |= writable;
         return 0;
     }
     if (*count >= capacity) return -1;
     uint32_t slot = (uint32_t)(*count)++;
     uses[slot] = (nvn_image_use){texture, writable};
     texture->use_epoch = g_use_epoch; texture->use_slot = slot;
     ```
     (The replay thread is the only writer; 64-bit epoch cannot wrap in
     practice. Ensure `tex_ent` zero-init resets the stamp on slot reuse.)
   - Cache `placed_pool_find` results per binding/stream instead of one
     global `g_placed_last`: e.g. a 16-entry `{uint64_t pool_gen, addr,
     size; VkBuffer buf; VkDeviceSize off; int valid;}` table indexed by
     stream/slot or a small hash; invalidate by `g_pool_gen`/address/size.
     This cuts the 0.89 % binary searches when alternating 12 vertex streams
     and UBOs every draw.
3. **Vertex-state / pipeline-hash caching:**
   - Add `uint64_t g_vstate_gen` incremented in the `OP_BIND_VATTR` and
     `OP_BIND_VSTREAM` handlers only when the new bytes differ from the old
     (`memcmp` before `memcpy`); these records are currently copied and set
     `g_state_dirty = 1` unconditionally (`nvn_vk.c:4493-4494`). Compare
     `OP_BIND_STATE`/blend/depth states similarly if the game rebinds equal
     objects.
   - In `prog_vk` cache the vertex-input portion of `state_hash` keyed by
     `g_vstate_gen` (`uint64_t vhash_gen, vhash`). Recompute the
     `pv->sh[0].nvin`/stream/attr/alpha/topology loop only when the generation
     changes; mix the cached value into the non-vertex base hash. This
     removes the 0.92 % `state_hash` self cost and the per-draw
     attr/stream loops for repeated states.
   - Replace `fmt_of`'s linear range scan (`dm/gfx/nvn/nvn_tex.c` lines
     13-31) with a 256-entry static lookup table built once (or a switch for
     the common ranges); it is called from `nvn_fmt_bpb` in per-draw
     vertex/index layout code (`fmt_of` 0.57 % self). Cache the vertex
     `element_end[16]`/`used_stream[16]` calculation per `(prog_vk,
     g_vstate_gen)` if profiling shows the loop still matters.
4. **Skip `index_extrema` for placed streams / lazy staging:**
   - In `nvkd_draw_common`, resolve used streams first. For each used stream,
     check `compute_vertex_source` (using the new overlap cache) and
     `placed_pool_find`; record `vbufs/voffsets` and `need_stage` per stream.
     Only if at least one stream needs staging should you compute
     `first_vertex/last_vertex` with `index_extrema()` (for indexed draws)
     and `element_end[16]`/format widths for the staged streams. In BotW
     `idx_kb = vtx_kb = 0`, so this removes ~2.4 % of replay CPU
     (`index_extrema` ~0.31 ms/frame) with no behavioral change. Keep the
     non-indexed `da->first`/`da->count` bounds and the unplaced staging path
     identical for other titles; add a unit test with a non-placed pool so
     the staged path still computes extrema and bounds correctly.
5. **Trim always-on instrumentation and environment reads:**
   - Make `prof_start`/`prof_add` (`nvn_vk.c:821-823`) `static inline` with
     `if (__builtin_expect(g_profile, 0))` around the clock read/update, or
     define no-op macros when profiling is compiled out. In the sampler run
     these calls cost ~0.8 % self.
   - Cache `NX_VK_PASSLOG` and `NX_VK_GPU_TIME` once in `vk_ready()` into
     static ints; replace `nx_env_bool("NX_VK_PASSLOG", 0)` in
     `nvkd_rp_close`, `nvn_image_shader_barrier`, `nvkd_barrier` and
     `mtl_present_locked`, and `NX_VK_GPU_TIME` in `mtl_present_locked`,
     with the cached flags. `getenv` is 0.41 % self; 148 samples come from
     `nvkd_barrier` and 50 from `nvkd_rp_close`.
6. **Descriptor-bound code not active on BotW but worth fixing generally:**
   `draw_tex_record` (6436) creates/destroys a `VkDescriptorPool`/set and
   framebuffer per call; when a game uses DrawTexture heavily, add a per-frame
   descriptor pool ring and reuse `fb_cache_get` (already used) and pipeline
   `draw_tex_pipeline` cache. BotW has `c_drawtex = 0`, so no measured gain
   here; do it with the generic batching work rather than for this route.
7. **Test plan:** `t_nvn_draw`, `t_nvn_drawtex`, `t_nvn_stage_bind`,
   `t_nvn_indexed`, `t_nvn_tex_ubo`, `t_nvn_view_swizzle`, `t_nvn_texture`,
   plus tool tests; then 2-run BotW free-run/default with `NX_VK_PROF=1`
   (check `PROF_DESC`, `PROF_EMIT`, `c_vp/c_sc/c_vbuf/c_ibuf`, `pdesc_skip`)
   and an unprofiled FPS A/B. Expected combined saving ~1–2 ms/frame.

### 7.5 Pipeline creation hitches (rank 7, P1)

**Goal:** remove 30–70 ms frames caused by first-time pipeline variant
compilation (observed 6–20 new pipelines in one frame; 48 ms in
`PROF_PIPELINE` on frame 4247 in the profiled run).

1. **Gate the unconditional feedback-loop pipeline flags first (cheap
   experiment).** `pvk_pipeline` (1275-1278), `clear_pipeline` (5653-5656)
   and the DrawTexture pipeline (6406-6409) set
   `VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT |
   DEPTH_STENCIL_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT` on **every** graphics
   pipeline whenever the device supports the extension, even though direct
   feedback sampling is disabled (`NX_VK_FEEDBACK_LOOP=0`) and images only
   get the feedback usage bit when that env is enabled
   (`nvn_vk.c:1990-1992`). Gate those pipeline flags behind the same
   `NX_VK_FEEDBACK_LOOP`/actual-feedback-image condition (or only set them
   when an attachment actually uses feedback-loop usage). This may let
   Honeykrisp skip feedback-loop constraints/lossless-compression
   interactions during pipeline compilation and state setup; verify rendering
   unchanged and compare pipeline compile time with `NX_VK_PROF` (no host
   correctness change expected).
2. **Persist the Vulkan pipeline cache more aggressively.**
   `nx_vk_pipeline_cache_save` is called on graceful exit; add periodic saves
   (e.g. after any batch of new pipelines/frame 300 summary, atomic
   temp+rename as already implemented) from the replay thread or a helper, and
   save on SIGTERM/window close/suspend paths (`dm_gfx_suspend` already calls
   `mtl_arch_save`/drain; wire `nx_vk_pipeline_cache_save` for the Vulkan
   host). Ensure the cache file path (`NX_VK_PIPELINE_CACHE` or `DM_TEMP`) is
   user-writable and not in the repository. This does not eliminate cold
   first-run hitches but makes every later run warm; the prepared script and
   bench should pass a persistent/warm cache for normal performance numbers
   and report cold-cache numbers separately.
3. **Prewarm known pipeline states during loading / ahead of first draw:**
   - Add an opt-in trace (`NX_VK_PIPE_TRACE=<path>`) in `pvk_pipeline` on a
     cache miss that writes a compact record of the shader stage keys
     (`pv->cserial`), `ncolor`/color formats/depth/samples (render-pass
     identity), and the NVN state fields that enter `state_hash`
     (polygon/depth/stencil/channel/blend/vertex input/alpha/topology). This
     is the Vulkan analogue of the profile's Metal `pso_manifest` data; the
     Metal tables are not directly reusable because pipeline keys include
     Vulkan render-pass handles and translated SPIR-V module objects.
   - Record one representative BotW route per scene (shrine start, Zora
     stand/pan, HUD/menus) with a warm pipeline cache; replay the captured
     records at startup/loading or when a scene's program set is known
     (`nvn_sparams`/scene load), calling `vkCreateGraphicsPipelines` with the
     pipeline cache off the frame loop while the loading screen is active.
     Skip entries already warm; validate the pipeline cache header path.
   - For future `nvn` titles, include this trace/prewarm as a preparation
     step alongside `pso_manifest` only after a generic trace format exists;
     do not ship game-derived captures in the repository (keep them in the
     prepared build folder like shader caches).
4. **Reduce variant cardinality with dynamic state (if Honeykrisp
   supports it):**
   - Query `VK_EXT_extended_dynamic_state`, `..._2`, `..._3` in `nx_vk.c`
     (enable features and add to `wanted[]` only if supported); add
     `VK_DYNAMIC_STATE_CULL_MODE`, `FRONT_FACE`, `PRIMITIVE_TOPOLOGY`,
     `DEPTH_TEST_ENABLE`, `DEPTH_WRITE_ENABLE`, `DEPTH_COMPARE_OP`,
     `STENCIL_*`, `PRIMITIVE_RESTART_ENABLE` etc. to `dyn[]` in
     `pvk_pipeline`, emit them in `nvkd_draw_common` with cached
     valid flags (use the same cache-across-pass logic from 7.4), and drop
     them from `state_hash`. This reduces both pipeline count and compile
     cost; test alpha/depth/stencil/draw tests carefully (state cache
     correctness is essential). If a state cannot be dynamic on the device,
     keep it in the pipeline key as today.
5. **Async compile caveat:** `vkCmdBindPipeline` needs a real `VkPipeline`
   when recording a draw, so simply moving `vkCreateGraphicsPipelines` to a
   worker does not remove the wait on the first draw that uses it unless
   compilation is started before that draw (program-link prewarm / previous
   frame's predicted states). A bounded async queue helps only for batches of
   new variants discovered together; measure first with the trace.
6. **Wire long-frame attribution:** implement `mtl_create_stats` /
   `mtl_create_ns` (currently stubs) to report Vulkan pipeline creations and
   time so `[longframe]` shows the 6–20 pipeline frames instead of
   "new pipelines 0"; also fix `pso_new`/`lib_new` TSV rows. Acceptance:
   cold-cache route max/p99 improves; warm-cache route has zero new
   pipelines in the timing window; no `[RED]` lines; render screenshots equal.

### 7.6 Texture lookup, view/framebuffer caches and `tex_gc` (rank 8, P1)

**Goal:** remove the ~1,000 fast-path misses/frame (540 no-view + 437
feedback), the global view-generation invalidation they suffer after every
retire, and the O(1,024)/O(256) scans in the retire path.

1. **Instrument the no-view miss first** (one-hour change, tells you which fix
   matters):
   - In `texid_image` (`nvn_vk_draw.inc:2625`) extend the existing
     `g_texid_miss_reason[]` counters with: `plain_view_state` was 0 vs 2,
     `fc->view == NULL`, `fc->img != fe->img`, `fc->vtype` mismatch,
     `fc->view_generation` stale, `e != e_pre` (feedback snapshot), and
     texture-id-slot collision. Print alongside the existing `prof: texid
     fast` line in `mtl_sub_commit`.
   - Run one `NX_VK_PROF=1` frame or a short BotW route and read the counts.
     If most no-view misses are `view_generation stale`, implement the
     per-texture generation below; if they are `fc->view == NULL` on every
     repeated bind, find why the slow path does not populate `g_tid_fast`
     (`e == e_pre && !(locked_ep & 1)` condition) rather than widening the
     cache blindly.
2. **Per-texture view generation instead of the global
   `g_sampled_view_generation`:**
   - Add `uint64_t view_gen` to `tex_ent` (in `nvn_vk.c` near the `tex_ent`
     definition). Initialize to 0 for a new entry and bump it whenever that
     texture's cached views can become invalid:
     - in `tex_retire()` for the retiring entry (before it is put on
       `g_tex_free`; this makes existing `g_tid_fast` entries reject on the
       `live/serial` check as well);
     - in `tex_drop_format_list()` (it replaces the image and creates a new
       view);
     - in `cached_view()` when its LRU slot is evicted: store the owning
       `tex_ent *owner` (and `owner_serial`) in `tex_view_ent`; if the owner
       is still live with that serial, bump `owner->view_gen`;
     - in `nvn_views_drop_image()` for matching live entries (perform the
       invalidation while the entry is still live, or look it up under
       `mu_lock`; do not free the actual `VkImageView` until the batch that
       may reference it retires — `sub_free_iv` already defers destruction
       through the batch free list).
   - Replace `fc->view_generation == g_sampled_view_generation` in
     `tid_fast_ent` with `fc->view_gen == fe->view_gen`; store
     `fe->view_gen` when populating `g_tid_fast`. Keep the existing
     `serial`, `img`, `vtype`, `live` checks. This lets an unrelated texture's
     view retirement stop invalidating every other texture's fast-path entry.
   - Do not try to cache the feedback-snapshot result in the normal fast
     path: the snapshot is a different `tex_ent` by design. Reducing
     `cl_feedback` is covered in 7.2.2.
3. **Make `nvn_views_drop_image` and `fb_cache_drop_view` batch/indexed:**
   - `nvn_views_drop_image` (1882) currently scans all `g_ntv` (up to 1,024)
     entries and all `TV_MEMO_N` (64) memo entries for each retired texture,
     then calls `tv_hash_rebuild()` for every removal. Add a secondary
     serial→entry index (e.g., bucket `g_tviews` by `serial` alone with a
     `serial_next` field) so a drop visits only matching entries; update it
     in `tv_hash_add`/`tv_hash_del`. In `tex_gc_drain`, accumulate removals
     and call `tv_hash_rebuild()` once after the whole batch (or delete via
     the existing hash key once per entry).
   - `fb_cache_drop_view` (1705) scans all 256 framebuffer entries for every
     dropped view (`sub_free_iv` calls it). Either keep a small per-view hash
     of framebuffer slots (a fixed 256-entry cache has ≤ 9 views each; a
     `view → slot` open-addressed table with tombstones is cheap) or add
     `fb_cache_invalidate_views(views, n)` called once per `tex_gc_drain`
     with all retired views: scan `g_fb_cache` once, mark matching entries
     free, queue their `sub_free_fb`, and remove the per-view scan from
     `sub_free_iv` (keep a fallback for direct view frees such as eviction or
     format-list rebuilds). Remember `sub_free_fb`/`sub_free_iv` are already
     deferred to the batch free list, so batching destruction is safe.
   - `tex_gc_drain` (962) allocates one `tex_gc` per retired texture via
     `calloc` in `tex_retire` (2894) and drains it at every `sub_submit`.
     Replace with a `tex_gc` freelist recycled after drain; in `tex_gc_drain`,
     free images last/in batch and do view/fb invalidation once. This should
     cut the 0.83 % `tex_gc_drain` inclusive share and the 0.25 %
     `fb_cache_drop_view` self share.
4. **Reduce slow-path lock cost after the miss rate falls:**
   - The slow path holds `g_mu` (`nvn_vk.c:166`) around `tid_find` and
     texture resolution. If misses remain a measurable cost, shard the
     texture-id/tex-entry lookup tables by `id`/`serial` high bits (or use a
     per-table `pthread_rwlock_t` with a read fast path) rather than a single
     recursive mutex. Preserve the existing lock order (`replay_lock` →
     `mu_lock`; never the reverse) and add a concurrency test; `mu_lock` is
     recursive because registration can re-enter.
   - `tex_stale`'s `nvn_flush_stamp` takes a lock (22 `pthread_mutex_lock`
     samples); it is already gated by `nvn_flush_epoch()` in the fast path.
     Keep that gate; if slow-path flushes remain frequent, cache the stamp
     per texture with the flush epoch as it does today instead of taking a
     table lock per bind.

### 7.7 Retire, allocations and command buffers (rank 9, P1)

**Goal:** cut `PROF_FREE` (0.83 ms/frame mean, 2.1 ms p99), `_int_malloc`
(0.55 %) and allocator lock contention across the 40 guest threads and the
replay thread.

1. **Reuse command buffers:**
   - Currently `rp_cb()` calls `nx_vk_oneshot_begin()` (one
     `vkAllocateCommandBuffers` from `vk->cmd_pool` and `vkBeginCommandBuffer`
     per batch) and `sub_retire_oldest` calls `vkFreeCommandBuffers` after
     the fence completes. `nx_vk_oneshot_end` similarly creates/destroys its
     own fence for uploads/readbacks.
   - Create `vk->cmd_pool` with
     `VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT` (check the current
     flags at `nx_vk.c:508`); keep a ring of reusable primary command buffers
     in `NxVk` (e.g., 16 entries with an in-use/free list) and a per-buffer
     slot in `sub_batch`. `rp_cb()` takes a free buffer and begins it;
     `sub_retire_oldest` returns it to the free list after the fence is
     confirmed (do not reset it while in flight). If the ring is exhausted,
     wait/poll for the oldest batch or grow it; the existing early-submit cap
     bounds in-flight batches. Use the same ring or a second small ring for
     `nx_vk_oneshot_begin/end`, reusing its fence from `g_fence_pool` rather
     than `vkCreateFence`/`vkWaitForFences`/`vkDestroyFence` per call.
   - Verify batch ordering: a reset command buffer from a completed batch is
     only reused after `sub_retire_oldest`, which is gated by the batch fence;
     never reuse `g_cb` before `vkEndCommandBuffer`/submit.
2. **Pool every per-batch/per-transient host object:**
   - `sub_batch` (`calloc`/`free` in `sub_submit`/`retire`), `sub_obj`
     (`sub_obj_new` calloc / `sub_frees_run` free), `sample_event`
     (`sample_append` calloc / retire free), `sample_pool` (calloc +
     `vkCreateQueryPool`/`vkDestroyQueryPool` per batch), `post_event` array
     (`realloc`/free) and `tex_gc` (`calloc`/free): add small freelists on the
     replay thread (or lock-free/mutex-protected for `tex_gc` pushed by guest
     threads; an atomic exchange LIFO works because nodes are never used while
     on the freelist). For `sample_pool`, keep the `VkQueryPool` object alive
     in an idle list after retire and reuse it (`vkCmdResetQueryPool` at next
     begin); destroy all pools only at device shutdown. This removes per-batch
     driver allocation/destruction and allocator calls from `PROF_FREE`.
   - `nq_job`, `nq_node`, `nq_receipt`, `nq_signal` and `nq_node.bytes`: the
     queue-worker/guest-submit path allocates/frees these per submission
     (`nvn_queue.inc:215-268`); `nq_bytes` reallocs a node buffer from zero
     every job and `nq_job_free` frees it. Keep a bounded free list of jobs/
     nodes/receipts and reuse node byte buffers by capacity class (4 KiB,
     16 KiB, 64 KiB, …); return buffers to the pool in `nq_job_free` instead
     of `free`. This reduces malloc lock contention between the guest submit
     thread and the replay thread. Be careful not to reuse a buffer of the
     same `nq_job` while it is still queued (the job owns them until freed
     after retirement/queue completion; the existing code already frees under
     `g_sub_mu` in the worker/queue path).
   - `dref_twin_refresh` (`2509`) allocates a `VkBufferImageCopy *regs` with
     `malloc` per refresh (and `hb_take` for staging); use a grow-only
     thread-local array (single replay thread) instead of malloc/free.
     Similarly cache the `uv`/scratch arrays already static in
     `nvkd_draw_common` (they are; keep that pattern in new code).
3. **`sub_retire_oldest` other costs:**
   - `vkGetQueryPoolResults` for samples/queries and `vkDestroyQueryPool` per
     batch are removed by replaying sample pools; keep query result reads
     only for pending events.
   - `sub_free_iv` calls `fb_cache_drop_view` for every destroyed view; combine
     with the batched invalidation in 7.6.3 rather than scanning per object.
   - Compute copyback (`comp_bytes` 59.7 KB/frame) is small and deferred; no
     change needed unless a game has large outputs.
4. **Acceptance:** `PROF_FREE` and `free`/`_int_malloc` samples should drop;
   check no validation errors/crashes over a 60 s route and thread tests
   (`ctest -R 'nvn|memory'`, tool tests). Watch for command-buffer reuse
   hazards under early submits and pending query pools; start with a generous
   ring and add counters for ring exhaustion.

### 7.8 Locks and serialization (rank 11, P2, architectural)

**Goal:** stop guest threads blocking behind the replay thread for a whole
frame, and stop `g_sub_mu` from serializing next-frame submit preparation with
current-frame replay.

1. **Measure first:** add per-lock wait-time/count telemetry (both worker and
   guest callers) for `g_sub_mu`, `g_replay_mu`, `g_mu`, `nq_mu` and
   `tex_fill`; print in the 300-frame report (`@sub_wait_ms` columns or log
   lines). The thread sampler currently only samples the replay worker, so
   guest-side lock waits are invisible; a tiny epoch-based wait counter is
   cheap.
2. **`g_sub_mu` overlap (`nvn_queue.inc:195-209,263-269`):**
   - Split `nvn_queue_submit`'s work into:
     1. **Parse/expand** (`nq_flatten`/`nq_record`, compact-record expansion
        and byte copy) into a job-owned arena: no shared graphics state, no
        lock;
     2. **Snapshot/pin** (`cap_rec_fields`/`nq_snapshot_object`:
        `mtl_tex_pin`, `mtl_prog_snapshot`, program/tex copy and `nvn_hm`
        insert): needs lifetime protection against replay retirement.
   - Move stage 1 outside `g_sub_mu`. For stage 2, either keep a short
     `g_sub_mu` critical section or replace it with a reference/pin protocol
     backed by `mu_lock`: a texture/program must be pinned before a concurrent
     `tex_retire`/`prog_release` can drop its host object, and release must
     take the same lock. Audit all `mtl_tex_release`/`mtl_prog_release` paths
     (which currently take `g_sub_mu`/`replay_lock`) before removing the
     lock; write a concurrency rationale in the code comment.
   - The queue worker currently holds `g_sub_mu` for the whole
     `mtl_exec`/`mtl_sub_commit`/`mtl_present`. If flatten moves out, the
     guest can parse the next frame's command list while the worker records
     the current one; only the snapshot/pin phase remains serialized.
   - Expected gain: hides guest-side command-list translation/flatten CPU
     (currently included in `@sub_cpu_ms` and blocked behind replay), improves
     overlap on pan frames; test with `DM_NVN_PROF=1` before/after to measure
     translation time and with a thread race/TSAN run.
3. **Defer `mtl_tex_release` (`nvn_vk.c:2916`) off the replay lock:**
   - Guest texture finalize paths call `mtl_tex_release` thousands of times
     per frame; each call acquires `g_replay_mu` + `mu_lock`, so these calls
     block while the replay thread encodes/submits a submission. Replace with
     a pending-release queue: guest thread stores `{serial, finalize_epoch}`
     in a lock-free/atomic singly-linked list (or mutex-protected list not
     held by worker), and the replay thread drains it at a safe point (before
     a submission or retire boundary) where no recorded command can reference
     the texture; at that point mark `finalized`, retire if unpinned, and
     enqueue the `tex_gc`. `mtl_tex_pin`/`unpin` must consult the pending
     state; pinned serials must stay live until unpinned, and a serial
     recreated before retirement must clear/merge pending state. Reuse the
     existing `pend_get_locked`/pin/finalize machinery for correctness.
   - Move `g_tex_gc_mu` to an atomic `g_tex_gc` head exchange (push from
     guest, `atomic_exchange` drain in `tex_gc_drain`) — no mutex needed for
     a singly-linked stack; `tex_gc` nodes are freed only after drain detach.
   - `mtl_wait`/`mtl_present`/`mtl_read_texels` still need replay_lock because
     they wait/read GPU results; those are once/frame or diagnostic and fine.
4. **`g_mu` sharding** (after 7.6): table lookups from guest registration/
   release and slow texture path; use per-shard locks keyed by id/serial, or
   a read-mostly epoch snapshot for lookups, preserving the existing
   `replay_lock → mu_lock` order. Keep the recursive lock initially; convert
   only after a correctness review and concurrency test.
5. **Acceptance:** measure per-lock wait telemetry and `@sub_cpu_ms`/FPS;
   run the thread tests (including TSAN where available), a memory/alias
   stress test, and BotW route with zero `[RED]`/crashes. This work is
   higher risk than 7.1–7.4 and should come after the low-risk wins.

### 7.9 Instrumentation and GPU timestamp fixes (rank 12/tooling)

**Goal:** make BotW's own GPU-time logic and the host's long-frame/pacing
metrics see real GPU work, and make the report columns truthful.

1. **Real GPU timestamps in the Vulkan host:**
   - Maintain a timestamp query pool (or reuse a ring of query pools) and
     record `vkCmdWriteTimestamp` at the start/end of each submission batch
     (and per `sub_cut`/segment if needed). Read results when the batch
     fence retires (same place `PROF_GPU`/`prof_qp` already does), convert
     with `timestampPeriod` and store in a per-frame ring (e.g., 16–64
     frames).
   - Implement `mtl_gpu_ms(frame)` and `mtl_gpu_span(frame, &t0, &t1)` against
     that ring; keep the profiler query path (`NX_VK_PROF`) optional instead
     of creating a timestamp pool only in prof mode. Beware: timestamp query
     commands themselves can create driver work; use one query pool with
     several slots and only when GPU-time reporting is needed (default on for
     `@gpu_ms`/frame-step, disabled with an env for A/B).
   - For BotW's NVN `TIMESTAMP`/`TIMESTAMP_TOP` reports
     (`nvn_report_counter`, 1410), either:
     - record a `vkCmdWriteTimestamp` in the command stream at the report
       point (TOP_OF_PIPE for top, BOTTOM_OF_PIPE for frame end) and defer
       writing `NVNcounterData` to guest memory until the owning batch
       retires, using a `counter_event` list analogous to `sample_event`;
       treat the pending report address as a GPU-written range so a render
       condition or CPU read of it calls `sub_flush()` first; or
     - at minimum, keep CPU timestamps only if tests show deferred semantics
       break a game; document the limitation in the game note. BotW's dynamic
       resolution/status uses these values; the 27 ms/25 ms thresholds in
       `dm/games/01007EF00011E000/README.md` are evaluated against the 60 Hz
       frame, so CPU record time is not a substitute for GPU time.
   - Validate with `t_nvn_indexed` (timestamp report tests), a unit test that
     compares timestamp monotonicity across batches, and BotW logs/output.
2. **Wire the remaining host stubs used by `hle_nvn.c` telemetry:**
   - `mtl_create_stats` / `mtl_create_ns`: count `vkCreateGraphicsPipelines`
     calls (all pipeline paths: `pvk_pipeline`, `clear_pipeline`,
     `draw_tex_pipeline`, compute pipelines) and accumulate wall/CPU ns so
     `@pso_new`/`@lib_new` and `[longframe]` report real values. Note
     `mtl_create_stats` expects cumulative counters (the caller takes
     differences), and `mtl_create_ns` cumulative ns.
   - `mtl_upload_ns_take`/`mtl_upload_gpu_ns_take`/`mtl_upload_bytes`:
     accumulate CPU upload time and bytes in `upload_guest_texture_impl` and
     staging paths; reset after `take`. `mtl_pkg_stats` for texture
     uploads/reuploads (even 0 for BotW), `mtl_bw`/`mtl_udc_saved_bytes` can
     report pass attachment load/store estimates from `rp_get`/draw masks if
     exact hardware counters are unavailable (label them host estimates in
     the log; do not present zeros as measured).
   - `thread_selfcounts` on Linux (`src/platform/linux/nx_host_stubs.c:24`):
     implement a best-effort instruction/cycle counter via `perf_event_open`
     on the calling thread if permitted, else return 0 with a one-time log
     that counters are unavailable; do not leave `@sub_instr` silently zero.
     `@mprotect_*`/`@faults` can be wired from `nx_mem` stat hooks for games
     that use write tracking.
   - Add a `@gpu_ms` column to `frames.tsv` once `mtl_gpu_ms` works, so
     `bench.py` reports GPU p50/p95 directly and `[longframe]` reports real
     GPU time instead of `0.0 ms`.
3. **Fix always-on profiling/env overhead** (also in 7.4.5): inline/gate
   `prof_start`/`prof_add`, cache `NX_VK_PASSLOG`/`NX_VK_GPU_TIME`/other
   per-draw env flags at init (`g_profile`, `g_debug`, texture dump flags are
   already cached; `barrier_keep_enabled`/`defer_clear_enabled` cache once).
   Audit `nx_env*` calls reachable from draw/emit/barrier/present hot paths;
   the `grep` list in §5.8 is a good checklist. Keep `NX_VK_PROF` logging
   off by default; its ~10 % overhead is acceptable only for relative
   profiling.
4. **Profiler/tooling documentation:** add a short `docs/reference/rendering.md`
   entry describing the Vulkan metrics that are real vs zero on Linux, and
   update `dm/tools/prof_report.py` notes if the binary build flags matter.
   For future measurements, expose `NX_VK_PROF` summary in a machine-readable
   line (or a `--json` option in a helper) so comparisons do not require
   parsing hundreds of thousands of log lines.

### 7.10 General / non-BotW fixes (keep out of BotW hot path)

1. **Memory write tracking (`src/memory/nx_mem.c`):** BotW has 0
   write-protection faults (`packaged textures` line), so do not change this
   for BotW. For games that use dirty tracking heavily:
   - In `nx_mem_dirty_commit` (229), fault-around: on a fault at host page
     `h`, walk adjacent host pages that are tracked `PROT_READ` in the same
     `NxMemRange` (bounded window, e.g. 16 pages) and `mprotect` the whole
     run RW once, marking all corresponding guest pages `DIRTY|TRACKED`;
     return the full dirty run via `first_dirty/dirty_len`. Return per-fault
     `dirty_len` can cover multiple pages (existing callers already use a
     range).
   - Similarly, group contiguous `PROT_READ` pages in
     `nx_mem_protect_tracked` (205); keep W^X transitions in
     `nx_mem_make_executable`/JIT code batched per contiguous region and
     avoid redundant `nx_icache_flush` on unchanged code.
   - Tests: `t_memory_16k`, dirty-span/fault tests, and a partial-upload game
     route; do not enable extra tracking on BotW.
2. **DrawTexture per-call allocations (`draw_tex_record`, 6436):** currently
   creates a `VkDescriptorPool`/descriptor set and acquires a framebuffer per
   call; for UI-heavy titles maintain a per-frame descriptor pool ring and
   reuse cached pipelines/framebuffers (already uses `fb_cache_get` and
   `draw_tex_pipeline`). BotW `c_drawtex=0`; no effect on this route.
3. **Frontend/audio/logging:** `nx_window_wait` already uses
   `SDL_WaitEventTimeout` (no 4 ms spin), audio uses an SDL stream callback
   (silent fallback only sleeps when no device); leave them. If a title logs
   on a hot path, move `nx_log` to a lock-free ring drained by a writer thread
   rather than holding `g_log_mu` across `fprintf`/`fflush`; BotW normally
   logs only every 300 frames/long frames so this is not a BotW bottleneck.
4. **Audio underruns:** the audio log shows ~0.32–0.47 ms render time against
   a 5 ms budget and 1,242 catch-up renders over the run; if audio underruns
   appear under load, the existing callback/256-frame hint should be audited
   separately, but it did not affect FPS in these runs.

### 7.11 Recommended implementation order and validation gates

Implement in this order; each step should be a separate commit/measurement
with the same route and session conditions:

| Phase | Changes | Expected effect | Gate |
|---|---|---|---|
| 0 (baseline) | Add the missing counters from 7.6.1 and 7.9 (Vulkan pipeline/longframe/GPU time, overlap cache hit/miss, lock waits) | Trustworthy attribution; no behavior change | Existing CTests/pytest; BotW route with `NX_VK_PROF`/sampler |
| 1 | 7.1 CPU affinity/QoS policy; 7.3 overlap bitmap; 7.4.4 skip `index_extrema`; 7.4.5/7.9.3 inline profiling/cache env; 7.4.3 state hash/`fmt_of` table | ~1.5–2.5 ms/frame host replay saving + avoids E-core/frequency collapse | Default zora-pan no sustained hold 2; free-run p50 lower; zero `[RED]`/pixel match |
| 2 | 7.4.1 cache persistence across passes; 7.4.2 descriptor `add_write`/image-use/placement cache; 7.6 texture view/fb cache; 7.7 object/command-buffer pools | ~0.8–1.5 ms/frame and fewer retire/alloc stalls | `ctest` 47 tests, pytest tools, BotW 2-run A/B + warm cache |
| 3 | 7.5 gate feedback flags, pipeline cache persistence/prewarm; 7.2.2 feedback snapshot cache; 7.2.3 depth clear experiment; 7.2.5 query lifetime | Remove 30–70 ms pipeline hitches, reduce pass/stream count and feedback copies | p95/p99/max improvement, screenshots, `t_nvn_texture`/`t_nvn_depth` |
| 4 | 7.8 locks (defer tex release, split flatten/snapshot, batch caches); 7.2.7 dynamic rendering prototype; 7.2.8 Mesa batching if driver fix | Remaining large architectural overlap gains; only after phases 1–3 are stable | Lock-wait telemetry, TSAN/thread tests, sustained route/soak |
| 5 | 7.9 GPU timestamps/report correctness; 7.10 generic `nx_mem`/DrawTexture work for other titles | Correct GPU-aware pacing/dynamic resolution and broader title support | `t_nvn_indexed` timestamps, BotW dynamic-resolution observation, other-title routes |

**Definition of done for the BotW 1080p route (headless baseline):**
- `scripts/bench.py --route zora-pan --runs 2 --headless` default and
  `DM_FPS_HOLD=off`, reporting median FPS/p50/p95/p99/max, `game_speed`,
  `red_lines == 0`, and `log.txt` frame-step hold history.
- No `hold 1 → 2` lock in standing/walking; pan segments ≥ 55 FPS target or
  explicitly documented remaining gap; free-run p95 ≤ 25 ms ideally, with
  installed P-core policy measured both pinned and unpinned.
- Warm pipeline-cache run has zero pipeline creations in the timer window;
  cold run shows only bounded hitch impact.
- `ctest` (all profile tests) and `python3 -m pytest dm/tools/tests -q` pass;
  visual checks with `NX_VK_PRESENT_DUMP`/`NX_VK_DRAWAT` and
  `NX_VK_VALIDATION=1` where available; memory/tests for 16K pages.

---

## 8. Artifacts and reproduction commands

- Run outputs:
  `games/The_Legend_of_Zelda_BotW/01007EF00011E000_build/bench/20261217-analysis/`
  - `release-ab/{base-1,free-1}/` — default and free-run release A/B
  - `prof-zora/base-1/` — `NX_VK_PROF=1` run and log
  - `sample-zora/base-1/` — `NX_PROF_SAMPLE` run and log
  - `pinned-ab/{pinned-1,pinned-free-1}/` — CPU affinity experiment (P-cores 4–11)
- Profile/sampler:
  `/tmp/opencode/prof-build/nxnative-asahi` (RelWithDebInfo,
  `-fno-omit-frame-pointer`), `/tmp/opencode/prof/zora.bin` (+ `.maps`,
  `.threads`), reports `/tmp/opencode/prof/zora_report.txt`,
  `/tmp/opencode/prof/zora_full.txt`, `/tmp/opencode/prof/zora_lines.txt`.
- CSV / analyzer:
  `/tmp/opencode/release_base.csv`, `release_free.csv`, `sample_free.csv`;
  `python3 scripts/frame_time_analyzer.py <csv>`.
- Commands used:

```sh
# sampling profile (free run)
python3 scripts/bench.py games/The_Legend_of_Zelda_BotW/01007EF00011E000_build \
  --route zora-pan --runs 1 --headless \
  --out games/The_Legend_of_Zelda_BotW/01007EF00011E000_build/bench/20261217-analysis/sample-zora \
  --variant base:host=/tmp/opencode/prof-build/nxnative-asahi \
  --env DM_FPS_HOLD=off --env NX_PROF_SAMPLE=/tmp/opencode/prof/zora.bin:1000
python3 dm/tools/prof_report.py /tmp/opencode/prof/zora.bin --top 5000

# per-submission profile (free run)
python3 scripts/bench.py games/The_Legend_of_Zelda_BotW/01007EF00011E000_build \
  --route zora-pan --runs 1 --headless \
  --out games/The_Legend_of_Zelda_BotW/01007EF00011E000_build/bench/20261217-analysis/prof-zora \
  --env DM_FPS_HOLD=off --env NX_VK_PROF=1

# release default vs free-run
python3 scripts/bench.py games/The_Legend_of_Zelda_BotW/01007EF00011E000_build \
  --route zora-pan --runs 1 --headless \
  --out games/The_Legend_of_Zelda_BotW/01007EF00011E000_build/bench/20261217-analysis/release-ab \
  --variant base: --variant free:DM_FPS_HOLD=off

# P-core affinity experiment (pinned-ab/; E-only variant was not run)
taskset -c 4-11 python3 scripts/bench.py ... --variant pinned: --variant pinned-free:DM_FPS_HOLD=off
```

Caveats: all runs are headless (no Vulkan swapchain/compositor present), single
samples except where A/B pairs are noted, with `SDL_AUDIODRIVER=dummy`. The
release A/B free run and sampling run were separate runs with several FPS
session variance; use the relative per-feature evidence and repeat with the
same host/session for acceptance. Profiled bucket times include the profiler's
own clock/log overhead; pipeline-cache cold start is included in these runs
(no `--pipeline-cache` was supplied). Line numbers are current-tree and may
drift after edits.

---

## 9. Implemented fixes and post-fix validation (2026-12-17)

This section records what was implemented from §7 after the baseline analysis,
and the measured result. The baseline numbers in §2–§3 are unchanged.

### 9.1 What was implemented

| §7 area | Implemented in the working tree | Still open / intentionally not changed |
|---|---|---|
| 7.1 CPU placement | `src/platform/linux/nx_platform.c/.h` detects P/E cores from sysfs capacity/frequency and pins critical host threads (replay, acquire, present, guest critical/main) to fast CPUs by default. `NX_CPU_PIN=off\|critical\|all` overrides it (`critical` is the default). | Linux QoS remains a no-op; frame-step policy was not changed. Mesa submit batching is not enabled (the measured regression is in `dm/games/01007EF00011E000/README.md`). |
| 7.3 Compute-write overlap | The pending-write set is merged into sorted spans (`CW_SPANS_MAX = 512`) with an epoch stamp and binary-search query; per-slot dirty bitmaps cover UBO/SSBO/vertex-buffer bindings; an 8-entry index-overlap cache avoids repeated index-range checks; `compute_vertex_source` is probed directly. | The architectural overlap/lock rework in 7.8 is not part of this pass. |
| 7.4 Descriptor/emit CPU | Persistent dynamic/descriptor state caches survive render passes and reset at command-buffer start or after direct binders. State/binding dedupe uses `memcmp` for vertex attribute/stream, texture/sampler/image and blend/depth/stencil/raster/colour state; `g_vstate_gen` advances only on real vertex-state changes. `state_hash` is cached, `fmt_of` is a table, and profiling helpers are inline. Indexed draws skip `index_extrema` when all used streams resolve to placed/computed buffers, with a 64-entry placed-buffer cache and a per-program vertex-layout cache. Push descriptors use a descriptor diff cache keyed by the stable `g_pvks` index, and `add_write` has a count-1 fast path. Per-texture view generations are monotonic across `tex_ent` slot reuse, and image-use tracking is epoch-stamped. Program-table caches (`g_last_pipe`, descriptor diff, bound draw program) use table indices instead of `prog_vk *`. | Further pass coalescing and dynamic rendering (7.2.7) are not done. |
| 7.5 Pipeline hitches | `mtl_create_stats` / `mtl_create_ns` now report real pipeline creation counts and nanoseconds (atomic counters around the graphics, compute, clear-triangle and DrawTexture pipeline creation sites), so `[longframe]` reports actual pipeline work. Feedback-loop pipeline creation flags are gated by `g_feedback_loop_on`. `vk_ready()` preserves env-requested flags (`NX_VK_PASSLOG`, `NX_VK_GPU_TIME`, `NX_VK_FEEDBACK_LOOP`) instead of overwriting them with cached values. | Async/prewarm pipeline compilation and 7.5 feedback-snapshot reuse were not kept; feedback snapshot cache changes were reverted because they broke `t_nvn_texture`. |
| 7.6 Texture/view/framebuffer | Linear-format range checks use 256-entry lookup tables in `dm/gfx/nvn/nvn_tex.c`. The texture view cache is invalidated per texture via monotonic `view_gen` and owner checks, not a global bump. `tex_gc` uses a replay-lock-protected freelist. | The full 7.6 cache redesign and `g_mu` sharding remain open. |
| 7.7 Retire / allocation | Vulkan command buffers are recycled through a 32-entry pool; `sub_obj`, sample event, sample pool and `tex_gc` use freelists; draw/dispatch descriptor scratch arrays are grow-only; evicted pipelines are destroyed on batch retirement instead of while recording. | Batch/lock redesign in 7.8 remains open. |
| 7.9 Instrumentation | Profiling helpers are inline and env flags are cached; `mtl_create_stats`/`mtl_create_ns` are no longer stubs. `mtl_gpu_ms`/`mtl_gpu_span` and real GPU timestamps are still zero/stubbed, so game-side dynamic-resolution and GPU-aware frame-step behavior are unchanged. | 7.9 GPU timestamp/report correctness remains open. |
| 7.10 General host work | No new BotW-specific rules were added; all changes above are host/driver-interface level. | General `nx_mem` / DrawTexture work for other titles remains open. |

### 9.2 Validation

- Host build: `cmake --build build-asahi -j12`.
- CTests: **47/47 passed** (`ctest --test-dir build-asahi --output-on-failure -j8`).
- Tool tests: **1695 passed, 99 skipped, 1436 subtests passed**
  (`python3 -m pytest dm/tools/tests -q`).
- BotW `zora-pan`, headless, fresh scratch/pipeline-cache per run:

| Run | Variant | FPS | p50 (ms) | p95 (ms) | p99 (ms) | max (ms) | game_speed | red_lines |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| Baseline (`20261217-analysis/release-ab`) | default, unpinned | 33.5 | 33.18 | 35.01 | 49.96 | 50.68 | 0.994 | 0 |
| Baseline (`20261217-analysis/release-ab`) | free-run, unpinned | 50.1 | 19.67 | 23.37 | 24.83 | 27.98 | 0.999 | 0 |
| Baseline (`20261217-analysis/pinned-ab`) | default, pinned P-cores | 46.8 | 16.93 | — | — | — | — | 0 |
| Baseline (`20261217-analysis/pinned-ab`) | free-run, pinned P-cores | 58.4 | 16.68 | 20.77 | — | — | — | 0 |
| `20261217-fixes3/base-1` | default, current tree | **46.2** | 17.10 | 33.62 | 34.64 | 66.42 | 0.997 | 0 |
| `20261217-fixes3/free-1` | free-run (`DM_FPS_HOLD=off`), current tree | **58.1** | 16.66 | 21.30 | 25.81 | 66.23 | 1.000 | 0 |
| `20261217-soak1` (3 runs, medians) | free-run, current tree | **58.2** | 16.65 | 21.01 | 25.56 | 47.29 | 1.000 | 0 |
| `20261217-fixes2/base-1` | default, earlier same-tree pass | 46.4 | 16.82 | 33.65 | 34.79 | 88.57 | 0.995 | 0 |
| `20261217-fixes2/free-1` | free-run, earlier same-tree pass | 58.1 | 16.65 | 21.16 | 24.87 | 51.27 | 1.000 | 0 |
| `20261217-fixes1/free-1` | free-run, earlier same-tree pass | 57.2 | 16.73 | 21.56 | 25.97 | 105.88 | 1.001 | 0 |

The current tree therefore restores the pinned default/free-run performance
without requiring an external `taskset`, and improves free-run p50/p95 over
the unpinned baseline. Default-mode p95 remains around 33 ms because the game
still drops into its own hold-2 (33.3 ms) pacing on late pan frames; fixing
that needs the remaining GPU-submit/pass-count work in §5.1–§5.2, not host
caching. The free-run max still shows cold-cache pipeline-compilation hitches
on new shader combinations (pipeline cache is fresh per run).

Artifacts for these runs are in
`games/The_Legend_of_Zelda_BotW/01007EF00011E000_build/bench/20261217-fixes3/`,
`.../20261217-soak1/`, `.../20261217-fixes2/` and `.../20261217-fixes1/`. The
host CPU-affinity policy is logged as `cpu affinity: 8 fast CPUs of 12 allowed`;
set `NX_CPU_PIN=off` to reproduce the unpinned baseline placement.

### 9.3 Game speed on 1.5.0 and the stats overlay (2026-12-17)

- **Fixed Link's double speed on the prepared 1.5.0 build.** The game's
  `setWaitVsyncInterval` (`main+0xdcad20`) stores the interval through
  `main+0xdcb15c`, which clamps it to at least 2 vsyncs; the 60 fps frame-step
  stub hands it 1, so the stored interval read back by `ksys::VFR::updateInterval`
  (`main+0x11c10fc`) stayed at 2, giving ratio 2/2 = 1.0 every 16.7 ms frame.
  The stub's game-time counter added the pre-clamp step, so the log still read
  1.000 while the world, Link on foot and the horse ran at double speed. Two
  registered cuts in `dm/games/01007EF00011E000/patches.py` for main
  `16a91992…` (`main+0xdcb16c` and `main+0xdcb174`) lift the stored floor from
  2 to 1; the prepared `patched_v720896/main.patched.bin` and its cut/changed
  tables were updated in place. Headless Hateno runs at `DM_FPS_TARGET=30`
  (native speed) and target 60 after the fix show matching displacement over
  the same walk window; `bench/speedfix30/` and `bench/speedfix60/`.
- **Added the Linux window performance overlay.** The Vulkan presenter now
  draws one-second rolling FPS, process CPU% (100% = all logical CPUs, capped
  at 100%), GPU busy% (from pooled timestamp queries around NVN replay
  batches, capped at 100%) and RSS memory in the top-right corner by default
  (`NX_OSD=0` disables it); the overlay render pass is restricted to the panel
  rectangle. `DM_OPMODE` now defaults to docked (console, 1920×1080) for every
  game on the Linux front end, and the launcher's Console mode row defaults to
  Docked; see
  [Performance overlay in the Linux Vulkan window](reference/rendering.md#performance-overlay-in-the-linux-vulkan-window).
  Headless runs do not create it and pay no timestamp-query cost.
- **Soft textures and frame-step hitches (2026-12-17).** The docked 1600×900
  world textures sampled one mip coarser than desktop players expect; the
  coherent BC1 mip chains (`24e61`, `24d02`) were verified by dumping them.
  `nvn_lod_bias -1` on BOTW surfaces (shared `nvn_aniso.h` surface-sampler
  predicate; `NX_VK_LOD_BIAS` override) sharpened a same-frame A/B (sampler
  alternated every present at frame 2396) by about 18% high-pass texture
  detail without touching lookups, shadow maps or single-LOD reads. Pipeline
  compile hitches no longer step the frame hold: `nvn_fstep.h` `hitch` from
  `fstep_tick`/`mtl_create_stats` keeps hold 1 through the Hateno load's
  190-new-pipeline / 261 ms frames while still paying their time back as debt.
  Checks: CTest 47/47, docs/env-switch/launcher-settings tests 24 passed,
  `t_aniso` passed, and the new `t_fstep` hitch cases passed.
- **Windowed check (virtual 1920×1080 KWin Wayland, 36–44 s Hateno route,**
  `NX_VK_SWAP_DUMP`, warm pipeline cache): 58.0 FPS, frame p50 16.48 ms,
  p95 21.53 ms, p99 40.84 ms, 11 over budget, no hold changes, 0 red lines;
  the captured frame shows the overlay (`FPS 59.9 CPU 12% GPU 76% MEM 398 MB`)
  and the Hateno scene with the sharper textures. Headless same route/cache:
  59.2 FPS, p50 16.58 ms, p95 20.83 ms, p99 33.4 ms, 5 over budget, no hold
  changes, 0 red lines.
- **Final checks (2026-12-17):** CTests **47/47 passed**; tool tests **1695
  passed, 99 skipped, 1436 subtests passed**; docs tests **6 passed**. Final
  headless run on the current Hateno save (`zora-pan` keys, 45–100 s window,
  fresh cache, `bench/20261217-final-speedfix/`): default **60.0 FPS** (p50
  16.64 ms, p95 19.49 ms, p99 20.82 ms), free-run **60.0 FPS** (p50 16.64 ms,
  p95 19.44 ms, p99 20.60 ms), **game_speed 1.000**, 0 red lines.

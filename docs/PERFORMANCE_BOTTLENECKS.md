# Performance bottleneck analysis

Static review of the first-party host code (`src/`, `dm/host`, `dm/gfx/nvn`). The third-party code
in `dm/third_party` was not reviewed. Nothing here was profiled. Every item is a candidate, so
confirm it with `scripts/bench.py` or the built-in `g_profile` counters before you change code.
Line numbers are from the current tree.

## High impact

### 1. Pipeline creation happens on the replay thread, mid-frame
[nvn_vk_draw.inc](../src/graphics/nvn/nvn_vk_draw.inc#L1218) (also L4425 and L5081) calls
`vkCreateGraphicsPipelines` inline when a draw's state key misses the per-program cache.
- Each program keeps only `GRAPHICS_PIPELINE_VARIANTS = 8` variants ([L500](../src/graphics/nvn/nvn_vk_draw.inc#L500)).
  The oldest is evicted and destroyed (L1223) and the list is shifted with `memmove`. A program that
  uses more than 8 state combinations (blend, depth, format, render-pass) recompiles pipelines
  repeatedly, and each compile is a visible hitch on Honeykrisp.
- The on-disk `VkPipelineCache` ([nx_vk.c](../src/graphics/vulkan/nx_vk.c#L662)) softens repeat
  runs. It does not remove the first-run stutter.
- Suggestions:
  - Raise or make adaptive the variant count, and evict by LRU rather than FIFO.
  - Compile pipelines on a worker thread, or ahead of time, when a program is linked
    (VK_EXT_graphics_pipeline_library if Honeykrisp exposes it).
  - Use `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT` plus an async fallback.
  - Make more state dynamic (`VK_EXT_extended_dynamic_state*`). Only viewport, scissor and
    stencil reference are dynamic today ([L1206](../src/graphics/nvn/nvn_vk_draw.inc#L1206)),
    so blend constants, cull, front face, depth and stencil state all multiply the variant count.

### 2. Render passes and framebuffers are created on demand
- `vkCreateFramebuffer` and `vkCreateImageView` appear at
  [L1601](../src/graphics/nvn/nvn_vk_draw.inc#L1601), L4589-4596, L4955-4964 and L5226-5228.
  The main path has a 256-entry framebuffer cache, but clear, blit and DrawTexture
  paths create and destroy objects per call.
- DrawTexture ([L5221](../src/graphics/nvn/nvn_vk_draw.inc#L5221)) creates a descriptor pool,
  allocates a set and creates a framebuffer on every call. For UI-heavy games that run many
  DrawTexture calls per frame, this is a large driver cost.
- Suggestions: use a per-frame descriptor-pool ring that is reset (not created and destroyed), and
  cache DrawTexture framebuffers in the existing FB cache. Consider
  `VK_KHR_dynamic_rendering` to remove render passes and framebuffers entirely.

### 3. Synchronous GPU waits (`sub_flush` / `mtl_wait`)
- `sub_flush` ([nvn_vk.c](../src/graphics/nvn/nvn_vk.c#L713)) submits and then calls
  `sub_wait_all`, which blocks the CPU until the GPU is idle. It runs whenever the CPU must read GPU results
  (readbacks, fences, query results). Each call drains the whole pipeline, so CPU and GPU stop
  overlapping.
- `mtl_wait` ([nvn_vk.c](../src/graphics/nvn/nvn_vk.c#L2056)) calls `sub_submit` and then waits on
  one fence while holding `replay_lock`. The replay mutex is held for the whole GPU wait, which blocks
  other threads that record work.
- One-shot submits in `nx_vk.c` ([L630-645](../src/graphics/vulkan/nx_vk.c#L630)) create a fence,
  submit, wait and destroy for every call. `vkDeviceWaitIdle` is used on swapchain recreation (L801).
  This is acceptable for rare events but not per frame.
- Suggestions: count how often each flush reason fires per frame. Use timeline semaphores
  instead of per-batch fences. Release `replay_lock` while waiting. Replace blocking readbacks
  with deferred, fence-tracked ones where the guest allows.

### 4. Guest write-tracking uses one `mprotect` and one fault per dirty page
[nx_mem.c](../src/memory/nx_mem.c#L224) `nx_mem_dirty_commit` runs `mprotect` on a single host
page for each write fault, then marks the guest pages dirty. `nx_mem.c:97` does the same for permission
changes.
- A game that touches many tracked pages (texture or buffer uploads through tracked
  memory) pays one SIGSEGV, one signal handler and one `mprotect` syscall per page. That costs microseconds each.
- The page size is the host page size. Asahi uses 16 KiB pages, so each fault covers 4 guest
  pages, which is already coarser than a 4 KiB page.
- Suggestions: batch-unprotect a run of adjacent pages on a fault (fault-around), and use
  `userfaultfd` write-protect or soft-dirty bits where available. Avoid tracking memory that is
  uploaded wholesale every frame; treat it as always dirty instead.
- `nx_icache_flush` ([L304](../src/memory/nx_mem.c#L304)) and the W^X `mprotect` transitions used
  for JIT patching ([L307](../src/memory/nx_mem.c#L307)) should be batched per code region, not per patch.

## Medium impact

### 5. Per-dispatch heap allocation (compute path)
Fixed: the compute dispatch path now uses the draw path's grow-only scratch
(`nvn_vk_draw.inc`, `nvkd_compute` dispatch setup) instead of seven
`calloc`/`free` pairs per dispatch. `vkUpdateDescriptorSets` copies the writes
before recording and `sub_free_hbuf` copies the upload block out of each
`hbuf`, so no recorded state points into the scratch.

### 6. One global mutex around the Vulkan layer
`mu_lock()` is used at 26 call sites in `nvn_vk.c` and `nvn_vk_draw.inc`
([nvn_vk.c:131](../src/graphics/nvn/nvn_vk.c#L131)). It calls `pthread_once` every time it takes the
lock. It is also held across `vkCreateSampler` ([L1385](../src/graphics/nvn/nvn_vk_draw.inc#L1385)).
Guest threads that make NVN calls, such as texture and sampler registration, contend with the
replay thread. There is also `g_replay_mu`, `g_tex_gc_mu` and `g_cb_ext_mu`. Consider reader/writer
locks or sharding. Take `pthread_once` out of the fast path by initializing the lock in
startup. Create samplers outside the lock, or cache them by a hash of their parameters.

### 7. Sampler cache miss path
The sampler lookup ([nvn_vk_draw.inc:1370-1396](../src/graphics/nvn/nvn_vk_draw.inc#L1370))
creates a `VkSampler` under the global lock, and the unregistered-handle fallback creates a new
sampler on **every call** and never caches it (L1395). This leaks an object per call and
costs a driver call each time. Cache the default sampler once.

### 8. Descriptor update cost per draw
[L3501-3504](../src/graphics/nvn/nvn_vk_draw.inc#L3501) does `memcmp` on buffer and image infos to skip
redundant writes. That is a good idea, but it still runs per binding per draw. Consider
dirty bits set at bind time, or `VK_EXT_descriptor_buffer` / push descriptors, to avoid the
compare-and-update cycle.

### 9. Fixed-size small caches with linear scans
- The framebuffer cache scans 256 entries linearly with `memcmp` on every lookup
  ([L1563-1590](../src/graphics/nvn/nvn_vk_draw.inc#L1563)). Use a hash.
- The pipeline variant lookup (L1000) scans up to 8 entries per draw. This is cheap, but the
  last-pipeline shortcut (`g_last_pipe*`) hides it only for repeated draws.
- The clear-pipeline cache (L4364) is also a linear scan.

## Low impact / latency

### 10. Polling loops with fixed sleeps
- The main thread polls the window every 4 ms with `nanosleep`
  ([nx_front.c:50](../src/platform/linux/nx_front.c#L50)). That is cheap, but it adds up to 4 ms of input
  latency on the window thread and wakes the CPU 250 times a second. Use SDL's
  `SDL_WaitEventTimeout` instead.
- The audio output thread sleeps and relocks `o->mu` in a loop
  ([nx_audio_sdl.c:89-102](../src/platform/linux/nx_audio_sdl.c#L89)). An SDL audio stream callback
  or a condition variable would cut wakeups and underrun risk.

### 11. Logging under a global mutex
`nx_platform.c` takes `g_log_mu` for every log line (L25, 51, 67). Any log line that is on the hot
path serializes guest threads. Check that `[RED]` and per-frame logs are rate-limited, and consider a
lock-free ring buffer drained by one writer thread.

## Suggested measurement order

1. Run `scripts/bench.py` with `g_profile` enabled. Look at `PROF_GPU` (time blocked on
   fences), `PROF_FREE` and `g_prof_disp_alloc`.
2. Count pipeline creations and flushes per frame (items 1 and 3). Those two usually
   explain frame-time spikes.
3. Count write faults per frame in `nx_mem_dirty_commit` (item 4).
4. Use `perf record` on the replay thread to check lock contention (item 6).
5. Fix the items in order of measured cost. Items 5 and 7 are small, safe changes to start with.

// NVN replay backend on Vulkan.
//
// The interface layer (dm/gfx/nvn/hle_nvn.c) records NVN commands into the
// game's command memory. This file owns the host-side objects those records
// name and submits the Vulkan work. The first milestone is deliberately the
// core path: pools, textures, samplers, programs, render-target selection,
// clears, buffer copies/fills, events, fences and submission. Draws and
// dispatches are the next block and report their unsupported state instead of
// drawing a wrong picture.
#include "dm.h"
#include "nvn_obj.h"
#include "nvn_mtl.h"
#include "nvn_tex.h"
#include "nvn_deswizzle.h"
#include "nvn_timestamp.h"
#include "nvn_aniso.h"
#include "nvn_vk_state.h"
#include "nvn_spv_builtin.h"
#include "nvn_upscaler_spv.h"
#include "nvn_upscaler.h"
#include "graphics/vulkan/nx_vk.h"
#include "memory/nx_mem.h"
#include "platform/linux/nx_front.h"
#include "platform/linux/nx_platform.h"
#ifdef NXNATIVE_TEST_SHADERS
#include "spv_smoke.h"
#endif

#include <fcntl.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>

extern int nvn_host_readable(uint64_t address, uint64_t size);
extern uint64_t nvn_sparse_gen(void);
enum {
    RP_CLOSE_OTHER = 0, RP_CLOSE_TARGET, RP_CLOSE_SUBMIT, RP_CLOSE_DISPATCH,
    RP_CLOSE_BARRIER, RP_CLOSE_SHADER_BARRIER, RP_CLOSE_COPY, RP_CLOSE_CLEAR,
    RP_CLOSE_FEEDBACK, RP_CLOSE_UPLOAD, RP_CLOSE_TEX_REBUILD, RP_CLOSE_LAYOUT,
    RP_CLOSE_READBACK, RP_CLOSE_COUNTER, RP_CLOSE_DRAW_TEX, RP_CLOSE_COUNT
};
void nvkd_rp_close(int why);   // the open render pass, in nvn_vk_draw.inc
uint64_t g_last_window_draw;
static uint64_t g_hbuf_bytes, g_hbuf_calls, g_hbuf_big;

typedef struct {
    uint64_t lo, hi;
    int addressed;   // the game holds a GPU address in this range (nvnBufferInitialize / nvnTextureGetTextureAddress): raw global memory may reach it
    int placed;      // 1: mmem is mapped directly at [lo, hi) via VK_EXT_map_memory_placed (zero-copy)
    VkBuffer mbuf;   // raw-global-memory / zero-copy buffer of this pool, device-addressed
    VkDeviceMemory mmem;
    void *mmap;
    uint64_t mgpu, msize;
} pool_ent;

typedef struct tex_ent {
    uint64_t serial, generation;
    tex_t t;
    int live, index;
    int active_pos;                   // 1-based index in g_active_tex while live or referenced
    unsigned pins;
    int finalized;
    int hnext;                        // next entry in the serial hash bucket (index + 1)
    struct tex_ent *storage;          // shared image owner, or NULL for an owning entry
    unsigned storage_refs;            // active aliases of an owning entry
    int storage_next;                 // next image owner in the storage hash (index + 1)
    int storage_indexed;
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkFormat fmt;
    VkRenderPass rp;
    VkFramebuffer fb;
    VkImageViewType view_type;
    VkImageAspectFlags aspect;
    uint32_t layers, levels, samples;
    int can_attach;                   // the format supports this image's attachment aspect
    int can_sample;                   // the format supports sampled reads
    int can_storage;                  // this image was created for storage access
    int block_attachment;             // an uncompressed attachment view may write the blocks
    int recycled_dirty;               // recycled from img_pool; zero-clear before uninitialized attachment load
    uint64_t view_gen;                // bumped when this texture's cached views are invalidated
    uint64_t use_epoch;               // draw epoch that last added this texture to image_uses
    uint32_t use_slot;                // index in that draw's image_uses array
    int has_fmt_list;                 // created with VkImageFormatListCreateInfo (only nx_vk_format_list_compatible views legal)
    int has_ikey;
    VkImageType ikey_type;
    uint32_t ikey_w, ikey_h, ikey_d;
    VkImageCreateFlags ikey_flags;
    VkImageUsageFlags ikey_usage;
    uint8_t plain_view_state;         // 0 unknown, 1 sampled view matches e->view, 2 custom view needed
    VkImageLayout layout;
    int gpu_dirty;                    // last write was ours; otherwise the guest memory is uploaded
    uint64_t wgen, rgen;              // GPU write generation, and the one last ordered for reads
    // The CPU upload is current as of this flush serial: NVN requires the game
    // to flush a range after writing it for the GPU to see it, so a texture is
    // re-uploaded when its storage was flushed since, instead of at every draw
    // (Super Mario Odyssey sampled about 600 textures a frame and uploaded
    // each one again, 45 ms).
    int up_valid;
    uint64_t up_flush, up_flush_epoch;
    size_t up_size;
} tex_ent;

// `layout` is tracked once per NVN texture, so every explicit transition must
// cover the complete Vulkan image. This keeps mip and array subresources in
// the same layout state as the texture-level tracker.
static VkImageSubresourceRange tex_subresources(const tex_ent *e) {
    return (VkImageSubresourceRange){e->aspect, 0, e->levels, 0, e->layers};
}

typedef struct {
    uint64_t serial;
    prog_t p;
    int live;
} prog_ent;

typedef struct {
    int id;
    samp_par p;
    VkSampler vk;
    VkSampler vk_nocmp;   // same sampler with compare turned off (non-Dref sampling)
} samp_ent;

typedef struct {
    volatile uint32_t *val;
    uint32_t mode, value;
} post_event;

static NxVk g_vk;
// Emit one image barrier for a texture. With maintenance9 enabled, a barrier
// over a 3D array-compatible image may span several mip levels only when its
// layer range is VK_REMAINING_ARRAY_LAYERS (VUID-VkImageMemoryBarrier-
// maintenance9-10799); split such ranges into one barrier per level.
static void tex_barrier(VkCommandBuffer cb, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage,
                        const tex_ent *e, const VkImageMemoryBarrier *b) {
    if (!g_vk.caps.maintenance9 || e->t.d.target != NVN_TEXTURE_TARGET_3D ||
        b->subresourceRange.levelCount <= 1 ||
        b->subresourceRange.layerCount == VK_REMAINING_ARRAY_LAYERS) {
        vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, b);
        return;
    }
    VkImageMemoryBarrier one = *b;
    one.subresourceRange.levelCount = 1;
    for (uint32_t l = 0; l < b->subresourceRange.levelCount; l++) {
        one.subresourceRange.baseMipLevel = b->subresourceRange.baseMipLevel + l;
        vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &one);
    }
}

static PFN_vkCmdPushDescriptorSetKHR g_push_descriptor_set;
static uint32_t g_max_push_descriptors;
static _Atomic int g_vk_ready;
static int g_pipeline_dirty;
// NVN binds programs per stage (BindProgram's mask): a game may bind its
// vertex program and its fragment program separately, as Unity does (The
// Somnium Files, Picross S). Stage 5 is compute, which NVN binds apart from
// the graphics stages. Each slot holds the program that last claimed it.
static const prog_t *g_bound_stage[6];
// NVN state outlives a submission, and the queue frees the snapshots it made
// for one when it completes. The replay keeps its own copies of the objects
// its persistent state points at (render targets and per-stage programs), or
// the next submission would read freed memory.
static tex_t g_rt_color_copy[8], g_rt_depth_copy;
static prog_t g_bound_prog_copy[6];
static uint64_t g_vbuf_addr, g_vbuf_size;
// Recursive: a guest thread registers a texture (g_mu) and looks it up again
// inside the same call; replay lookups take it too, against that registration.
static pthread_mutex_t g_mu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static void mu_lock(void) { pthread_mutex_lock(&g_mu); }
static void mu_unlock(void) { pthread_mutex_unlock(&g_mu); }

// Registered texture and image ids, looked up on every draw. The guest thread
// registers them while the replay looks them up: the maps take g_mu, and the
// entries are addressed by index so a realloc of their array is safe.
static tex_id_ent *tid_find_locked(int id) {
    if (!g_tid_hash) return NULL;
    for (int i = g_tid_hash[id_hash_bucket(id, g_tid_hash_n)]; i; i = g_tids[i - 1].hnext)
        if (g_tids[i - 1].id == id) return &g_tids[i - 1];
    return NULL;
}
static tex_id_ent *tid_find(int id) {
    mu_lock();
    tex_id_ent *r = tid_find_locked(id);
    mu_unlock();
    return r;
}
static img_id_ent *imgid_find(int id) {
    mu_lock();
    img_id_ent *r = NULL;
    if (g_img_hash)
        for (int i = g_img_hash[id_hash_bucket(id, g_img_hash_n)]; i && !r; i = g_imgids[i - 1].hnext)
            if (g_imgids[i - 1].id == id) r = &g_imgids[i - 1];
    mu_unlock();
    return r;
}

static pool_ent *g_pools; static int g_npools, g_cpools;
// Pool insertion and removal move the table entries. Retain the last range
// by value and invalidate it when the table changes.
static _Atomic uint64_t g_pool_generation = 1;
static _Thread_local struct { pool_ent range; uint64_t generation; } g_pool_last_hit;
// Replaying a draw can retain an entry while other textures are initialized.
// The index array can grow without moving any entries in these blocks.
enum { TEX_BLOCK_ENTRIES = 256 };
static tex_ent **g_tex_blocks;
static int g_ntex;
static int *g_active_tex;             // indices of entries with live || storage_refs
// The memory range and creation generation of each entry in g_active_tex, in
// the same slots. Exact overlap checks can scan these 24-byte entries instead
// of chasing 1 KiB tex_ent records through the block table. Breath of the Wild
// can have over 40,000 active textures during gameplay.
typedef struct { uint64_t lo, hi, gen; } tex_range;
static tex_range *g_active_range;
static int g_nactive_tex, g_active_tex_cap;
static _Atomic uint64_t g_tex_generation;
// Address buckets are an inexpensive rejection test for writes into memory
// that no texture uses. Addresses 8 GiB apart share a bucket, so a hit still
// requires an exact range scan. All counts are maintained under g_mu.
enum { TEX_ADDRESS_SHIFT = 16, TEX_ADDRESS_BUCKETS = 1 << 17 };
static uint32_t g_texture_address_count[TEX_ADDRESS_BUCKETS];
static unsigned g_texture_address_wide;

static void tex_address_track(tex_range range, int add) {
    if (range.lo >= range.hi) return;
    uint64_t first = range.lo >> TEX_ADDRESS_SHIFT;
    uint64_t last = (range.hi - 1) >> TEX_ADDRESS_SHIFT;
    if (last - first >= TEX_ADDRESS_BUCKETS) {
        g_texture_address_wide += add;
        return;
    }
    for (uint64_t page = first; page <= last; page++)
        g_texture_address_count[page & (TEX_ADDRESS_BUCKETS - 1)] += add;
}

static int tex_address_maybe_used(uint64_t lo, uint64_t hi) {
    if (lo >= hi) return 0;
    uint64_t first = lo >> TEX_ADDRESS_SHIFT;
    uint64_t last = (hi - 1) >> TEX_ADDRESS_SHIFT;
    if (g_texture_address_wide || last - first >= TEX_ADDRESS_BUCKETS) return 1;
    for (uint64_t page = first; page <= last; page++)
        if (g_texture_address_count[page & (TEX_ADDRESS_BUCKETS - 1)]) return 1;
    return 0;
}

static tex_ent *tex_at(int index) {
    return &g_tex_blocks[index / TEX_BLOCK_ENTRIES][index % TEX_BLOCK_ENTRIES];
}

static tex_range tex_range_of(const tex_ent *e) {
    uintptr_t lo = e->t.mem ? (uintptr_t)e->t.mem : 0;
    return (tex_range){lo, lo ? lo + e->t.L.size : 0, e->generation};
}

static void tex_active_add(tex_ent *e) {
    if (e->active_pos) return;
    if (g_nactive_tex == g_active_tex_cap) {
        int cap = g_active_tex_cap ? g_active_tex_cap * 2 : 256;
        int *arr = realloc(g_active_tex, (size_t)cap * sizeof *arr);
        if (!arr) die("NVN Vulkan active texture table allocation failed");
        tex_range *ranges = realloc(g_active_range, (size_t)cap * sizeof *ranges);
        if (!ranges) die("NVN Vulkan active texture range table allocation failed");
        g_active_tex = arr;
        g_active_range = ranges;
        g_active_tex_cap = cap;
    }
    g_active_tex[g_nactive_tex] = e->index;
    g_active_range[g_nactive_tex] = tex_range_of(e);
    tex_address_track(g_active_range[g_nactive_tex], 1);
    e->active_pos = ++g_nactive_tex;
}

static void tex_active_remove(tex_ent *e) {
    int pos = e->active_pos;
    if (!pos) return;
    int idx = pos - 1;
    tex_address_track(g_active_range[idx], -1);
    int last = --g_nactive_tex;
    if (idx != last) {
        int moved = g_active_tex[last];
        g_active_tex[idx] = moved;
        g_active_range[idx] = g_active_range[last];
        tex_at(moved)->active_pos = pos;
    }
    e->active_pos = 0;
}
// Textures are looked up by serial on every sampled binding, and a game
// initializes (and finalizes) thousands of them: a linear scan over every one
// ever seen cost Super Mario Odyssey 15 ms a frame once it held 20,000
// entries. The hash makes the lookup constant time and the free list reuses a
// finalized texture's entry, whose Vulkan objects are destroyed with the batch
// that may still read them.
static int *g_tex_buckets; static int g_tex_nbuckets;   // index + 1, 0 empty
static int g_tex_free;                                  // first free entry, index + 1
static _Atomic uint64_t g_tex_retire_gen = 1;
static _Atomic uint64_t g_tid_epoch = 2; // even: stable, odd: tid/texture mutation in progress
static _Atomic uint64_t g_samp_gen = 1;
static int g_state_dirty = 1;
static int g_push_dirty = 1;
static VkPipelineLayout g_cur_push_pl = VK_NULL_HANDLE;
static void fb_cache_drop_view(VkImageView iv);
static void staging_cache_clear(void);
static uint64_t g_drv_gen[3][6];
static int g_rt_cache_valid;
static size_t g_draw_pvk_idx;
static void staging_cache_invalidate_range(uint64_t addr, uint64_t size);
static void desc_cache_reset(void);
static void tid_fast_bump_id(int id);
enum { UB_DYN_N = 1024 };
static uint64_t g_ub_dyn_pages[UB_DYN_N];
static int g_ub_dyn_overflow;
static uint64_t g_placed_ubo_lo = UINT64_MAX, g_placed_ubo_hi;
static void ub_dyn_mark(uint64_t addr, uint64_t size) {
    if (!size || g_ub_dyn_overflow) return;
    uint64_t p0 = addr >> 12, p1 = (addr + size - 1) >> 12;
    for (uint64_t pg = p0; pg <= p1; pg++) {
        uint64_t key = pg + 1;
        uint32_t h = (uint32_t)(pg * 2654435761ull) & (UB_DYN_N - 1);
        int placed = 0;
        for (int probe = 0; probe < 16; probe++) {
            uint32_t idx = (h + (uint32_t)probe) & (UB_DYN_N - 1);
            if (g_ub_dyn_pages[idx] == key) { placed = 1; break; }
            if (g_ub_dyn_pages[idx] == 0) { g_ub_dyn_pages[idx] = key; placed = 1; break; }
        }
        if (!placed) { g_ub_dyn_overflow = 1; return; }
    }
}
static int ub_dyn_overlaps(uint64_t addr, uint64_t size) {
    if (g_ub_dyn_overflow) return 1;
    if (!size) return 0;
    uint64_t p0 = addr >> 12, p1 = (addr + size - 1) >> 12;
    for (uint64_t pg = p0; pg <= p1; pg++) {
        uint64_t key = pg + 1;
        uint32_t h = (uint32_t)(pg * 2654435761ull) & (UB_DYN_N - 1);
        for (int probe = 0; probe < 16; probe++) {
            uint32_t idx = (h + (uint32_t)probe) & (UB_DYN_N - 1);
            if (g_ub_dyn_pages[idx] == key) return 1;
            if (g_ub_dyn_pages[idx] == 0) break;
        }
    }
    return 0;
}
// A finalized texture's Vulkan objects go here from the guest thread, which
// does not hold the replay lock; the next submission drains the list (under
// the lock) so their destruction follows the batch that may still read them.
typedef struct {
    VkImageType type;
    VkFormat fmt;
    uint32_t w, h, d, levels, layers, samples;
    VkImageCreateFlags flags;
    VkImageUsageFlags usage;
    int has_fmt_list;
} img_pool_key;
typedef struct tex_gc { struct tex_gc *next; uint64_t serial; VkImage img; VkDeviceMemory mem; VkImageView view; VkFramebuffer fb; int has_ikey; img_pool_key ikey; } tex_gc;
static tex_gc *g_tex_gc;
static pthread_mutex_t g_tex_gc_mu = PTHREAD_MUTEX_INITIALIZER;
static prog_ent *g_progs; static int g_nprog;
static samp_ent *g_samps; static int g_nsamp, g_csamp;
static _Atomic uint64_t g_completed;
static post_event *g_post;
static size_t g_npost, g_post_capacity;
static _Atomic uint64_t g_vk_barriers, g_vk_barriers_skip;
static uint64_t g_last_fence;
static VkCommandBuffer g_cb;

typedef struct sample_queue {
    struct sample_queue *next;
    uint64_t serial, total;
    int valid;
} sample_queue;
// Query pools are per submission batch and hold several queries, instead of
// one pool per render pass: creating/resetting/destroying a pool for every
// pass made samples-passed capture one of the largest host costs on
// Honeykrisp (each reset is a compute dispatch and each pool a BO plus a
// descriptor-table entry).
enum { SAMPLE_POOL_CAP = 16 };
typedef struct sample_pool {
    struct sample_pool *next;
    VkQueryPool pool;
    uint32_t next_slot;
} sample_pool;
typedef struct sample_event {
    struct sample_event *next, *report_next;
    sample_queue *queue;
    VkQueryPool pool;
    uint32_t slot;
    uint64_t address, timestamp, version;
    int kind; // 0 query, 1 reset, 2 report, 3 failed query
} sample_event;
static sample_queue *g_sample_queues, *g_sample_queue;
static sample_pool *g_sample_pools;
static sample_event *g_sample_events, **g_sample_tail = &g_sample_events;
// At most one occlusion query is active per command buffer. It begins
// outside any render pass and spans passes until an NVN reset/report, a queue
// switch or the end of the submission (all of which end it outside a pass).
static struct {
    int active;
    sample_pool *pool;
    uint32_t slot;
} g_active_sample;
static size_t g_sample_reports_pending;
static sample_event *g_pending_sample_reports;
static uint64_t g_sample_report_generation, g_sample_texture_generation;
static void sample_events_retire(sample_event *events);
static void sample_events_discard(sample_event *events);
static void sample_pools_destroy(sample_pool *pools);
static void sample_pools_reuse(sample_pool *pools);
static void sample_end_active(void);
// ---------- Replay submission batching ----------
// NVN submits a command list as one GPU submission. The replay used to end,
// submit and wait every operation (draw, clear, copy, barrier); a Picross S
// scene then took 42 ms a frame, almost all of it driver and fence time
// rather than GPU work. Operations now record into one command buffer, which
// is submitted and waited when the CPU needs the GPU's results (present,
// readback, indirect arguments, storage-buffer copy-back, guest copies) and at
// the end of the NVN submission. Vulkan objects an operation created stay
// alive until that wait, since they are still in use.
typedef struct sub_obj {
    struct sub_obj *next;
    int kind;                 // 0 descriptor pool, 1 framebuffer, 2 image view, 3 buffer view, 4 buffer + memory, 5 image + memory, 6 pipeline
    VkDescriptorPool pool; VkFramebuffer fb; VkImageView iv; VkBufferView bv;
    VkBuffer buf; VkDeviceMemory mem; VkImage img; VkPipeline pipeline;
    int has_ikey;
    img_pool_key ikey;
} sub_obj;
typedef struct upload_block {
    struct upload_block *next;
    VkBuffer buf;
    VkDeviceMemory mem;
    void *map;
    size_t cap, used;
    int uniform_page;
} upload_block;
static upload_block *g_recorded_uploads, *g_available_uploads;
static upload_block *g_uniform_page, *g_available_uniform_pages;
typedef struct {
    uint64_t address, size;
    VkBuffer buffer;
    const void *map;
} compute_write;
typedef struct {
    uint8_t *dst;
    const uint8_t *src;
    uint32_t rows, row_bytes, dst_pitch;
} linear_readback;
// A submitted batch: its command buffer, its fence, the objects it uses and
// the NVN fence number and event posts it completes with. Batches are waited
// and freed in submission order.
typedef struct sub_batch {
    struct sub_batch *next;
    VkCommandBuffer cb;
    VkFence fence;
    uint64_t fence_no;
    sub_obj *objs;
    upload_block *uploads;
    post_event *posts;
    size_t nposts;
    linear_readback *lin_rbs;
    size_t nlin_rbs;
    uint64_t compute_lo, compute_hi;
    uint64_t placed_ubo_lo, placed_ubo_hi;
    VkQueryPool prof_qp;
    sample_event *samples;
    sample_pool *sample_pools;
    size_t ncompute;
    compute_write compute[];
} sub_batch;
static sub_batch *g_batches_head, *g_batches_tail;
static linear_readback *g_lin_rbs;
static size_t g_nlin_rb, g_lin_rb_cap;
static void linear_readback_push(uint8_t *dst, const uint8_t *src, uint32_t rows, uint32_t row_bytes, uint32_t dst_pitch) {
    if (g_nlin_rb == g_lin_rb_cap) {
        size_t ncap = g_lin_rb_cap ? g_lin_rb_cap * 2 : 16;
        linear_readback *nr = realloc(g_lin_rbs, ncap * sizeof *nr);
        if (!nr) return;
        g_lin_rbs = nr;
        g_lin_rb_cap = ncap;
    }
    g_lin_rbs[g_nlin_rb++] = (linear_readback){dst, src, rows, row_bytes, dst_pitch};
}
static int linear_readback_overlaps(const uint8_t *mem, size_t size) {
    if (!mem || !size) return 0;
    uintptr_t lo = (uintptr_t)mem, hi = lo + size;
    for (size_t i = 0; i < g_nlin_rb; i++) {
        uintptr_t rlo = (uintptr_t)g_lin_rbs[i].dst;
        uintptr_t rhi = rlo + (size_t)g_lin_rbs[i].rows * g_lin_rbs[i].dst_pitch;
        if (lo < rhi && rlo < hi) return 1;
    }
    for (const sub_batch *b = g_batches_head; b; b = b->next) {
        for (size_t i = 0; i < b->nlin_rbs; i++) {
            uintptr_t rlo = (uintptr_t)b->lin_rbs[i].dst;
            uintptr_t rhi = rlo + (size_t)b->lin_rbs[i].rows * b->lin_rbs[i].dst_pitch;
            if (lo < rhi && rlo < hi) return 1;
        }
    }
    return 0;
}
static compute_write g_compute_writes[128];
static uint64_t g_gmem_epoch;   // bumped per submitted batch (raw-global-memory mirror refresh)
static size_t g_compute_write_count, g_submitted_compute_batches;
static uint64_t g_compute_write_lo = UINT64_MAX, g_compute_write_hi;
static uint64_t g_compute_tex_generation;

static int compute_range_overlaps(const compute_write *writes, size_t count,
                                  uint64_t address, uint64_t bytes) {
    for (size_t i = 0; i < count; i++) {
        const compute_write *w = &writes[i];
        if ((address >= w->address && address - w->address < w->size) ||
            (address < w->address && w->address - address < bytes)) return 1;
    }
    return 0;
}

// The overlap query runs for every bound slot of every draw while a compute
// batch is in flight (5 stages x 32 slots + index + 16 vertex buffers), and
// BOTW keeps a compute batch pending through most of a frame. The pending
// write set only changes on a dispatch, a submit and a retire, so cache the
// union of its ranges sorted and merged: a query then needs one binary search
// instead of walking the unsubmitted list and every batch's list. The union is
// exact for the overlap predicate (a range overlaps some write exactly when it
// overlaps their union); compute_vertex_source still uses the individual
// writes. Overflowing the span table falls back to the lists.
enum { CW_SPANS_MAX = 512 };
typedef struct { uint64_t lo, hi; } cw_span;
static cw_span g_cw_spans[CW_SPANS_MAX];
static size_t g_cw_span_count;
static int g_cw_spans_overflow;
static uint64_t g_cw_epoch = 1, g_cw_spans_epoch;

static void compute_writes_changed(void) { g_cw_epoch++; }

static int cw_span_cmp(const void *a, const void *b) {
    const cw_span *x = a, *y = b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

static void compute_spans_refresh(void) {
    if (g_cw_spans_epoch == g_cw_epoch) return;
    g_cw_spans_epoch = g_cw_epoch;
    size_t n = 0;
    int over = 0;
#define CW_SPAN_ADD(addr, size) do { \
        uint64_t _a = (addr), _s = (size); \
        if (_s) { \
            if (n < CW_SPANS_MAX && _a + _s > _a) g_cw_spans[n++] = (cw_span){_a, _a + _s}; \
            else over = 1; \
        } \
    } while (0)
    for (size_t i = 0; i < g_compute_write_count; i++)
        CW_SPAN_ADD(g_compute_writes[i].address, g_compute_writes[i].size);
    for (const sub_batch *b = g_batches_head; b; b = b->next)
        for (size_t i = 0; i < b->ncompute; i++)
            CW_SPAN_ADD(b->compute[i].address, b->compute[i].size);
#undef CW_SPAN_ADD
    if (over) { g_cw_spans_overflow = 1; g_cw_span_count = 0; return; }
    g_cw_spans_overflow = 0;
    qsort(g_cw_spans, n, sizeof g_cw_spans[0], cw_span_cmp);
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        if (m && g_cw_spans[i].lo <= g_cw_spans[m - 1].hi) {
            if (g_cw_spans[i].hi > g_cw_spans[m - 1].hi) g_cw_spans[m - 1].hi = g_cw_spans[i].hi;
        } else g_cw_spans[m++] = g_cw_spans[i];
    }
    g_cw_span_count = m;
}

static int compute_spans_overlap(uint64_t address, uint64_t bytes) {
    compute_spans_refresh();
    if (!g_cw_span_count) return 0;
    // Most bindings lie outside the whole pending set; reject them with the
    // union's outer bounds before the search.
    if (address >= g_cw_spans[g_cw_span_count - 1].hi) return 0;
    if (address < g_cw_spans[0].lo && g_cw_spans[0].lo - address >= bytes) return 0;
    // First span that ends after the query start.
    size_t lo = 0, hi = g_cw_span_count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (g_cw_spans[mid].hi <= address) lo = mid + 1; else hi = mid;
    }
    if (lo == g_cw_span_count) return 0;
    const cw_span *s = &g_cw_spans[lo];
    return s->lo < address ? 1 : s->lo - address < bytes;
}

// The pending reports sit at a handful of guest addresses, but the overlap
// check runs for every bound slot of every draw and walked the whole list
// each time. Cache the list's address range (recomputed when its generation
// moves) and answer disjoint queries without the walk.
static uint64_t g_samp_rep_lo, g_samp_rep_hi, g_samp_rep_cached_gen = UINT64_MAX;
static int sample_write_overlaps(uint64_t address, uint64_t bytes) {
    if (!address || !bytes || !g_pending_sample_reports) return 0;
    if (g_samp_rep_cached_gen != g_sample_report_generation) {
        uint64_t lo = UINT64_MAX, hi = 0;
        for (sample_event *e = g_pending_sample_reports; e; e = e->report_next) {
            if (!e->address) continue;
            if (e->address < lo) lo = e->address;
            if (e->address + sizeof(NVNcounterData) > hi) hi = e->address + sizeof(NVNcounterData);
        }
        g_samp_rep_lo = lo; g_samp_rep_hi = hi;
        g_samp_rep_cached_gen = g_sample_report_generation;
    }
    if (address >= g_samp_rep_hi) return 0;
    if (address < g_samp_rep_lo && g_samp_rep_lo - address >= bytes) return 0;
    for (sample_event *e = g_pending_sample_reports; e; e = e->report_next)
        if (e->address && (address >= e->address
            ? address - e->address < sizeof(NVNcounterData)
            : e->address - address < bytes)) return 1;
    return 0;
}

static int compute_write_overlaps_slow(uint64_t address, uint64_t bytes) {
    if (!address || !bytes) return 0;
    if (sample_write_overlaps(address, bytes)) return 1;
    if (!g_compute_write_count && !g_submitted_compute_batches) return 0;
    if (nvn_sparse_gen()) return 1;
    compute_spans_refresh();
    if (g_cw_spans_overflow) {
        // More distinct ranges than the span table holds: answer from the
        // lists, with the same outer-bound prefilter they used before.
        if (g_compute_write_count && address < g_compute_write_hi &&
            (address >= g_compute_write_lo || bytes > g_compute_write_lo - address) &&
            compute_range_overlaps(g_compute_writes, g_compute_write_count, address, bytes)) return 1;
        if (g_submitted_compute_batches) for (const sub_batch *b = g_batches_head; b; b = b->next)
            if (b->ncompute && address < b->compute_hi &&
                (address >= b->compute_lo || bytes > b->compute_lo - address) &&
                compute_range_overlaps(b->compute, b->ncompute, address, bytes)) return 1;
        return 0;
    }
    return compute_spans_overlap(address, bytes);
}

// The same (address, bytes) query repeats for every draw bound to the same
// buffers while the pending write set is unchanged (it only moves on a
// dispatch, a submit and a retire, all of which bump g_cw_epoch; sample
// reports and sparse texture creation carry their own generations). Memoize
// the answer per epoch: NX_VK_CW_MEMO=0 disables for A/B.
typedef struct {
    uint64_t addr, bytes, epoch, samp_gen, sparse_gen;
    int result, used;
} cw_memo_ent;
enum { CW_MEMO_N = 512 };
static __thread cw_memo_ent g_cw_memo[CW_MEMO_N];   // replay thread hits; guest-thread callers keep private tables
static inline __attribute__((always_inline)) int cw_memo_enabled(void) {
    static int v = -1;
    if (__builtin_expect(v < 0, 0)) v = nx_env_bool("NX_VK_CW_MEMO", 1);
    return v;
}
static int compute_write_overlaps(uint64_t address, uint64_t bytes) {
    if (!address || !bytes || !cw_memo_enabled()) return compute_write_overlaps_slow(address, bytes);
    uint64_t sp = nvn_sparse_gen();
    uint64_t h = address * 0x9E3779B97F4A7C15ull ^ bytes * 0xC2B2AE3D27D4EB4Full ^
                 (g_cw_epoch + 0x9E3779B97F4A7C15ull + (g_cw_epoch << 6) + (g_cw_epoch >> 2));
    cw_memo_ent *m = &g_cw_memo[h & (CW_MEMO_N - 1)];
    if (m->used && m->addr == address && m->bytes == bytes && m->epoch == g_cw_epoch &&
        m->samp_gen == g_sample_report_generation && m->sparse_gen == sp)
        return m->result;
    int r = compute_write_overlaps_slow(address, bytes);
    *m = (cw_memo_ent){address, bytes, g_cw_epoch, g_sample_report_generation, sp, r, 1};
    return r;
}

// A new texture can name storage that was known only as a buffer when the
// dispatch was recorded. Drain before any texture upload sees those bytes.
static int compute_texture_ranges_changed(void) {
    if (nvn_sparse_gen()) return 1;
    if (g_sample_texture_generation == g_sample_report_generation &&
        g_compute_tex_generation == atomic_load(&g_tex_generation)) return 0;
    mu_lock();
    uint64_t generation = atomic_load(&g_tex_generation);
    for (int i = 0; i < g_nactive_tex; i++) {
        const tex_range *r = &g_active_range[i];
        if (!r->hi || (g_sample_texture_generation == g_sample_report_generation &&
                       r->gen <= g_compute_tex_generation)) continue;
        if (compute_write_overlaps(r->lo, r->hi - r->lo)) {
            mu_unlock();
            return 1;
        }
    }
    g_compute_tex_generation = generation;
    g_sample_texture_generation = g_sample_report_generation;
    mu_unlock();
    return 0;
}

static const compute_write *compute_vertex_source(uint64_t address, uint64_t bytes) {
    if (!address || !bytes) return NULL;
    if (g_compute_write_count && address >= g_compute_write_lo && address < g_compute_write_hi) {
        for (size_t i = g_compute_write_count; i > 0; i--) {
            const compute_write *w = &g_compute_writes[i - 1];
            if (address < w->address) continue;
            uint64_t offset = address - w->address;
            if (!(offset & 3) && offset < w->size && bytes <= w->size - offset) return w;
        }
    }
    if (g_submitted_compute_batches) {
        const compute_write *hit = NULL;
        sub_batch *hit_batch = NULL;
        for (sub_batch *b = g_batches_head; b; b = b->next) {
            if (!b->ncompute || address < b->compute_lo || address >= b->compute_hi) continue;
            for (size_t i = b->ncompute; i > 0; i--) {
                const compute_write *w = &b->compute[i - 1];
                if (address < w->address) continue;
                uint64_t offset = address - w->address;
                if (!(offset & 3) && offset < w->size && bytes <= w->size - offset) {
                    hit = w;
                    hit_batch = b;
                    break;
                }
            }
        }
        if (hit && hit_batch && hit_batch->uploads) {
            // Keep the earlier batch's upload blocks alive until this later batch retires.
            upload_block *tail = hit_batch->uploads;
            while (tail->next) tail = tail->next;
            tail->next = g_recorded_uploads;
            g_recorded_uploads = hit_batch->uploads;
            hit_batch->uploads = NULL;
        }
        return hit;
    }
    return NULL;
}

// Commits are logical fence points. Recording continues across them (an NVN
// command list's GPU work is one stream) and a submission covers every commit
// made before it, so a frame's two command lists go to the GPU as one batch:
// each extra submit on this driver blocks until an earlier one completes
// (15.5 ms), which serialized CPU recording and GPU work.
static uint64_t g_logical_fence;
static uint64_t g_sub_t0;             // when the submission being recorded began
// Per-submission replay profiles (NX_VK_PROF=1): where the worker's CPU time
// goes, printed by mtl_sub_commit.
enum { PROF_STAGES, PROF_PIPELINE, PROF_FB, PROF_DESC, PROF_HBUF, PROF_BARRIER, PROF_DRAW, PROF_PRESENT, PROF_TEX, PROF_VIEW, PROF_CMD, PROF_SAMP, PROF_UPLOAD, PROF_GPU, PROF_UPD, PROF_CMD2, PROF_SUBMIT, PROF_FREE, PROF_IDX, PROF_VTX, PROF_EMIT,
       PROF_E_PIPE, PROF_E_DIFF, PROF_E_DPUSH, PROF_E_DSET, PROF_E_PUSH, PROF_E_VP, PROF_E_SC, PROF_E_BLEND, PROF_E_DBIAS, PROF_E_LW, PROF_E_STEN, PROF_E_VBUF, PROF_E_DUMMY, PROF_E_IBUF, PROF_E_DRAW, PROF_E_IMG, PROF_E_PROBE, PROF_E_RPDONE, PROF_E_FREE,
       PROF_N };
enum { EM_PIPE, EM_DIFF, EM_DPUSH, EM_DSET, EM_PUSH, EM_VP, EM_SC, EM_BLEND, EM_DBIAS, EM_LW, EM_STEN, EM_VBUF, EM_DUMMY, EM_IBUF, EM_DRAW, EM_IMG, EM_PROBE, EM_RPDONE, EM_FREE, EM_DESC_RESET, EM_N };
static uint64_t g_emit_calls[EM_N];
static int g_sub_batches;
static int g_sub_uploads;
static unsigned g_feedback_copies;
static uint64_t g_vertex_prefix_saved;
static uint64_t g_prof_ubo_b, g_prof_c1_b, g_prof_drv_b, g_prof_idx_b, g_prof_vtx_b;
static uint64_t g_prof_ubo_ext_b, g_prof_ubo_full_b, g_prof_ubo_full_n;
static uint64_t g_prof_desc_pushed, g_prof_desc_skipped;
static uint64_t g_prof_pipeline_created, g_prof_pipeline_evicted;
static uint64_t g_prof_disp_chk, g_prof_disp_alloc, g_prof_disp_desc, g_prof_disp_out;
static uint64_t g_prof_rp_barrier_close, g_prof_gpu_ns;
static uint64_t g_prof_pass_close[RP_CLOSE_COUNT];
static uint64_t g_prof_pass_draws[6], g_prof_pass_area;
struct prof_dim_ent { uint32_t w, h; uint64_t n; };
static struct prof_dim_ent g_prof_pass_dims[24];
static int g_prof_pass_ndim;
static uint64_t g_prof_aux_passes[4];
static uint64_t g_prof_bar_req[256], g_prof_bar_rpon[256], g_prof_bar_calls;
// Clear placement stats: how many clears run with a pass open, and how many
// clear an attachment that pass already has (an in-pass clear could replace
// the close and its own pass).
static uint64_t g_clr_calls, g_dclr_calls;
static uint64_t g_fb_copies, g_fb_bytes;
// Deferred full-image colour clears. A clear of the current render target is
// not recorded at once: if the texture next opens as a pass attachment with
// the same mip/layer range and format, and nothing touched it in between (a
// sample, an upload, a copy or a compute dispatch resolves it first and
// flushes), the pass begins with LOAD_OP_CLEAR instead of the clear's own
// transfer commands. Depth/stencil clears stay immediate: Honeykrisp cannot
// take the transfer clear path for depth formats, and LOAD_OP_CLEAR applies a
// zero depth value in depth passes (t_nvn_depth). Entries never cross a
// submission boundary. NX_VK_DEFER_CLEAR=0 restores immediate colour clears.
typedef struct {
    uint64_t serial;        // tex_ent serial resolved at push
    uint64_t guest_serial;  // tex_t serial
    tex_t guest;            // snapshot by value: g_rt_*_copy is overwritten by later SetRenderTarget records
    uint64_t up_flush;      // ent up_flush at push
    uint32_t mip, base_layer, layers;
    uint32_t aspects;
    VkFormat fmt;
    int is_depth;
    VkClearValue value;
} defer_ent;
static defer_ent g_defer_ents[16];
static int g_defer_n;
static uint64_t g_def_c_push, g_def_flushed, g_def_dropped;
static int defer_clear_enabled(void) {
    static int v = -1;
    if (v < 0) v = nx_env_bool("NX_VK_DEFER_CLEAR", 1);
    return v;
}
static int defer_find(uint64_t serial) {
    for (int i = 0; i < g_defer_n; i++) if (g_defer_ents[i].serial == serial) return i;
    return -1;
}

static void defer_flush_one(int i);       // definitions in nvn_vk_draw.inc
static void defer_flush_for(const tex_ent *e);
static void defer_flush_for_guest(const tex_t *guest);
static void defer_flush_all(void);

static void defer_push(tex_ent *e, const tex_t *guest, uint32_t mip, uint32_t base_layer, uint32_t layers,
                       uint32_t aspects, VkFormat fmt, int is_depth, const VkClearValue *value) {
    defer_ent d = {0};
    d.serial = e->serial;
    d.guest_serial = guest->serial;
    d.guest = *guest;
    d.up_flush = e->up_flush;
    d.mip = mip; d.base_layer = base_layer; d.layers = layers;
    d.aspects = aspects; d.fmt = fmt; d.is_depth = is_depth; d.value = *value;
    for (int i = 0; i < g_defer_n; i++)
        if (g_defer_ents[i].serial == d.serial) { g_defer_ents[i] = d; return; }
    if (g_defer_n >= (int)(sizeof g_defer_ents / sizeof *g_defer_ents)) defer_flush_one(0);
    g_defer_ents[g_defer_n++] = d;
}

static unsigned g_compute_readbacks, g_compute_deferred, g_compute_vertex_reads;
static uint64_t g_compute_readback_bytes;
static uint64_t g_prof[PROF_N];
static uint64_t g_texid_fast_hits, g_texid_fast_misses;
// Why the texture fast path missed (see texid_image): counts, printed with the
// hit/miss totals so a low hit rate can be attributed before widening it.
enum { TEXID_MISS_NO_ENTRY, TEXID_MISS_EPOCH, TEXID_MISS_RETIRED, TEXID_MISS_NO_VIEW,
       TEXID_MISS_STALE, TEXID_MISS_NO_IMAGE, TEXID_MISS_FEEDBACK, TEXID_MISS_REASONS };
static uint64_t g_texid_miss_reason[TEXID_MISS_REASONS];
static _Atomic int g_profile;
static int g_passlog_on, g_gpu_time_on, g_feedback_loop_on;
static uint64_t g_vstate_gen = 1;
static uint64_t g_draw_use_epoch;
// Monotonic per-texture view generation. Never reset when a tex_ent slot is
// reused: a tid_fast entry for an old texture with the same serial/image/
// VkImageView handle must not match a recreated entry's cached view.
static _Atomic uint64_t g_view_gen_seq = 1;
static inline uint64_t tex_view_gen_next(void) {
    return atomic_fetch_add_explicit(&g_view_gen_seq, 1, memory_order_relaxed) + 1;
}
static inline void tex_view_gen_bump(tex_ent *e) { e->view_gen = tex_view_gen_next(); }
// Which UBO/SSBO/vertex-buffer slots changed since the overlap cache last
// refreshed them (the bound range is queried once per change instead of
// re-checking all 160 UBO/SSBO slots on every draw).
static uint32_t g_ovl_ubo_dirty[6], g_ovl_ssbo_dirty[6];
static uint16_t g_ovl_vbuf_dirty;
static _Atomic uint64_t g_pipe_create_count, g_pipe_create_ns;
static inline void pipe_created_ns(uint64_t start_ns) {
    atomic_fetch_add_explicit(&g_pipe_create_count, 1, memory_order_relaxed);
    if (start_ns) atomic_fetch_add_explicit(&g_pipe_create_ns, nx_monotonic_ns() - start_ns, memory_order_relaxed);
}
static void prof_pass_aux(int kind, uint32_t w, uint32_t h) {
    if (!g_profile) return;
    if (kind >= 0 && kind < 4) g_prof_aux_passes[kind]++;
    g_prof_pass_area += (uint64_t)w * h;
}
static int g_debug;
static int g_draw_at_enabled;
static uint64_t g_draw_at;
static const char *g_texture_dump;
static int g_texture_bind_enabled;
static uint64_t g_texture_bind;
static inline __attribute__((always_inline)) uint64_t prof_start(void) { return __builtin_expect(g_profile != 0, 0) ? nx_monotonic_ns() : 0; }
static inline __attribute__((always_inline)) void prof_add(int counter, uint64_t start) {
    if (__builtin_expect(g_profile != 0, 0)) g_prof[counter] += nx_monotonic_ns() - start;
}
static uint64_t g_op_ns[256]; static int g_op_n[256];   // NX_VK_PROF: per replay op
static int g_sub_draws, g_sub_dispatches;
static sub_obj *g_sub_objs;           // objects of the batch being recorded
// The replay is one stream: the queue worker records a submission, while guest
// threads may read a texture back or present at any time. They share the
// submission's command buffer and its deferred objects, so every replay entry
// point serializes on this lock (the worker holds it for a whole submission).
// Recursive: a present reads its frame back through mtl_read_texels.
static pthread_mutex_t g_replay_mu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static uint64_t g_dbg_img_create, g_dbg_img_free;
static void replay_lock(void) { pthread_mutex_lock(&g_replay_mu); }
static void replay_unlock(void) { pthread_mutex_unlock(&g_replay_mu); }

static sub_obj *g_sub_obj_free;   // replay-lock-protected freelist
static sub_obj *sub_obj_new(int kind) {
    sub_obj *o = g_sub_obj_free;
    if (o) {
        g_sub_obj_free = o->next;
        memset(o, 0, sizeof *o);
    } else {
        o = calloc(1, sizeof *o);
        if (!o) { LOG("[RED] [nvn/vk] out of memory tracking a replay object"); return NULL; }
    }
    o->kind = kind; o->next = g_sub_objs; g_sub_objs = o;
    return o;
}
static void sub_free_pool(VkDescriptorPool p) { sub_obj *o = sub_obj_new(0); if (o) o->pool = p; else vkDestroyDescriptorPool(g_vk.device, p, NULL); }
static void sub_free_fb(VkFramebuffer f) { sub_obj *o = sub_obj_new(1); if (o) o->fb = f; else vkDestroyFramebuffer(g_vk.device, f, NULL); }
static void sub_free_iv(VkImageView v) { fb_cache_drop_view(v); sub_obj *o = sub_obj_new(2); if (o) o->iv = v; else vkDestroyImageView(g_vk.device, v, NULL); }
static void sub_free_bv(VkBufferView v) { sub_obj *o = sub_obj_new(3); if (o) o->bv = v; else vkDestroyBufferView(g_vk.device, v, NULL); }
static void sub_free_buffer(VkBuffer b, VkDeviceMemory m) { sub_obj *o = sub_obj_new(4); if (o) { o->buf = b; o->mem = m; } else nx_vk_destroy_buffer(&g_vk, b, m); }
enum { IMG_POOL_N = 64 };
typedef struct {
    int used;
    img_pool_key key;
    VkImage img;
    VkDeviceMemory mem;
    uint64_t stamp;
} img_pool_ent;
static img_pool_ent g_img_pool[IMG_POOL_N];
static uint64_t g_img_pool_clock;
static int img_pool_take(const img_pool_key *key, VkImage *img, VkDeviceMemory *mem) {
    for (int i = 0; i < IMG_POOL_N; i++) {
        if (g_img_pool[i].used && memcmp(&g_img_pool[i].key, key, sizeof *key) == 0) {
            *img = g_img_pool[i].img;
            *mem = g_img_pool[i].mem;
            g_img_pool[i].used = 0;
            return 1;
        }
    }
    return 0;
}
static void img_pool_put(const img_pool_key *key, VkImage img, VkDeviceMemory mem) {
    int victim = -1;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < IMG_POOL_N; i++) {
        if (!g_img_pool[i].used) { victim = i; break; }
        if (g_img_pool[i].stamp < oldest) { oldest = g_img_pool[i].stamp; victim = i; }
    }
    if (victim >= 0) {
        if (g_img_pool[victim].used) {
            nx_vk_destroy_image(&g_vk, g_img_pool[victim].img, g_img_pool[victim].mem);
            g_dbg_img_free++;
        }
        g_img_pool[victim] = (img_pool_ent){1, *key, img, mem, ++g_img_pool_clock};
        return;
    }
    nx_vk_destroy_image(&g_vk, img, mem);
    g_dbg_img_free++;
}
static void sub_free_image(VkImage i, VkDeviceMemory m) { sub_obj *o = sub_obj_new(5); if (o) { o->img = i; o->mem = m; } else nx_vk_destroy_image(&g_vk, i, m); }
static void sub_free_image_keyed(VkImage i, VkDeviceMemory m, int has_ikey, const img_pool_key *key) {
    sub_obj *o = sub_obj_new(5);
    if (o) { o->img = i; o->mem = m; o->has_ikey = has_ikey; if (has_ikey) o->ikey = *key; }
    else nx_vk_destroy_image(&g_vk, i, m);
}
static void sub_free_pipeline(VkPipeline pipeline) {
    sub_obj *object = sub_obj_new(6);
    if (!object) die("NVN Vulkan backend: cannot track an evicted pipeline");
    object->pipeline = pipeline;
}

// One descriptor pool per batch: a pool for every draw cost more than the
// draw's commands (Picross S spent milliseconds a frame in pool creation).
static VkDescriptorPool g_batch_dpool;
static int g_batch_dpool_sets;
static VkDescriptorPool batch_desc_pool(void) {
    if (g_batch_dpool && g_batch_dpool_sets > 0) { g_batch_dpool_sets--; return g_batch_dpool; }
    VkDescriptorPoolSize ps[8] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2048}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2048},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2048},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 2048}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 512},
        {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 512}, {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 512},
    };
    VkDescriptorPoolCreateInfo pci = {0};
    pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.maxSets = 64; pci.poolSizeCount = 8; pci.pPoolSizes = ps;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (vkCreateDescriptorPool(g_vk.device, &pci, NULL, &pool) != VK_SUCCESS) return VK_NULL_HANDLE;
    sub_free_pool(pool);   // destroyed when the batch completes
    g_batch_dpool = pool; g_batch_dpool_sets = 63;
    return pool;
}

// Keep each upload's bookkeeping with its allocation. The block moves from
// the recorded list to the submission and back to the available list.
static void sub_recycle_uploads(upload_block *blocks) {
    while (blocks) {
        upload_block *block = blocks;
        blocks = block->next;
        upload_block **available = block->uniform_page ? &g_available_uniform_pages : &g_available_uploads;
        block->used = 0;
        block->next = *available;
        *available = block;
    }
}

static void sub_frees_run(sub_obj *objs) {
    while (objs) {
        sub_obj *o = objs; objs = o->next;
        switch (o->kind) {
        case 0: vkDestroyDescriptorPool(g_vk.device, o->pool, NULL); break;
        case 1: vkDestroyFramebuffer(g_vk.device, o->fb, NULL); break;
        case 2: vkDestroyImageView(g_vk.device, o->iv, NULL); break;
        case 3: vkDestroyBufferView(g_vk.device, o->bv, NULL); break;
        case 4: nx_vk_destroy_buffer(&g_vk, o->buf, o->mem); break;
        case 5:
            if (o->has_ikey) img_pool_put(&o->ikey, o->img, o->mem);
            else { nx_vk_destroy_image(&g_vk, o->img, o->mem); g_dbg_img_free++; }
            break;
        case 6: vkDestroyPipeline(g_vk.device, o->pipeline, NULL); break;
        }
        o->next = g_sub_obj_free;
        g_sub_obj_free = o;
    }
}
// The command buffer the current NVN submission records into, opened on the
// first operation that needs one.
// The view cache (nvn_vk_draw.inc) drops a finalized texture's views.
void nvn_views_drop_serial(uint64_t serial);
void nvn_views_drop_image(uint64_t serial, VkImage img);

// Called with the replay lock held, before a batch is submitted: the texture
// views and images of finalized textures join that batch's free list, so they
// outlive every command that could still read them (the queue is ordered).
static tex_gc *g_tex_gc_free;   // replay-lock-protected freelist
static void tex_gc_drain(void) {
    tex_gc *list;
    pthread_mutex_lock(&g_tex_gc_mu);
    list = g_tex_gc; g_tex_gc = NULL;
    pthread_mutex_unlock(&g_tex_gc_mu);
    while (list) {
        tex_gc *g = list; list = g->next;
        if (g->img) nvn_views_drop_image(g->serial, g->img);
        if (g->fb) sub_free_fb(g->fb);
        if (g->view) sub_free_iv(g->view);
        if (g->img) sub_free_image_keyed(g->img, g->mem, g->has_ikey, &g->ikey);
        g->next = g_tex_gc_free;
        g_tex_gc_free = g;
    }
}

static int g_sub_ops;   // operations recorded into the current batch
static VkQueryPool g_prof_qp;
// GPU-busy timestamps for the on-screen stats overlay (NxVk's OSD, NX_OSD=1
// by default): one timestamp pair around each NVN replay batch, read when the
// batch retires, so the overlay can report how much wall time the GPU spent
// executing game work. Query pools are reused instead of created per batch.
enum { GPU_QP_POOL_CAP = 32 };
static VkQueryPool g_gpu_qp_pool[GPU_QP_POOL_CAP];
static int g_gpu_qp_pool_n;
static _Atomic uint64_t g_gpu_busy_ns;
static _Atomic int g_gpu_stats_on = -1;
static int gpu_stats_wanted(void) {
    int v = atomic_load_explicit(&g_gpu_stats_on, memory_order_relaxed);
    if (v < 0) {
        v = nx_env_bool("NX_OSD", 1) && g_vk.surface != VK_NULL_HANDLE &&
            g_vk.caps.props.limits.timestampPeriod > 0 &&
            g_vk.caps.props.limits.timestampComputeAndGraphics;
        atomic_store_explicit(&g_gpu_stats_on, v, memory_order_relaxed);
    }
    return v;
}
uint64_t nvn_gpu_busy_ns(void) { return atomic_load_explicit(&g_gpu_busy_ns, memory_order_relaxed); }
static VkQueryPool gpu_qp_take(void) {
    if (g_gpu_qp_pool_n) return g_gpu_qp_pool[--g_gpu_qp_pool_n];
    VkQueryPoolCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                  .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 };
    VkQueryPool q = VK_NULL_HANDLE;
    return vkCreateQueryPool(g_vk.device, &qci, NULL, &q) == VK_SUCCESS ? q : VK_NULL_HANDLE;
}
static void gpu_qp_put(VkQueryPool q) {
    if (!q) return;
    if (g_gpu_qp_pool_n < GPU_QP_POOL_CAP) { g_gpu_qp_pool[g_gpu_qp_pool_n++] = q; return; }
    vkDestroyQueryPool(g_vk.device, q, NULL);
}
// Submission command buffers are allocated from the device's reset-capable
// pool and returned after their batch fence completes, rather than allocated
// and freed on every submission. nx_vk_oneshot_begin/end stays for the rare
// synchronous uploads/readbacks that wait on their own submission.
enum { NVN_CB_POOL_CAP = 32 };
static VkCommandBuffer g_nvn_cb_free[NVN_CB_POOL_CAP];
static int g_nvn_cb_free_n;
static VkCommandBuffer nvn_cb_begin(void) {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (g_nvn_cb_free_n) {
        cb = g_nvn_cb_free[--g_nvn_cb_free_n];
        if (vkResetCommandBuffer(cb, 0) != VK_SUCCESS) {
            vkFreeCommandBuffers(g_vk.device, g_vk.cmd_pool, 1, &cb);
            cb = VK_NULL_HANDLE;
        }
    }
    if (!cb) {
        VkCommandBufferAllocateInfo ai = {0};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = g_vk.cmd_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(g_vk.device, &ai, &cb) != VK_SUCCESS) return VK_NULL_HANDLE;
    }
    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) {
        vkFreeCommandBuffers(g_vk.device, g_vk.cmd_pool, 1, &cb);
        return VK_NULL_HANDLE;
    }
    return cb;
}
static void nvn_cb_recycle(VkCommandBuffer cb) {
    if (!cb) return;
    if (g_nvn_cb_free_n < NVN_CB_POOL_CAP) { g_nvn_cb_free[g_nvn_cb_free_n++] = cb; return; }
    vkFreeCommandBuffers(g_vk.device, g_vk.cmd_pool, 1, &cb);
}
static void nvkd_cb_state_reset(void);
static VkCommandBuffer rp_cb(void) {
    if (!g_cb) {
        g_cb = nvn_cb_begin();
        if (g_cb) nvkd_cb_state_reset();
        g_sub_ops = 0;
        if (g_cb && (g_profile || gpu_stats_wanted())) {
            g_prof_qp = gpu_qp_take();
            if (g_prof_qp) {
                vkCmdResetQueryPool(g_cb, g_prof_qp, 0, 2);
                vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_prof_qp, 0);
            }
        }
    }
    if (g_cb) g_sub_ops++;
    return g_cb;
}
// An operation's last call: the recording continues into the submission batch.
static int rp_done(VkCommandBuffer cb) { (void)cb; return 0; }
enum { FENCE_POOL_CAP = 32 };
static VkFence g_fence_pool[FENCE_POOL_CAP];
static int g_fence_pool_n;

static VkFence fence_pool_take(void) {
    if (g_fence_pool_n > 0) {
        VkFence f = g_fence_pool[--g_fence_pool_n];
        if (vkResetFences(g_vk.device, 1, &f) == VK_SUCCESS) return f;
        vkDestroyFence(g_vk.device, f, NULL);
    }
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f = VK_NULL_HANDLE;
    return vkCreateFence(g_vk.device, &fi, NULL, &f) == VK_SUCCESS ? f : VK_NULL_HANDLE;
}

static void fence_pool_put(VkFence f) {
    if (!f) return;
    if (g_fence_pool_n < FENCE_POOL_CAP) { g_fence_pool[g_fence_pool_n++] = f; return; }
    vkDestroyFence(g_vk.device, f, NULL);
}

// End the open recording and submit it without waiting: the GPU runs it while
// the next submission is recorded. The queue is ordered, so a later submission
// sees its results; only a CPU read, a present or a wait needs completion.
static int sub_submit(void) {
    uint64_t placed_ubo_lo = g_placed_ubo_lo, placed_ubo_hi = g_placed_ubo_hi;
    defer_flush_all();
    staging_cache_clear();
    desc_cache_reset();
    g_rt_cache_valid = 0;
    g_cur_push_pl = VK_NULL_HANDLE;
    tex_gc_drain();
    if (!g_cb && !g_npost && !g_sub_objs && !g_recorded_uploads && !g_sample_events && !g_sample_pools) return 0;
    uint64_t start = prof_start();
    VkCommandBuffer cb = g_cb;
    nvkd_rp_close(RP_CLOSE_SUBMIT);
    sample_end_active();
    g_cb = VK_NULL_HANDLE;
    g_uniform_page = NULL;

    sub_batch *b = calloc(1, sizeof *b + g_compute_write_count * sizeof b->compute[0]);
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (!b) goto fail;
    if (cb) {
        uint64_t end_start = prof_start();
        if (g_prof_qp) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_prof_qp, 1);
        r = vkEndCommandBuffer(cb);
        prof_add(PROF_CMD, end_start);
        if (r != VK_SUCCESS) goto fail;
    }
    b->fence = fence_pool_take();
    if (!b->fence) { r = VK_ERROR_OUT_OF_HOST_MEMORY; goto fail; }
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = cb ? 1 : 0,
        .pCommandBuffers = cb ? &cb : NULL,
    };
    uint64_t queue_start = prof_start();
    if (g_draw_at_enabled) { static int bseq; LOG("[nvn/vk] submit batch %d ops %d draws %llu cb %p", ++bseq, g_sub_ops, (unsigned long long)g_sub_draws, (void*)cb); }
    struct timespec cpu_start, cpu_end;
    if (g_profile) clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_start);
    r = vkQueueSubmit(g_vk.queue, 1, &si, b->fence);
    if (g_profile) {
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_end);
        uint64_t wall = nx_monotonic_ns() - queue_start;
        double cpu_ms = (cpu_end.tv_sec - cpu_start.tv_sec) * 1000.0 +
                        (cpu_end.tv_nsec - cpu_start.tv_nsec) / 1e6;
        g_prof[PROF_PRESENT] += wall;
        LOG("[nvn/vk] queue submit: wall %.2f cpu %.2f ms", wall / 1e6, cpu_ms);
    }
    if (r != VK_SUCCESS) goto fail;

    b->cb = cb;
    b->prof_qp = g_prof_qp;
    b->samples = g_sample_events;
    g_sample_events = NULL;
    g_sample_tail = &g_sample_events;
    b->sample_pools = g_sample_pools;
    g_sample_pools = NULL;
    g_prof_qp = VK_NULL_HANDLE;
    b->objs = g_sub_objs;
    b->uploads = g_recorded_uploads;
    g_recorded_uploads = NULL;
    b->fence_no = g_logical_fence;
    b->placed_ubo_lo = placed_ubo_lo;
    b->placed_ubo_hi = placed_ubo_hi;
    b->posts = g_post;
    b->nposts = g_npost;
    b->lin_rbs = g_lin_rbs;
    b->nlin_rbs = g_nlin_rb;
    g_lin_rbs = NULL;
    g_nlin_rb = g_lin_rb_cap = 0;
    if (g_compute_write_count) {
        b->ncompute = g_compute_write_count;
        b->compute_lo = g_compute_write_lo;
        b->compute_hi = g_compute_write_hi;
        memcpy(b->compute, g_compute_writes, b->ncompute * sizeof b->compute[0]);
        g_submitted_compute_batches++;
        g_compute_write_count = 0;
        g_compute_write_lo = UINT64_MAX;
        g_compute_write_hi = 0;
    }
    compute_writes_changed();
    g_sub_objs = NULL;
    g_batch_dpool = VK_NULL_HANDLE;
    g_batch_dpool_sets = 0;
    g_post = NULL;
    g_npost = g_post_capacity = 0;
    if (g_profile) g_sub_batches++;
    if (g_batches_tail) g_batches_tail->next = b; else g_batches_head = b;
    g_batches_tail = b;
    g_gmem_epoch++;
    if (g_debug) LOG("[nvn/vk] submit: %d ops (fence %llu)", g_sub_ops, (unsigned long long)b->fence_no);
    prof_add(PROF_SUBMIT, start);
    g_sub_ops = 0;
    return 0;

fail:
    g_compute_write_count = 0;
    g_compute_write_lo = UINT64_MAX;
    g_compute_write_hi = 0;
    compute_writes_changed();
    free(g_lin_rbs);
    g_lin_rbs = NULL;
    g_nlin_rb = g_lin_rb_cap = 0;
    sample_events_discard(g_sample_events);
    g_sample_events = NULL;
    g_sample_tail = &g_sample_events;
    sample_pools_destroy(g_sample_pools);
    g_sample_pools = NULL;
    LOG("[RED] [nvn/vk] Vulkan batch submission failed: %d", (int)r);
    gpu_qp_put(g_prof_qp);
    g_prof_qp = VK_NULL_HANDLE;
    if (b && b->fence) vkDestroyFence(g_vk.device, b->fence, NULL);
    free(b);
    if (cb) vkFreeCommandBuffers(g_vk.device, g_vk.cmd_pool, 1, &cb);
    // Retired objects may still be referenced by an earlier submission.
    if (g_batches_tail && g_sub_objs) {
        sub_obj *last = g_sub_objs;
        while (last->next) last = last->next;
        last->next = g_batches_tail->objs;
        g_batches_tail->objs = g_sub_objs;
    } else {
        sub_frees_run(g_sub_objs);
    }
    g_sub_objs = NULL;
    sub_recycle_uploads(g_recorded_uploads);
    g_recorded_uploads = NULL;
    g_batch_dpool = VK_NULL_HANDLE;
    g_batch_dpool_sets = 0;
    g_npost = 0;
    g_sub_ops = 0;
    return -1;
}
// Free a completed batch: its command buffer, fence, objects, and post its
// events (they complete with its fence, as NVN signals them).
static void sub_retire_oldest(void) {
    sub_batch *b = g_batches_head;
    g_batches_head = b->next;
    if (!g_batches_head) g_batches_tail = NULL;
    uint64_t start = prof_start();
    // Complete guest writes before waking waiters or recycling upload storage.
    if (b->ncompute) {
        for (size_t i = 0; i < b->ncompute; i++) {
            const compute_write *w = &b->compute[i];
            memcpy((void *)(uintptr_t)w->address, w->map, (size_t)w->size);
        }
        g_submitted_compute_batches--;
        compute_writes_changed();
    }
    if (b->nlin_rbs) {
        for (size_t i = 0; i < b->nlin_rbs; i++) {
            const linear_readback *rb = &b->lin_rbs[i];
            if (rb->dst_pitch == rb->row_bytes) {
                memcpy(rb->dst, rb->src, (size_t)rb->rows * rb->row_bytes);
            } else {
                for (uint32_t y = 0; y < rb->rows; y++)
                    memcpy(rb->dst + (size_t)y * rb->dst_pitch,
                           rb->src + (size_t)y * rb->row_bytes, rb->row_bytes);
            }
        }
        free(b->lin_rbs);
    }
    sample_events_retire(b->samples);
    sample_pools_reuse(b->sample_pools);
    for (size_t i = 0; i < b->nposts; i++) {
        const post_event *post = &b->posts[i];
        if (!post->val) continue;
        _Atomic uint32_t *value = (_Atomic uint32_t *)post->val;
        if (post->mode == 0) atomic_store_explicit(value, post->value, memory_order_release);
        else atomic_fetch_add_explicit(value, post->value, memory_order_release);
    }
    if (b->fence_no > g_completed) g_completed = b->fence_no;
    free(b->posts);
    sub_frees_run(b->objs);
    sub_recycle_uploads(b->uploads);
    if (b->prof_qp) {
        uint64_t ts[2] = {0, 0};
        if (vkGetQueryPoolResults(g_vk.device, b->prof_qp, 0, 2, sizeof ts, ts, sizeof ts[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] > ts[0]) {
            double period = g_vk.caps.props.limits.timestampPeriod > 0 ? g_vk.caps.props.limits.timestampPeriod : 1.0;
            uint64_t ns = (uint64_t)((double)(ts[1] - ts[0]) * period);
            g_prof_gpu_ns += ns;
            atomic_fetch_add_explicit(&g_gpu_busy_ns, ns, memory_order_relaxed);
        }
        gpu_qp_put(b->prof_qp);
    }
    fence_pool_put(b->fence);
    nvn_cb_recycle(b->cb);
    free(b);
    prof_add(PROF_FREE, start);
}

static VkResult sub_wait_oldest(uint64_t timeout) {
    uint64_t start = prof_start();
    VkResult result = vkWaitForFences(g_vk.device, 1, &g_batches_head->fence, VK_TRUE, timeout);
    prof_add(PROF_GPU, start);
    if (result == VK_SUCCESS) sub_retire_oldest();
    else if (result != VK_TIMEOUT) LOG("[RED] [nvn/vk] Vulkan batch fence wait failed: %d", (int)result);
    return result;
}

static void sub_poll(void) {
    while (g_batches_head && vkGetFenceStatus(g_vk.device, g_batches_head->fence) == VK_SUCCESS)
        sub_retire_oldest();
}

static int sub_wait_all(void) {
    while (g_batches_head)
        if (sub_wait_oldest(UINT64_MAX) != VK_SUCCESS) return -1;
    return 0;
}
// Submit what is recorded and wait for the GPU to finish all of it (the CPU is
// about to read its results).
static int sub_flush(void) {
    uint64_t t0 = prof_start();
    int r = sub_submit();
    if (sub_wait_all() != 0) r = -1;
    if (g_profile) {
        LOG("[nvn/vk] mid-frame flush: %d ops, wait done in %.2f ms", g_sub_ops, (double)(nx_monotonic_ns() - t0) / 1e6);
        static int bt; if (bt < 3) { bt++; void dm_backtrace(uint64_t fp); dm_backtrace((uint64_t)__builtin_frame_address(0)); }
    }
    return r;
}

static p_set_rt g_rt;
static int g_draw_warned, g_dispatch_warned;
static int g_rc_skip;
typedef struct { uint64_t address, version; } unknown_counter;
static unknown_counter *g_unknown_counter_reports;
static uint64_t g_counter_version;
static size_t g_unknown_counter_report_count, g_unknown_counter_report_capacity;
static int g_unknown_counter_reports_all;
static int g_counter_warned;
static unsigned g_samples_reports, g_conditions_unknown;
static uint64_t g_present_count;
static _Atomic uint64_t g_stat_draws, g_stat_passes;


static int nvn_counter_report_unknown(uint64_t address) {
    if (g_unknown_counter_reports_all) return 1;
    for (size_t i = 0; i < g_unknown_counter_report_count; i++)
        if (g_unknown_counter_reports[i].address == address) return 1;
    return 0;
}

static uint64_t nvn_counter_report_mark_unknown(uint64_t address) {
    uint64_t version = ++g_counter_version;
    if (g_unknown_counter_reports_all) return version;
    for (size_t i = 0; i < g_unknown_counter_report_count; i++) {
        if (g_unknown_counter_reports[i].address == address) {
            g_unknown_counter_reports[i].version = version;
            return version;
        }
    }
    if (g_unknown_counter_report_count == g_unknown_counter_report_capacity) {
        size_t cap = g_unknown_counter_report_capacity ? g_unknown_counter_report_capacity * 2 : 64;
        if (cap < g_unknown_counter_report_capacity || cap > SIZE_MAX / sizeof *g_unknown_counter_reports) {
            g_unknown_counter_reports_all = 1;
            return version;
        }
        void *p = realloc(g_unknown_counter_reports, cap * sizeof *g_unknown_counter_reports);
        if (!p) { g_unknown_counter_reports_all = 1; return version; }
        g_unknown_counter_reports = p;
        g_unknown_counter_report_capacity = cap;
    }
    g_unknown_counter_reports[g_unknown_counter_report_count++] = (unknown_counter){address, version};
    return version;
}

static void nvn_counter_report_mark_known(uint64_t address, uint64_t version) {
    for (size_t i = 0; i < g_unknown_counter_report_count; i++) {
        if (g_unknown_counter_reports[i].address == address &&
            (!version || g_unknown_counter_reports[i].version == version)) {
            g_unknown_counter_reports[i] = g_unknown_counter_reports[--g_unknown_counter_report_count];
            return;
        }
    }
}

static sample_event *g_sample_free;   // replay-lock-protected freelist
static sample_event *sample_append(int kind) {
    sample_event *e = g_sample_free;
    if (e) {
        g_sample_free = e->next;
        memset(e, 0, sizeof *e);
    } else {
        e = calloc(1, sizeof *e);
        if (!e) die("NVN Vulkan backend: sample query allocation failed");
    }
    e->kind = kind;
    e->queue = g_sample_queue;
    *g_sample_tail = e;
    g_sample_tail = &e->next;
    return e;
}

// Queries live outside render passes so one occlusion query can span every
// pass until an NVN reset/report (or a submission/queue boundary) ends it.
// Pools whose batch has retired are kept idle and reset on reuse: creating a
// query pool allocates driver storage and a descriptor-table slot, which was
// a measurable per-frame cost on Honeykrisp.
static sample_pool *g_sample_pool_idle;
static void sample_pools_destroy(sample_pool *pools) {
    while (pools) {
        sample_pool *p = pools;
        pools = p->next;
        if (p->pool) vkDestroyQueryPool(g_vk.device, p->pool, NULL);
        free(p);
    }
}
static void sample_pools_reuse(sample_pool *pools) {
    while (pools) {
        sample_pool *p = pools;
        pools = p->next;
        p->next = g_sample_pool_idle;
        p->next_slot = 0;
        g_sample_pool_idle = p;
    }
}
static void sample_ensure_active(VkCommandBuffer cb) {
    if (!g_sample_queue || g_active_sample.active) return;
    static int enabled = -1;
    if (enabled < 0) enabled = nx_env_bool("NX_VK_SAMPLE_QUERIES", 1);
    if (!enabled) return;
    if (!g_vk.caps.features.occlusionQueryPrecise) {
        static int warned;
        if (!warned) {
            warned = 1;
            LOG("[RED] [nvn/vk] precise samples-passed queries are unavailable");
        }
        sample_append(3);
        return;
    }
    sample_pool *p = g_sample_pools;
    if (!p || p->next_slot >= SAMPLE_POOL_CAP) {
        if (g_sample_pool_idle) {
            p = g_sample_pool_idle;
            g_sample_pool_idle = p->next;
        } else {
            p = calloc(1, sizeof *p);
            if (!p) die("NVN Vulkan backend: sample query pool allocation failed");
            VkQueryPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = SAMPLE_POOL_CAP};
            if (vkCreateQueryPool(g_vk.device, &ci, NULL, &p->pool) != VK_SUCCESS) {
                free(p);
                static int warned;
                if (!warned) {
                    warned = 1;
                    LOG("[RED] [nvn/vk] precise samples-passed queries are unavailable");
                }
                sample_append(3);
                return;
            }
        }
        p->next_slot = 0;
        p->next = g_sample_pools;
        g_sample_pools = p;
        vkCmdResetQueryPool(cb, p->pool, 0, SAMPLE_POOL_CAP);
    }
    uint32_t slot = p->next_slot++;
    vkCmdBeginQuery(cb, p->pool, slot, VK_QUERY_CONTROL_PRECISE_BIT);
    g_active_sample.active = 1;
    g_active_sample.pool = p;
    g_active_sample.slot = slot;
}
static void sample_end_active(void) {
    if (!g_active_sample.active) return;
    sample_pool *p = g_active_sample.pool;
    uint32_t slot = g_active_sample.slot;
    g_active_sample.active = 0;
    g_active_sample.pool = NULL;
    if (g_cb) vkCmdEndQuery(g_cb, p->pool, slot);
    sample_event *e = sample_append(0);
    e->pool = p->pool;
    e->slot = slot;
}

static void sample_report_remove(sample_event *event) {
    sample_event **link = &g_pending_sample_reports;
    while (*link && *link != event) link = &(*link)->report_next;
    if (*link) *link = event->report_next;
    g_sample_reports_pending--;
    g_sample_report_generation++;
}

static void sample_events_discard(sample_event *events) {
    while (events) {
        sample_event *e = events;
        events = e->next;
        e->queue->valid = 0;
        if (e->kind == 2) sample_report_remove(e);
        e->next = g_sample_free;
        g_sample_free = e;
    }
}
static void sample_events_retire(sample_event *events) {
    while (events) {
        sample_event *e = events;
        events = e->next;
        if (e->kind == 0) {
            uint64_t value = 0;
            VkResult result = vkGetQueryPoolResults(g_vk.device, e->pool, e->slot, 1, sizeof value,
                                                     &value, sizeof value, VK_QUERY_RESULT_64_BIT);
            if (result == VK_SUCCESS) {
                e->queue->total += value;
            } else {
                LOG("[RED] [nvn/vk] samples-passed query read failed: %d", (int)result);
                e->queue->valid = 0;
            }
        } else if (e->kind == 1) {
            e->queue->total = 0;
            e->queue->valid = 1;
        } else if (e->kind == 2) {
            sample_report_remove(e);
            if (e->queue->valid && nvn_host_readable(e->address, sizeof(NVNcounterData))) {
                NVNcounterData result = {e->queue->total, e->timestamp};
                memcpy((void *)(uintptr_t)e->address, &result, sizeof result);
                nvn_counter_report_mark_known(e->address, e->version);
            }
        } else e->queue->valid = 0;
        e->next = g_sample_free;
        g_sample_free = e;
    }
}


static void nvn_report_counter(const uint8_t *record) {
    uint64_t type = 0, address = 0;
    memcpy(&type, record, sizeof type);
    memcpy(&address, record + sizeof type, sizeof address);
    if (type == NVN_COUNTER_TYPE_TIMESTAMP || type == NVN_COUNTER_TYPE_TIMESTAMP_TOP) {
        if (!address || !nvn_host_readable(address, sizeof(NVNcounterData))) {
            LOG("[RED] [nvn/vk] timestamp counter destination %#llx is not host-readable",
                (unsigned long long)address);
            return;
        }
        // The timestamp is the CPU's guest clock, and a render condition later in
        // this submission must see it: write it now (prior GPU work need not have
        // completed for a time value; the value names when the report was reached).
        if (compute_write_overlaps(address, sizeof(NVNcounterData))) sub_flush();
        NVNcounterData result = {0, nvn_timestamp_from_ns(guest_ns())};
        memcpy((void *)(uintptr_t)address, &result, sizeof result);
        nvn_counter_report_mark_known(address, 0);
        return;
    }
    if (type == NVN_COUNTER_TYPE_SAMPLES_PASSED && g_sample_queue) {
        if (!address || !nvn_host_readable(address, sizeof(NVNcounterData))) {
            LOG("[RED] [nvn/vk] samples-passed counter destination %#llx is not host-readable",
                (unsigned long long)address);
            return;
        }
        nvkd_rp_close(RP_CLOSE_COUNTER);
        sample_end_active();
        if (!rp_cb()) return;
        sample_event *e = sample_append(2);
        e->address = address;
        e->timestamp = nvn_timestamp_from_ns(guest_ns());
        e->version = nvn_counter_report_mark_unknown(address);
        e->report_next = g_pending_sample_reports;
        g_pending_sample_reports = e;
        g_sample_reports_pending++;
        g_sample_report_generation++;
        if (g_profile) g_samples_reports++;
        return;
    }
    if (address) nvn_counter_report_mark_unknown(address);
    if (!g_counter_warned) {
        g_counter_warned = 1;
        LOG("[RED] [nvn/vk] non-timestamp counter reports are unsupported; conditional rendering will draw when their result is unknown");
    }
}

static void nvn_render_condition(const p_render_cond *condition) {
    if (condition->mode >= 2) {
        g_rc_skip = condition->mode == 3;
        return;
    }
    uint64_t a = condition->addr, b = condition->addr + 16, x = 0, y = 0;
    if (sample_write_overlaps(a, sizeof x) || sample_write_overlaps(b, sizeof y)) sub_flush();
    int known = a <= UINT64_MAX - 16 && b >= condition->addr &&
        nvn_host_readable(a, sizeof x) && nvn_host_readable(b, sizeof y) &&
        !nvn_counter_report_unknown(a) && !nvn_counter_report_unknown(b);
    if (known) {
        if (compute_write_overlaps(a, sizeof x) || compute_write_overlaps(b, sizeof y)) sub_flush();
        memcpy(&x, (const void *)(uintptr_t)a, sizeof x);
        memcpy(&y, (const void *)(uintptr_t)b, sizeof y);
        g_rc_skip = condition->mode ? x == y : x != y;
    } else {
        // An unsupported or failed counter report leaves the condition unknown.
        g_rc_skip = 0;
        if (g_profile) g_conditions_unknown++;
    }
    if (g_debug)
        LOG("[nvn/vk] render condition mode %d at %#llx: %llu / %llu%s%s",
            condition->mode, (unsigned long long)condition->addr,
            (unsigned long long)x, (unsigned long long)y,
            known ? "" : " (unknown, drawn)", g_rc_skip ? " -> not drawn" : "");
}

static void warn_once(int *flag, const char *what) {
    if (!__atomic_exchange_n(flag, 1, __ATOMIC_RELAXED)) LOG("[RED] NVN Vulkan backend: %s is not implemented yet; the command is dropped", what);
}

static const char *pipeline_cache_path(void) {
    static char p[1200];
    const char *e = nx_env("NX_VK_PIPELINE_CACHE");
    if (e && *e) return e;
    const char *dir = nx_env("DM_TEMP");
    snprintf(p, sizeof p, "%s/nvn-pipeline-cache.bin", dir && *dir ? dir : nx_cache_dir());
    return p;
}
static void vk_ready(void) {
    if (g_vk_ready) return;
    NxVkConfig cfg = {0};
    cfg.app_name = "nxnative-asahi NVN";
    cfg.app_version = 1;
    cfg.enable_validation = nx_env_bool("NX_VK_VALIDATION", 0);
    cfg.allow_cpu = nx_env_bool("NX_VK_ALLOW_CPU", 0);
    cfg.device_filter = nx_env("NX_VK_DEVICE");
    cfg.window = nx_front_window();
    cfg.enable_swapchain = cfg.window != NULL;
    if (nx_vk_init(&g_vk, &cfg) != 0) die("NVN Vulkan backend: cannot create a Vulkan device");
#ifndef DM_GAME_NVn_EXPOSURE
#define DM_GAME_NVn_EXPOSURE 1.0f
#endif
    {
        float exposure = DM_GAME_NVn_EXPOSURE;
        const char *ee = nx_env("NX_VK_EXPOSURE");
        if (ee && *ee) exposure = (float)strtod(ee, NULL);
        nx_vk_set_present_exposure(&g_vk, exposure);
        if (exposure != 1.0f) LOG("[nvn/vk] present exposure %.3g (profile, NX_VK_EXPOSURE overrides)", exposure);
    }
    if (nx_env_bool("NX_VK_PUSH_DESCRIPTORS", 1) &&
        nx_vk_supports_extension(&g_vk, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) {
        g_push_descriptor_set = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(g_vk.device, "vkCmdPushDescriptorSetKHR");
        VkPhysicalDevicePushDescriptorPropertiesKHR push = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR,
        };
        VkPhysicalDeviceProperties2 props = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &push };
        vkGetPhysicalDeviceProperties2(g_vk.physical, &props);
        if (g_push_descriptor_set) g_max_push_descriptors = push.maxPushDescriptors;
    }
    nx_vk_pipeline_cache_load(&g_vk, pipeline_cache_path());
    if (nx_env_bool("NX_VK_NO_PUSH_DESC", 0)) g_max_push_descriptors = 0;
    g_profile = nx_env_bool("NX_VK_PROF", 0);
    g_debug = nx_env_bool("NX_VK_DEBUG", 0);
    g_passlog_on = nx_env_bool("NX_VK_PASSLOG", 0);
    g_gpu_time_on = nx_env_bool("NX_VK_GPU_TIME", 0);
    g_feedback_loop_on = g_vk.caps.attachment_feedback_loop && nx_env_bool("NX_VK_FEEDBACK_LOOP", 0);
    if (g_profile && g_max_push_descriptors)
        LOG("[nvn/vk] push descriptors enabled (limit %u)", g_max_push_descriptors);
    const char *draw_at = nx_env("NX_VK_DRAWAT");
    g_draw_at_enabled = draw_at != NULL;
    if (draw_at) g_draw_at = (uint64_t)atoll(draw_at);
    g_texture_dump = nx_env("NX_VK_TEXDUMP");
    const char *bind = nx_env("NX_VK_TEXBIND");
    g_texture_bind_enabled = bind && *bind;
    if (g_texture_bind_enabled) g_texture_bind = strtoull(bind, NULL, 0);
    g_vk_ready = 1;
    // g_st is static zero-initialized. Do not clear it here: the guest may have
    // selected its depth mode before the first program forced Vulkan creation.
    for (int i = 0; i < 8; i++)
        g_st.blend[i] = (blend_st){.target = i, .src_rgb = NVN_BLEND_FUNC_ONE, .dst_rgb = NVN_BLEND_FUNC_ZERO,
            .src_a = NVN_BLEND_FUNC_ONE, .dst_a = NVN_BLEND_FUNC_ZERO,
            .eq_rgb = NVN_BLEND_EQUATION_ADD, .eq_a = NVN_BLEND_EQUATION_ADD};
    g_st.chmask.mask = 0xffffffffu;
    g_st.color.logic_op = NVN_LOGIC_OP_COPY;
    g_st.poly.front = NVN_FRONT_FACE_CCW;
    g_st.ds.df = NVN_DEPTH_FUNC_LEQUAL;
    g_st.dr[0] = 0.0f; g_st.dr[1] = 1.0f;
    LOG("[nvn/vk] device %s, API %u.%u.%u", g_vk.caps.device_name, VK_API_VERSION_MAJOR(g_vk.caps.api_version),
        VK_API_VERSION_MINOR(g_vk.caps.api_version), VK_API_VERSION_PATCH(g_vk.caps.api_version));
}

static tex_ent *tex_find(uint64_t serial);
static tex_ent *tex_ensure(const tex_t *t);
static void nvkd_prefetch(const prog_t *p);
static void tex_dump_now(const tex_t *t, uint32_t index);
int nvn_dpool_base(const void *pool, int tex);
void nvkd_rp_close(int why);   // the open render pass, in nvn_vk_draw.inc

#ifdef NXNATIVE_TEST_SHADERS
static VkPipeline g_test_pipe;
static VkPipelineLayout g_test_pl;
static VkRenderPass g_test_rp;
static VkShaderModule g_test_vs, g_test_fs;
static VkFormat g_test_fmt;

static int test_pipeline(VkFormat fmt, VkRenderPass *rp_out) {
    if (g_test_pipe && g_test_fmt == fmt) { *rp_out = g_test_rp; return 1; }
    if (!g_test_vs) g_test_vs = nx_vk_shader_module(&g_vk, k_vs_spv, sizeof k_vs_spv);
    if (!g_test_fs) g_test_fs = nx_vk_shader_module(&g_vk, k_fs_spv, sizeof k_fs_spv);
    if (!g_test_vs || !g_test_fs) return 0;
    VkAttachmentDescription at = {0};
    at.format = fmt; at.samples = VK_SAMPLE_COUNT_1_BIT;
    at.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at.initialLayout = VK_IMAGE_LAYOUT_GENERAL; at.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {0};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1; sub.pColorAttachments = &ref;
    VkSubpassDependency dep[2] = {{0}};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL; dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].srcAccessMask = VK_ACCESS_MEMORY_READ_BIT; dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].srcSubpass = 0; dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; dep[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; dep[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    VkRenderPassCreateInfo rci = {0};
    rci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rci.attachmentCount = 1; rci.pAttachments = &at;
    rci.subpassCount = 1; rci.pSubpasses = &sub;
    rci.dependencyCount = 2; rci.pDependencies = dep;
    if (vkCreateRenderPass(g_vk.device, &rci, NULL, &g_test_rp) != VK_SUCCESS) return 0;
    VkPipelineShaderStageCreateInfo st[2] = {{0}};
    st[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = g_test_vs; st[0].pName = "main";
    st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = g_test_fs; st[1].pName = "main";
    VkVertexInputBindingDescription vb = {0, 8, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
    VkPipelineVertexInputStateCreateInfo vi = {0};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = 1; vi.pVertexAttributeDescriptions = &va;
    VkPipelineInputAssemblyStateCreateInfo ia = {0};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO; ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport vp = {0, 0, 64, 64, 0, 1};
    VkRect2D sc = {{0, 0}, {64, 64}};
    VkPipelineViewportStateCreateInfo vps = {0};
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1; vps.pViewports = &vp; vps.scissorCount = 1; vps.pScissors = &sc;
    VkPipelineRasterizationStateCreateInfo rs = {0};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {0};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba = {0}; cba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cbs = {0};
    cbs.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO; cbs.attachmentCount = 1; cbs.pAttachments = &cba;
    VkPipelineLayoutCreateInfo plci = {0};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    if (vkCreatePipelineLayout(g_vk.device, &plci, NULL, &g_test_pl) != VK_SUCCESS) return 0;
    VkGraphicsPipelineCreateInfo gp = {0};
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.stageCount = 2; gp.pStages = st;
    gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vps;
    gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pColorBlendState = &cbs;
    gp.layout = g_test_pl; gp.renderPass = g_test_rp; gp.subpass = 0;
    if (vkCreateGraphicsPipelines(g_vk.device, VK_NULL_HANDLE, 1, &gp, NULL, &g_test_pipe) != VK_SUCCESS) return 0;
    g_test_fmt = fmt; *rp_out = g_test_rp;
    return 1;
}

static void copy_image_to_guest(const tex_t *t, tex_ent *e, VkCommandBuffer cb) {
    uint32_t w = t->d.width ? t->d.width : 1, h = t->d.height ? t->d.height : 1;
    VkImageMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = e->layout; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = e->img; b.subresourceRange = tex_subresources(e);
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, e, &b);
    size_t row = (size_t)w * 4, bytes = row * h;
    VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory bmem = VK_NULL_HANDLE; void *map = NULL;
    if (bytes && nx_vk_create_buffer(&g_vk, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &buf, &bmem, &map) == 0) {
        VkBufferImageCopy r = {0}; r.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; r.imageExtent = (VkExtent3D){w, h, 1};
        vkCmdCopyImageToBuffer(cb, e->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &r);
        VkBufferMemoryBarrier bb = {0};
        bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer = buf; bb.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &bb, 0, NULL);
        VkImageMemoryBarrier back = b;
        back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; back.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; back.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        tex_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, e, &back);
        nx_vk_oneshot_end(&g_vk, cb);
        if (map && t->mem) {
            size_t dst_row = t->L.layer_size ? (size_t)(t->L.layer_size / (t->d.height ? t->d.height : 1)) : row;
            if (dst_row < row) row = dst_row;
            for (uint32_t y = 0; y < h; y++) memcpy(t->mem + (size_t)y * dst_row, (uint8_t *)map + (size_t)y * (size_t)w * 4, row);
        }
        vkUnmapMemory(g_vk.device, bmem); nx_vk_destroy_buffer(&g_vk, buf, bmem);
    } else nx_vk_oneshot_end(&g_vk, cb);
    e->layout = VK_IMAGE_LAYOUT_GENERAL;
}

static void render_triangle(const tex_t *t) {
    sub_flush();   // the test path waits for its own readback: prior clears land first
    tex_ent *e = tex_ensure(t);
    if (!e) return;
    VkRenderPass rp = VK_NULL_HANDLE;
    if (!test_pipeline(e->fmt, &rp)) return;
    if (!e->fb) {
        VkFramebufferCreateInfo fci = {0};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = rp; fci.attachmentCount = 1; fci.pAttachments = &e->view;
        fci.width = t->d.width ? t->d.width : 1; fci.height = t->d.height ? t->d.height : 1; fci.layers = 1;
        vkCreateFramebuffer(g_vk.device, &fci, NULL, &e->fb);
    }
    VkBuffer vbuf = VK_NULL_HANDLE; VkDeviceMemory vmem = VK_NULL_HANDLE; void *vmap = NULL;
    if (!g_vbuf_addr || g_vbuf_size < 24 || nx_vk_create_buffer(&g_vk, g_vbuf_size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &vbuf, &vmem, &vmap) != 0) return;
    memcpy(vmap, (void *)(uintptr_t)g_vbuf_addr, g_vbuf_size);
    VkCommandBuffer cb = nx_vk_oneshot_begin(&g_vk);
    if (!cb) { nx_vk_destroy_buffer(&g_vk, vbuf, vmem); return; }
    VkClearValue clr = {0}; clr.color = (VkClearColorValue){{0, 0, 1, 1}};
    VkRenderPassBeginInfo rbi = {0};
    rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rbi.renderPass = rp; rbi.framebuffer = e->fb; rbi.renderArea = (VkRect2D){{0, 0}, {t->d.width, t->d.height}}; rbi.clearValueCount = 1; rbi.pClearValues = &clr;
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_test_pipe);
    VkDeviceSize off = 0;
    vkCmdBindVertexBuffers(cb, 0, 1, &vbuf, &off);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
    copy_image_to_guest(t, e, cb);
    e->layout = VK_IMAGE_LAYOUT_GENERAL; e->gpu_dirty = 1; e->wgen++;
    nx_vk_destroy_buffer(&g_vk, vbuf, vmem);
}
#endif


static VkFormat vkfmt(int f);   // the full NVN format map lives with the draw/replay block

// A format with no alpha channel reads alpha as 1, as NVN's X channel and the
// Metal host's no-alpha formats do. Vulkan substitutes the RGBA format of the
// same size, so a sampled view maps A to ONE (an attachment keeps the identity
// view: a render target writes the guest's spare channel as it is).
static int nvn_fmt_no_alpha(int f) {
    switch (f) {
    case NVN_FORMAT_RGBX8: case NVN_FORMAT_RGBX8SN: case NVN_FORMAT_RGBX8UI: case NVN_FORMAT_RGBX8I:
    case NVN_FORMAT_RGBX8_SRGB:
    case NVN_FORMAT_RGBX16F: case NVN_FORMAT_RGBX16: case NVN_FORMAT_RGBX16SN:
    case NVN_FORMAT_RGBX16UI: case NVN_FORMAT_RGBX16I:
    case NVN_FORMAT_RGBX32F: case NVN_FORMAT_RGBX32UI: case NVN_FORMAT_RGBX32I:
    case NVN_FORMAT_RGB8: case NVN_FORMAT_RGB8SN: case NVN_FORMAT_RGB8UI: case NVN_FORMAT_RGB8I:
    case NVN_FORMAT_RGB16F: case NVN_FORMAT_RGB16: case NVN_FORMAT_RGB16SN:
    case NVN_FORMAT_RGB16UI: case NVN_FORMAT_RGB16I:
    case NVN_FORMAT_RGB32F: case NVN_FORMAT_RGB32UI: case NVN_FORMAT_RGB32I:
    case NVN_FORMAT_RGB5: case NVN_FORMAT_BGR5:
    case NVN_FORMAT_BGRX8: case NVN_FORMAT_BGRX8_SRGB:
    case NVN_FORMAT_RGB_DXT1: case NVN_FORMAT_RGB_DXT1_SRGB:
        return 1;
    default:
        return 0;
    }
}

static tex_ent *tex_ensure_impl(const tex_t *t);
// Pin/finalize state for serials with no live entry. The guest can finalize a
// texture before the submit whose snapshot pins it, and the snapshot can pin
// a serial whose entry was already retired; the replay then recreates the
// entry on its next ensure. Only this remembered state lets the job's unpin
// retire the recreation: without it the pin is dropped and the entry never
// retires, leaking one image per such texture (BOTW recreates its transient
// render targets over the same storage every frame, so the leak is per
// frame). All functions here run under g_mu.
typedef struct { uint64_t serial; unsigned pins; int finalized; int next; } tex_pend_ent; // next: chain index + 1, 0 = end; serial 0 = free slot
static tex_pend_ent *g_pend;
static int g_npend, g_cpend, g_pend_live, g_pend_free;
static int *g_pend_buckets, g_pend_nbuckets;
static int pend_bucket(uint64_t s, int n) {
    s ^= s >> 33; s *= 0xff51afd7ed558ccdull;
    s ^= s >> 33; s *= 0xc4ceb9fe1a85ec53ull;
    s ^= s >> 33;
    return (int)(s & (uint64_t)(n - 1));
}
static void pend_rehash_locked(int n) {
    int *nb = calloc((size_t)n, sizeof *nb);
    if (!nb) die("NVN Vulkan pending texture table allocation failed");
    free(g_pend_buckets);
    g_pend_buckets = nb; g_pend_nbuckets = n;
    for (int i = 0; i < g_npend; i++) {
        tex_pend_ent *e = &g_pend[i];
        if (!e->serial) continue;
        int h = pend_bucket(e->serial, n);
        e->next = nb[h];
        nb[h] = i + 1;
    }
}
static tex_pend_ent *pend_find_locked(uint64_t serial) {
    if (!g_pend_buckets || !serial) return NULL;
    for (int i = g_pend_buckets[pend_bucket(serial, g_pend_nbuckets)]; i; i = g_pend[i - 1].next)
        if (g_pend[i - 1].serial == serial) return &g_pend[i - 1];
    return NULL;
}
static void pend_erase_locked(uint64_t serial) {
    if (!g_pend_buckets) return;
    int *link = &g_pend_buckets[pend_bucket(serial, g_pend_nbuckets)];
    while (*link) {
        tex_pend_ent *e = &g_pend[*link - 1];
        if (e->serial == serial) {
            *link = e->next;
            e->serial = 0; e->pins = 0; e->finalized = 0;
            e->next = g_pend_free;
            g_pend_free = (int)(e - g_pend) + 1;
            g_pend_live--;
            return;
        }
        link = &e->next;
    }
}
// Entries for serials that are finalized and never recreated again would
// accumulate for the lifetime of the process. Bound the table: past the cap,
// finalized-only entries (no pins outstanding) are dropped, which only
// restores the leak for those serials if they are ever ensured again.
static void pend_prune_locked(void) {
    for (int i = 0; i < g_npend; i++)
        if (g_pend[i].serial && g_pend[i].finalized && !g_pend[i].pins)
            pend_erase_locked(g_pend[i].serial);
}
static tex_pend_ent *pend_get_locked(uint64_t serial) {
    tex_pend_ent *e = pend_find_locked(serial);
    if (e) return e;
    if (!g_pend_buckets) pend_rehash_locked(256);
    else if (g_pend_live > g_pend_nbuckets * 2) pend_rehash_locked(g_pend_nbuckets * 2);
    if (g_pend_live >= (1 << 20)) pend_prune_locked();
    int index;
    if (g_pend_free) {
        index = g_pend_free - 1;
        e = &g_pend[index];
        g_pend_free = e->next;
    } else {
        if (g_npend == g_cpend) {
            int cap = g_cpend ? g_cpend * 2 : 256;
            g_pend = realloc(g_pend, (size_t)cap * sizeof *g_pend);
            if (!g_pend) die("NVN Vulkan pending texture table allocation failed");
            g_cpend = cap;
        }
        index = g_npend++;
        e = &g_pend[index];
    }
    memset(e, 0, sizeof *e);
    e->serial = serial;
    int h = pend_bucket(serial, g_pend_nbuckets);
    e->next = g_pend_buckets[h];
    g_pend_buckets[h] = index + 1;
    g_pend_live++;
    return e;
}
static void pend_take_locked(uint64_t serial, unsigned *pins, int *finalized) {
    tex_pend_ent *e = pend_find_locked(serial);
    *pins = e ? e->pins : 0;
    *finalized = e && e->finalized;
    if (e) pend_erase_locked(serial);
}
static tex_ent *tex_ensure(const tex_t *t) {
    uint64_t t0 = prof_start();
    tex_ent *r = tex_ensure_impl(t);
    prof_add(PROF_TEX, t0);
    return r;
}

// Storage sharing: a compressible 2D texture whose guest storage (pool,
// offset) and descriptor match an existing entry's reuses that entry's image
// instead of allocating another. Transient render targets are recreated over
// the same pool slot every frame; without sharing each one allocates its own
// image and the device runs out of memory. Aliases resolve to the owner in
// tex_ensure/texid_image; the owner retires only after its last alias.
static int *g_tex_storage;
static int g_tex_storage_n, g_n_storage_owner;

static int tex_storage_shareable(const tex_t *t) {
    return t->mem && (t->d.target == NVN_TEXTURE_TARGET_2D || t->d.target == NVN_TEXTURE_TARGET_2D_ARRAY) &&
           t->d.levels <= 1 && !(t->d.flags & NVN_TEXTURE_FLAGS_SPARSE);
}
static uint32_t tex_storage_hash(const tex_t *t) {
    uint64_t h = (uint64_t)(uintptr_t)t->pool ^ (uint64_t)(uintptr_t)t->mem ^ t->off;
    h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33;
    return (uint32_t)h;
}
static void tex_storage_grow(void) {
    int nn = g_tex_storage_n ? g_tex_storage_n * 2 : 256;
    int *nb = calloc((size_t)nn, sizeof *nb);
    if (!nb) return;
    for (int i = 0; i < g_ntex; i++) {
        tex_ent *o = tex_at(i);
        if (!o->live || !o->storage_indexed) continue;
        uint32_t h = tex_storage_hash(&o->t) & (uint32_t)(nn - 1);
        o->storage_next = nb[h];
        nb[h] = i + 1;
    }
    free(g_tex_storage);
    g_tex_storage = nb; g_tex_storage_n = nn;
}
static void tex_storage_index(tex_ent *e) {
    if (e->storage || e->storage_indexed || !tex_storage_shareable(&e->t)) return;
    if (!g_tex_storage) tex_storage_grow();
    if (g_n_storage_owner > g_tex_storage_n * 2) tex_storage_grow();
    uint32_t h = tex_storage_hash(&e->t) & (uint32_t)(g_tex_storage_n - 1);
    int e_bw = 0, e_bh = 0;
    int e_bpb = nvn_fmt_bpb(e->t.d.format, &e_bw, &e_bh);
    for (int i = g_tex_storage[h]; i;) {
        tex_ent *o = tex_at(i - 1);
        int next = o->storage_next;
        int o_bw = 0, o_bh = 0;
        if (o->live && o->t.pool == e->t.pool && o->t.mem == e->t.mem && o->t.off == e->t.off &&
            o->t.d.target == e->t.d.target && o->t.d.flags == e->t.d.flags &&
            o->t.d.width == e->t.d.width && o->t.d.height == e->t.d.height && o->t.d.depth == e->t.d.depth &&
            o->t.d.levels == e->t.d.levels && o->t.d.stride == e->t.d.stride && o->t.d.samples == e->t.d.samples &&
            nvn_fmt_bpb(o->t.d.format, &o_bw, &o_bh) == e_bpb && o_bw == e_bw && o_bh == e_bh &&
            ((o->t.d.format >= NVN_FORMAT_STENCIL8 && o->t.d.format <= NVN_FORMAT_DEPTH32F_STENCIL8) ==
             (e->t.d.format >= NVN_FORMAT_STENCIL8 && e->t.d.format <= NVN_FORMAT_DEPTH32F_STENCIL8))) {
            e->storage = o;
            o->storage_refs++;
            return;
        }
        i = next;
    }
    e->storage_indexed = 1;
    e->storage_next = g_tex_storage[h];
    g_tex_storage[h] = e->index + 1;
    g_n_storage_owner++;
}
static void tex_storage_unlink(tex_ent *e) {
    if (!e->storage_indexed || !g_tex_storage) return;
    uint32_t h = tex_storage_hash(&e->t) & (uint32_t)(g_tex_storage_n - 1);
    int *link = &g_tex_storage[h];
    int found = 0;
    while (*link) {
        tex_ent *o = tex_at(*link - 1);
        if (o == e) { *link = o->storage_next; found = 1; break; }
        link = &o->storage_next;
    }
    e->storage_next = 0;
    e->storage_indexed = 0;
    if (found) g_n_storage_owner--;
}
static tex_ent *tex_ensure_impl(const tex_t *t) {
    if (!t || !t->serial) return NULL;
    mu_lock();
    tex_ent *e = tex_find(t->serial);
    if (!e) { mtl_tex_init(t); e = tex_find(t->serial); }   // g_mu is recursive
    if (!e) { mu_unlock(); return NULL; }
    // Resolve storage aliases to their owner before any image check: an alias
    // never owns an image, so falling through would allocate a private one on
    // the alias entry that its retire path then drops without freeing.
    if (!e->storage && !e->storage_indexed) tex_storage_index(e);
    if (e->storage) {
        tex_t owner_t = e->storage->t;
        mu_unlock();
        return tex_ensure_impl(&owner_t);
    }
    mu_unlock();
    if (e->img) return e;
    e->fmt = vkfmt(t->d.format);
    if (e->fmt == VK_FORMAT_UNDEFINED) {
        LOG("[RED] [nvn/vk] texture format %d is not mapped (serial %llu target %d %ux%ux%u flags %#x pool %p off %#llx)",
            t->d.format, (unsigned long long)t->serial, t->d.target, t->d.width, t->d.height, t->d.depth,
            t->d.flags, (void *)t->pool, (unsigned long long)t->off);
        static int traced;
        if (!traced++) dm_backtrace((uint64_t)__builtin_frame_address(0));
        return NULL;
    }
    uint32_t layers = 1;
    VkImageViewType view_type = VK_IMAGE_VIEW_TYPE_2D;
    if (t->d.target == NVN_TEXTURE_TARGET_2D_ARRAY) {
        layers = t->d.depth ? t->d.depth : 1;
        view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    } else if (t->d.target == NVN_TEXTURE_TARGET_CUBEMAP) {
        layers = t->d.depth ? t->d.depth : 6;
        view_type = VK_IMAGE_VIEW_TYPE_CUBE;
    } else if (t->d.target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY) {
        layers = (t->d.depth ? t->d.depth : 1) * 6;
        view_type = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    } else if (t->d.target == NVN_TEXTURE_TARGET_3D) {
        layers = 1;
        view_type = VK_IMAGE_VIEW_TYPE_3D;
    } else if (t->d.depth > 1) {
        static int warned;
        if (!warned) { warned = 1; LOG("[RED] [nvn/vk] unsupported texture target %d depth %u", t->d.target, t->d.depth); }
        return NULL;
    }
    uint32_t samples = t->d.samples ? t->d.samples : 1;
    if (samples != 1 && samples != 2 && samples != 4 && samples != 8 && samples != 16) {
        LOG("[RED] [nvn/vk] unsupported sample count %u", samples); return NULL;
    }
    uint32_t w = t->d.width ? t->d.width : 1, h = t->d.height ? t->d.height : 1;
    uint32_t levels = t->d.levels ? t->d.levels : 1;
    int depth_fmt = t->d.format == NVN_FORMAT_DEPTH16 || t->d.format == NVN_FORMAT_DEPTH24 ||
                    t->d.format == NVN_FORMAT_DEPTH32F || t->d.format == NVN_FORMAT_DEPTH24_STENCIL8 ||
                    t->d.format == NVN_FORMAT_DEPTH32F_STENCIL8 || t->d.format == NVN_FORMAT_STENCIL8;
    // The image takes exactly the uses its format has. Asking for a use the
    // format lacks (a colour attachment on a block-compressed or sampled-only
    // format, a storage image on a packed one) makes image creation invalid,
    // and a format with no sampled read cannot be replayed at all.
    VkFormatProperties fp = {0};
    vkGetPhysicalDeviceFormatProperties(g_vk.physical, e->fmt, &fp);
    uint32_t f = fp.optimalTilingFeatures;
    uint32_t need = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                    (depth_fmt ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
    if ((f & need) != need) {
        static int warned[8]; static int nwarned;
        int known = 0;
        for (int i = 0; i < nwarned; i++) if (warned[i] == t->d.format) known = 1;
        if (!known && nwarned < (int)(sizeof warned / sizeof *warned)) {
            warned[nwarned++] = t->d.format;
            LOG("[RED] [nvn/vk] texture format %d (Vulkan format %d) lacks the transfer and %s support this replay needs on this device; its textures are dropped",
                t->d.format, (int)e->fmt, depth_fmt ? "depth/stencil attachment" : "sampled read");
        }
        return NULL;
    }
    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    int can_attach = 0;
    if (depth_fmt) {
        if (f & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) { usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT; can_attach = 1; }
    } else if (f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) { usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; can_attach = 1; }
    if (can_attach && (usage & VK_IMAGE_USAGE_SAMPLED_BIT) && g_feedback_loop_on)
        usage |= VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    // Omit VK_IMAGE_USAGE_STORAGE_BIT on render targets unless flagged
    // NVN_TEXTURE_FLAGS_IMAGE (or registered via mtl_reg_image) so Honeykrisp
    // can enable Apple Silicon AGX lossless framebuffer compression.
    if ((f & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) &&
        (!can_attach || (t->d.flags & NVN_TEXTURE_FLAGS_IMAGE) || (e->t.d.flags & NVN_TEXTURE_FLAGS_IMAGE)) &&
        (samples == 1 || g_vk.caps.features.shaderStorageImageMultisample))
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    VkExtent3D extent = {w, h, is3d && t->d.depth ? t->d.depth : 1};
    // NVN views reinterpret a texture's format (an sRGB twin of a linear
    // texture, R32UI over the same storage, depth as R32F). Vulkan only allows
    // a view whose format differs from the image's with MUTABLE_FORMAT, and a
    // view registered after the image exists cannot add it then.
    VkImageCreateFlags image_flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (!is3d && samples == 1 && w == h && layers >= 6) image_flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (is3d && g_vk.caps.api_version >= VK_API_VERSION_1_1 && g_vk.caps.image_2d_view_of_3d)
        image_flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    VkImageType image_type = is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    // Keep block-compressed sampling and integer block writes in a single
    // image. The compressed view does not inherit colour-attachment usage.
    int bw, bh;
    int block_bytes = nvn_fmt_bpb(t->d.format, &bw, &bh);
    int block_attachment = 0;
    VkImageUsageFlags base_usage = usage;
    if ((bw > 1 || bh > 1) && (block_bytes == 8 || block_bytes == 16) &&
        g_vk.caps.api_version >= VK_API_VERSION_1_1 && (!is3d || g_vk.caps.image_2d_view_of_3d)) {
        VkFormat block_fmt = block_bytes == 8 ? VK_FORMAT_R16G16B16A16_UINT : VK_FORMAT_R32G32B32A32_UINT;
        VkFormatProperties block_props;
        vkGetPhysicalDeviceFormatProperties(g_vk.physical, block_fmt, &block_props);
        VkImageCreateFlags block_flags = image_flags | VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT |
                                        VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        VkImageUsageFlags block_usage = usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkImageFormatProperties ip;
        if ((block_props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) &&
            vkGetPhysicalDeviceImageFormatProperties(g_vk.physical, e->fmt, image_type,
                VK_IMAGE_TILING_OPTIMAL, block_usage, block_flags, &ip) == VK_SUCCESS &&
            extent.width <= ip.maxExtent.width && extent.height <= ip.maxExtent.height &&
            extent.depth <= ip.maxExtent.depth && levels <= ip.maxMipLevels &&
            layers <= ip.maxArrayLayers && (samples & ip.sampleCounts)) {
            block_attachment = 1;
            image_flags = block_flags;
            usage = block_usage;
        }
    }
    // Honeykrisp AGX lossless compression on A2B10G10R10_UNORM_PACK32 or 3D
    // attachments can surface AGX's (1,0,1,1) magenta fault color across
    // GENERAL-layout loads/aliases (BotW Load Saves / Pause screen capture).
    int want_fmt_list = (image_flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) &&
                        !(image_flags & VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT) &&
                        !(usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
                        (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) &&
                        e->fmt != VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
                        t->d.target != NVN_TEXTURE_TARGET_3D &&
                        (g_vk.caps.api_version >= VK_API_VERSION_1_2 || nx_vk_supports_extension(&g_vk, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME));
    img_pool_key ikey = {image_type, e->fmt, extent.width, extent.height, extent.depth, levels, layers, samples, image_flags, usage, want_fmt_list};
    int recycled = img_pool_take(&ikey, &e->img, &e->mem);
    int used_fmt_list = want_fmt_list;
    if (!recycled) {
        if (nx_vk_create_image_ex(&g_vk, image_type, e->fmt, extent, levels, layers, samples, VK_IMAGE_TILING_OPTIMAL, image_flags,
                                  usage, VK_IMAGE_LAYOUT_UNDEFINED, want_fmt_list, &used_fmt_list, &e->img, &e->mem) != 0) return NULL;
        g_dbg_img_create++;
    }
    e->recycled_dirty = recycled;
    e->has_fmt_list = used_fmt_list;
    e->has_ikey = 1;
    e->ikey_type = image_type;
    e->ikey_w = extent.width; e->ikey_h = extent.height; e->ikey_d = extent.depth;
    e->ikey_flags = image_flags;
    e->ikey_usage = usage;
    VkImageAspectFlags aspect = depth_fmt ? ((t->d.format == NVN_FORMAT_DEPTH24_STENCIL8 || t->d.format == NVN_FORMAT_DEPTH32F_STENCIL8 || t->d.format == NVN_FORMAT_STENCIL8) ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : VK_IMAGE_ASPECT_DEPTH_BIT) : VK_IMAGE_ASPECT_COLOR_BIT;
    if (t->d.format == NVN_FORMAT_STENCIL8) aspect = VK_IMAGE_ASPECT_STENCIL_BIT;
    VkImageViewUsageCreateInfo view_usage = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = base_usage,
    };
    VkImageViewCreateInfo vi = {0};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.pNext = block_attachment ? &view_usage : NULL;
    vi.image = e->img; vi.viewType = view_type; vi.format = e->fmt;
    vi.subresourceRange = (VkImageSubresourceRange){aspect, 0, levels, 0, layers};
    if (vkCreateImageView(g_vk.device, &vi, NULL, &e->view) != VK_SUCCESS) { nx_vk_destroy_image(&g_vk, e->img, e->mem); e->img = VK_NULL_HANDLE; e->mem = VK_NULL_HANDLE; return NULL; }
    e->view_type = view_type; e->aspect = aspect; e->layers = layers; e->levels = levels; e->samples = samples;
    e->can_attach = can_attach;
    e->block_attachment = block_attachment;
    e->can_sample = (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    e->can_storage = (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
    e->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    e->gpu_dirty = 0;
    return e;
}

static void clear_color_record(const p_clear_color *c);

static void pool_find(uint64_t addr, uint64_t len, pool_ent **out) {
    mu_lock();
    *out = NULL;
    for (int i = 0; i < g_npools; i++) if (addr >= g_pools[i].lo && addr <= g_pools[i].hi && len <= g_pools[i].hi - addr) { *out = &g_pools[i]; break; }
    mu_unlock();
}

static int tex_bucket(uint64_t serial, int nbuckets) {
    serial ^= serial >> 33; serial *= 0xff51afd7ed558ccdull;
    serial ^= serial >> 33; serial *= 0xc4ceb9fe1a85ec53ull;
    serial ^= serial >> 33;
    return (int)(serial & (uint64_t)(nbuckets - 1));
}
static void tex_hash_rebuild(int nbuckets) {
    int *b = calloc((size_t)nbuckets, sizeof *b);
    if (!b) return;
    free(g_tex_buckets);
    g_tex_buckets = b; g_tex_nbuckets = nbuckets;
    for (int i = 0; i < g_ntex; i++) {
        tex_ent *entry = tex_at(i);
        if (!entry->live) continue;
        int h = tex_bucket(entry->serial, nbuckets);
        entry->hnext = b[h];
        b[h] = i + 1;
    }
}
static tex_ent *tex_find_locked(uint64_t serial) {
    if (!g_tex_buckets || !serial) return NULL;
    for (int i = g_tex_buckets[tex_bucket(serial, g_tex_nbuckets)]; i;) {
        tex_ent *entry = tex_at(i - 1);
        if (entry->serial == serial && entry->live) return entry;
        i = entry->hnext;
    }
    return NULL;
}
static tex_ent *tex_find(uint64_t serial) {
    mu_lock();
    tex_ent *e = tex_find_locked(serial);
    mu_unlock();
    return e;
}
// Grow before the new entry is marked live: a rebuild walks the live entries,
// and inserting a live entry into a table that already holds it links it to
// itself (the chain never ends).
static void tex_hash_ensure(void) {
    if (!g_tex_buckets) tex_hash_rebuild(64);
    else if (g_ntex > g_tex_nbuckets * 2) tex_hash_rebuild(g_tex_nbuckets * 2);
}
static void tex_hash_insert(tex_ent *e) {
    if (!g_tex_buckets) return;
    int h = tex_bucket(e->serial, g_tex_nbuckets);
    e->hnext = g_tex_buckets[h];
    g_tex_buckets[h] = e->index + 1;
}
static void tex_hash_remove(tex_ent *e) {
    if (!g_tex_buckets) return;
    int *pp = &g_tex_buckets[tex_bucket(e->serial, g_tex_nbuckets)];
    while (*pp && tex_at(*pp - 1) != e) pp = &tex_at(*pp - 1)->hnext;
    if (*pp) *pp = e->hnext;
}
void nvn_views_drop_serial(uint64_t serial);
void nvn_views_drop_image(uint64_t serial, VkImage img);   // the view cache, in nvn_vk_draw.inc
static void tex_gc_drain(void);
static prog_ent *prog_find(uint64_t serial) {
    mu_lock();
    prog_ent *r = NULL;
    for (int i = 0; i < g_nprog; i++) if (g_progs[i].serial == serial && g_progs[i].live) { r = &g_progs[i]; break; }
    mu_unlock();
    return r;
}

void mtl_init(void) { vk_ready(); }
void mtl_prepare(void) { vk_ready(); }

static uint64_t g_pool_gen;   // bumped whenever the pool list changes (the raw-global-memory table rebuilds then)

// Placed zero-copy guest heap chunks (VK_EXT_map_memory_placed).
// Backed in <= 256 MiB chunks at svcSetHeapSize time before the guest sees the
// heap pointer: zero concurrency race, zero init memcpy, and covers every NVN
// memory pool inside the guest heap (including 4 KiB-aligned ones), eliminating
// gmem_refresh() stalls and per-draw vertex/index staging.
extern int dm_game_imports(const char *prefix);
#pragma weak dm_game_imports
enum { HEAP_CHUNK_MAX = 256ull << 20, MAX_HEAP_CHUNKS = 64 };
typedef struct {
    uint64_t lo, hi, gpu;
    VkBuffer buf;
    VkDeviceMemory mem;
} heap_chunk;
static heap_chunk g_heap_chunks[MAX_HEAP_CHUNKS];
static void mirror_retire_locked(VkBuffer buf, VkDeviceMemory mem);
static int g_heap_nchunks;
static _Atomic uint64_t g_heap_placed_base, g_heap_placed_end;

int nvn_placed_heap_contains(uintptr_t addr, size_t n) {
    if (!n) return 0;
    uint64_t lo = atomic_load_explicit(&g_heap_placed_base, memory_order_acquire);
    uint64_t hi = atomic_load_explicit(&g_heap_placed_end, memory_order_acquire);
    return lo && hi > lo && (uint64_t)addr >= lo && (uint64_t)addr <= hi && (uint64_t)n <= hi - (uint64_t)addr;
}

static int heap_covered_locked(uint64_t lo, uint64_t hi) {
    uint64_t base = atomic_load_explicit(&g_heap_placed_base, memory_order_relaxed);
    uint64_t end = atomic_load_explicit(&g_heap_placed_end, memory_order_relaxed);
    return g_heap_nchunks > 0 && lo >= base && hi <= end;
}

static void heap_chunk_unmap_none(const heap_chunk *c) {
    VkMemoryUnmapInfoKHR ui = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR,
        .flags = VK_MEMORY_UNMAP_RESERVE_BIT_EXT,
        .memory = c->mem,
    };
    g_vk.unmap_memory2(g_vk.device, &ui);
    (void)mmap((void *)(uintptr_t)c->lo, (size_t)(c->hi - c->lo),
               PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
}

int nvn_guest_heap_resize(void *base, size_t prev_size, size_t new_size) {
    if (!base) return -1;
    if (!nx_env_bool("NX_VK_PLACED_HEAP", 1)) return -1;
    if (dm_game_imports && (dm_game_imports("eglGetDisplay") || dm_game_imports("vkCreateInstance"))) return -1;
    vk_ready();
    if (!g_vk_ready || !g_vk.caps.map_memory_placed || !g_vk.caps.map_memory_unmap_reserve ||
        !g_vk.map_memory2 || !g_vk.unmap_memory2 || !g_vk.caps.buffer_device_address) return -1;
    VkDeviceSize align = g_vk.caps.min_placed_alignment;
    uint64_t ubase = (uint64_t)(uintptr_t)base;
    if (!align || (align & (align - 1)) != 0 || (ubase & (align - 1)) != 0 ||
        (prev_size & (align - 1)) != 0 || (new_size & (align - 1)) != 0) return -1;

    static PFN_vkGetBufferDeviceAddress pfn_bda;
    if (!pfn_bda) {
        pfn_bda = (PFN_vkGetBufferDeviceAddress)vkGetDeviceProcAddr(g_vk.device, "vkGetBufferDeviceAddress");
        if (!pfn_bda) pfn_bda = (PFN_vkGetBufferDeviceAddress)vkGetInstanceProcAddr(g_vk.instance, "vkGetBufferDeviceAddress");
    }
    if (!pfn_bda) return -1;

    if (new_size > prev_size) {
        mu_lock();
        uint64_t cur_base = atomic_load_explicit(&g_heap_placed_base, memory_order_relaxed);
        uint64_t cur_end = atomic_load_explicit(&g_heap_placed_end, memory_order_relaxed);
        if (prev_size > 0 && (!g_heap_nchunks || cur_base != ubase || cur_end != ubase + prev_size)) {
            mu_unlock();
            return -1;
        }
        int start_chunks = g_heap_nchunks;
        if (prev_size == 0) atomic_store_explicit(&g_heap_placed_base, ubase, memory_order_relaxed);
        size_t off = prev_size;
        int ok = 1;
        while (off < new_size) {
            if (g_heap_nchunks >= MAX_HEAP_CHUNKS) { ok = 0; break; }
            uint64_t csz = new_size - off;
            if (csz > HEAP_CHUNK_MAX) csz = HEAP_CHUNK_MAX;
            uint64_t clo = ubase + off;
            VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            ci.size = csz;
            ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                       VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                       VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            VkBuffer buf = VK_NULL_HANDLE;
            if (vkCreateBuffer(g_vk.device, &ci, NULL, &buf) != VK_SUCCESS) { ok = 0; break; }
            VkMemoryRequirements mr;
            vkGetBufferMemoryRequirements(g_vk.device, buf, &mr);
            if ((mr.size & (align - 1)) != 0) { vkDestroyBuffer(g_vk.device, buf, NULL); ok = 0; break; }
            // Guest CPU runs its entire heap here, so require HOST_CACHED | HOST_COHERENT.
            uint32_t mt = 0;
            if (nx_vk_memory_type(&g_vk, mr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &mt) != 0 &&
                nx_vk_memory_type(&g_vk, mr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                  VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &mt) != 0) {
                vkDestroyBuffer(g_vk.device, buf, NULL); ok = 0; break;
            }
            VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL,
                                            VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
            VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &af, mr.size, mt};
            VkDeviceMemory mem = VK_NULL_HANDLE;
            if (vkAllocateMemory(g_vk.device, &mai, NULL, &mem) != VK_SUCCESS ||
                vkBindBufferMemory(g_vk.device, buf, mem, 0) != VK_SUCCESS) {
                if (mem) vkFreeMemory(g_vk.device, mem, NULL);
                vkDestroyBuffer(g_vk.device, buf, NULL);
                ok = 0; break;
            }
            VkMemoryMapPlacedInfoEXT pinfo = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT,
                .pPlacedAddress = (void *)(uintptr_t)clo,
            };
            VkMemoryMapInfoKHR mi = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR,
                .pNext = &pinfo,
                .flags = VK_MEMORY_MAP_PLACED_BIT_EXT,
                .memory = mem,
                .offset = 0,
                .size = csz,
            };
            void *mapped = NULL;
            VkResult mr2 = g_vk.map_memory2(g_vk.device, &mi, &mapped);
            if (mr2 != VK_SUCCESS || mapped != (void *)(uintptr_t)clo) {
                if (mr2 == VK_SUCCESS) {
                    VkMemoryUnmapInfoKHR ui = {VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, NULL, 0, mem};
                    g_vk.unmap_memory2(g_vk.device, &ui);
                }
                vkFreeMemory(g_vk.device, mem, NULL);
                vkDestroyBuffer(g_vk.device, buf, NULL);
                ok = 0; break;
            }
            VkBufferDeviceAddressInfo ai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, buf};
            g_heap_chunks[g_heap_nchunks++] = (heap_chunk){clo, clo + csz, pfn_bda(g_vk.device, &ai), buf, mem};
            off += csz;
        }
        if (!ok) {
            while (g_heap_nchunks > start_chunks) {
                heap_chunk *c = &g_heap_chunks[--g_heap_nchunks];
                heap_chunk_unmap_none(c);
                vkDestroyBuffer(g_vk.device, c->buf, NULL);
                vkFreeMemory(g_vk.device, c->mem, NULL);
            }
            mu_unlock();
            return -1;
        }
        atomic_store_explicit(&g_heap_placed_end, ubase + new_size, memory_order_release);
        g_pool_gen++;
        int nchunks = g_heap_nchunks;
        mu_unlock();
        LOG("[nvn/vk] placed guest heap: %.2f GiB in %d zero-copy chunk(s) (%p)",
            (double)new_size / (1024.0 * 1024.0 * 1024.0), nchunks, base);
        return 0;
    } else if (new_size < prev_size) {
        mu_lock();
        if (!g_heap_nchunks || atomic_load_explicit(&g_heap_placed_base, memory_order_relaxed) != ubase) { mu_unlock(); return -1; }
        uint64_t cut = ubase + new_size;
        atomic_store_explicit(&g_heap_placed_end, cut, memory_order_release);
        while (g_heap_nchunks > 0 && g_heap_chunks[g_heap_nchunks - 1].hi > cut) {
            heap_chunk c = g_heap_chunks[--g_heap_nchunks];
            if (c.lo >= cut) {
                heap_chunk_unmap_none(&c);
            } else {
                size_t keep = (size_t)(cut - c.lo);
                void *saved = malloc(keep);
                if (saved) memcpy(saved, (const void *)(uintptr_t)c.lo, keep);
                heap_chunk_unmap_none(&c);
                void *restored = mmap((void *)(uintptr_t)c.lo, keep, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
                if (saved) {
                    if (restored == (void *)(uintptr_t)c.lo) memcpy(restored, saved, keep);
                    free(saved);
                }
            }
            mirror_retire_locked(c.buf, c.mem);
        }
        uint64_t new_end = g_heap_nchunks ? g_heap_chunks[g_heap_nchunks - 1].hi : atomic_load_explicit(&g_heap_placed_base, memory_order_relaxed);
        atomic_store_explicit(&g_heap_placed_end, new_end, memory_order_release);
        g_pool_gen++;
        mu_unlock();
        return 0;
    }
    return 0;
}

void mtl_pool_add(const void *mem, uint64_t size) {
    if (!mem || !size) return;
    mu_lock();
    pool_ent e = {(uint64_t)(uintptr_t)mem, (uint64_t)(uintptr_t)mem + size, 0};
    if (g_npools == g_cpools) { g_cpools = g_cpools ? g_cpools * 2 : 16; g_pools = realloc(g_pools, (size_t)g_cpools * sizeof *g_pools); }
    g_pools[g_npools++] = e;
    if (!heap_covered_locked(e.lo, e.hi)) g_pool_gen++;
    mu_unlock();
}
void mtl_pool_addressed(const void *mem, uint64_t size) {
    if (!mem || !size) return;
    mu_lock();
    uint64_t lo = (uint64_t)(uintptr_t)mem, hi = lo + size;
    // Prefer marking an enclosing parent NVN pool addressed (when within
    // GMEM_POOL_MAX) instead of registering thousands of tiny 4 KiB-aligned
    // texture sub-ranges: parent pools are 16 KiB-aligned for placed zero-copy
    // mapping and keep the gmem table compact.
    for (int i = 0; i < g_npools; i++) {
        if (lo >= g_pools[i].lo && hi <= g_pools[i].hi &&
            (g_pools[i].hi - g_pools[i].lo) <= (512ull * 1024 * 1024)) {
            if (!g_pools[i].addressed) {
                g_pools[i].addressed = 1;
                if (!heap_covered_locked(g_pools[i].lo, g_pools[i].hi)) g_pool_gen++;
            }
            mu_unlock(); return;
        }
    }
    pool_ent e = {lo, hi, 1};
    if (g_npools == g_cpools) { g_cpools = g_cpools ? g_cpools * 2 : 16; g_pools = realloc(g_pools, (size_t)g_cpools * sizeof *g_pools); }
    g_pools[g_npools++] = e;
    if (!heap_covered_locked(lo, hi)) g_pool_gen++;
    mu_unlock();
}
// Mirrors of deleted or resized pools, freed into the current batch by the
// table rebuild (the encode thread owns the batch free lists; guest threads
// only enqueue here, under g_mu).
typedef struct mirror_ret { struct mirror_ret *next; VkBuffer buf; VkDeviceMemory mem; } mirror_ret;
static mirror_ret *g_mirror_retired;
static void mirror_retire_locked(VkBuffer buf, VkDeviceMemory mem) {
    if (!buf) return;
    mirror_ret *r = malloc(sizeof *r);
    if (!r) return;   // leak rather than free under a batch that may read it
    r->buf = buf; r->mem = mem; r->next = g_mirror_retired; g_mirror_retired = r;
}
static void mirror_retired_drain(void) {
    while (g_mirror_retired) {
        mirror_ret *r = g_mirror_retired;
        g_mirror_retired = r->next;
        sub_free_buffer(r->buf, r->mem);
        free(r);
    }
}
typedef struct { uint64_t lo, hi; VkBuffer buf; } placed_ent;
static placed_ent *g_placed_tab;
static int g_nplaced_tab, g_cplaced_tab;
static uint64_t g_placed_built_gen = UINT64_MAX;
enum { PLACED_CACHE_N = 64 };
static placed_ent g_placed_cache[PLACED_CACHE_N];
static inline unsigned placed_cache_slot(uint64_t addr) {
    return (unsigned)(((addr >> 4) * 0x9E3779B97F4A7C15ull) >> 58) & (PLACED_CACHE_N - 1);
}

static int placed_cmp(const void *a, const void *b) {
    const placed_ent *x = (const placed_ent *)a, *y = (const placed_ent *)b;
    return x->lo < y->lo ? -1 : x->lo > y->lo ? 1 : 0;
}
static void placed_tab_rebuild(void) {
    mu_lock();
    int n = g_heap_nchunks;
    for (int i = 0; i < g_npools; i++) if (g_pools[i].placed && g_pools[i].mbuf) n++;
    if (n > g_cplaced_tab) {
        int nc = n ? n * 2 : 64;
        placed_ent *nt = realloc(g_placed_tab, (size_t)nc * sizeof *nt);
        if (!nt) { mu_unlock(); return; }
        g_placed_tab = nt; g_cplaced_tab = nc;
    }
    int k = 0;
    for (int i = 0; i < g_heap_nchunks; i++)
        g_placed_tab[k++] = (placed_ent){g_heap_chunks[i].lo, g_heap_chunks[i].hi, g_heap_chunks[i].buf};
    for (int i = 0; i < g_npools; i++) if (g_pools[i].placed && g_pools[i].mbuf) {
        g_placed_tab[k++] = (placed_ent){g_pools[i].lo, g_pools[i].lo + g_pools[i].msize, g_pools[i].mbuf};
    }
    g_nplaced_tab = k;
    g_placed_built_gen = g_pool_gen;
    mu_unlock();
    if (k > 1) qsort(g_placed_tab, (size_t)k, sizeof *g_placed_tab, placed_cmp);
    memset(g_placed_cache, 0, sizeof g_placed_cache);
}
static int placed_pool_find(uint64_t addr, uint64_t size, VkBuffer *out_buf, VkDeviceSize *out_off) {
    if (!addr || !size) return 0;
    if (g_placed_built_gen != g_pool_gen) placed_tab_rebuild();
    if (!g_nplaced_tab) return 0;
    // Direct-mapped cache of recent placed chunks: streams, index buffers and
    // UBOs alternate every draw, so a small array of last hits avoids most
    // binary searches without a linear cache scan.
    unsigned slot = placed_cache_slot(addr);
    const placed_ent *c = &g_placed_cache[slot];
    if (c->buf && addr >= c->lo && addr < c->hi && size <= c->hi - addr) {
        *out_buf = c->buf;
        *out_off = (VkDeviceSize)(addr - c->lo);
        return 1;
    }
    int lo = 0, hi = g_nplaced_tab - 1;
    while (lo <= hi) {
        int mid = lo + ((hi - lo) >> 1);
        const placed_ent *e = &g_placed_tab[mid];
        if (addr < e->lo) hi = mid - 1;
        else if (addr >= e->hi) lo = mid + 1;
        else {
            if (size <= e->hi - addr) {
                g_placed_cache[slot] = *e;
                *out_buf = e->buf;
                *out_off = (VkDeviceSize)(addr - e->lo);
                return 1;
            }
            return 0;
        }
    }
    return 0;
}

static void pool_unplace_locked(pool_ent *p) {
    if (!p->placed || !p->mmem || !p->mmap || !p->msize) return;
    void *saved = malloc((size_t)p->msize);
    if (saved) memcpy(saved, p->mmap, (size_t)p->msize);
    VkMemoryUnmapInfoKHR ui = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR,
        .flags = VK_MEMORY_UNMAP_RESERVE_BIT_EXT,
        .memory = p->mmem,
    };
    g_vk.unmap_memory2(g_vk.device, &ui);
    void *restored = mmap((void *)(uintptr_t)p->lo, (size_t)p->msize,
                          PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (saved) {
        if (restored == (void *)(uintptr_t)p->lo) memcpy(restored, saved, (size_t)p->msize);
        free(saved);
    }
    p->placed = 0;
    p->mmap = NULL;
}
void mtl_pool_del(const void *mem) {
    mu_lock();
    for (int i = 0; i < g_npools; i++) if (g_pools[i].lo == (uint64_t)(uintptr_t)mem) {
        int bump = !heap_covered_locked(g_pools[i].lo, g_pools[i].hi);
        pool_unplace_locked(&g_pools[i]);
        mirror_retire_locked(g_pools[i].mbuf, g_pools[i].mmem);
        g_pools[i] = g_pools[--g_npools];
        if (bump) g_pool_gen++;
        break;
    }
    mu_unlock();
}
// Raw global memory (DMSH_KIND_GMEM_MAP / DMSH_KIND_GMEM_LOG): a shader that
// loads or stores at an address it read from memory finds the pool holding the
// address in a sorted table (start, end, delta = pool GPU address - guest
// base; dmsh_abi.h DMSH_GMEM_MAP_*) and goes through a physical pointer. On
// Metal the pool buffers wrap the guest pages in place; Vulkan has no such
// zero-copy pool buffer on Honeykrisp, so each addressed pool gets a mirror
// VkBuffer with a device address, refreshed from guest memory at map binds
// and copied back (through the deferred compute-write landing) when a shader
// with the write log is bound. Mirrors and replaced tables are never freed
// (a submitted batch may still reference them); pool churn leaks them slowly.
enum { GMEM_POOL_MAX = 0x7fffffffULL, GMEM_TOTAL_MAX = (uint64_t)8 << 30,
       GMEM_LOG_BYTES = DMSH_GMEM_MAP_ENTRIES / 32 * 4 };
static VkBuffer g_gmem_table, g_gmem_zero_log;
static VkDeviceMemory g_gmem_table_mem;
static void *g_gmem_table_map, *g_gmem_log_map;
static uint64_t g_gmem_built_gen = UINT64_MAX, g_gmem_mirror_bytes, g_gmem_refresh_skip_logged, g_gmem_over_logged, g_gmem_nrebuild;
static int g_gmem_table_ready;
static uint64_t g_gmem_map_binds, g_gmem_log_binds;
static int g_gmem_copyback_pending;   // a GMEM_LOG bind registered mirror copybacks not yet landed
static uint64_t gmem_mirror_create(pool_ent *p, uint64_t size) {
    // Manual create/allocate (nx_vk_create_buffer cannot): the memory must be
    // allocated with the device-address flag for the buffer's usage to be legal.
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
               VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
               VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkMemoryRequirements mr;
    uint32_t mt = 0;
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL,
                                    VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &af, 0, 0};
    if (vkCreateBuffer(g_vk.device, &ci, NULL, &p->mbuf) != VK_SUCCESS) {
        static int said; if (!said++) LOG("[RED] [nvn/vk] raw global memory: mirror buffer creation failed for a %llu-byte pool", (unsigned long long)size);
        return 0;
    }
    vkGetBufferMemoryRequirements(g_vk.device, p->mbuf, &mr);
    if (nx_vk_memory_type(&g_vk, mr.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &mt) != 0 &&
        nx_vk_memory_type(&g_vk, mr.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &mt) != 0) {
        static int said; if (!said++) LOG("[RED] [nvn/vk] raw global memory: no host-visible memory type for a %llu-byte pool", (unsigned long long)size);
        vkDestroyBuffer(g_vk.device, p->mbuf, NULL); p->mbuf = VK_NULL_HANDLE;
        return 0;
    }
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mt;
    if (vkAllocateMemory(g_vk.device, &mai, NULL, &p->mmem) != VK_SUCCESS ||
        vkBindBufferMemory(g_vk.device, p->mbuf, p->mmem, 0) != VK_SUCCESS) {
        static int said; if (!said++) LOG("[RED] [nvn/vk] raw global memory: mirror allocation failed for a %llu-byte pool", (unsigned long long)size);
        if (p->mmem) { vkFreeMemory(g_vk.device, p->mmem, NULL); p->mmem = VK_NULL_HANDLE; }
        vkDestroyBuffer(g_vk.device, p->mbuf, NULL); p->mbuf = VK_NULL_HANDLE; p->mmap = NULL;
        return 0;
    }
    // Zero-copy placed mapping via VK_EXT_map_memory_placed when alignment,
    // non-overlap, and private-RW backing checks all pass; otherwise fall back
    // to a standard host-visible mirror mapping.
    p->placed = 0;
    p->mmap = NULL;
    VkResult mres = vkMapMemory(g_vk.device, p->mmem, 0, size, 0, &p->mmap);
    if (mres != VK_SUCCESS) {
        static int said; if (!said++) LOG("[RED] [nvn/vk] raw global memory: mirror map failed (%d) for a %llu-byte pool", (int)mres, (unsigned long long)size);
        vkFreeMemory(g_vk.device, p->mmem, NULL); p->mmem = VK_NULL_HANDLE;
        vkDestroyBuffer(g_vk.device, p->mbuf, NULL); p->mbuf = VK_NULL_HANDLE; p->mmap = NULL;
        return 0;
    }
    // Not the PLT, and not vkGetDeviceProcAddr alone: the host's instance is
    // created at Vulkan 1.1, where the loader hides this 1.2 entry point from
    // device proc addr (verified against the system loader), and the direct
    // PLT slot stayed null in this binary. The instance trampoline works.
    static PFN_vkGetBufferDeviceAddress pfn_bda;
    if (!pfn_bda) {
        pfn_bda = (PFN_vkGetBufferDeviceAddress)vkGetDeviceProcAddr(g_vk.device, "vkGetBufferDeviceAddress");
        if (!pfn_bda) pfn_bda = (PFN_vkGetBufferDeviceAddress)vkGetInstanceProcAddr(g_vk.instance, "vkGetBufferDeviceAddress");
    }
    if (!pfn_bda) {
        static int said2; if (!said2++) LOG("[RED] [nvn/vk] raw global memory: vkGetBufferDeviceAddress not found in the device dispatch table");
        pool_unplace_locked(p);
        vkDestroyBuffer(g_vk.device, p->mbuf, NULL); p->mbuf = VK_NULL_HANDLE;
        vkFreeMemory(g_vk.device, p->mmem, NULL); p->mmem = VK_NULL_HANDLE;
        p->mmap = NULL;
        return 0;
    }
    VkBufferDeviceAddressInfo ai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, p->mbuf};
    p->mgpu = pfn_bda(g_vk.device, &ai);
    p->msize = size;
    if (!p->placed) memcpy(p->mmap, (const void *)(uintptr_t)p->lo, (size_t)size);
    return p->mgpu;
}
// (Re)build the pool table from the addressed pools, creating mirrors for
// pools that have none. Caller holds mu_lock.
static void gmem_map_rebuild(void) {
    mirror_retired_drain();
    // A fresh table buffer per rebuild: batches in flight may still be
    // reading the previous one through their descriptors.
    {
        VkBuffer nb = VK_NULL_HANDLE; VkDeviceMemory nmem = VK_NULL_HANDLE; void *nmap = NULL;
        if (nx_vk_create_buffer(&g_vk, (size_t)DMSH_GMEM_MAP_ENTRIES * DMSH_GMEM_MAP_ENTRY,
                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                &nb, &nmem, &nmap) == 0 && nmap) {
            if (g_gmem_table) sub_free_buffer(g_gmem_table, g_gmem_table_mem);
            g_gmem_table = nb; g_gmem_table_mem = nmem; g_gmem_table_map = nmap;
        } else {
            static int said; if (!said++) LOG("[RED] [nvn/vk] raw global memory: pool table buffer creation failed; keeping the previous table");
        }
    }
    if (!g_gmem_table_map) return;
    typedef struct { uint64_t lo, hi, delta; } gmem_span;
    int max_spans = g_heap_nchunks + g_npools;
    gmem_span *spans = malloc((size_t)(max_spans ? max_spans : 1) * sizeof *spans);
    if (!spans) return;
    int ns = 0, over = 0;
    for (int i = 0; i < g_heap_nchunks; i++)
        spans[ns++] = (gmem_span){g_heap_chunks[i].lo, g_heap_chunks[i].hi, g_heap_chunks[i].gpu - g_heap_chunks[i].lo};
    for (int i = 0; i < g_npools; i++) {
        pool_ent *p = &g_pools[i];
        if (!p->addressed) continue;
        uint64_t size = p->hi - p->lo;
        if (!size) continue;
        if (heap_covered_locked(p->lo, p->hi)) continue;
        if (!p->mbuf || p->msize != size) {
            if (size > GMEM_POOL_MAX || g_gmem_mirror_bytes + size > GMEM_TOTAL_MAX) { over++; continue; }
            if (p->mbuf) { g_gmem_mirror_bytes -= p->msize; pool_unplace_locked(p); mirror_retire_locked(p->mbuf, p->mmem); p->mbuf = VK_NULL_HANDLE; p->mmem = VK_NULL_HANDLE; p->mmap = NULL; }
            if (!gmem_mirror_create(p, size)) { over++; continue; }
            g_gmem_mirror_bytes += size;
        }
        spans[ns++] = (gmem_span){p->lo, p->hi, p->mgpu - p->lo};
    }
    // Sort spans by lo (insertion sort is fast for small ns, qsort via gmem_span_cmp otherwise).
    for (int i = 1; i < ns; i++) {
        gmem_span key = spans[i];
        int j = i - 1;
        while (j >= 0 && spans[j].lo > key.lo) { spans[j + 1] = spans[j]; j--; }
        spans[j + 1] = key;
    }
    uint8_t *t = g_gmem_table_map;
    memset(t, 0, (size_t)DMSH_GMEM_MAP_ENTRIES * DMSH_GMEM_MAP_ENTRY);
    for (int k = 1; k < DMSH_GMEM_MAP_ENTRIES; k++) memset(t + (size_t)k * DMSH_GMEM_MAP_ENTRY, 0xff, 8);
    int m = 1; uint64_t end = 0;
    for (int i = 0; i < ns; i++) {
        uint64_t lo = spans[i].lo > end ? spans[i].lo : end, hi = spans[i].hi;
        if (lo >= hi) continue;
        if (m == DMSH_GMEM_MAP_ENTRIES) { over++; continue; }
        uint64_t e[3] = {lo, hi, spans[i].delta};
        memcpy(t + (size_t)m * DMSH_GMEM_MAP_ENTRY, e, sizeof e);
        // Hints for the 2 MiB chunks wholly inside this entry (dmsh_abi.h).
        uint64_t chunk = 1ull << DMSH_GMEM_HINT_SHIFT;
        for (uint64_t c = (lo + chunk - 1) >> DMSH_GMEM_HINT_SHIFT, last = hi >> DMSH_GMEM_HINT_SHIFT; c < last && c < (1ull << 19); c++) {
            uint32_t hint = (uint32_t)(c << 13 | (unsigned)m);
            memcpy(t + (size_t)(c % DMSH_GMEM_MAP_ENTRIES) * DMSH_GMEM_MAP_ENTRY + 24, &hint, sizeof hint);
        }
        m++;
        end = hi;
    }
    free(spans);
    if (over && !g_gmem_over_logged++)
        LOG("[RED] [nvn/vk] raw global memory: %d addressed pools have no mirror (size or total cap, or no table slot); their addresses are not reached", over);
    g_gmem_built_gen = g_pool_gen;
    g_placed_built_gen = UINT64_MAX;
    g_gmem_nrebuild++;
    {
        static int said;
        if (!said++) {
            int nplaced = 0, nmirror = 0;
            for (int j = 0; j < g_npools; j++) if (g_pools[j].mbuf) { if (g_pools[j].placed) nplaced++; else nmirror++; }
            LOG("[nvn/vk] raw global memory: pool table of %d ranges (%d placed heap + %d placed pools, %d mirror), %llu MiB mirror",
                m - 1, g_heap_nchunks, nplaced, nmirror, (unsigned long long)(g_gmem_mirror_bytes >> 20));
        }
    }
}
typedef struct { void *dst; uint64_t src, size; } refresh_ent;
static uint64_t g_gmem_copy_bytes;
// Refresh every mirror from guest memory. (Soft-dirty page tracking via
// /proc/self/pagemap does not reach the guest mappings: they live above
// TASK_SIZE, where pagemap reads return EOF, verified on this kernel; the
// passes below therefore always copy whole pools.)
static int gmem_refresh(void) {
    // A mirror a submitted or recording batch still reads must not be
    // overwritten, and one a GPU store is about to write must not be refreshed
    // from stale guest bytes: wait for submitted batches, and skip the
    // refresh while copybacks from a GMEM_LOG bind are unlanded.
    if (g_gmem_copyback_pending || g_compute_write_count) {
        if (!g_gmem_refresh_skip_logged++) LOG("[nvn/vk] raw global memory: mirror refresh skipped while store copybacks are pending");
        return 0;
    }
    static refresh_ent *list;
    static int list_cap;
    mu_lock();
    int n = 0;
    if (g_npools > list_cap) {
        int nc = g_npools ? g_npools * 2 : 64;
        refresh_ent *nl = realloc(list, (size_t)nc * sizeof *nl);
        if (!nl) { mu_unlock(); return 0; }
        list = nl; list_cap = nc;
    }
    for (int i = 0; i < g_npools; i++)
        if (g_pools[i].mbuf && !g_pools[i].placed) list[n++] = (refresh_ent){g_pools[i].mmap, g_pools[i].lo, g_pools[i].msize};
    mu_unlock();
    if (!n) return 1;   // all mirrored pools are zero-copy placed: no GPU stall, no memcpy!
    sub_poll();
    if (g_batches_head && sub_wait_all() != 0) return 0;
    for (int i = 0; i < n; i++) { memcpy(list[i].dst, (const void *)(uintptr_t)list[i].src, (size_t)list[i].size); g_gmem_copy_bytes += list[i].size; }
    return 1;
}
static void gmem_copyback_register(int can_flush) {
    // Every mirrored pool may have been stored to: land whole mirrors back to
    // guest memory with the deferred compute writes. Capacity is bounded; on
    // overflow flush what is registered and continue in the next batch (the
    // landing still copies each pool whole before any later refresh).
    mu_lock();
    int nmir = 0;
    for (int i = 0; i < g_npools; i++) if (g_pools[i].mbuf && !g_pools[i].placed) nmir++;
    mu_unlock();
    if (!nmir) return;
    if (g_compute_write_count && g_compute_write_count + (size_t)nmir > sizeof g_compute_writes / sizeof *g_compute_writes) {
        if (can_flush) sub_flush();
        if (g_compute_write_count + (size_t)nmir > sizeof g_compute_writes / sizeof *g_compute_writes) {
            LOG("[RED] [nvn/vk] raw global memory: %d mirror copybacks do not fit the deferred-write table; stores may not reach guest memory", nmir);
            return;
        }
    }
    mu_lock();
    for (int i = 0; i < g_npools; i++) if (g_pools[i].mbuf && !g_pools[i].placed) {
        pool_ent *p = &g_pools[i];
        g_compute_writes[g_compute_write_count++] = (compute_write){p->lo, p->msize, p->mbuf, p->mmap};
        if (p->lo < g_compute_write_lo) g_compute_write_lo = p->lo;
        if (p->hi > g_compute_write_hi) g_compute_write_hi = p->hi;
    }
    compute_writes_changed();
    mu_unlock();
    g_gmem_copyback_pending = 1;
}
static VkBuffer gmem_bind_buffer(int is_map, int can_flush, int *ok) {
    *ok = 1;
    if (is_map) g_gmem_map_binds++; else g_gmem_log_binds++;
    if ((g_gmem_map_binds + g_gmem_log_binds) % 4096 == 0) {
        static uint64_t nbuild; (void)nbuild;
        LOG("[nvn/vk] raw global memory binds so far: %llu map, %llu log, rebuilds %llu, pool gen %llu",
            (unsigned long long)g_gmem_map_binds, (unsigned long long)g_gmem_log_binds,
            (unsigned long long)g_gmem_nrebuild, (unsigned long long)g_pool_gen);
    }
    if (!g_vk.caps.buffer_device_address) {
        // No device addresses: the empty table (loads read 0, stores dropped).
        if (!g_gmem_zero_log) {
            VkDeviceMemory mem = VK_NULL_HANDLE;
            if (nx_vk_create_buffer(&g_vk, (size_t)DMSH_GMEM_MAP_ENTRIES * DMSH_GMEM_MAP_ENTRY,
                                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    &g_gmem_zero_log, &mem, &g_gmem_log_map) != 0) *ok = 0;
            else if (g_gmem_log_map) memset(g_gmem_log_map, 0, (size_t)DMSH_GMEM_MAP_ENTRIES * DMSH_GMEM_MAP_ENTRY);
        }
        return g_gmem_zero_log;
    }
    if (!g_gmem_zero_log) {
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (nx_vk_create_buffer(&g_vk, (size_t)GMEM_LOG_BYTES,
                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                &g_gmem_zero_log, &mem, &g_gmem_log_map) != 0) { *ok = 0; return VK_NULL_HANDLE; }
    }
    if (!is_map) {
        if (g_gmem_table_ready) gmem_copyback_register(can_flush);
        if (g_gmem_log_map) memset(g_gmem_log_map, 0, GMEM_LOG_BYTES);
        return g_gmem_zero_log;
    }
    mu_lock();
    if (g_pool_gen != g_gmem_built_gen) gmem_map_rebuild();
    g_gmem_table_ready = 1;
    mu_unlock();
    // Refresh once per submitted batch: guest writes made before a submission
    // are visible to its dispatches, and writes for the next submission are
    // picked up at its first bind.
    static uint64_t refreshed_epoch = UINT64_MAX;
    if (g_gmem_copyback_pending && !g_compute_write_count && !g_submitted_compute_batches) g_gmem_copyback_pending = 0;
    if (g_gmem_epoch != refreshed_epoch && !g_compute_write_count && !g_gmem_copyback_pending) {
        if (gmem_refresh()) refreshed_epoch = g_gmem_epoch;
    }
    return g_gmem_table;
}
void mtl_pool_replace(const void *const *del, int ndel, const void *const *add, const uint64_t *size, int nadd) {
    for (int i = 0; i < ndel; i++) mtl_pool_del(del[i]);
    for (int i = 0; i < nadd; i++) mtl_pool_add(add[i], size[i]);
}
// Returning a guest pool removes its owners from storage lookup, so a later
// pool reusing the address cannot be mistaken for sharing with the old one.
// Live entries keep their images; aliases already resolved keep working.
void mtl_alias_drop_pool(const void *pool) {
    if (!pool || !g_tex_storage) return;
    mu_lock();
    for (int b = 0; b < g_tex_storage_n; b++) {
        int *link = &g_tex_storage[b];
        while (*link) {
            tex_ent *o = tex_at(*link - 1);
            if (o->t.pool == pool) {
                *link = o->storage_next;
                o->storage_next = 0;
                o->storage_indexed = 0;
                g_n_storage_owner--;
            } else {
                link = &o->storage_next;
            }
        }
    }
    mu_unlock();
}
void mtl_sp_phys_gone(const void *mem, uint64_t size) { (void)mem; (void)size; }
void dm_gfx_addr_note(uint64_t a, char *note, size_t n) {
    pool_ent *p = NULL; pool_find(a, 1, &p);
    if (note && n) snprintf(note, n, "%s%#llx", p ? "in a memory pool at " : "not in a pool", (unsigned long long)(p ? a - p->lo : a));
}
int mtl_addr_known(uint64_t addr, uint64_t len) { pool_ent *p; pool_find(addr, len, &p); return p != NULL; }
int mtl_addr(uint64_t addr, uint64_t len, void **buf, uint64_t *off) {
    pool_ent *p; pool_find(addr, len, &p);
    if (!p) return 0;
    if (buf) *buf = (void *)(uintptr_t)addr;
    if (off) *off = 0;
    return 1;
}
int mtl_gpu_addr(uint64_t addr, uint64_t len, void **buf, uint64_t *off, uint64_t *gpu) {
    if (!mtl_addr(addr, len, buf, off)) return 0;
    if (gpu) *gpu = addr;
    return 1;
}

void mtl_tex_init(const tex_t *t) {
    if (!t || !t->serial) return;
    mu_lock();
    tex_ent *e = tex_find_locked(t->serial);
    if (!e) {
        int index;
        if (g_tex_free) {
            index = g_tex_free - 1;
            e = tex_at(index);
            g_tex_free = e->hnext;
        } else {
            index = g_ntex;
            if (index % TEX_BLOCK_ENTRIES == 0) {
                size_t block = (size_t)index / TEX_BLOCK_ENTRIES;
                tex_ent **blocks = realloc(g_tex_blocks, (block + 1) * sizeof *blocks);
                if (!blocks) die("NVN Vulkan texture table allocation failed");
                g_tex_blocks = blocks;
                blocks[block] = calloc(TEX_BLOCK_ENTRIES, sizeof **blocks);
                if (!blocks[block]) die("NVN Vulkan texture entry allocation failed");
            }
            e = tex_at(index);
            g_ntex++;
        }
        memset(e, 0, sizeof *e);
        e->index = index;
        e->serial = t->serial;
        e->view_gen = tex_view_gen_next();
        tex_hash_ensure();
        e->live = 1;
        pend_take_locked(e->serial, &e->pins, &e->finalized);
        tex_hash_insert(e);
    }
    int was_active = e->active_pos != 0;
    tex_range old_range = was_active ? g_active_range[e->active_pos - 1] : (tex_range){0, 0, 0};
    // A rewritten descriptor changes the storage key: leave the old storage
    // lookup before overwriting (unlink hashes the old descriptor).
    if (e->storage) {
        tex_ent *owner = e->storage;
        e->storage = NULL;
        if (owner->storage_refs) owner->storage_refs--;
    }
    if (e->storage_indexed) tex_storage_unlink(e);
    e->t = *t;
    tex_range new_range = tex_range_of(e);
    if (!was_active || old_range.lo != new_range.lo || old_range.hi != new_range.hi) {
        if (was_active) tex_active_remove(e);
        e->generation = atomic_fetch_add_explicit(&g_tex_generation, 1, memory_order_relaxed) + 1;
        tex_active_add(e);
    }
    // Index storage sharing at guest-init time, as the alias link must exist
    // before the owner can finalize (its image then survives for the alias).
    tex_storage_index(e);
    mu_unlock();
}

// Called with both replay and table locks held after the last queue reference.
static void tex_retire(tex_ent *e) {
    // No g_tid_epoch bump here: that epoch guards texture-id registration
    // changes only, so the sampled-texture fast cache survives the thousands
    // of retirements a frame performs. Slot reuse after a retire is caught by
    // the fast cache's serial check, and the slow path keeps retire_gen.
    tex_view_gen_bump(e);
    atomic_fetch_add_explicit(&g_tex_retire_gen, 1, memory_order_release);
    if (e->storage) {
        tex_ent *owner = e->storage;
        e->storage = NULL;
        if (owner->storage_refs) owner->storage_refs--;
        tex_active_remove(e);
        if (e->finalized) pend_get_locked(e->serial)->finalized = 1;
        tex_hash_remove(e);
        e->live = 0;
        e->hnext = g_tex_free;
        g_tex_free = e->index + 1;
        if (!owner->storage_refs && owner->finalized && !owner->pins) tex_retire(owner);
        return;
    }
    if (e->storage_indexed && e->storage_refs > 0) return;   // aliases still use the image; the last alias retires it
    if (e->storage_indexed) tex_storage_unlink(e);
    tex_active_remove(e);
    if (e->finalized) pend_get_locked(e->serial)->finalized = 1;
    tex_gc *g = g_tex_gc_free;
    if (g) g_tex_gc_free = g->next;
    else {
        g = calloc(1, sizeof *g);
        if (!g) die("NVN Vulkan texture retirement allocation failed");
    }
    g->serial = e->serial;
    g->img = e->img;
    g->mem = e->mem;
    g->view = e->view;
    g->fb = e->fb;
    g->has_ikey = e->has_ikey;
    if (e->has_ikey) {
        g->ikey = (img_pool_key){e->ikey_type, e->fmt, e->ikey_w, e->ikey_h, e->ikey_d, e->levels, e->layers, e->samples, e->ikey_flags, e->ikey_usage, e->has_fmt_list};
    }
    pthread_mutex_lock(&g_tex_gc_mu);
    g->next = g_tex_gc;
    g_tex_gc = g;
    pthread_mutex_unlock(&g_tex_gc_mu);

    tex_hash_remove(e);
    e->live = 0;
    e->hnext = g_tex_free;
    g_tex_free = e->index + 1;
}

void mtl_tex_release(tex_t *t) {
    if (!t) return;
    // The replay lock is needed here: recorded operations still reference the
    // texture by serial until the next submission replays them, so retiring
    // its entries first would give those draws no image. It is the same lock
    // that guards the recording and replay on the main thread.
    replay_lock();
    mu_lock();
    tex_ent *e = tex_find_locked(t->serial);
    if (e) {
        e->finalized = 1;
        if (!e->pins) tex_retire(e);
    } else {
        pend_get_locked(t->serial)->finalized = 1;
    }
    mu_unlock();
    replay_unlock();
}

void mtl_tex_pin(uint64_t serial) {
    mu_lock();
    tex_ent *e = tex_find_locked(serial);
    if (e) e->pins++;
    else pend_get_locked(serial)->pins++;
    mu_unlock();
}

void mtl_tex_unpin(uint64_t serial) {
    // Take the replay lock only for an unpin that can retire an entry.
    mu_lock();
    tex_ent *e = tex_find_locked(serial);
    if (!e) {
        tex_pend_ent *p = pend_find_locked(serial);
        if (p) {
            if (p->pins) p->pins--;
            if (!p->pins && !p->finalized) pend_erase_locked(serial);
        }
        mu_unlock();
        return;
    }
    int retire = e->pins && !--e->pins && e->finalized;
    mu_unlock();
    if (!retire) return;

    replay_lock();
    mu_lock();
    e = tex_find_locked(serial);
    if (e && e->finalized && !e->pins) tex_retire(e);
    mu_unlock();
    replay_unlock();
}
static void tex_dirty_set(const tex_t *t, int gpu) {
    if (!t) return;
    mu_lock();
    tex_ent *e = tex_find_locked(t->serial);
    if (e && e->storage) e = e->storage;
    if (e) {
        e->gpu_dirty = gpu;
        if (!gpu) e->up_valid = 0;
    }
    mu_unlock();
}
void mtl_tex_cpu_written(const tex_t *t) { tex_dirty_set(t, 0); }
void mtl_tex_linear_cpu_written(const tex_t *t) { tex_dirty_set(t, 0); }
void mtl_tex_gpu_written(const tex_t *t) { tex_dirty_set(t, 1); }
int mtl_tex_gpu_owned(uint64_t serial) { (void)serial; return 0; }
int mtl_tex_cpu_rewritten(const tex_t *t) { (void)t; return 0; }

void mtl_reg_tex(int id, const tex_t *t, const view_t *v) {
    if (!t) return;
    mu_lock();
    atomic_fetch_add_explicit(&g_tid_epoch, 1, memory_order_release);
    tex_id_ent *e = tid_find(id);
    if (!e) {
        // A fixed, generous table: reallocating it would move entries the
        // replay holds pointers to (a title's first frame registers thousands
        // of textures while the replay resolves them).
        if (!g_tids) { g_ctid = 65536; g_tids = calloc((size_t)g_ctid, sizeof *g_tids); }
        if (g_ntid == g_ctid) {
            static int warned;
            if (!warned++) LOG("[RED] [nvn/vk] more than %d registered texture ids; the table no longer grows", g_ctid);
            atomic_fetch_add_explicit(&g_tid_epoch, 1, memory_order_release);
            mu_unlock(); return;
        }
        tid_hash_ensure();
        e = &g_tids[g_ntid]; memset(e, 0, sizeof *e); e->id = id;
        tid_hash_put(g_ntid); g_ntid++;
    }
    e->t = *t; e->gone = 0;
    e->has_view = v != NULL;
    if (v) e->v = *v;
    tid_fast_bump_id(id);
    atomic_fetch_add_explicit(&g_tid_epoch, 1, memory_order_release);
    mu_unlock();
    mtl_tex_init(t);
}
void mtl_reg_tex_gone(int id) {
    mu_lock();
    atomic_fetch_add_explicit(&g_tid_epoch, 1, memory_order_release);
    tex_id_ent *e = tid_find(id);
    if (e && !e->gone) e->gone = 1;
    tid_fast_bump_id(id);
    atomic_fetch_add_explicit(&g_tid_epoch, 1, memory_order_release);
    mu_unlock();
}
void mtl_reg_image(int id, const tex_t *t, const view_t *v) {
    if (!t) return;
    mu_lock();
    img_id_ent *e = imgid_find(id);
    if (!e) {
        if (!g_imgids) { g_cimg = 4096; g_imgids = calloc((size_t)g_cimg, sizeof *g_imgids); }
        if (g_nimg == g_cimg) {
            static int warned;
            if (!warned++) LOG("[RED] [nvn/vk] more than %d registered image ids; the table no longer grows", g_cimg);
            mu_unlock(); return;
        }
        img_hash_ensure();
        e = &g_imgids[g_nimg]; memset(e, 0, sizeof *e); e->id = id;
        img_hash_put(g_nimg); g_nimg++;
    }
    e->t = *t; e->t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE; e->gone = 0;
    e->has_view = v != NULL;
    if (v) e->v = *v;
    tex_ent *te = tex_find_locked(t->serial);
    if (te) te->t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;
    tex_t copy = e->t;
    mu_unlock();
    mtl_tex_init(&copy);
}
void mtl_reg_samp(int id, const samp_par *p) {
    mu_lock();
    for (int i = g_nsamp - 1; i >= 0; i--) {
        if (g_samps[i].id == id) {
            if (memcmp(&g_samps[i].p, p, sizeof *p) == 0) {
                mu_unlock();
                return;
            }
            g_samps[i].p = *p;
            g_samps[i].vk = VK_NULL_HANDLE;
            g_samps[i].vk_nocmp = VK_NULL_HANDLE;
            atomic_fetch_add_explicit(&g_samp_gen, 1, memory_order_release);
            mu_unlock();
            return;
        }
    }
    if (g_nsamp == g_csamp) { g_csamp = g_csamp ? g_csamp * 2 : 64; g_samps = realloc(g_samps, (size_t)g_csamp * sizeof *g_samps); }
    g_samps[g_nsamp++] = (samp_ent){id, *p, VK_NULL_HANDLE, VK_NULL_HANDLE};
    atomic_fetch_add_explicit(&g_samp_gen, 1, memory_order_release);
    mu_unlock();
}
void mtl_set_tex_pool_n(int n) { (void)n; }
void mtl_set_samp_pool_n(int n) { (void)n; }

// Read one mip (a region of it, one or more slices) back into the guest's
// linear buffer in the texture's own format: a block-compressed format returns
// its blocks and a multisampled colour target is resolved first. Region offsets
// and sizes are in texels; the destination holds one block row per `row` bytes.
void mtl_read_texels(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img) {
    static int logged;
    if (g_profile && logged < 6) { logged++; LOG("[nvn/vk] readback serial %llx %ux%u", (unsigned long long)(t ? t->serial : 0), t ? t->d.width : 0, t ? t->d.height : 0); void dm_backtrace(uint64_t fp); dm_backtrace((uint64_t)__builtin_frame_address(0)); }
    replay_lock();
    if (!t || !dst) { replay_unlock(); return; }
    tex_ent *e = tex_ensure(t);
    if (!e) { replay_unlock(); return; }
    sub_flush();   // the CPU reads what the GPU has written
    int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    uint32_t lw = t->d.width >> level, lh = t->d.height >> level;
    uint32_t lz = is3d ? (t->d.depth >> level) : 1;
    if (!lw) lw = 1;
    if (!lh) lh = 1;
    if (!lz) lz = 1;
    if (level >= e->levels || (!is3d && layer0 >= e->layers)) {
        warn_once(&g_draw_warned, "texture readback of an unsupported subresource");
        { replay_unlock(); return; }
    }
    // A region's z offset and depth select slices of a 3D texture or layers of
    // an array, as NVN's CPU read does.
    uint32_t z0 = r && r->zoffset > 0 ? (uint32_t)r->zoffset : 0;
    uint32_t nz = r && r->depth > 0 ? (uint32_t)r->depth : 1;
    if (is3d) {
        if (z0 >= lz) { replay_unlock(); return; }
        if (nz > lz - z0) nz = lz - z0;
    } else {
        uint32_t first = layer0 + z0;
        if (first >= e->layers) { replay_unlock(); return; }
        if (nz > e->layers - first) nz = e->layers - first;
    }
    int bw = 0, bh = 0;
    int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (bpb <= 0 || bw <= 0 || bh <= 0) {
        warn_once(&g_draw_warned, "texture readback of a format without a block layout");
        { replay_unlock(); return; }
    }
    uint32_t blocks_x = (lw + (uint32_t)bw - 1) / (uint32_t)bw;
    uint32_t blocks_y = (lh + (uint32_t)bh - 1) / (uint32_t)bh;
    if (blocks_x > SIZE_MAX / (size_t)bpb) { replay_unlock(); return; }
    size_t src_row = (size_t)blocks_x * (size_t)bpb;
    if (blocks_y > SIZE_MAX / src_row) { replay_unlock(); return; }
    size_t slice_bytes = src_row * blocks_y;
    if (slice_bytes > SIZE_MAX / nz) { replay_unlock(); return; }
    // Each slice's buffer offset must be a multiple of 4 and of the texel block.
    size_t slice_stride = slice_bytes;
    size_t align = bpb >= 4 ? (size_t)bpb : 4;
    if (slice_stride % align) slice_stride += align - slice_stride % align;
    if (slice_stride > SIZE_MAX / nz) { replay_unlock(); return; }
    size_t bytes = slice_stride * nz;
    // The requested rectangle, in texels, clamped to this level.
    uint32_t x0 = r && r->xoffset > 0 ? (uint32_t)r->xoffset : 0;
    uint32_t y0 = r && r->yoffset > 0 ? (uint32_t)r->yoffset : 0;
    uint32_t cw = r && r->width > 0 ? (uint32_t)r->width : lw;
    uint32_t ch = r && r->height > 0 ? (uint32_t)r->height : lh;
    if (x0 > lw) x0 = lw;
    if (y0 > lh) y0 = lh;
    if (cw > lw - x0) cw = lw - x0;
    if (ch > lh - y0) ch = lh - y0;
    if (!cw || !ch) { replay_unlock(); return; }
    size_t xb = (size_t)(x0 / (uint32_t)bw) * (size_t)bpb;
    uint32_t yb = y0 / (uint32_t)bh;
    size_t wb = (size_t)((cw + (uint32_t)bw - 1) / (uint32_t)bw) * (size_t)bpb;
    uint32_t hb = (ch + (uint32_t)bh - 1) / (uint32_t)bh;

    // A multisampled colour target has no guest-readable samples: resolve it
    // into a single-sample image of the same format first. Depth and stencil
    // samples have no core resolve command, so those keep the red line.
    VkImage rimg = VK_NULL_HANDLE;
    VkDeviceMemory rmem = VK_NULL_HANDLE;
    int resolve = e->samples > 1;
    if (resolve) {
        if (e->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
            warn_once(&g_draw_warned, "readback of a multisampled depth or stencil texture");
            { replay_unlock(); return; }
        }
        VkFormatProperties fp = {0};
        vkGetPhysicalDeviceFormatProperties(g_vk.physical, e->fmt, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            warn_once(&g_draw_warned, "readback of a multisampled texture of a format without resolve support");
            { replay_unlock(); return; }
        }
        if (nx_vk_create_image(&g_vk, VK_IMAGE_TYPE_2D, e->fmt, (VkExtent3D){lw, lh, 1}, 1, nz, 1,
                               VK_IMAGE_TILING_OPTIMAL, 0,
                               VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               VK_IMAGE_LAYOUT_UNDEFINED, &rimg, &rmem) != 0) {
            warn_once(&g_draw_warned, "readback of a multisampled texture could not allocate its resolve target");
            { replay_unlock(); return; }
        }
    }
    VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; void *map = NULL;
    if (nx_vk_create_buffer(&g_vk, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &buf, &mem, &map) != 0) {
        if (rimg) nx_vk_destroy_image(&g_vk, rimg, rmem);
        { replay_unlock(); return; }
    }
    VkCommandBuffer cb = nx_vk_oneshot_begin(&g_vk);
    if (!cb) {
        nx_vk_destroy_buffer(&g_vk, buf, mem);
        if (rimg) nx_vk_destroy_image(&g_vk, rimg, rmem);
        { replay_unlock(); return; }
    }
    VkImageSubresourceRange whole = tex_subresources(e);
    VkImageMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = e->layout; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = e->img; b.subresourceRange = whole;
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, e, &b);
    for (uint32_t z = 0; z < nz; z++) {
        VkImage copy_img = e->img;
        VkImageLayout copy_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        VkImageAspectFlags copy_aspect = (e->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
            ? VK_IMAGE_ASPECT_DEPTH_BIT : e->aspect;
        VkImageSubresourceLayers sub = {copy_aspect, level, is3d ? 0 : layer0 + z0 + z, 1};
        int32_t oz = is3d ? (int32_t)(z0 + z) : 0;
        if (resolve) {
            if (z == 0) {
                VkImageSubresourceRange rr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, nz};
                VkImageMemoryBarrier tb = {0};
                tb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                tb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; tb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                tb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; tb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                tb.image = rimg; tb.subresourceRange = rr;
                tb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &tb);
                VkImageResolve res = {0};
                res.srcSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, level, layer0 + z0, nz};
                res.srcOffset = (VkOffset3D){0, 0, 0};
                res.dstSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, nz};
                res.dstOffset = (VkOffset3D){0, 0, 0};
                res.extent = (VkExtent3D){lw, lh, 1};
                vkCmdResolveImage(cb, e->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rimg,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &res);
                VkImageMemoryBarrier rb = tb;
                rb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; rb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                rb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; rb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &rb);
            }
            copy_img = rimg;
            sub = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, z, 1};
            oz = 0;
        }
        VkBufferImageCopy cp = {0};
        cp.bufferOffset = (VkDeviceSize)z * slice_stride;
        cp.imageSubresource = sub;
        cp.imageOffset = (VkOffset3D){0, 0, oz};
        cp.imageExtent = (VkExtent3D){lw, lh, 1};
        vkCmdCopyImageToBuffer(cb, copy_img, copy_layout, buf, 1, &cp);
    }
    VkBufferMemoryBarrier bb = {0};
    bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = buf; bb.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &bb, 0, NULL);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    tex_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, e, &b);
    nx_vk_oneshot_end(&g_vk, cb);
    e->layout = VK_IMAGE_LAYOUT_GENERAL;
    if (map) {
        for (uint32_t z = 0; z < nz; z++) {
            const uint8_t *zsrc = (const uint8_t *)map + (size_t)z * slice_stride;
            uint8_t *zdst = dst + (size_t)z * (img ? img : row * hb);
            size_t n = wb;
            if (n > row) n = row;
            for (uint32_t y = 0; y < hb; y++)
                memcpy(zdst + (size_t)y * row, zsrc + (size_t)(yb + y) * src_row + xb, n);
        }
    }
    nx_vk_destroy_buffer(&g_vk, buf, mem);
    if (rimg) nx_vk_destroy_image(&g_vk, rimg, rmem);
    replay_unlock();
}

void mtl_prog_release(prog_t *p) {
    if (!p) return;
    mu_lock();
    prog_ent *e = prog_find(p->serial); if (e) e->live = 0;
    mu_unlock();
}
void mtl_prog_unpin(prog_t *p) { (void)p; }
void mtl_prog_snapshot(prog_t *copy, const prog_t *source) { if (copy && source) *copy = *source; }
void mtl_prog_prefetch(const prog_t *p) { nvkd_prefetch(p); }
void mtl_prog_forget(const prog_t *p) {
    if (!p) return;
    mu_lock();
    prog_ent *e = prog_find(p->serial); if (e) e->live = 0;
    mu_unlock();
}

void mtl_sub_begin(void) {
    replay_lock();
    vk_ready();
    staging_cache_clear();
    // Recording continues into the open batch: consecutive NVN command lists
    // are one GPU stream until something needs the GPU's results (present,
    // readback, a wait) or the batch grows too large.
    if (g_sub_ops > 4000) sub_submit();
    g_sub_t0 = prof_start();
    // Render-target and pipeline state are NVN command-buffer state and persist
    // across submissions; only a recorded SetRenderTargets changes g_rt.
}
void mtl_sub_ready(uint64_t guest_ns) { (void)guest_ns; }
void mtl_queue_activate(uint64_t serial) {
    replay_lock();
    if (g_sample_queue && g_sample_queue->serial == serial) {
        replay_unlock();
        return;
    }
    nvkd_rp_close(RP_CLOSE_COUNTER);
    sample_end_active();
    for (sample_queue *q = g_sample_queues; q; q = q->next) {
        if (q->serial == serial) {
            g_sample_queue = q;
            replay_unlock();
            return;
        }
    }
    sample_queue *q = calloc(1, sizeof *q);
    if (!q) die("NVN Vulkan backend: sample queue allocation failed");
    q->serial = serial;
    q->valid = 1;
    q->next = g_sample_queues;
    g_sample_queues = g_sample_queue = q;
    replay_unlock();
}
void mtl_queue_forget(uint64_t serial) {
    replay_lock();
    sample_queue **link = &g_sample_queues;
    while (*link && (*link)->serial != serial) link = &(*link)->next;
    if (*link && sub_flush() == 0) {
        sample_queue *q = *link;
        *link = q->next;
        if (g_sample_queue == q) g_sample_queue = NULL;
        free(q);
    }
    replay_unlock();
}
void mtl_sub_copy(uint64_t src, uint64_t dst, uint64_t n) {
    static int logged;
    if (g_profile && logged < 40) { logged++; LOG("[nvn/vk] sub copy %#llx -> %#llx (%llu bytes)", (unsigned long long)src, (unsigned long long)dst, (unsigned long long)n); }
    sub_flush(); if (src && dst && n) memmove((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, n);
}
void mtl_sub_fill(uint64_t dst, uint64_t n, uint32_t value) {
    static int logged;
    if (g_profile && logged < 40) { logged++; LOG("[nvn/vk] sub fill %#llx (%llu bytes) = %#x", (unsigned long long)dst, (unsigned long long)n, value); }
    sub_flush();
    if (!dst || !n) return;
    uint8_t *p = (uint8_t *)(uintptr_t)dst;
    uint64_t words = n / 4;
    for (uint64_t i = 0; i < words; i++) memcpy(p + i * 4, &value, 4);
    if (n & 3) memcpy(p + words * 4, &value, (size_t)(n & 3));
}
void mtl_sub_event(volatile uint32_t *val, uint32_t mode, uint32_t v) {
    if (compute_write_overlaps((uintptr_t)val, sizeof *val)) sub_flush();
    if (g_npost == g_post_capacity) {
        size_t capacity = g_post_capacity ? 2 * g_post_capacity : 8;
        post_event *posts = realloc(g_post, capacity * sizeof *posts);
        if (!posts) die("NVN Vulkan backend: event post allocation failed");
        g_post = posts;
        g_post_capacity = capacity;
    }
    g_post[g_npost++] = (post_event){val, mode, v};
}
void mtl_sub_counter(uint64_t addr, uint32_t type) { (void)addr; (void)type; }
uint64_t mtl_sub_commit(void) {
    int ops = g_sub_ops;
    uint64_t f = ++g_logical_fence;
    // Signal-only submissions still need a completion point on the GPU queue.
    if (g_npost) sub_submit();
    else if (!g_cb) {
        // State-only lists are ordered behind the latest in-flight work.
        if (g_batches_tail) g_batches_tail->fence_no = f;
        else g_completed = f;
    }
    if (g_profile && g_sub_t0) {
        LOG("[nvn/vk] submission: %d ops, recorded in %.2f ms", ops, (double)(nx_monotonic_ns() - g_sub_t0) / 1e6);
        LOG("[nvn/vk] prof: draws %d dispatch %d batches %d | gpu wait %.2f | stages %.2f pipeline %.2f fb %.2f desc %.2f hbuf %.2f tex %.2f view %.2f barriers %.2f cmd %.2f ms",
            g_sub_draws, g_sub_dispatches, g_sub_batches, g_prof[PROF_GPU] / 1e6,
            g_prof[PROF_STAGES] / 1e6, g_prof[PROF_PIPELINE] / 1e6, g_prof[PROF_FB] / 1e6, g_prof[PROF_DESC] / 1e6,
            g_prof[PROF_HBUF] / 1e6, g_prof[PROF_TEX] / 1e6, g_prof[PROF_VIEW] / 1e6,
            g_prof[PROF_BARRIER] / 1e6, g_prof[PROF_CMD] / 1e6);
        LOG("[nvn/vk] prof: sampler %.2f upload %.2f update %.2f tail %.2f (idx %.2f vtx %.2f emit %.2f) submit %.2f free %.2f ms (%d uploads), gpu %.2f ms, textures %d samplers %d", g_prof[PROF_SAMP] / 1e6, g_prof[PROF_UPLOAD] / 1e6,
            g_prof[PROF_UPD] / 1e6, g_prof[PROF_CMD2] / 1e6, g_prof[PROF_IDX] / 1e6, g_prof[PROF_VTX] / 1e6, g_prof[PROF_EMIT] / 1e6,             g_prof[PROF_SUBMIT] / 1e6, g_prof[PROF_FREE] / 1e6, g_sub_uploads, g_prof_gpu_ns / 1e6, g_ntex, g_nsamp);
        LOG("[nvn/vk] prof: emit ms: pipe %.2f diff %.2f dpush %.2f dset %.2f push %.2f vp %.2f sc %.2f blend %.2f dbias %.2f lw %.2f sten %.2f vbuf %.2f dummy %.2f ibuf %.2f draw %.2f | post img %.2f probe %.2f rp_done %.2f free %.2f",
            g_prof[PROF_E_PIPE] / 1e6, g_prof[PROF_E_DIFF] / 1e6, g_prof[PROF_E_DPUSH] / 1e6, g_prof[PROF_E_DSET] / 1e6, g_prof[PROF_E_PUSH] / 1e6,
            g_prof[PROF_E_VP] / 1e6, g_prof[PROF_E_SC] / 1e6, g_prof[PROF_E_BLEND] / 1e6, g_prof[PROF_E_DBIAS] / 1e6, g_prof[PROF_E_LW] / 1e6, g_prof[PROF_E_STEN] / 1e6,
            g_prof[PROF_E_VBUF] / 1e6, g_prof[PROF_E_DUMMY] / 1e6, g_prof[PROF_E_IBUF] / 1e6, g_prof[PROF_E_DRAW] / 1e6,
            g_prof[PROF_E_IMG] / 1e6, g_prof[PROF_E_PROBE] / 1e6, g_prof[PROF_E_RPDONE] / 1e6, g_prof[PROF_E_FREE] / 1e6);
        LOG("[nvn/vk] prof: emit calls: pipe %llu diff %llu dpush %llu dset %llu push %llu vp %llu sc %llu blend %llu dbias %llu lw %llu sten %llu vbuf %llu dummy %llu ibuf %llu draw %llu | img %llu probe %llu rp_done %llu descreset %llu",
            (unsigned long long)g_emit_calls[EM_PIPE], (unsigned long long)g_emit_calls[EM_DIFF], (unsigned long long)g_emit_calls[EM_DPUSH], (unsigned long long)g_emit_calls[EM_DSET],
            (unsigned long long)g_emit_calls[EM_PUSH], (unsigned long long)g_emit_calls[EM_VP], (unsigned long long)g_emit_calls[EM_SC], (unsigned long long)g_emit_calls[EM_BLEND],
            (unsigned long long)g_emit_calls[EM_DBIAS], (unsigned long long)g_emit_calls[EM_LW], (unsigned long long)g_emit_calls[EM_STEN], (unsigned long long)g_emit_calls[EM_VBUF],
            (unsigned long long)g_emit_calls[EM_DUMMY], (unsigned long long)g_emit_calls[EM_IBUF], (unsigned long long)g_emit_calls[EM_DRAW], (unsigned long long)g_emit_calls[EM_IMG], (unsigned long long)g_emit_calls[EM_PROBE],
            (unsigned long long)g_emit_calls[EM_RPDONE], (unsigned long long)g_emit_calls[EM_DESC_RESET]);
        memset(g_emit_calls, 0, sizeof g_emit_calls);
        LOG("[nvn/vk] prof: images created %llu freed %llu live %lld", (unsigned long long)g_dbg_img_create, (unsigned long long)g_dbg_img_free, (long long)(g_dbg_img_create - g_dbg_img_free));
        LOG("[nvn/vk] prof: bytes KB: ubo %llu (ext %llu full %lluKB/%llu) c1 %llu drv %llu idx %llu vtx %llu | pdesc %llu skip %llu | rp_barrier_close %llu",
            (unsigned long long)(g_prof_ubo_b / 1024),
            (unsigned long long)(g_prof_ubo_ext_b / 1024),
            (unsigned long long)(g_prof_ubo_full_b / 1024), (unsigned long long)g_prof_ubo_full_n,
            (unsigned long long)(g_prof_c1_b / 1024),
            (unsigned long long)(g_prof_drv_b / 1024), (unsigned long long)(g_prof_idx_b / 1024),
            (unsigned long long)(g_prof_vtx_b / 1024),
            (unsigned long long)g_prof_desc_pushed, (unsigned long long)g_prof_desc_skipped,
            (unsigned long long)g_prof_rp_barrier_close);
        LOG("[nvn/vk] prof: texid fast hits %llu misses %llu | no entry %llu epoch %llu retired %llu no view %llu stale %llu no image %llu feedback %llu",
            (unsigned long long)g_texid_fast_hits, (unsigned long long)g_texid_fast_misses,
            (unsigned long long)g_texid_miss_reason[TEXID_MISS_NO_ENTRY], (unsigned long long)g_texid_miss_reason[TEXID_MISS_EPOCH],
            (unsigned long long)g_texid_miss_reason[TEXID_MISS_RETIRED], (unsigned long long)g_texid_miss_reason[TEXID_MISS_NO_VIEW],
            (unsigned long long)g_texid_miss_reason[TEXID_MISS_STALE], (unsigned long long)g_texid_miss_reason[TEXID_MISS_NO_IMAGE],
            (unsigned long long)g_texid_miss_reason[TEXID_MISS_FEEDBACK]);
        LOG("[nvn/vk] prof: graphics pipelines created %llu evicted %llu",
            (unsigned long long)g_prof_pipeline_created, (unsigned long long)g_prof_pipeline_evicted);
        if (g_sub_dispatches) {
            LOG("[nvn/vk] prof: dispatch ms: chk %.2f alloc %.2f desc %.2f out %.2f",
                g_prof_disp_chk / 1e6, g_prof_disp_alloc / 1e6, g_prof_disp_desc / 1e6, g_prof_disp_out / 1e6);
        }
        g_prof_ubo_b = g_prof_c1_b = g_prof_drv_b = g_prof_idx_b = g_prof_vtx_b = 0;
        g_prof_ubo_ext_b = g_prof_ubo_full_b = g_prof_ubo_full_n = 0;
        g_prof_desc_pushed = g_prof_desc_skipped = 0;
        g_prof_pipeline_created = g_prof_pipeline_evicted = 0;
        g_prof_disp_chk = g_prof_disp_alloc = g_prof_disp_desc = g_prof_disp_out = 0;
        g_prof_rp_barrier_close = g_prof_gpu_ns = 0;
        {
            int best[6]; for (int k = 0; k < 6; k++) best[k] = -1;
            for (int op = 0; op < 256; op++) if (g_op_n[op]) {
                for (int k = 0; k < 6; k++) if (best[k] < 0 || g_op_ns[op] > g_op_ns[best[k]]) {
                    for (int m = 5; m > k; m--) best[m] = best[m - 1];
                    best[k] = op; break;
                }
            }
            char line[256]; size_t used = 0; uint64_t total = 0; int calls = 0;
            for (int op = 0; op < 256; op++) { total += g_op_ns[op]; calls += g_op_n[op]; }
            for (int k = 0; k < 6 && best[k] >= 0; k++) {
                int o = best[k];
                used += (size_t)snprintf(line + used, sizeof line - used, " op%d %dx %.2f", o, g_op_n[o], g_op_ns[o] / 1e6);
            }
            LOG("[nvn/vk] prof: op time %.2f ms in %d calls:%s | end %.2f queue %.2f", total / 1e6, calls, line, g_prof[PROF_CMD] / 1e6, g_prof[PROF_PRESENT] / 1e6);
            memset(g_op_n, 0, sizeof g_op_n); memset(g_op_ns, 0, sizeof g_op_ns);
        }
        {
            uint64_t np = 0;
            for (int k = 0; k < RP_CLOSE_COUNT; k++) np += g_prof_pass_close[k];
            LOG("[nvn/vk] prof: passes %llu area %.2f MP | close: other %llu target %llu submit %llu dispatch %llu barrier %llu shaderbar %llu copy %llu clear %llu feedback %llu upload %llu rebuild %llu layout %llu readback %llu counter %llu drawtex %llu | draws/pass 0:%llu 1-4:%llu 5-16:%llu 17-64:%llu 65-256:%llu 257+:%llu | aux clearC %llu clearT %llu drawT %llu clearD %llu",
                (unsigned long long)np, (double)g_prof_pass_area / 1e6,
                (unsigned long long)g_prof_pass_close[RP_CLOSE_OTHER], (unsigned long long)g_prof_pass_close[RP_CLOSE_TARGET],
                (unsigned long long)g_prof_pass_close[RP_CLOSE_SUBMIT], (unsigned long long)g_prof_pass_close[RP_CLOSE_DISPATCH],
                (unsigned long long)g_prof_pass_close[RP_CLOSE_BARRIER], (unsigned long long)g_prof_pass_close[RP_CLOSE_SHADER_BARRIER],
                (unsigned long long)g_prof_pass_close[RP_CLOSE_COPY], (unsigned long long)g_prof_pass_close[RP_CLOSE_CLEAR],
                (unsigned long long)g_prof_pass_close[RP_CLOSE_FEEDBACK], (unsigned long long)g_prof_pass_close[RP_CLOSE_UPLOAD],
                (unsigned long long)g_prof_pass_close[RP_CLOSE_TEX_REBUILD], (unsigned long long)g_prof_pass_close[RP_CLOSE_LAYOUT],
                (unsigned long long)g_prof_pass_close[RP_CLOSE_READBACK], (unsigned long long)g_prof_pass_close[RP_CLOSE_COUNTER],
                (unsigned long long)g_prof_pass_close[RP_CLOSE_DRAW_TEX],
                (unsigned long long)g_prof_pass_draws[0], (unsigned long long)g_prof_pass_draws[1], (unsigned long long)g_prof_pass_draws[2],
                (unsigned long long)g_prof_pass_draws[3], (unsigned long long)g_prof_pass_draws[4], (unsigned long long)g_prof_pass_draws[5],
                (unsigned long long)g_prof_aux_passes[0], (unsigned long long)g_prof_aux_passes[1],
                (unsigned long long)g_prof_aux_passes[2], (unsigned long long)g_prof_aux_passes[3]);
            char dl[512]; size_t du = 0;
            for (int k = 0; k < g_prof_pass_ndim && k < 12; k++) {
                int best = -1;
                for (int j = 0; j < g_prof_pass_ndim; j++) {
                    if (!g_prof_pass_dims[j].n) continue;
                    int used = 0;
                    for (int m = 0; m < k; m++) {
                        int bj = g_prof_pass_dims[j].n;
                        (void)bj;
                    }
                    (void)used;
                    if (best < 0 || g_prof_pass_dims[j].n > g_prof_pass_dims[best].n) best = j;
                }
                if (best < 0 || !g_prof_pass_dims[best].n) break;
                du += (size_t)snprintf(dl + du, sizeof dl - du, " %ux%u=%llu", g_prof_pass_dims[best].w, g_prof_pass_dims[best].h,
                    (unsigned long long)g_prof_pass_dims[best].n);
                g_prof_pass_dims[best].n = 0;
                if (du > sizeof dl - 32) break;
            }
            LOG("[nvn/vk] prof: pass dims:%s", dl);
            {
                char bl[320]; size_t bu = 0;
                for (int rank = 0; rank < 6; rank++) {
                    int best = -1;
                    for (int k = 0; k < 256; k++) if (g_prof_bar_req[k] && (best < 0 || g_prof_bar_req[k] > g_prof_bar_req[best])) best = k;
                    if (best < 0) break;
                    bu += (size_t)snprintf(bl + bu, sizeof bl - bu, " 0x%x=%llu/%llu", best,
                        (unsigned long long)g_prof_bar_req[best], (unsigned long long)g_prof_bar_rpon[best]);
                    g_prof_bar_req[best] = g_prof_bar_rpon[best] = 0;
                }
                LOG("[nvn/vk] prof: barriers total %llu req/rp-on:%s", (unsigned long long)g_prof_bar_calls, bl);
                memset(g_prof_bar_req, 0, sizeof g_prof_bar_req);
                memset(g_prof_bar_rpon, 0, sizeof g_prof_bar_rpon);
                g_prof_bar_calls = 0;
            }
            LOG("[nvn/vk] prof: clears %llu | depth clears %llu",
                (unsigned long long)g_clr_calls, (unsigned long long)g_dclr_calls);
            LOG("[nvn/vk] prof: defer color push %llu flushed %llu dropped %llu",
                (unsigned long long)g_def_c_push,
                (unsigned long long)g_def_flushed, (unsigned long long)g_def_dropped);
            g_def_c_push = g_def_flushed = g_def_dropped = 0;
            LOG("[nvn/vk] prof: feedback copies %llu bytes %.2f MB",
                (unsigned long long)g_fb_copies, (double)g_fb_bytes / 1048576.0);
            g_fb_copies = g_fb_bytes = 0;
            g_clr_calls = g_dclr_calls = 0;
            memset(g_prof_pass_close, 0, sizeof g_prof_pass_close);
            memset(g_prof_pass_draws, 0, sizeof g_prof_pass_draws);
            g_prof_pass_area = 0;
            memset(g_prof_pass_dims, 0, sizeof g_prof_pass_dims);
            g_prof_pass_ndim = 0;
            memset(g_prof_aux_passes, 0, sizeof g_prof_aux_passes);
        }
        LOG("[nvn/vk] prof: staging %llu calls, %llu KB, %llu large; compute output dispatches %u (%llu bytes), deferred %u, GPU vertex bindings %u",
            (unsigned long long)g_hbuf_calls, (unsigned long long)(g_hbuf_bytes / 1024), (unsigned long long)g_hbuf_big,
            g_compute_readbacks, (unsigned long long)g_compute_readback_bytes,
            g_compute_deferred, g_compute_vertex_reads);
        if (g_vertex_prefix_saved)
            LOG("[nvn/vk] prof: omitted %llu KB of vertex prefixes", (unsigned long long)(g_vertex_prefix_saved / 1024));
        g_vertex_prefix_saved = 0;
        if (g_feedback_copies) LOG("[nvn/vk] prof: %u attachment feedback copies", g_feedback_copies);
        g_feedback_copies = 0;
        if (g_samples_reports || g_conditions_unknown)
            LOG("[nvn/vk] prof: %u samples-passed reports, %u render conditions with unknown operands",
                g_samples_reports, g_conditions_unknown);
        g_samples_reports = g_conditions_unknown = 0;
        g_compute_readbacks = g_compute_deferred = g_compute_vertex_reads = 0;
        g_compute_readback_bytes = 0;
        g_hbuf_calls = g_hbuf_bytes = g_hbuf_big = 0;
        g_sub_uploads = 0;
        g_sub_draws = g_sub_dispatches = g_sub_batches = 0;
        memset(g_prof, 0, sizeof g_prof);
    }
    g_last_fence = f;
    replay_unlock();
    return f;
}
uint64_t mtl_completed_fence(void) {
    replay_lock();
    sub_poll();
    uint64_t c = g_completed;
    replay_unlock();
    return c;
}
uint64_t mtl_last_fence(void) { return g_last_fence; }

int mtl_wait(uint64_t fence, uint64_t timeout_ns) {
    uint64_t start = (g_profile || (timeout_ns && timeout_ns != UINT64_MAX)) ? nx_monotonic_ns() : 0;
    replay_lock();
    sub_poll();
    if (fence > g_completed && fence <= g_logical_fence &&
        (!g_batches_tail || fence > g_batches_tail->fence_no))
        sub_submit();
    while (g_batches_head && fence > g_completed && fence <= g_batches_tail->fence_no) {
        uint64_t remaining = timeout_ns;
        if (timeout_ns && timeout_ns != UINT64_MAX) {
            uint64_t elapsed = nx_monotonic_ns() - start;
            remaining = elapsed < timeout_ns ? timeout_ns - elapsed : 0;
        }
        if (sub_wait_oldest(remaining) != VK_SUCCESS) break;
    }
    int done = fence <= g_completed;
    replay_unlock();
    if (g_profile)
        LOG("[nvn/vk] wait fence %llu: %.2f ms%s", (unsigned long long)fence,
            (nx_monotonic_ns() - start) / 1e6, done ? "" : " (not done)");
    return done;
}
int mtl_wait_acq(uint64_t fence, uint64_t timeout_ns) { return mtl_wait(fence, timeout_ns); }
static void pipeline_cache_save_locked(void) {
    if (g_vk_ready && g_pipeline_dirty && nx_vk_pipeline_cache_save(&g_vk, pipeline_cache_path()) == 0)
        g_pipeline_dirty = 0;
}

void mtl_finish(void) {
    if (!g_vk_ready) return;
    replay_lock();
    sub_flush();
    nx_vk_wait_idle(&g_vk);
    static uint64_t last_save;
    uint64_t now = nx_monotonic_ns();
    if (!last_save || now - last_save > 10000000000ull) {
        pipeline_cache_save_locked();
        last_save = now;
    }
    replay_unlock();
}
void mtl_drain(void) { mtl_finish(); }
void mtl_arch_save(int wait_ms, int ending) {
    if (!ending || !g_vk_ready) return;
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    if (wait_ms < 0) wait_ms = 0;
    deadline.tv_sec += wait_ms / 1000;
    deadline.tv_nsec += (long)(wait_ms % 1000) * 1000000;
    if (deadline.tv_nsec >= 1000000000) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000;
    }
    if (pthread_mutex_timedlock(&g_replay_mu, &deadline) == 0) {
        pipeline_cache_save_locked();
        replay_unlock();
    }
}
void mtl_warm_stop(void) {}

// Copy the guest's texture storage into its VkImage. Linear textures are taken
// row by row; block-linear ones are deswizzled on the CPU first (the GPU
// deswizzler is a later optimisation; correctness comes first).
static int upload_guest_texture_impl(const tex_t *t, tex_ent *e);
static int upload_guest_texture(const tex_t *t, tex_ent *e) {
    defer_flush_for(e);
    uint64_t _tu = prof_start();
    if (g_profile) g_sub_uploads++;
    int _r = upload_guest_texture_impl(t, e);
    prof_add(PROF_UPLOAD, _tu);
    return _r;
}
uint64_t nvn_flush_stamp(const void *p, uint64_t n);   // hle_nvn.c: the newest flush over a range
uint64_t nvn_flush_epoch(void);   // hle_nvn.c: incremented whenever flushed ranges change
// Whether the GPU has written [addr, addr + len): a render target or storage
// image with its dirty flag, or a storage buffer bound for writing this batch.
// A CPU read of such a range must wait for the GPU; one of plain guest data
// need not (indirect arguments and multi-draw lists are built by the CPU).
int nvn_range_gpu_written(uint64_t addr, uint64_t len) {
    if (!addr || !len) return 1;
    if (compute_write_overlaps(addr, len)) return 1;
    int hit = 0;
    mu_lock();
    if (tex_address_maybe_used(addr, addr + len)) {
        for (int i = 0; i < g_nactive_tex && !hit; i++) {
            tex_ent *e = tex_at(g_active_tex[i]);
            if ((!e->live && !e->storage_refs) || !e->gpu_dirty || !e->t.mem) continue;
            uint64_t lo = (uint64_t)(uintptr_t)e->t.mem, hi = lo + e->t.L.size;
            hit = addr < hi && lo < addr + len;
        }
    }
    mu_unlock();
    for (int st = 0; st < 6 && !hit; st++)
        for (int sl = 0; sl < 16; sl++) {
            uint64_t lo = g_st.ssbo[st][sl].addr, n = g_st.ssbo[st][sl].size;
            if (lo && n && addr < lo + n && lo < addr + len) { hit = 1; break; }
        }
    return hit;
}

// Whether the guest storage was flushed since the image's last upload. A
// texture the GPU wrote (a render target) holds the GPU's content and is not
// uploaded.
static int tex_stale(tex_ent *e, const tex_t *t) {
    if (e->gpu_dirty) return 0;
    if (!e->up_valid || !t->mem || e->up_size != t->L.size) return 1;
    uint64_t ep = nvn_flush_epoch();
    if (e->up_flush_epoch == ep) return 0;
    if (nvn_flush_stamp(t->mem, t->L.size) != e->up_flush) return 1;
    e->up_flush_epoch = ep;
    return 0;
}

static int upload_guest_texture_impl(const tex_t *t, tex_ent *e) {
    if (!t->mem) return -1;
    // The flush serial is taken before the storage is read: a flush after this
    // point is newer than the stamp and uploads the content again next time.
    uint64_t up_epoch = nvn_flush_epoch();
    uint64_t up_flush = nvn_flush_stamp(t->mem, t->L.size);
    e->up_valid = 0;
    if (e->samples > 1) { LOG("[RED] [nvn/vk] cannot upload CPU data into a %u-sample texture", e->samples); return -1; }
    uint32_t w = t->d.width ? t->d.width : 1, h = t->d.height ? t->d.height : 1;
    int bw = 0, bh = 0;
    int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (bpb <= 0 || bw <= 0 || bh <= 0) {
        LOG("[RED] [nvn/vk] texture format %d has no block layout", t->d.format);
        return -1;
    }
    uint32_t levels = t->d.levels ? t->d.levels : 1;
    uint32_t layers = e->layers ? e->layers : 1;
    int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    uint32_t depth = is3d && t->d.depth ? t->d.depth : 1;
    // A Vulkan region can copy all array layers of a mip in order. The
    // staging layout packs those layers together, then aligns the next mip.
    VkBufferImageCopy copies[32] = {0};
    if (levels > sizeof copies / sizeof *copies) return -1;
    size_t total = 0;
    size_t offset_alignment = (size_t)bpb * 4;
    for (uint32_t l = 0; l < levels; l++) {
        uint32_t lw = w >> l, lh = h >> l, ld = depth >> l;
        if (!lw) lw = 1;
        if (!lh) lh = 1;
        if (!ld) ld = 1;
        size_t bx = (lw + (uint32_t)bw - 1) / (uint32_t)bw;
        size_t by = (lh + (uint32_t)bh - 1) / (uint32_t)bh;
        total += (offset_alignment - total % offset_alignment) % offset_alignment;
        copies[l].bufferOffset = total;
        copies[l].imageSubresource = (VkImageSubresourceLayers){
            (e->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT :
            (e->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT, l, 0, layers};
        copies[l].imageExtent = (VkExtent3D){lw, lh, ld};
        total += bx * by * ld * (size_t)bpb * layers;
    }
    if (!total) return -1;
    VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; void *map = NULL;
    if (nx_vk_create_buffer(&g_vk, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &buf, &mem, &map) != 0) return -1;
    for (uint32_t l = 0; l < levels; l++) {
        VkExtent3D extent = copies[l].imageExtent;
        size_t bx = (extent.width + (uint32_t)bw - 1) / (uint32_t)bw;
        size_t by = (extent.height + (uint32_t)bh - 1) / (uint32_t)bh;
        size_t row = bx * (size_t)bpb;
        size_t rows = by * extent.depth;
        uint8_t *dst = (uint8_t *)map + copies[l].bufferOffset;
        for (uint32_t layer = 0; layer < layers; layer++, dst += row * rows) {
            if (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) {
                size_t pitch = l ? row : (t->L.layer_size ? (size_t)(t->L.layer_size / by) : row);
                if (pitch < row) pitch = row;
                const uint8_t *src = t->mem + (size_t)layer * t->L.layer_size + nvn_tex_level_offset(&t->d, l);
                for (size_t y = 0; y < rows; y++) memcpy(dst + y * row, src + y * pitch, row);
            } else if (nvn_deswizzle(&t->d, l, layer, t->mem, dst, row) != 0) {
                vkUnmapMemory(g_vk.device, mem);
                nx_vk_destroy_buffer(&g_vk, buf, mem);
                LOG("[RED] [nvn/vk] cannot deswizzle format %d level %u", t->d.format, l);
                return -1;
            }
        }
    }
    // Inside a submission the upload is recorded after the commands already in
    // the batch (whose layout transitions it must follow); on its own it is a
    // submission of its own that the caller waits for (readback, present).
    int batched = g_cb != VK_NULL_HANDLE;
    if (batched) nvkd_rp_close(RP_CLOSE_UPLOAD);   // a transfer cannot record inside a render pass
    VkCommandBuffer cb = batched ? rp_cb() : nx_vk_oneshot_begin(&g_vk);
    if (!cb) { vkUnmapMemory(g_vk.device, mem); nx_vk_destroy_buffer(&g_vk, buf, mem); return -1; }
    VkImageMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = e->layout; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = e->img;
    b.subresourceRange = tex_subresources(e);
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, e, &b);
    vkCmdCopyBufferToImage(cb, buf, e->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels, copies);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    tex_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, e, &b);
    if (batched) {
        vkUnmapMemory(g_vk.device, mem);
        sub_free_buffer(buf, mem);   // the batch still reads it
    } else {
        nx_vk_oneshot_end(&g_vk, cb);
        vkUnmapMemory(g_vk.device, mem);
        nx_vk_destroy_buffer(&g_vk, buf, mem);
    }
    e->layout = VK_IMAGE_LAYOUT_GENERAL;
    e->recycled_dirty = 0;
    e->up_valid = 1; e->up_flush = up_flush; e->up_flush_epoch = up_epoch; e->up_size = (size_t)t->L.size;
    return 0;
}

// DM_UPSCALER switches, read by nvn_upscaler.inc (kept here so the source
// scan of env_switches.tsv sees the names in the tracked replay file).
static const char *nvn_up_env_mode(void) { return nx_env("DM_UPSCALER"); }
static const char *nvn_up_env_sharpness(void) { return nx_env("DM_UPSCALER_SHARPNESS"); }
static const char *nvn_up_env_keys(void) { return nx_env("DM_UPSCALER_KEYS"); }

#include "nvn_vk_draw.inc"

static float nx_half_to_float(uint16_t hv) {
    uint32_t sign = (uint32_t)(hv >> 15) << 31;
    uint32_t exp = (hv >> 10) & 0x1f;
    uint32_t frac = hv & 0x3ff;
    uint32_t bits;
    if (exp == 0) {
        if (!frac) return sign ? -0.0f : 0.0f;
        exp = 1;
        while (!(frac & 0x400)) { frac <<= 1; exp--; }
        frac &= 0x3ff;
        bits = sign | ((exp + 112) << 23) | (frac << 13);
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | (frac << 13);
    } else {
        bits = sign | ((exp + 112) << 23) | (frac << 13);
    }
    float f; memcpy(&f, &bits, sizeof f); return f;
}

// NX_VK_PRESENT_DUMP=<dir>[:<n>]: write the first n presented frames (default
// 3) as PPM files, for headless bring-up where no window surface exists. The
// Image readback uses the texture's own format; RG8 and depth/float formats
// are also supported for intermediate-target diagnostics. A lower-left window
// origin flips the rows so the file reads like the screen.
static void tex_write_ppm(const tex_t *t, uint32_t index, const char *dir, const char *prefix) {
    if (t->d.target != NVN_TEXTURE_TARGET_2D &&
        !(t->d.target == NVN_TEXTURE_TARGET_2D_ARRAY && t->d.depth == 1)) {
        static int tlogged;
        if (tlogged < 20) { tlogged++; LOG("[nvn/vk] dump: serial %llx target %d depth %u %ux%u fmt %#x (layer 0 dumped)",
            (unsigned long long)t->serial, (int)t->d.target, t->d.depth, t->d.width, t->d.height, t->d.format); }
    }
    int bw = 0, bh = 0, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    uint32_t w = t->d.width, h = t->d.height;
    unsigned dump_level = 0;
    { const char *dl = nx_env("NX_VK_DUMP_LEVEL"); if (dl && *dl) dump_level = (unsigned)atoi(dl); }
    if (dump_level) { w >>= dump_level; h >>= dump_level; if (!w) w = 1; if (!h) h = 1; }
    int packed10 = t->d.format == NVN_FORMAT_RGB10A2 || t->d.format == NVN_FORMAT_RGB10A2SN;
    int r11g11b10 = t->d.format == NVN_FORMAT_R11G11B10F;
    int rg8 = t->d.format == NVN_FORMAT_RG8;
    int depth16 = t->d.format == NVN_FORMAT_DEPTH16;
    int float32 = t->d.format == NVN_FORMAT_R32F || t->d.format == NVN_FORMAT_DEPTH32F;
    int r16f = t->d.format == NVN_FORMAT_R16F;
    int r8 = t->d.format == NVN_FORMAT_R8;
    int r16u = t->d.format == NVN_FORMAT_R16;
    if ((bpb != 4 && !rg8 && !depth16 && !r16f && !r8 && !r16u) || bw != 1 || bh != 1 || !w || !h) {
        static int warned;
        if (!warned++) LOG("[nvn/vk] present dump: format %#x is not an 8-bit colour format; frames are not written", t->d.format);
        return;
    }
    uint8_t *px = malloc((size_t)w * h * bpb);
    if (!px) return;
    NVNcopyRegion all = {0, 0, 0, (int)w, (int)h, 1};
    unsigned dump_layer = 0;
    { const char *dl = nx_env("NX_VK_DUMP_LAYER"); if (dl && *dl) dump_layer = (unsigned)atoi(dl); }
    if (nx_env("NX_VK_DUMP_ALL_LAYERS") && *nx_env("NX_VK_DUMP_ALL_LAYERS")) {
        tex_ent *e = tex_ensure(t);
        unsigned nl = (e && e->layers > 1) ? e->layers : 1;
        for (unsigned lay = 0; lay < nl; lay++) {
            memset(px, 0, (size_t)w * h * bpb);
            mtl_read_texels(t, dump_level, lay, &all, px, (size_t)w * bpb, (size_t)w * h * bpb);
            char lpath[600];
            snprintf(lpath, sizeof lpath, "%s/%s_%08x_L%u.ppm", dir, prefix, index, lay);
            FILE *lf = fopen(lpath, "wb");
            if (!lf) continue;
            fprintf(lf, "P6\n%u %u\n255\n", w, h);
            for (uint32_t y = 0; y < h; y++) {
                const uint8_t *row = px + (size_t)(g_origin_ll ? h - 1 - y : y) * w * bpb;
                for (uint32_t x = 0; x < w; x++) {
                    const uint8_t *p = row + (size_t)x * bpb;
                    uint8_t rgb[3];
                    if (depth16) { uint16_t v; memcpy(&v, p, 2); rgb[0] = (uint8_t)(v >> 8); rgb[1] = (uint8_t)v; rgb[2] = 0; }
                    else { rgb[0] = p[0]; rgb[1] = bpb > 1 ? p[1] : p[0]; rgb[2] = bpb > 2 ? p[2] : p[0]; }
                    fwrite(rgb, 1, 3, lf);
                }
            }
            fclose(lf);
        }
        free(px);
        return;
    }
    mtl_read_texels(t, dump_level, dump_layer, &all, px, (size_t)w * bpb, (size_t)w * h * bpb);
    char path[600];
    snprintf(path, sizeof path, "%s/%s_%08x.ppm", dir, prefix, index);
    FILE *f = fopen(path, "wb");
    if (!f) { free(px); return; }
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    int bgra = t->d.format == NVN_FORMAT_BGRA8 || t->d.format == NVN_FORMAT_BGRA8_SRGB;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = px + (size_t)(g_origin_ll ? h - 1 - y : y) * w * bpb;
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *p = row + (size_t)x * bpb;
            uint8_t rgb[3];
            if (packed10) {
                uint32_t v; memcpy(&v, p, 4);
                rgb[0] = (uint8_t)((v & 0x3ff) >> 2);
                rgb[1] = (uint8_t)(((v >> 10) & 0x3ff) >> 2);
                rgb[2] = (uint8_t)(((v >> 20) & 0x3ff) >> 2);
            } else if (r11g11b10) {
                uint32_t v; memcpy(&v, p, 4);
                float f[3];
                for (int c = 0; c < 3; c++) {
                    uint32_t bits = c == 0 ? (v & 0x7ff) : c == 1 ? ((v >> 11) & 0x7ff) : ((v >> 22) & 0x3ff);
                    int e = (int)(bits >> (c == 2 ? 5 : 6));
                    uint32_t m = bits & ((1u << (c == 2 ? 5 : 6)) - 1);
                    if (e == 0) f[c] = (float)m / (float)(1u << (c == 2 ? 5 : 6)) * powf(2.0f, -14.0f);
                    else if (e == (c == 2 ? 31 : 31)) f[c] = 65504.0f;
                    else f[c] = (1.0f + (float)m / (float)(1u << (c == 2 ? 5 : 6))) * powf(2.0f, (float)e - 15.0f);
                }
                for (int c = 0; c < 3; c++) {
                    float x = f[c] / (1.0f + f[c]);   // tonemap for the dump
                    x = powf(x < 0 ? 0 : x > 1 ? 1 : x, 1.0f / 2.2f);
                    rgb[c] = (uint8_t)(x * 255.0f + 0.5f);
                }
            } else if (r8) {
                rgb[0] = rgb[1] = rgb[2] = p[0];
            } else if (rg8) {
                rgb[0] = p[0]; rgb[1] = p[1]; rgb[2] = 0;
            } else if (depth16) {
                // Preserve both bytes for depth comparisons: R is the high
                // byte, G the low byte, and B is zero.
                uint16_t value; memcpy(&value, p, sizeof value);
                rgb[0] = (uint8_t)(value >> 8); rgb[1] = (uint8_t)value; rgb[2] = 0;
            } else if (r16u) {
                uint16_t hv; memcpy(&hv, p, sizeof hv);
                rgb[0] = (uint8_t)(hv >> 8); rgb[1] = (uint8_t)(hv & 0xff); rgb[2] = 0;
            } else if (r16f) {
                uint16_t hv; memcpy(&hv, p, sizeof hv);
                float value = nx_half_to_float(hv);
                float x = value > 0 ? value / (1.0f + value) : 0.0f;   // tonemap, as R11G11B10F above
                uint8_t g8 = (uint8_t)(powf(x, 1.0f / 2.2f) * 255.0f + 0.5f);
                rgb[0] = rgb[1] = rgb[2] = g8;
            } else if (float32) {
                float value; memcpy(&value, p, sizeof value);
                if (!(value >= 0.0f)) value = 0.0f;
                if (value > 1.0f) value = 1.0f;
                rgb[0] = rgb[1] = rgb[2] = (uint8_t)(value * 255.0f + 0.5f);
            } else {
                rgb[0] = bgra ? p[2] : p[0]; rgb[1] = p[1]; rgb[2] = bgra ? p[0] : p[2];
            }
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
    free(px);
}

static void present_dump(const tex_t *t, uint32_t index) {
    static int on = -1, limit = 3, every = 1;
    static char dir[512];
    if (on < 0) {
        const char *e = getenv("NX_VK_PRESENT_DUMP");
        on = e && *e != 0;
        if (on) {
            snprintf(dir, sizeof dir, "%s", e);
            char *c = strchr(dir, ':');
            if (c) {
                *c = 0;
                char *e = strchr(c + 1, ':');
                limit = atoi(c + 1);
                if (e) every = atoi(e + 1);
            }
        }
    }
    if (!on || !limit || every < 1 || (int)index > limit || index % (uint32_t)every) return;
    tex_write_ppm(t, index, dir, "frame");
}

// DM_CTL graphics requests (hle_hid.c): "shot <path>" (dm_gfx_shot_at), "texdump <dir>" and "passdump <n>",
// the Vulkan counterparts of the Metal backend's. A shot reads the presented texture (crop applied) back at
// present time and writes a PNG (stored-deflate encoder below, no compression library); texdump writes the
// presented target of the next frame as PPM into the given directory (upstream dumps every colour target of
// that frame; the presented target is the one guaranteed still resident here); passdump writes the presented
// target of each of the next n frames into NX_VK_PASSDUMP's directory ("passdump" by default).
static pthread_mutex_t g_shot_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_shot_pending, g_td_pending;
static uint64_t g_shot_frame, g_pd_until;
static char g_shot_path[512], g_td_path[512], g_pd_dir[512];
void dm_gfx_shot_at(long k, const char *path) {
    if (!path || !*path) return;
    pthread_mutex_lock(&g_shot_mu);
    snprintf(g_shot_path, sizeof g_shot_path, "%s", path);
    g_shot_frame = g_present_count + (k > 0 ? (uint64_t)k : 1);
    g_shot_pending = 1;
    pthread_mutex_unlock(&g_shot_mu);
}
void dm_gfx_texdump_next(const char *path) {
    if (!path || !*path) return;
    pthread_mutex_lock(&g_shot_mu);
    snprintf(g_td_path, sizeof g_td_path, "%s", path);
    g_td_pending = 1;
    pthread_mutex_unlock(&g_shot_mu);
}
void dm_gfx_passdump_next(long n) {
    pthread_mutex_lock(&g_shot_mu);
    const char *e = nx_env("NX_VK_PASSDUMP");
    snprintf(g_pd_dir, sizeof g_pd_dir, "%s", e && *e ? e : "passdump");
    g_pd_until = g_present_count + (n > 0 ? (uint64_t)n : 1);
    pthread_mutex_unlock(&g_shot_mu);
}
static uint32_t shot_crc_update(uint32_t crc, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(crc & 1));
    }
    return crc;
}
static int png_write_chunk(FILE *f, const char *type, const uint8_t *data, size_t n) {
    uint8_t hdr[4] = { (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n };
    if (fwrite(hdr, 1, 4, f) != 4 || fwrite(type, 1, 4, f) != 4 || (n && fwrite(data, 1, n, f) != n)) return -1;
    uint32_t crc = shot_crc_update(0xffffffffu, (const uint8_t *)type, 4);
    crc = shot_crc_update(crc, data, n);
    uint8_t tail[4] = { (uint8_t)(~crc >> 24), (uint8_t)(~crc >> 16), (uint8_t)(~crc >> 8), (uint8_t)~crc };
    return fwrite(tail, 1, 4, f) != 4 ? -1 : 0;
}
static void shot_capture(const tex_t *t, const int crop[4], const char *path) {
    int bw = 0, bh = 0, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    int packed10 = t->d.format == NVN_FORMAT_RGB10A2 || t->d.format == NVN_FORMAT_RGB10A2SN;
    int rg8 = t->d.format == NVN_FORMAT_RG8;
    int r8 = t->d.format == NVN_FORMAT_R8;
    int depth16 = t->d.format == NVN_FORMAT_DEPTH16;
    if (((bpb != 4 && !rg8 && !r8 && !depth16) || bw != 1 || bh != 1)) {
        static int warned;
        if (!warned++) LOG("[RED] [nvn/vk] shot: format %#x is not an 8-bit colour format; nothing written", t->d.format);
        return;
    }
    uint32_t x = 0, y = 0, w = t->d.width, h = t->d.height;
    if (crop && crop[2] > 0 && crop[3] > 0) {
        x = crop[0] < 0 ? 0 : (uint32_t)crop[0];
        y = crop[1] < 0 ? 0 : (uint32_t)crop[1];
        w = (uint32_t)crop[2];
        h = (uint32_t)crop[3];
        if (x + w > t->d.width) w = t->d.width > x ? t->d.width - x : 0;
        if (y + h > t->d.height) h = t->d.height > y ? t->d.height - y : 0;
    }
    if (!w || !h) return;
    uint8_t *px = malloc((size_t)w * h * (size_t)bpb);
    uint8_t *rgba = malloc((size_t)w * h * 4);
    if (!px || !rgba) { free(px); free(rgba); return; }
    NVNcopyRegion reg = { (int)x, (int)y, 0, (int)w, (int)h, 1 };
    mtl_read_texels(t, 0, 0, &reg, px, (size_t)w * (size_t)bpb, (size_t)w * h * (size_t)bpb);
    int bgra = t->d.format == NVN_FORMAT_BGRA8 || t->d.format == NVN_FORMAT_BGRA8_SRGB;
    for (uint32_t yy = 0; yy < h; yy++) {
        const uint8_t *row = px + (size_t)(g_origin_ll ? h - 1 - yy : yy) * w * (size_t)bpb;
        uint8_t *out = rgba + (size_t)yy * w * 4;
        for (uint32_t xx = 0; xx < w; xx++) {
            const uint8_t *p = row + (size_t)xx * (size_t)bpb;
            uint8_t *o = out + (size_t)xx * 4;
            if (packed10) {
                uint32_t v;
                memcpy(&v, p, 4);
                o[0] = (uint8_t)((v & 0x3ff) >> 2); o[1] = (uint8_t)(((v >> 10) & 0x3ff) >> 2); o[2] = (uint8_t)(((v >> 20) & 0x3ff) >> 2); o[3] = 255;
            } else if (depth16) {
                uint16_t v; memcpy(&v, p, 2); o[0] = (uint8_t)(v >> 8); o[1] = (uint8_t)v; o[2] = 0; o[3] = 255;
            } else if (r8) {
                o[0] = o[1] = o[2] = p[0]; o[3] = 255;
            } else if (rg8) {
                o[0] = p[0]; o[1] = p[1]; o[2] = p[0]; o[3] = 255;
            } else {
                o[0] = bgra ? p[2] : p[0]; o[1] = p[1]; o[2] = bgra ? p[0] : p[2]; o[3] = 255;
            }
        }
    }
    free(px);
    // PNG with stored DEFLATE blocks: filter 0 rows, zlib header 78 01, Adler-32 trailer.
    size_t raw_len = (size_t)h * (1 + (size_t)w * 4);
    uint8_t *raw = malloc(raw_len);
    if (!raw) { free(rgba); return; }
    for (uint32_t yy = 0; yy < h; yy++) {
        raw[(size_t)yy * (1 + (size_t)w * 4)] = 0;
        memcpy(raw + (size_t)yy * (1 + (size_t)w * 4) + 1, rgba + (size_t)yy * w * 4, (size_t)w * 4);
    }
    free(rgba);
    size_t zlen = 2 + raw_len + 5 * (raw_len / 65535 + 1) + 4;
    uint8_t *z = malloc(zlen);
    if (!z) { free(raw); return; }
    size_t zo = 0;
    z[zo++] = 0x78; z[zo++] = 0x01;
    uint32_t adler_a = 1, adler_b = 0;
    for (size_t i = 0; i < raw_len; i++) {
        adler_a += raw[i];
        if ((i & 0xfff) == 0xfff) { adler_a %= 65521; adler_b %= 65521; }
        adler_b += adler_a;
    }
    uint32_t adler = (adler_b % 65521 << 16) | (adler_a % 65521);
    for (size_t off = 0;;) {
        size_t chunk = raw_len - off > 65535 ? 65535 : raw_len - off;
        int last = off + chunk == raw_len;
        z[zo++] = last ? 1 : 0;
        z[zo++] = chunk & 0xff; z[zo++] = chunk >> 8;
        uint32_t nlen = ~((uint32_t)chunk) & 0xffff;
        z[zo++] = nlen & 0xff; z[zo++] = nlen >> 8;
        memcpy(z + zo, raw + off, chunk);
        zo += chunk;
        off += chunk;
        if (last) break;
    }
    z[zo++] = adler >> 24; z[zo++] = adler >> 16; z[zo++] = adler >> 8; z[zo++] = adler;
    free(raw);
    FILE *f = fopen(path, "wb");
    if (!f) { free(z); LOG("[RED] [nvn/vk] shot: cannot write %s", path); return; }
    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    uint8_t ihdr[13];
    ihdr[0] = w >> 24; ihdr[1] = w >> 16; ihdr[2] = w >> 8; ihdr[3] = w;
    ihdr[4] = h >> 24; ihdr[5] = h >> 16; ihdr[6] = h >> 8; ihdr[7] = h;
    ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    int bad = fwrite(sig, 1, 8, f) != 8 || png_write_chunk(f, "IHDR", ihdr, 13) || png_write_chunk(f, "IDAT", z, zo) || png_write_chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(z);
    if (bad) LOG("[RED] [nvn/vk] shot: writing %s failed", path);
    else LOG("[nvn/vk] shot: %s (%ux%u)", path, w, h);
}
// DM_CTL "bufsnap <key> <addr> <bytes> <path>": guest memory as the GPU left it right after the next
// dispatch of the shader whose key (the 16 hex digits of its prog_key, prefix-matched) is given
// (nvn_mtl.m dm_gfx_bufsnap). The snapshot flushes the submission and waits it out, then copies from the
// guest pool mapping: a diagnostic, so the stall is acceptable, and the copy is ordered by the wait.
static pthread_mutex_t g_bs_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_bs_key[32], g_bs_path[512];
static uint64_t g_bs_addr;
static size_t g_bs_n;
static int g_bs_on;
void dm_gfx_bufsnap(const char *key, uint64_t a, size_t n, const char *path) {
    pthread_mutex_lock(&g_bs_mu);
    snprintf(g_bs_key, sizeof g_bs_key, "%s", key);
    snprintf(g_bs_path, sizeof g_bs_path, "%s", path);
    g_bs_addr = a;
    g_bs_n = n;
    g_bs_on = 1;
    pthread_mutex_unlock(&g_bs_mu);
    LOG("DM_CTL: bufsnap of %#llx + %zu bytes after the next dispatch of %s -> %s", (unsigned long long)a, n, key, path);
}
static void bufsnap_after(const prog_t *p) {
    if (!atomic_load(&g_bs_on)) return;
    uint8_t kb[8];
    if (!prog_key(p, 5, kb)) return;
    char hex[17];
    for (int i = 0; i < 8; i++) snprintf(hex + i * 2, 3, "%02x", kb[i]);
    hex[16] = 0;
    pthread_mutex_lock(&g_bs_mu);
    if (!g_bs_on || strncmp(hex, g_bs_key, strlen(g_bs_key))) { pthread_mutex_unlock(&g_bs_mu); return; }
    uint64_t a = g_bs_addr;
    size_t n = g_bs_n;
    char path[512];
    snprintf(path, sizeof path, "%s", g_bs_path);
    g_bs_on = 0;
    pthread_mutex_unlock(&g_bs_mu);
    sub_flush();
    sub_wait_all();
    const void *src = NULL;
    for (int i = 0; i < g_npools; i++) {
        pool_ent *pl = &g_pools[i];
        if (pl->mmap && a >= pl->lo && a + n <= pl->hi) { src = (const uint8_t *)pl->mmap + (a - pl->lo); break; }
    }
    if (!src || !n) { LOG("[RED] [nvn/vk] bufsnap: %#llx + %zu bytes is in no memory pool", (unsigned long long)a, n); return; }
    FILE *f = fopen(path, "wb");
    int ok = f && fwrite(src, 1, n, f) == n;
    if (f) fclose(f);
    LOG("bufsnap after %s: %zu bytes %s %s", hex, n, ok ? "saved to" : "could not be written to", path);
}

// NVN2 ray tracing, registration half (hle_nvn.c's builder setters and dispatch recorders call these):
// programs register their RT modules by serial; shader-group handles encode the serial and module index.
// Execution (acceleration-structure building and the route-B library dispatch) is NOT implemented on this
// backend yet: dispatches are validated and dropped with one log line, so an RT title runs without its RT
// passes instead of dying on an unbound import. See docs/reference/rendering.md (NVN2 ray tracing).
typedef struct { uint64_t serial; int nmod; uint32_t trace_depth, callable_depth, flags; } rt_prog_t;
static rt_prog_t g_rt_progs[64];
static int g_nrt_prog;
static pthread_mutex_t g_rt_mu = PTHREAD_MUTEX_INITIALIZER;
static int rt_addr_in_pools(uint64_t a, uint64_t size) {
    for (int i = 0; i < g_npools; i++) {
        pool_ent *pl = &g_pools[i];
        if (a >= pl->lo && a + size <= pl->hi) return 1;
    }
    return 0;
}
int mtl_rt_program_set(prog_t *program, int count, const NVNshaderData *modules, uint32_t trace_depth, uint32_t callable_depth, uint32_t flags) {
    if (!program || !program->serial || count <= 0 || !modules) {
        LOG("[RED] [nvn/vk] ray-tracing program set with no modules or no serial");
        return 0;
    }
    for (int i = 0; i < count; i++) {
        uint64_t a = modules[i].data;
        uint32_t nctl = 0, ncode = 0;
        if (modules[i].control) nvn_ctl_lens(modules[i].control, &nctl, &ncode);
        uint64_t sz = ncode ? ncode : 1;
        if (!a || !rt_addr_in_pools(a, sz)) {
            LOG("[RED] [nvn/vk] ray-tracing module %d at %#llx + %#llx is in no memory pool", i, (unsigned long long)a, (unsigned long long)sz);
            return 0;
        }
    }
    pthread_mutex_lock(&g_rt_mu);
    if (g_nrt_prog < 64) {
        g_rt_progs[g_nrt_prog++] = (rt_prog_t){ program->serial, count, trace_depth, callable_depth, flags };
    }
    pthread_mutex_unlock(&g_rt_mu);
    static int logged;
    if (!logged++) LOG("[nvn/vk] ray tracing: RT program registered (%d modules, trace depth %u); RT execution is not implemented on the Vulkan backend yet (docs/reference/rendering.md)", count, trace_depth);
    return 1;
}
void mtl_rt_group_handle(const prog_t *program, const int32_t indices[3], void *out16) {
    uint32_t *w = out16;
    if (!out16) return;
    memset(out16, 0, 16);
    if (!program || !program->serial || !indices || indices[0] < 0) {
        static int logged;
        if (!logged++) LOG("[RED] [nvn/vk] shader-group handle for an unregistered RT program or bad tuple");
        return;
    }
    pthread_mutex_lock(&g_rt_mu);
    int nmod = 0;
    for (int i = 0; i < g_nrt_prog; i++) if (g_rt_progs[i].serial == program->serial) nmod = g_rt_progs[i].nmod;
    pthread_mutex_unlock(&g_rt_mu);
    if (indices[0] >= nmod) {
        static int logged;
        if (!logged++) LOG("[RED] [nvn/vk] shader-group module index %d of %d", indices[0], nmod);
        return;
    }
    // Token layout (ours, no library metadata yet): module index, 0, program serial lo/hi. Dispatches do
    // not execute, so nothing parses these beyond round-tripping through the game's SBT records.
    w[0] = (uint32_t)indices[0];
    w[1] = 0;
    w[2] = (uint32_t)program->serial;
    w[3] = (uint32_t)(program->serial >> 32);
}
static void rt_dispatch_validate(const p_rt_dispatch *dp) {
    if (!dp->width || !dp->height || !dp->depth) return;
    const nvn_rt_table *tabs[3] = { &dp->miss, &dp->hit, &dp->callable };
    const char *names[3] = { "miss", "hit", "callable" };
    for (int i = 0; i < 3; i++) {
        const nvn_rt_table *t = tabs[i];
        if (!t->size) continue;
        if ((t->address & 31) || t->stride < 32 || (t->stride & 31) || t->size < 16 || !rt_addr_in_pools(t->address, t->size)) {
            static int logged;
            if (!logged++) LOG("[RED] [nvn/vk] ray-tracing %s table %#llx + %#llx (stride %#llx) is invalid or outside a memory pool", names[i], (unsigned long long)t->address, (unsigned long long)t->size, (unsigned long long)t->stride);
            return;
        }
    }
    if (dp->callable.size) {
        static int logged;
        if (!logged++) LOG("[RED] [nvn/vk] ray-tracing callable shaders are not supported");
        return;
    }
    static int logged;
    if (!logged++) LOG("[nvn/vk] ray tracing: dispatch %ux%ux%u validated but not executed (no RT execution on the Vulkan backend yet)", dp->width, dp->height, dp->depth);
}

static void present_requests(const tex_t *t, const int crop[4]) {
    char path[512], dir[512];
    int shot = 0, td = 0, pd = 0;
    pthread_mutex_lock(&g_shot_mu);
    if (g_shot_pending && g_present_count >= g_shot_frame) { shot = 1; g_shot_pending = 0; snprintf(path, sizeof path, "%s", g_shot_path); }
    if (g_td_pending) { td = 1; g_td_pending = 0; snprintf(dir, sizeof dir, "%s", g_td_path); }
    if (g_pd_until && g_present_count <= g_pd_until) { pd = 1; snprintf(dir, sizeof dir, "%s", g_pd_dir); }
    pthread_mutex_unlock(&g_shot_mu);
    if (td) tex_write_ppm(t, (uint32_t)g_present_count, dir, "frame");
    if (pd) tex_write_ppm(t, (uint32_t)g_present_count, dir, "pass");
    if (shot) shot_capture(t, crop, path);
}


// DM_CTL diagnostics over the registered texture table (nvn_mtl.m's dm_gfx_texlist/texraw/addr_note):
// "texlist <target>" logs the registered textures of a target, "texraw <serial> <path>" saves a texture's
// level 0 raw, every slice, "addr <hex>" (dm_gfx_addr_note, also used by the crash dump) describes a guest
// address: its memory pool, a texture's storage containing it. addr_note takes no lock (the crash dump calls
// it while the process is going down; the tables are only reallocated, never freed).
void dm_gfx_texlist(int target) {
    replay_lock();
    for (int i = 0; i < g_ntid; i++) {
        tex_id_ent *e = &g_tids[i];
        if (e->gone || e->t.d.target != target) continue;
        const tex_t *t = &e->t;
        LOG("[texlist] tid=%d ser=%llu target %d %ux%ux%u format %#x levels %u flags %#x storage %p size %#llx",
            e->id, (unsigned long long)t->serial, t->d.target, t->d.width, t->d.height, t->d.depth,
            t->d.format, t->d.levels, t->d.flags, (void *)t->mem, (unsigned long long)t->L.size);
    }
    replay_unlock();
}
void dm_gfx_texraw(uint64_t serial, const char *path) {
    if (!path || !*path) return;
    replay_lock();
    tex_id_ent *e = NULL;
    for (int i = 0; i < g_ntid; i++) if (!g_tids[i].gone && g_tids[i].t.serial == serial) { e = &g_tids[i]; break; }
    if (!e) { replay_unlock(); LOG("[RED] [nvn/vk] texraw: no registered texture with serial %llu", (unsigned long long)serial); return; }
    const tex_t *t = &e->t;
    tex_ent *te = tex_ensure(t);
    unsigned layers = te && te->layers > 1 ? te->layers : 1;
    int bw = 0, bh = 0, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    FILE *f = fopen(path, "wb");
    if (!f) { replay_unlock(); LOG("[RED] [nvn/vk] texraw: cannot write %s", path); return; }
    if (bpb > 0 && bw == 1 && bh == 1 && t->d.width && t->d.height) {
        uint8_t *px = malloc((size_t)t->d.width * t->d.height * (size_t)bpb);
        if (px) {
            NVNcopyRegion all = {0, 0, 0, (int)t->d.width, (int)t->d.height, 1};
            for (unsigned lay = 0; lay < layers; lay++) {
                mtl_read_texels(t, 0, lay, &all, px, (size_t)t->d.width * (size_t)bpb, (size_t)t->d.width * t->d.height * (size_t)bpb);
                fwrite(px, 1, (size_t)t->d.width * t->d.height * (size_t)bpb, f);
            }
            free(px);
        }
    }
    fclose(f);
    replay_unlock();
    LOG("[nvn/vk] texraw: serial %llu -> %s (%u layers)", (unsigned long long)serial, path, layers);
}

// DM_CTL "restop": what the texture residency set holds (nvn_mtl.m res_top): the largest registered textures.
void dm_gfx_restop(void) {
    replay_lock();
    int top[10];
    int ntop = 0;
    uint64_t total = 0;
    for (;;) {
        uint64_t best = 0;
        int bi = -1;
        for (int i = 0; i < g_ntid; i++) {
            if (g_tids[i].gone) continue;
            int seen = 0;
            for (int j = 0; j < ntop; j++) if (top[j] == i) seen = 1;
            if (!seen && g_tids[i].t.L.size > best) { best = g_tids[i].t.L.size; bi = i; }
        }
        if (bi < 0 || !best || ntop == 10) break;
        top[ntop++] = bi;
        total += best;
    }
    for (int j = 0; j < ntop; j++) {
        const tex_t *t = &g_tids[top[j]].t;
        LOG("[restop] ser=%llu %ux%ux%u fmt %#x size %#llx", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format, (unsigned long long)t->L.size);
    }
    LOG("[restop] %d shown, %#llx bytes in the largest registered textures", ntop, (unsigned long long)total);
    replay_unlock();
}

// NX_VK_DUMP_TEX=<tex_t serial hex>:<dir>[:<present>]: dump that texture
// (level/layer 0) at the given present (default: the NX_VK_DRAWAT present,
// else the first). For persistent targets a draw-time dump never keeps.
static void serial_dump_at_present(void) {
    static int checked;
    static uint64_t serial;
    static char list[256];
    static char dir[512];
    static uint64_t at;
    if (!checked) {
        checked = 1;
        const char *e = nx_env("NX_VK_DUMP_TEX");
        if (!e || !*e) return;
        const char *colon = strchr(e, ':');
        if (!colon) return;
        snprintf(list, sizeof list, "%.*s", (int)(colon - e), e);
        serial = strtoull(list, NULL, 16);
        snprintf(dir, sizeof dir, "%s", colon + 1);
        if (strchr(list, 'x')) {   // optional <fmt hex>: segment before the dir
            char *p = dir;
            while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f')) p++;
            if (*p == ':' && p > dir) memmove(dir, p + 1, strlen(p));
        }
        char *c = strrchr(dir, ':');
        at = 0;
        if (c && strchr(c + 1, '/') == NULL) { at = strtoull(c + 1, NULL, 10); *c = 0; }
        if (!at) at = g_draw_at_enabled ? g_draw_at : 1;
        LOG("[nvn/vk] dump-tex init: list '%s' serial %llx dir '%s' at %llu", list, (unsigned long long)serial, dir, (unsigned long long)at);
    }
    if (!serial && !strchr(list, 'x')) return;
    if (g_present_count != at) return;
    if (strchr(list, 'x')) {   // <W>x<H>[:<fmt hex>] form: first live ent matching
        unsigned w, h;
        if (sscanf(list, "%ux%u", &w, &h) == 2) {
            int hits = 0;
            for (int i = 0; i < g_ntex; i++) {
                tex_ent *cand = tex_at(i);
                if (cand->live && cand->t.d.width == w && cand->t.d.height == h) {
                    LOG("[nvn/vk] dump-tex: size match serial %llx fmt %#x target %d pins %u finalized %d", (unsigned long long)cand->serial, cand->t.d.format, cand->t.d.target, cand->pins, cand->finalized);
                    tex_write_ppm(&cand->t, (uint32_t)cand->serial, dir, "tex");
                    if (++hits >= 16) break;
                }
            }
            if (!hits) LOG("[nvn/vk] dump-tex: no live %ux%u ent", w, h);
        }
        return;
    }
    for (char *p = list;;) {
        uint64_t s = strtoull(p, &p, 16);
        tex_ent *e2 = tex_find(s);
        if (!e2) LOG("[nvn/vk] dump-tex: serial %llx not found", (unsigned long long)s);
        else {
            LOG("[nvn/vk] dump-tex: serial %llx target %d depth %u levels %u %ux%u fmt %#x",
                (unsigned long long)s, (int)e2->t.d.target, e2->t.d.depth, e2->t.d.levels,
                e2->t.d.width, e2->t.d.height, e2->t.d.format);
            tex_write_ppm(&e2->t, (uint32_t)g_present_count, dir, "tex");
        }
        if (*p != ',') break;
        p++;
    }
}

// A dump of one texture by its serial, asked for from the draw block: the
// presented frame's intermediate targets are transient and finalized before
// present, so they are read while the pass that drew them is still recorded.
static void tex_dump_now(const tex_t *t, uint32_t index) {
    const char *e = g_texture_dump;
    if (!e || !*e) return;
    const char *dir = strchr(e, ':');   // <size>:<dir>
    if (!dir || !dir[1]) return;
    tex_write_ppm(t, index, dir + 1, "tex");
}

static uint64_t mtl_present_locked(const tex_t *t, double period_s, const int crop[4], uint64_t *copy) {
    (void)period_s;
    if (copy) *copy = 0;
    g_present_count++;
    if (g_passlog_on) LOG("[nvn/vk] passlog present %llu", (unsigned long long)g_present_count);
    if (!t) return g_present_count;
    tex_ent *e = tex_ensure(t);
    if (!e) return g_present_count;
    uint64_t p0 = prof_start();
    if (g_draw_at_enabled) LOG("[nvn/vk] present %llu of serial %llx %ux%u (last window draw %llx)", (unsigned long long)g_present_count,
                                    (unsigned long long)t->serial, t->d.width, t->d.height, (unsigned long long)g_last_window_draw);
    // The GPU renders, blits to the swapchain and presents on the same queue.
    // The next CPU recording can start as soon as these are submitted.
    sub_submit();
    if (g_gpu_time_on) {
        uint64_t g0 = nx_monotonic_ns();
        sub_wait_all();
        LOG("[nvn/vk] frame GPU time %.2f ms", (double)(nx_monotonic_ns() - g0) / 1e6);
    }

    uint64_t p1 = prof_start();
    if (tex_stale(e, t)) {
        if (compute_write_overlaps((uintptr_t)t->mem, t->L.size)) sub_flush();
        if (upload_guest_texture(t, e) != 0) return g_present_count;
    }
    if (g_debug)
        LOG("[nvn/vk] present: serial %llu %ux%u fmt %d level %u layer %u", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, t->d.levels, t->d.target);
    serial_dump_at_present();
    present_dump(t, g_present_count);
    present_requests(t, crop);
    uint64_t p2 = prof_start();
static int g_present_warned;
    // NVN scans out the window texture's encoded bytes even when the image
    // was declared RGBA8 and the game rendered through an sRGB view.
    int r = nx_vk_present_image(&g_vk, e->img, e->fmt, e->layout, t->d.width ? t->d.width : 1,
                                t->d.height ? t->d.height : 1, crop, g_origin_ll, 1, copy);
    if (g_profile)
        LOG("[nvn/vk] present: gpu wait %.2f ms, present %.2f ms", (double)(p1 - p0) / 1e6, (double)(nx_monotonic_ns() - p2) / 1e6);
    if (r == 1) {
        if (!g_present_warned) { g_present_warned = 1; LOG("[nvn/vk] present: no window surface; frames are rendered headless"); }
        return g_present_count;
    }
    if (r != 0) LOG("[RED] [nvn/vk] present failed (Vulkan result %d)", r);
    return g_present_count;
}
uint64_t mtl_present(const tex_t *t, double period_s, const int crop[4], uint64_t *copy) {
    replay_lock();
    uint64_t r = mtl_present_locked(t, period_s, crop, copy);
    replay_unlock();
    return r;
}
void mtl_present_wait(uint64_t ticket) { (void)ticket; }
void mtl_present_wait_texture(uint64_t ticket, uint64_t copy) {
    (void)ticket;
    if (!copy) return;
    replay_lock();
    if (nx_vk_present_wait(&g_vk, copy) != 0) LOG("[RED] [nvn/vk] swapchain copy wait failed");
    replay_unlock();
}
void mtl_present_flush(void) {}
void mtl_present_test_stall(uint64_t ns) { (void)ns; }
int mtl_display_hz(void) {
    if (!g_vk_ready || g_vk.surface == VK_NULL_HANDLE) return 0;
    return 60;   // the SDL3 window's refresh is not exposed by SDL3; FIFO presents pace at the real rate
}
int mtl_has_window(void) { return g_vk.surface != VK_NULL_HANDLE; }

void mtl_exec_rest(const uint64_t *h, int n) { (void)h; (void)n; }
void mtl_exec(const uint8_t *p) {
    if (!p) return;
    int prof = g_profile;
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        const uint8_t *a = p + 8;
        uint64_t t0 = prof ? nx_monotonic_ns() : 0;
        switch (h.op) {
        case OP_END: return;
        case OP_JUMP: { const uint8_t *t; memcpy(&t, a, 8); p = t; continue; }
        case OP_CALL: { uint64_t t; memcpy(&t, a, 8); mtl_exec((const uint8_t *)(uintptr_t)t); break; }
        case OP_SIGNAL_EVENT: { volatile uint32_t *v; uint32_t m, x; memcpy(&v, a, 8); memcpy(&m, a + 8, 4); memcpy(&x, a + 12, 4); mtl_sub_event(v, m, x); break; }
        case OP_COPY_B2B: { uint64_t s_, d, n; memcpy(&s_, a, 8); memcpy(&d, a + 8, 8); memcpy(&n, a + 16, 8); mtl_sub_copy(s_, d, n); break; }
        case OP_CLEAR_BUF: { uint64_t d; uint32_t v; memcpy(&d, a, 8); memcpy(&v, a + 8, 4); mtl_sub_fill(d, *(uint64_t *)(a + 16), v); break; }
        case OP_UPDATE_UB: {
            uint64_t d, n;
            memcpy(&d, a, 8);
            memcpy(&n, a + 8, 8);
            if (compute_write_overlaps(d, n)) sub_flush();
            if (d && n) {
                if (!ub_dyn_overlaps(d, n)) {
                    int hit = g_placed_ubo_lo < g_placed_ubo_hi && d < g_placed_ubo_hi && d + n > g_placed_ubo_lo;
                    for (sub_batch *b = g_batches_head; !hit && b; b = b->next)
                        if (b->placed_ubo_lo < b->placed_ubo_hi && d < b->placed_ubo_hi && d + n > b->placed_ubo_lo) hit = 1;
                    if (hit) sub_flush();
                    ub_dyn_mark(d, n);
                }
                staging_cache_invalidate_range(d, n);
                memcpy((void *)(uintptr_t)d, a + 16, n);
            }
            break;
        }
        case OP_SET_RT: {
            static uint64_t early_submit_frame = UINT64_MAX;
            static int early_submit_count;
            if (early_submit_frame != g_present_count) {
                early_submit_frame = g_present_count;
                early_submit_count = 0;
            }
            p_set_rt rt; memcpy(&rt, a, sizeof rt);
            // Submitting here lets the GPU start on the passes recorded so far
            // while the replay thread records the rest, so a long frame's CPU
            // and GPU overlap. On Honeykrisp a submit costs one DRM ioctl per
            // recorded pass, so the cost is per pass, not per command buffer:
            // NX_VK_EARLY_SUBMIT_OPS=0 costs ~32% of the frame rate on Breath
            // of the Wild while 60 and 300 ops measure the same. Cap the
            // splits per frame at 16.
            //
            // A target change ends the open pass anyway, so ending it here is
            // free.
            static int early_submit_ops = -1;
            if (early_submit_ops < 0) early_submit_ops = nx_env_int("NX_VK_EARLY_SUBMIT_OPS", 60);
            if (g_sub_ops >= early_submit_ops && early_submit_ops > 0 && early_submit_count < 16) {
                early_submit_count++;
                sub_submit();
            }
            for (int i = 0; i < rt.n && i < 8; i++) if (rt.color[i]) {
                memcpy(&g_rt_color_copy[i], rt.color[i], sizeof g_rt_color_copy[i]);
                rt.color[i] = &g_rt_color_copy[i];
            }
            if (rt.depth) { memcpy(&g_rt_depth_copy, rt.depth, sizeof g_rt_depth_copy); rt.depth = &g_rt_depth_copy; }
            g_rt = rt;
            g_rt_cache_valid = 0;
            break;
        }
        case OP_RESET_COUNTER: {
            uint64_t type; memcpy(&type, a, sizeof type);
            if (type == NVN_COUNTER_TYPE_SAMPLES_PASSED && g_sample_queue) {
                nvkd_rp_close(RP_CLOSE_COUNTER);
                sample_end_active();
                if (rp_cb()) sample_append(1);
            }
            break;
        }
        case OP_REPORT_COUNTER: nvn_report_counter(a); break;
        case OP_SET_TEX_POOL: g_st.tex_base = nvn_dpool_base(((const p_set_pool *)a)->pool, 1); for (int st = 0; st < 6; st++) g_drv_gen[2][st]++; break;
        case OP_SET_SAMP_POOL: g_st.samp_base = nvn_dpool_base(((const p_set_pool *)a)->pool, 0); for (int st = 0; st < 6; st++) g_drv_gen[2][st]++; break;
        case OP_BIND_PROGRAM: {
            const p_bind_program *b = (const p_bind_program *)a;
            uint32_t mask = (uint32_t)b->stages;
            if (mask & 0x1fu) g_draw_pvk_idx = 0;
            for (int st = 0; st < 6; st++) if (mask & (1u << st)) {
                if (!b->prog) { g_bound_stage[st] = NULL; continue; }
                memcpy(&g_bound_prog_copy[st], b->prog, sizeof g_bound_prog_copy[st]);
                g_bound_stage[st] = &g_bound_prog_copy[st];
            }
            break;
        }
        case OP_BIND_VATTR: { const p_bind_vattr *b = (const p_bind_vattr *)a; if (b->n > 0 && b->first >= 0 && b->first + b->n <= 32) {
            size_t bytes = (size_t)b->n * sizeof b->st[0];
            if (memcmp(&g_st.attr[b->first], b->st, bytes) != 0) {
                memcpy(&g_st.attr[b->first], b->st, bytes);
                g_vstate_gen++; g_state_dirty = 1;
            }
            g_st.nattr = b->first + b->n;
        } break; }
        case OP_BIND_VSTREAM: { const p_bind_vstream *b = (const p_bind_vstream *)a; if (b->n > 0 && b->first >= 0 && b->first + b->n <= 16) {
            size_t bytes = (size_t)b->n * sizeof b->st[0];
            if (memcmp(&g_st.stream[b->first], b->st, bytes) != 0) {
                memcpy(&g_st.stream[b->first], b->st, bytes);
                g_vstate_gen++; g_state_dirty = 1;
            }
            g_st.nstream = b->first + b->n;
        } break; }
        case OP_BIND_VBUF: case OP_BIND_VBUF1: { p_bind_vbuf tmp; const p_bind_vbuf *b = vbuf_rec(h.op, a, &tmp); if (b->n > 0 && b->first >= 0 && b->first + b->n <= 16) {
            for (int i = 0; i < b->n; i++) {
                int s = b->first + i;
                if (g_st.vbuf[s].address != b->r[i].address || g_st.vbuf[s].size != b->r[i].size) {
                    g_st.vbuf[s] = b->r[i];
                    g_ovl_vbuf_dirty |= (uint16_t)(1u << s);
                }
            }
            g_vbuf_addr = b->r[0].address; g_vbuf_size = b->r[0].size;
        } break; }
        case OP_BIND_UBO: case OP_BIND_UBO_SMALL: { p_bind_buf tmp; const p_bind_buf *b = bind_buf_rec(h.op, a, &tmp); if (b->stage >= 0 && b->stage < 6 && b->index >= 0 && b->index < 16) {
            const p_bind_buf *slot = &g_st.ubo[b->stage][b->index];
            if (slot->addr != b->addr || slot->size != b->size) g_ovl_ubo_dirty[b->stage] |= (uint32_t)1u << b->index;
            g_st.ubo[b->stage][b->index] = *b; g_st.ubo_set[b->stage] |= (uint16_t)(1u << b->index); if (b->stage == 5) g_drv_gen[0][5]++;
        } break; }
        case OP_BIND_SSBO: { const p_bind_buf *b = (const p_bind_buf *)a; if (b->stage >= 0 && b->stage < 6 && b->index >= 0 && b->index < 16) {
            const p_bind_buf *slot = &g_st.ssbo[b->stage][b->index];
            if (slot->addr != b->addr || slot->size != b->size) g_ovl_ssbo_dirty[b->stage] |= (uint32_t)1u << b->index;
            g_st.ssbo[b->stage][b->index] = *b; g_drv_gen[0][b->stage]++;
        } break; }
        case OP_BIND_TEX: case OP_BIND_TEX1: {
            p_bind_handles tmp;
            const p_bind_handles *b = bind_rec(h.op, a, &tmp);
            if (b->stage < 0 || b->stage >= 6 || b->first < 0 || b->first >= 256 ||
                b->n <= 0 || b->n > 32 || b->n > 256 - b->first) break;
            size_t bytes = (size_t)b->n * sizeof b->h[0];
            const void *handles = b->h;
            // Command lists can be reused after the engine changes the handles.
            if (b->defer && b->src && b->src <= UINT64_MAX - bytes && nvn_host_readable(b->src, bytes)) {
                if (compute_write_overlaps(b->src, bytes)) sub_flush();
                handles = (const void *)(uintptr_t)b->src;
            }
            if (memcmp(&g_st.tex[b->stage][b->first], handles, bytes) != 0) {
                memcpy(&g_st.tex[b->stage][b->first], handles, bytes);
                g_drv_gen[2][b->stage]++;
            }
            break;
        }
        case OP_BIND_SAMP: { const p_bind_handles *b = (const p_bind_handles *)a; if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->n > 0 && b->first + b->n <= 128) { size_t bytes = (size_t)b->n * 8; if (memcmp(&g_st.samp[b->stage][b->first], b->h, bytes) != 0) { memcpy(&g_st.samp[b->stage][b->first], b->h, bytes); g_drv_gen[2][b->stage]++; } } break; }
        case OP_BIND_IMG: { const p_bind_handles *b = (const p_bind_handles *)a; if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->n > 0 && b->first + b->n <= 32) { size_t bytes = (size_t)b->n * 8; if (memcmp(&g_st.img[b->stage][b->first], b->h, bytes) != 0) { memcpy(&g_st.img[b->stage][b->first], b->h, bytes); g_drv_gen[2][b->stage]++; } } break; }
        case OP_VIEWPORTS: { const p_viewports *b = (const p_viewports *)a; for (int i = 0; i < b->n && b->first + i < 16; i++) memcpy(g_st.vp[b->first + i], b->v[i], 16); g_st.has_vp = b->n > 0; break; }
        case OP_VP_SWIZZLE: {
            const p_vp_swizzle *b = (const p_vp_swizzle *)a;
            if (b->first < 0 || b->n < 0 || b->first > 16 || b->n > 16 - b->first) {
                LOG("[RED] [nvn/vk] viewport swizzle range %d + %d is out of bounds", b->first, b->n); break;
            }
            memcpy(&g_st.vp_sw[b->first], b->sw, 4 * (size_t)b->n);
            break;
        }
        case OP_LINE_WIDTH: { float w = ((const p_line_width *)a)->w; if (g_st.line_width != w) { g_st.line_width = w; g_state_dirty = 1; } break; }
        case OP_SCISSOR: { const p_scissor *b = (const p_scissor *)a; g_st.sc_x = b->x; g_st.sc_y = b->y; g_st.sc_w = b->w; g_st.sc_h = b->h; g_st.has_scissor = 1; break; }
        case OP_DEPTH_RANGE: { const p_depth_range *b = (const p_depth_range *)a; g_st.dr[0] = b->n; g_st.dr[1] = b->f; break; }
        case OP_DEPTH_CLAMP: { int v = ((const p_depth_clamp *)a)->on; if (g_st.depth_clamp != v) { g_st.depth_clamp = v; g_state_dirty = 1; } break; }
        case OP_PATCH_SIZE: { int v = ((const p_patch_size *)a)->n; if (g_st.patch_size != v) { g_st.patch_size = v; g_state_dirty = 1; } break; }
        case OP_RAST_DISCARD: { int v = ((const p_rast_discard *)a)->on; if (g_st.rast_discard != v) { g_st.rast_discard = v; g_state_dirty = 1; } break; }
        case OP_STENCIL: {
            const p_stencil *b = (const p_stencil *)a;
            for (int f = 0; f < 2; f++) if (b->face & (1 << f)) {
                if (b->which == 0) { uint32_t v = (uint32_t)b->value_mask; if (g_st.st_vmask[f] != v) { g_st.st_vmask[f] = v; g_state_dirty = 1; } }
                else if (b->which == 1) { uint32_t v = (uint32_t)b->mask; if (g_st.st_wmask[f] != v) { g_st.st_wmask[f] = v; g_state_dirty = 1; } }
                else g_st.st_ref[f] = (uint32_t)b->ref;
            }
            break;
        }
        case OP_PRIM_RESTART: { p_prim_restart v = *(const p_prim_restart *)a; if (memcmp(&g_st.restart, &v, sizeof v) != 0) { g_st.restart = v; g_state_dirty = 1; } break; }
        case OP_POLY_OFFSET: { const p_poly_offset *b = (const p_poly_offset *)a; if (!g_st.has_po || memcmp(&g_st.po, b, sizeof *b) != 0) { g_st.po = *b; g_st.has_po = 1; g_state_dirty = 1; } break; }
        case OP_BLEND_COLOR: { const float *c = ((const p_blend_color *)a)->rgba; if (memcmp(g_st.blend_color, c, 16) != 0) { memcpy(g_st.blend_color, c, 16); g_state_dirty = 1; } break; }
        case OP_ALPHA_REF: { float v = ((const p_alpha_ref *)a)->ref; if (g_st.alpha_ref != v) { g_st.alpha_ref = v; g_state_dirty = 1; } break; }
        case OP_PUSH_CONST: { const p_push_const *b = (const p_push_const *)a; if (b->size <= DMSH_PUSH_SIZE * DMSH_PUSH_BLOCKS && b->offset + b->size <= DMSH_PUSH_SIZE * DMSH_PUSH_BLOCKS) { uint8_t *dst = g_st.push[b->compute ? 1 : 0] + b->offset; if (memcmp(dst, b->data, b->size) != 0) { memcpy(dst, b->data, b->size); if (!b->compute) g_push_dirty = 1; } } break; }
        case OP_BIND_STATE: {
            const p_bind_state *b = (const p_bind_state *)a;
            int changed = 0;
            switch (b->kind) {
            case 0: {
                if (h.size - 8 >= 4 + sizeof(blend_st)) {
                    blend_st blend;
                    memcpy(&blend, b->bytes, sizeof blend);
                    if (blend.target >= 0 && blend.target < 8 && memcmp(&g_st.blend[blend.target], &blend, sizeof blend) != 0) {
                        g_st.blend[blend.target] = blend;
                        changed = 1;
                    }
                }
                break;
            }
            case 1: if (h.size - 8 >= 4 + sizeof(color_st) && memcmp(&g_st.color, b->bytes, sizeof g_st.color) != 0) { memcpy(&g_st.color, b->bytes, sizeof g_st.color); changed = 1; } break;
            case 2: if (h.size - 8 >= 4 + sizeof(chmask_st) && memcmp(&g_st.chmask, b->bytes, sizeof g_st.chmask) != 0) { memcpy(&g_st.chmask, b->bytes, sizeof g_st.chmask); changed = 1; } break;
            case 3: if (h.size - 8 >= 4 + sizeof(ms_st) && memcmp(&g_st.ms, b->bytes, sizeof g_st.ms) != 0) { memcpy(&g_st.ms, b->bytes, sizeof g_st.ms); changed = 1; } break;
            case 4: if (h.size - 8 >= 4 + sizeof(poly_st) && memcmp(&g_st.poly, b->bytes, sizeof g_st.poly) != 0) { memcpy(&g_st.poly, b->bytes, sizeof g_st.poly); changed = 1; } break;
            case 5: if (h.size - 8 >= 4 + sizeof(ds_st) && memcmp(&g_st.ds, b->bytes, sizeof g_st.ds) != 0) { memcpy(&g_st.ds, b->bytes, sizeof g_st.ds); changed = 1; } break;
            }
            if (changed) g_state_dirty = 1;
            break;
        }
        case OP_FENCE_SYNC: { sync_t *s; memcpy(&s, a, 8); s->fence = g_logical_fence + 1; s->fenced = 1; break; }
        case OP_CLEAR_COLOR: {
            const p_clear_color *c = (const p_clear_color *)a;
            if (!g_rc_skip && c->index >= 0 && c->index < g_rt.n && g_rt.color[c->index]) {
                clear_color_record(c);
            }
            break;
        }
        case OP_COPY_B2T: copy_b2t((const p_copy_b2t *)a, h.size); break;
        case OP_COPY_T2B: copy_t2b((const p_copy_b2t *)a, h.size); break;
        case OP_COPY_T2T: copy_t2t((const p_copy_t2t *)a); break;
        case OP_CLEAR_TEX: clear_tex_record((const p_clear_tex *)a); break;
        case OP_CLEAR_DS: {
            if (g_rc_skip) break;
            const p_clear_ds *c = (const p_clear_ds *)a;
            if (!g_rt.depth) break;
            tex_ent *e = tex_ensure(g_rt.depth);
            if (!e) break;
            VkImageAspectFlags clear_aspects = 0;
            if (c->depth_mask && (e->aspect & VK_IMAGE_ASPECT_DEPTH_BIT))
                clear_aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
            uint32_t stencil_mask = (uint32_t)c->stencil_mask & 0xff;
            if (stencil_mask && !(e->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) {
                static int warned_depth_only_stencil_clear;
                if (!warned_depth_only_stencil_clear++)
                    LOG("[nvn/vk] NVN stencil clear on a depth-only attachment has no stencil plane; applying any requested depth clear");
                stencil_mask = 0;
            }
            int partial_stencil = stencil_mask && stencil_mask != 0xff;
            if (stencil_mask) clear_aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
            if (!clear_aspects) break;
            g_dclr_calls++;
            uint32_t mip = g_rt.has_dview && g_rt.dview.set_levels ? g_rt.dview.base_level : 0;
            uint32_t base_layer = g_rt.has_dview && g_rt.dview.set_layers ? g_rt.dview.min_layer : 0;
            uint32_t layer_count = g_rt.has_dview && g_rt.dview.set_layers ? g_rt.dview.nlayers : e->layers;
            if (mip >= e->levels || base_layer >= e->layers || !layer_count || layer_count > e->layers - base_layer) {
                LOG("[RED] [nvn/vk] depth/stencil clear attachment view is out of range"); break;
            }
            uint32_t width = (uint32_t)g_rt.depth->d.width >> mip;
            uint32_t height = (uint32_t)g_rt.depth->d.height >> mip;
            if (!width) width = 1;
            if (!height) height = 1;
            int64_t x0 = g_st.has_scissor ? g_st.sc_x : 0;
            int64_t y0 = g_st.has_scissor ? g_st.sc_y : 0;
            int64_t x1 = g_st.has_scissor ? x0 + g_st.sc_w : width;
            int64_t y1 = g_st.has_scissor ? y0 + g_st.sc_h : height;
            if (g_st.has_scissor && (g_st.sc_w < 0 || g_st.sc_h < 0)) {
                LOG("[RED] [nvn/vk] depth/stencil clear has a negative scissor extent"); break;
            }
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > width) x1 = width;
            if (y1 > height) y1 = height;
            if (x1 <= x0 || y1 <= y0) break;
            defer_flush_for(e);
            if (defer_clear_enabled() && !partial_stencil &&
                g_rt.depth->d.target != NVN_TEXTURE_TARGET_3D &&
                x0 == 0 && y0 == 0 && x1 == width && y1 == height &&
                mip == 0 && e->samples == 1 &&
                clear_aspects == e->aspect && !linear_tex_cpu_visible(e)) {
                float depth = c->depth;
                if (!(depth >= 0.0f)) depth = 0.0f;
                else if (depth > 1.0f) depth = 1.0f;
                VkClearValue v = {0};
                v.depthStencil = (VkClearDepthStencilValue){depth, (uint32_t)c->stencil & 0xff};
                defer_push(e, g_rt.depth, mip, base_layer, layer_count, clear_aspects, e->fmt, 1, &v);
                e->gpu_dirty = 1; e->wgen++;
                break;
            }
            VkCommandBuffer cb = rp_cb();
            if (!cb) break;
            nvkd_rp_close(RP_CLOSE_CLEAR);   // a clear records outside any open render pass
            float depth = c->depth;
            if (!(depth >= 0.0f)) depth = 0.0f;
            else if (depth > 1.0f) depth = 1.0f;
            if (g_draw_at_enabled && g_draw_at == g_present_count)
                LOG("[nvn/vk] clear-ds serial %llx ent %d img %p layers %u fmt %#x depth %.9g dmask %u smask %#x base_layer %u layers %u mip %u rect %lld,%lld %lldx%lld scissor %d texdepth %u",
                    (unsigned long long)g_rt.depth->serial, e->index, (void*)e->img, e->layers, g_rt.depth->d.format, depth, c->depth_mask, stencil_mask,
                    base_layer, layer_count, mip, (long long)x0, (long long)y0, (long long)(x1 - x0), (long long)(y1 - y0), g_st.has_scissor, g_rt.depth->d.depth);
            VkClearDepthStencilValue v = {depth, (uint32_t)c->stencil & 0xff};
            VkImageSubresourceRange range = {clear_aspects, mip, 1, base_layer, layer_count};
            int is_3d = g_rt.depth->d.target == NVN_TEXTURE_TARGET_3D;
            uint32_t slice_count = is_3d ? (uint32_t)g_rt.depth->d.depth >> mip : 1;
            if (!slice_count) slice_count = 1;
            int rectangular_clear = x0 != 0 || y0 != 0 || x1 != width || y1 != height;
            // Honeykrisp's transfer clear path can call a missing format
            // clear callback for depth/stencil images. Attachment clears have
            // the same NVN semantics for 2D, array and cube targets, and also
            // preserve the exact rectangle when a scissor is active. Keep the
            // transfer path for full 3D clears, which do not need a 2D view.
            // A partial stencil-bit mask needs the triangle: a Vulkan attachment
            // clear writes all eight bits. It also needs a 2D view for 3D
            // targets, like a scissored clear.
            int attachment_clear = partial_stencil || !is_3d || rectangular_clear;
            if (attachment_clear) {
                if (!e->can_attach) {
                    static int warned;
                    if (!warned++) LOG("[RED] [nvn/vk] depth/stencil clear target format %d cannot be a render target on this device", g_rt.depth->d.format);
                    rp_done(cb); break;
                }
                if (is_3d && !g_vk.caps.image_2d_view_of_3d) {
                    rp_done(cb);
                    LOG("[RED] [nvn/vk] partial depth/stencil 3D clear requires image2DViewOf3D"); break;
                }
                VkRenderPass rp = rp_get(0, NULL, e->fmt, e->samples);
                if (!rp) {
                    rp_done(cb);
                    LOG("[RED] [nvn/vk] could not create depth/stencil clear render pass"); break;
                }
                VkPipeline tri = VK_NULL_HANDLE;
                if (partial_stencil) {
                    clr_key k = {0};
                    k.depth = e->fmt; k.samples = e->samples; k.stencil_mask = stencil_mask;
                    k.has_depth = (clear_aspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
                    k.depth_write = k.has_depth;
                    tri = clear_pipeline(&k, rp);
                    if (!tri) {
                        rp_done(cb);
                        LOG("[RED] [nvn/vk] partial stencil clear has no clear-triangle pipeline"); break;
                    }
                }
                VkImageMemoryBarrier b = {0};
                b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                b.oldLayout = e->layout; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = e->img; b.subresourceRange = tex_subresources(e);
                b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
                b.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, e, &b);
                uint32_t slices = is_3d ? slice_count : (partial_stencil ? layer_count : 1);
                int clear_ok = 1;
                // Clear-only passes draw no counted geometry (partial stencil
                // clears issue a clear triangle), so they stay outside the
                // samples-passed query.
                sample_end_active();
                for (uint32_t slice = 0; slice < slices; slice++) {
                    // A partial stencil mask is drawn as a triangle, which
                    // reaches only layer 0 of a layered framebuffer: use one
                    // single-layer pass per array layer.
                    uint32_t vlayers = is_3d ? 1 : (partial_stencil ? 1 : layer_count);
                    uint32_t vbase = is_3d ? slice : (partial_stencil ? base_layer + slice : base_layer);
                    VkImageViewCreateInfo vi = {0};
                    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO; vi.image = e->img;
                    vi.viewType = vlayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
                    vi.format = e->fmt;
                    vi.subresourceRange = (VkImageSubresourceRange){e->aspect, mip, 1,
                        vbase, vlayers};
                    VkImageView iv = VK_NULL_HANDLE;
                    if (vkCreateImageView(g_vk.device, &vi, NULL, &iv) != VK_SUCCESS) {
                        LOG("[RED] [nvn/vk] could not create depth/stencil clear image view");
                        clear_ok = 0; break;
                    }
                    VkFramebuffer fb = VK_NULL_HANDLE;
                    VkFramebufferCreateInfo fi = {0};
                    fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO; fi.renderPass = rp;
                    fi.attachmentCount = 1; fi.pAttachments = &iv; fi.width = width; fi.height = height;
                    fi.layers = vlayers;
                    if (vkCreateFramebuffer(g_vk.device, &fi, NULL, &fb) != VK_SUCCESS) {
                        sub_free_iv(iv);
                        LOG("[RED] [nvn/vk] could not create depth/stencil clear framebuffer");
                        clear_ok = 0; break;
                    }
                    VkRenderPassBeginInfo bi = {0};
                    bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO; bi.renderPass = rp; bi.framebuffer = fb;
                    bi.renderArea = (VkRect2D){{0, 0}, {width, height}};
                    atomic_fetch_add_explicit(&g_stat_passes, 1, memory_order_relaxed);
                    vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
                    prof_pass_aux(3, width, height);
                    if (partial_stencil) {
                        const uint32_t bits[4] = {0};
                        clear_tri_draw(cb, tri, width, height, (int32_t)x0, (int32_t)y0,
                                       (uint32_t)(x1 - x0), (uint32_t)(y1 - y0), bits, depth,
                                       (uint32_t)c->stencil & 0xff);
                    } else {
                        VkClearAttachment ca = {0}; ca.aspectMask = clear_aspects; ca.clearValue.depthStencil = v;
                        VkClearRect cr = {{{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}},
                            0, vlayers};
                        vkCmdClearAttachments(cb, 1, &ca, 1, &cr);
                    }
                    vkCmdEndRenderPass(cb);
                    sub_free_fb(fb); sub_free_iv(iv);
                }
                if (!clear_ok) { rp_done(cb); break; }
                e->layout = VK_IMAGE_LAYOUT_GENERAL;
            } else {
                VkImageMemoryBarrier b = {0};
                b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                b.oldLayout = e->layout; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = e->img; b.subresourceRange = tex_subresources(e);
                b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, e, &b);
                vkCmdClearDepthStencilImage(cb, e->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
                b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                b.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                tex_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, e, &b);
                e->layout = VK_IMAGE_LAYOUT_GENERAL;
            }
            rp_done(cb);
            e->gpu_dirty = 1; e->wgen++;
            break;
        }
        case OP_BARRIER: {
            int32_t bits = 0;
            if (h.size >= sizeof(op_hdr) + sizeof bits) memcpy(&bits, a, sizeof bits);
            nvkd_barrier(bits);
            break;
        }
        case OP_DRAW: {
            p_draw dt; const p_draw *d = draw_rec(a, h.size, &dt);
            if (g_rc_skip) break;
#ifdef NXNATIVE_TEST_SHADERS
            if (nx_env_bool("NX_VK_TEST_SHADERS", 0) && d->count > 0 && g_rt.n > 0 && g_rt.color[0] && g_vbuf_addr) {
                render_triangle(g_rt.color[0]);
                break;
            }
#endif
            if (g_debug) LOG("[nvn/vk] OP_DRAW prim %d first %d count %d instances %d vertex program %p rt %d", d->prim, d->first, d->count, d->instances, (void *)g_bound_stage[0], g_rt.n);
            if (g_bound_stage[0]) nvkd_draw_common(g_bound_stage, 0, d, NULL);
            else warn_once(&g_draw_warned, "NVN draw without a bound vertex program");
            break;
        }
        case OP_DRAW_IDX: {
            if (g_rc_skip) break;
            p_draw_idx dt; const p_draw_idx *d = draw_idx_rec(a, h.size, &dt);
            if (g_bound_stage[0]) nvkd_draw_common(g_bound_stage, 1, NULL, d);
            else warn_once(&g_draw_warned, "NVN indexed draw without a bound vertex program");
            break;
        }
        case OP_DRAW_TEX: if (!g_rc_skip) draw_tex_record((const p_draw_tex *)a); break;
        case OP_MULTI_DRAW: if (!g_rc_skip) nvkd_multi_draw((const p_multi_draw *)a); break;
        case OP_TF_BIND: case OP_TF_STATE: warn_once(&g_draw_warned, "NVN transform feedback"); break;
        case OP_WAIT_EVENT: case OP_WAIT_SYNC: warn_once(&g_draw_warned, "NVN wait record inside a command segment (waits cut segments and are enforced by the queue worker)"); break;
        case OP_RENDER_COND: nvn_render_condition((const p_render_cond *)a); break;
        case OP_DLSS: warn_once(&g_draw_warned, "NVN DLSS evaluation"); break;
        case OP_DISPATCH: {
            const p_dispatch *d = (const p_dispatch *)a;
            if (g_bound_stage[5]) { nvkd_dispatch(d); bufsnap_after(g_bound_stage[5]); }
            else warn_once(&g_dispatch_warned, "NVN compute dispatch without a bound program");
            break;
        }
        case OP_RT_DISPATCH: rt_dispatch_validate((const p_rt_dispatch *)a); break;
        default: break;
        }
        if (prof) { g_op_ns[h.op] += nx_monotonic_ns() - t0; g_op_n[h.op]++; }
        p += h.size;
    }
}

// Diagnostics: real values where the backend has them, zero/empty otherwise.
uint32_t mtl_present_qos(void) { return 0; }
int mtl_fps_target(void) {
    const char *e = nx_env("DM_FPS");
    if (e) { int v = atoi(e); if (v == 30 || v == 60) return v; }
    return 60;
}
double mtl_gpu_ms(uint64_t f) { (void)f; return 0; }
int mtl_gpu_span(uint64_t f, uint64_t *t0, uint64_t *t1) { (void)f; if (t0) *t0 = 0; if (t1) *t1 = 0; return 0; }
void mtl_set_frame(uint64_t f) { (void)f; }
void mtl_set_depth_zero(int on) {
    if (g_st.depth_zero != (on != 0) && g_npvk > 0)
        LOG("[RED] [nvn/vk] the depth mode changed after programs were loaded; the new mode applies to programs loaded from now on");
    g_st.depth_zero = on != 0;
}
void mtl_set_origin_lower_left(int on) { g_origin_ll = on != 0; }
// A queue's raster flip is captured when it is initialized; it can differ from
// the device's current window origin, so it must not be folded into the latter
// (the same distinction as the Metal host's queue_t.origin_ll).
void mtl_set_queue_origin_lower_left(int on) { g_queue_origin_ll = on != 0; }
void mtl_ub_present(double iv_ms) { (void)iv_ms; }
void mtl_ab_gpu(uint64_t f, double gpu_ms, double frame_ms) { (void)f; (void)gpu_ms; (void)frame_ms; }
// Cumulative replays, as the Metal host reports them: the periodic frame
// report subtracts the previous sample.
void mtl_stats(uint64_t *passes, uint64_t *draws) {
    if (passes) *passes = atomic_load_explicit(&g_stat_passes, memory_order_relaxed);
    if (draws) *draws = atomic_load_explicit(&g_stat_draws, memory_order_relaxed);
}
void mtl_args_stats(uint64_t *enc, uint64_t *reuse, uint64_t *patch) { if (enc) *enc = 0; if (reuse) *reuse = 0; if (patch) *patch = 0; }
void mtl_use_stats(uint64_t *call, uint64_t *skip) { if (call) *call = 0; if (skip) *skip = 0; }
uint64_t mtl_drawable_ns_take(void) { return 0; }
void mtl_bw(uint64_t *load, uint64_t *store, uint64_t *full_rw) { if (load) *load = 0; if (store) *store = 0; if (full_rw) *full_rw = 0; }
uint64_t mtl_udc_saved_bytes(void) { return 0; }
void mtl_vbuf_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d, uint64_t *e, uint64_t *f) { if (a) *a = 0; if (b) *b = 0; if (c) *c = 0; if (d) *d = 0; if (e) *e = 0; if (f) *f = 0; }
void mtl_pkg_stats(uint64_t *a, uint64_t *b) { if (a) *a = 0; if (b) *b = 0; }
unsigned mtl_cpu_tex_count(void) { return 0; }
uint64_t mtl_pkg_edge_skips(void) { return 0; }
uint64_t mtl_pkg_miss(void) { return 0; }
uint64_t mtl_upload_ns_take(void) { return 0; }
uint64_t mtl_upload_gpu_ns_take(void) { return 0; }
uint64_t mtl_upload_bytes(void) { return 0; }
void mtl_create_stats(uint64_t *lib, uint64_t *pso) {
    if (lib) *lib = 0;
    if (pso) *pso = atomic_load_explicit(&g_pipe_create_count, memory_order_relaxed);
}
void mtl_create_ns(uint64_t *lib_ns, uint64_t *pso_ns) {
    if (lib_ns) *lib_ns = 0;
    if (pso_ns) *pso_ns = atomic_load_explicit(&g_pipe_create_ns, memory_order_relaxed);
}
void mtl_res_stats(char *out, size_t n) { if (out && n) out[0] = 0; }
void mtl_barrier_stats(uint64_t *skip, uint64_t *full) {
    if (skip) *skip = atomic_load_explicit(&g_vk_barriers_skip, memory_order_relaxed);
    if (full) *full = atomic_load_explicit(&g_vk_barriers, memory_order_relaxed);
}
void mtl_dispatch_barrier_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) { if (a) *a = 0; if (b) *b = 0; if (c) *c = 0; if (d) *d = 0; }
uint64_t mtl_cut_count(void) { return 0; }
uint64_t mtl_copy_cut_count(void) { return 0; }
uint64_t mtl_blit_splits(void) { return 0; }
void mtl_ubd_stats(uint64_t *a, uint64_t *b) { if (a) *a = 0; if (b) *b = 0; }
void mtl_ubp_stats(uint64_t *a, uint64_t *b, uint64_t *c) { if (a) *a = 0; if (b) *b = 0; if (c) *c = 0; }
void mtl_ubp_why(uint64_t w[6]) { for (int i = 0; i < 6; i++) w[i] = 0; }
void mtl_lc_stats(uint64_t *a, uint64_t *b) { if (a) *a = 0; if (b) *b = 0; }
void mtl_sm_stats(uint64_t *a, uint64_t *b, uint64_t *c) { if (a) *a = 0; if (b) *b = 0; if (c) *c = 0; }
void mtl_cshoist_stats(uint64_t *a, uint64_t *b, uint64_t c[8]) { if (a) *a = 0; if (b) *b = 0; for (int i = 0; i < 8; i++) c[i] = 0; }
void mtl_geohoist_stats(uint64_t *a, uint64_t *b, uint64_t c[6]) { if (a) *a = 0; if (b) *b = 0; for (int i = 0; i < 6; i++) c[i] = 0; }
void mtl_geomesh_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d, uint64_t e[5]) { if (a) *a = 0; if (b) *b = 0; if (c) *c = 0; if (d) *d = 0; for (int i = 0; i < 5; i++) e[i] = 0; }
uint64_t mtl_geocomp_stats(char *out, size_t n) { if (out && n) out[0] = 0; return 0; }
void mtl_fb_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) { if (a) *a = 0; if (b) *b = 0; if (c) *c = 0; if (d) *d = 0; }
void mtl_pool_stats(uint64_t s[6]) { for (int i = 0; i < 6; i++) s[i] = 0; }
void mtl_gsb_stats(uint64_t *a, uint64_t *b) { if (a) *a = 0; if (b) *b = 0; }
void mtl_tf_stats(uint64_t v[4]) { for (int i = 0; i < 4; i++) v[i] = 0; }
void mtl_hybrid_stats(uint64_t *a, uint64_t *b, uint64_t *c) { if (a) *a = 0; if (b) *b = 0; if (c) *c = 0; }
void mtl_mem_stat(unsigned long long frame, unsigned long long mb) { (void)frame; (void)mb; }
void mtl_pso_line(char *out, size_t n) { if (out && n) out[0] = 0; }
int mtl_probe_ramp_on(void) { return 0; }
int mtl_warm_wait(int timeout_ms) { (void)timeout_ms; return 0; }
int mtl_link_active(void) { return 0; }
int mtl_link_wait_tick(int vsyncs, uint64_t timeout_ns) { (void)vsyncs; (void)timeout_ns; return 0; }
int mtl_link_wait_ticks(int ticks, uint64_t timeout_ns) { (void)ticks; (void)timeout_ns; return 0; }
uint64_t mtl_link_drain_take_ns(void) { return 0; }
int mtl_link_rate(void) { return 60; }
void mtl_link_mode_set(int mode) { (void)mode; }
double mtl_presented_time(uint64_t n) { (void)n; return -1; }
int mtl_link_tick(uint64_t n, double *target, double *lead_ms, int *ticks, double *gap_ms) { (void)n; if (target) *target = 0; if (lead_ms) *lead_ms = 0; if (ticks) *ticks = 0; if (gap_ms) *gap_ms = 0; return 0; }
int mtl_link_stalled(void) { return 0; }
int mtl_snap_on(void) { return 0; }
uint64_t mtl_snap_acquire_wait(void) { return 0; }
uint64_t mtl_present_screen_wait(double period) { (void)period; return 0; }
void mtl_present_recorded(uint64_t frame) { (void)frame; }
int mtl_link_wait_vsync(uint64_t *seen, uint64_t timeout_ns) { (void)timeout_ns; if (seen) *seen = 0; return 0; }
void mtl_alloc_stats(uint64_t *a, uint64_t *b, int *c) { if (a) *a = 0; if (b) *b = 0; if (c) *c = 0; }
void xv_test_counts(int *dc, int *viol) { if (dc) *dc = 0; if (viol) *viol = 0; }
uint64_t mtl_mtl_unused(void) { return 0; }

// Capture hooks are diagnostics; the capture writer is not part of this build.
void nvn_cap_submit(int n, const uint64_t *handles) { (void)n; (void)handles; }
void nvn_cap_present(const tex_t *t, const int crop[4]) { (void)t; (void)crop; }
void nvn_cap_queue(uint64_t serial, int waits) { (void)serial; (void)waits; }

uint64_t mach_absolute_time(void) { return nx_monotonic_ns(); }

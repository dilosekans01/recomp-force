/* Vulkan PICA200 renderer. Vertices are shaded on the CPU (pica_sw.c, worker pool); clipping, rasterization,
 * texturing, lighting, TEV, alpha/depth test and blending run on the GPU (shaders/pica.frag mirrors pica_sw.c).
 *
 * By default the guest vertex shader also runs on the GPU (shaders/pica_vs.vert interprets its bytecode; the CPU
 * only fetches attributes); PWR_VK_CPU_VS=1 uses the CPU interpreter's results instead (reference for A/B checks).
 *
 * Guest memory stays authoritative, because the game reads render targets back (DisplayTransfer to the LCD
 * framebuffers, TextureCopy, sampling a target as a texture):
 *   - draws are recorded as DrawRec and replayed grouped by color target ("seal"), because the game interleaves
 *     draws to its two eye targets and a render pass per switch cost ~27 ms of GPU time per frame. Order per target
 *     is kept; a segment is sealed early when a draw samples a target drawn in it, or when two color targets would
 *     share a depth buffer (their interleaving matters then);
 *   - a batch is one submission holding any number of render passes; it ends at the end of a command list, or
 *     early when a draw samples a texture overlapping a color target drawn in this batch. Ending it: record the
 *     download of every color target drawn in it and submit, without waiting (three batch sets in turn, each with its
 *     own command buffers, rings and fence). A target's newest download is converted back into the tiled guest
 *     framebuffer only when something reads its guest bytes (wb_complete: a GX command over them, a texture or another
 *     target there, the VBlank tick, a save state) or its set comes round again (2026-11-02: waiting for the GPU after
 *     every command list kept 144 FPS at ~120);
 *   - a target is uploaded from guest memory at the start of a batch only when the guest bytes changed since we last
 *     synced them (64-bit hash), e.g. after a MemoryFill clear. Depth is not written back (games here don't read it);
 *     its image stays authoritative until the guest bytes change;
 *   - textures are decoded to RGBA8 on the CPU and cached by (address, size, format), re-checked by hash once per
 *     command list. A texture whose bytes change after it was used in the current batch gets a new image.
 * Fog (mode 5) and stencil (D24S8) as in pica_sw.c. Not yet: gas, procedural textures, cube/shadow/projected textures, logic ops. */
#include "pica_int.h"
#include "rf/rf.h"
#include <vulkan/vulkan.h>
#include "vk_push.h"
#include "vk_rp.h"
#include "vk_wait.h"
#include "vk_diag.h"
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stddef.h>
#include <pthread.h>
#include <stdatomic.h>
#ifdef __APPLE__
#include <sys/sysctl.h>   /* pipe_threads: the performance cores */
#endif

#define R(i) pica_regs[i]
VkShaderModule pica_vsgen_module(VkDevice dev);   /* pica_vsgen.c */
/* Presenting with OpenGL (video_gl.c), the PICA renderer is pica_gl.c's: the public functions below forward to it */
#ifdef RF_OPENGL
#include "pica_gl.h"
#define GL_FWD(value) do { if (pica_gl_on()) return value; } while (0)
#define GL_FWD_VOID(call) do { if (pica_gl_on()) { call; return; } } while (0)
#else
#define GL_FWD(value) ((void)0)
#define GL_FWD_VOID(call) ((void)0)
#endif

int video_vk(VkPhysicalDevice *p, VkDevice *d, VkQueue *q, uint32_t *family);
void video_queue_lock(void);
void video_queue_unlock(void);
VkResult video_queue_submit(uint32_t n, const VkCommandBuffer *cbs, VkFence fence);   /* never waits for presenting (video.c) */
int video_fence_kept(VkFence fence);
void video_fence_submitted(VkFence fence);

static const uint32_t vert_spv[] =
#include "pica.vert.inc"
;
static const uint32_t vs_spv[] =
#include "pica_vs.vert.inc"
;
static const uint32_t frag_spv[] =
#include "pica.frag.inc"
;
static const uint32_t frag_nd_spv[] =   /* same shader without the gl_FragDepth write */
#include "pica_nd.frag.inc"
;
/* the same for the Vulkan 1.1 mode (vk_rp.h: SPIR-V 1.3, discard as such) */
static const uint32_t vert_spv11[] =
#include "pica.vert.11.inc"
;
static const uint32_t vs_spv11[] =
#include "pica_vs.vert.11.inc"
;
static const uint32_t frag_spv11[] =
#include "pica.frag.11.inc"
;
static const uint32_t frag_nd_spv11[] =
#include "pica_nd.frag.11.inc"
;
static const uint32_t frag_simple_spv[] =   /* PWR_VK_DBG=simplefs, in both modes (SPIR-V 1.3) */
#include "pica_simple.frag.inc"
;
/* GPU-cost tests, PWR_VK_DBG (the picture is wrong; the log's GPU times say what the left-out part cost, #37):
   scissor: a 1x1 scissor (no pixels), nodraw: state and descriptors only, half: every second draw, simplefs: a fragment
   shader that only passes the vertex color on (the pixels without pica.frag's shading), nolight: no fragment
   lighting, notex: no texture units (in the specialized pipelines: the generic ones, used while those compile, as ever),
   nofragdepth: no gl_FragDepth write (the world's W-buffered depth is then wrong: what losing the depth test before the
   shader costs; on a Ryzen's integrated Radeon at 4x, 4.2 of 18.4 ms a frame) */
enum { DBG_NONE, DBG_SCISSOR, DBG_NODRAW, DBG_HALF, DBG_SIMPLEFS, DBG_NOLIGHT, DBG_NOTEX, DBG_NOFRAGDEPTH };
static int vk_dbg;
/* the lighting setup in the pipeline key (pica_sc_light), else read from the registers (SC_LNUM bit 31): pica_vk_init */
static int light_spec = 1;

static VkPhysicalDevice phys; static VkDevice dev; static VkQueue queue; static uint32_t qfam;
/* This thread's fences, whose submission video.c may still hold (video_queue_submit): a wait has it submitted first, a
   status counts it as not done, so no fence is used here while the main thread submits it. */
static VkResult gx_fence_wait(VkFence *fence) { video_fence_submitted(*fence); return vk_wait_fences(dev, 1, fence); }
static int gx_fence_done(VkFence fence) { return !video_fence_kept(fence) && vkGetFenceStatus(dev, fence) == VK_SUCCESS; }
static VkCommandPool cpool; static VkCommandBuffer cb_up, cb_draw; static VkFence fence;
/* a batch is submitted in parts (see kick()): each part has its own upload and draw command buffers */
#define MAX_PARTS 32
static VkCommandBuffer cb_part[MAX_PARTS][2]; static int part;
static VkDescriptorSetLayout dsl; static VkPipelineLayout playout; static VkShaderModule vs_mod, vsi_mod, fs_mod, fs_nd_mod;
static int gpu_vs = 1;
/* Two things Azahar does on phones' drivers (init):
   static_ds: the depth, stencil and culling state baked into the pipelines (the pipeline key's ds), not set as Vulkan
   1.3's extended dynamic state, which Azahar leaves off on ARM's and Qualcomm's drivers as broken (vk_instance.cpp).
   On in the Vulkan 1.1 mode (its render passes need it anyway) and on ARM's driver (#52: Mali-G57, black screen).
   PWR_VK_STATIC_DS=1 or 0 forces it either way (A/B, e.g. on Adreno).
   no_interp: a draw whose translated vertex shader (pica_vsgen.c) or its pipeline is not ready yet is shaded on the
   CPU, not by the vertex-shader interpreter on the GPU (pica_vs.vert: a 65,536-step loop over dynamically indexed
   register arrays, a shader old Adreno compilers choke on: #53, an Adreno 640 crashing at the first new draws). Azahar
   has no GPU interpreter at all. On Android; PWR_VK_GPU_INTERP=1 or 0 forces it either way. */
extern int g_vk_driver_id;   /* video.c */
static int static_ds, no_interp;
/* The depth targets' format (init): D32_SFLOAT_S8_UINT where the GPU has it, else D24_UNORM_S8_UINT (Adreno 6xx has
   only that one with stencil, and Azahar uses it there), else D32_SFLOAT without the stencil test. Up to 2.0.8 a GPU
   without D32S8 went straight to D32_SFLOAT: #53, an Adreno 640 (Vulkan 1.1 mode) crashed in vkCreateFramebuffer at the
   first pass with such a depth attachment, and the game's stencil test was off there. depth_d24: the depth aspect's
   bytes are 24-bit unsigned in 32 (the top byte unused), not a float (surf_upload_, surf_detile). */
static VkFormat depth_format;
static int has_stencil, depth_d24; static VkImageAspectFlags ds_aspect;
static int depth_blit;   /* the depth format can be blitted: a depth target is written back from a 1x copy (nearest) */
static int state = -1;   /* -1 unknown, 0 off, 1 on */
static int vtrace;       /* PWR_VK_TRACE=1: log target uploads and fills */
static int q_res = 1, q_aniso = 1;   /* video.c settings: 3D internal resolution, anisotropic filtering (1 = off) */
static int cur_scale = 1;            /* render targets are cur_scale times their guest size (q_res, applied between batches) */
#define NSCAN_CB 4   /* scan-out copies (below), two a frame (top and bottom screen): each its command buffer and fence in turn */
static VkCommandBuffer cb_scans[NSCAN_CB]; static VkFence scan_fences[NSCAN_CB]; static int scan_used[NSCAN_CB], scan_next;

/* ---------------- memory ---------------- */
static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}
typedef struct { VkBuffer buf; VkDeviceMemory mem; uint8_t *ptr; VkDeviceSize size, used; } Ring;
static int ring_init(Ring *r, VkDeviceSize size, VkBufferUsageFlags usage, int cached) {
    memset(r, 0, sizeof *r);
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage };
    if (vkCreateBuffer(dev, &bi, NULL, &r->buf)) return -1;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, r->buf, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    /* CPU reads (downloads) need cached memory: reads from write-combined memory are very slow */
    if (cached) { uint32_t t = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT); if (t != UINT32_MAX) ai.memoryTypeIndex = t; }
    if (vkAllocateMemory(dev, &ai, NULL, &r->mem) || vkBindBufferMemory(dev, r->buf, r->mem, 0)) return -1;
    if (vkMapMemory(dev, r->mem, 0, size, 0, (void **)&r->ptr)) return -1;
    r->size = size; r->used = 0; return 0;
}
static void ring_free(Ring *r) {   /* (also a ring_init that failed part of the way) */
    if (r->ptr) vkUnmapMemory(dev, r->mem);
    if (r->buf) vkDestroyBuffer(dev, r->buf, NULL);
    if (r->mem) vkFreeMemory(dev, r->mem, NULL);
    memset(r, 0, sizeof *r);
}
/* A set's download ring at internal resolution S: 8 MB (color targets come down at 1x, depth too where its format can
   be blitted), plus room for two depth targets (400x240, 4 + 1 bytes a pixel) at S where it cannot: 104 MB at 10x.
   Sized for the resolution in use (rescale makes them again), not for 10x from the start: on a phone, where the GPU's
   memory is the device's, twelve sets of 104 MB took 1.2 GB before the game drew anything (#66: a phone with 12 GB ran
   out of memory and froze). */
static VkDeviceSize dl_size(int S) { return (8u << 20) + (depth_blit ? 0 : (VkDeviceSize)2 * 400 * 240 * 5 * (VkDeviceSize)(S * S)); }
/* space in a ring for this batch, or UINT64_MAX when full (caller flushes and retries) */
static VkDeviceSize ring_alloc(Ring *r, VkDeviceSize n, VkDeviceSize align) {
    VkDeviceSize o = (r->used + align - 1) / align * align;
    if (o + n > r->size) return UINT64_MAX;
    r->used = o + n; return o;
}
static Ring vbuf, ibuf, ubuf, lbuf, upbuf, dlbuf, abuf, pbuf;   /* abuf: vertex attributes, pbuf: shader programs */
static Ring *const set_ring_ptr[8] = { &vbuf, &ibuf, &ubuf, &lbuf, &upbuf, &dlbuf, &abuf, &pbuf };

typedef struct { VkImage img; VkDeviceMemory mem; VkImageView view; VkDeviceSize bytes; } Img;
static int img_create_mip(Img *im, uint32_t w, uint32_t h, uint32_t levels, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
    VkImageCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
        .extent = { w, h, 1 }, .mipLevels = levels, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (vkCreateImage(dev, &ci, NULL, &im->img)) return -1;
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, im->img, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    if (vkAllocateMemory(dev, &ai, NULL, &im->mem) || vkBindImageMemory(dev, im->img, im->mem, 0)) return -1;
    im->bytes = mr.size;
    im->view = VK_NULL_HANDLE;   /* copies and blits only (the 1x read-back images): no view (it needs a view usage) */
    if (!(usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) return 0;
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt, .subresourceRange = { aspect, 0, levels, 0, 1 } };
    return vkCreateImageView(dev, &vi, NULL, &im->view) ? -1 : 0;
}
static int img_create(Img *im, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
    return img_create_mip(im, w, h, 1, fmt, usage, aspect);
}
/* Batch sets: a batch is submitted without waiting, so twelve sets of command buffers, rings and fences take turns (a
   frame is about 10 batches; with six, a GPU running behind for a moment held the GX worker up to 4 ms, a frame missed at
   144 FPS); a set is used again once its last batch has finished (set_next). The rings above are the current set's. */
#define NSETS 12
#define MAX_SBUF 64
typedef struct {
    VkCommandBuffer cb[MAX_PARTS][2]; VkFence fence; int in_flight;
    VkQueryPool qp;   /* the batch's GPU time (start, end), then each pass's (PQ_MAX at most), read when the set comes round again */
    uint8_t npq, pq_depth[64];   /* passes timed; whether each used its depth attachment */
    Ring rings[8];
    Img dead[512]; int ndead;   /* images let go while it was current: destroyed once its next batch has finished */
    VkBuffer dbuf[8]; VkDeviceMemory dmem[8]; int ndbuf;   /* one-off upload buffers (up_alloc), likewise */
    VkBuffer sbuf[MAX_SBUF]; VkDeviceMemory smem[MAX_SBUF]; int nsbuf;   /* texture packs' staging buffers (stage_make), likewise */
    VkPushArena push;   /* its draws' descriptor sets where the device has no push descriptors (vk_push.c), likewise */
} BatchSet;
static BatchSet sets[NSETS]; static int cur_set;
static unsigned set_uses[NSETS];   /* times each set became current (a read-back recorded in an earlier use is done) */
static void img_destroy(Img *im) {
    if (g_vk_rp) vk_rp_forget(im->view);   /* the Vulkan 1.1 mode's framebuffers made with it */
    vkDestroyImageView(dev, im->view, NULL); vkDestroyImage(dev, im->img, NULL); vkFreeMemory(dev, im->mem, NULL);
}
static void sets_idle(void);
static void img_retire(Img *im) {
    BatchSet *b = &sets[cur_set];
    if (b->ndead == 512) { if (vtrace) fprintf(stderr, "vk: 512 images retired in one batch: the GPU made idle\n"); sets_idle(); }
    b->dead[b->ndead++] = *im; memset(im, 0, sizeof *im);
}
static void set_free_dead(BatchSet *b) {
    for (int i = 0; i < b->ndead; i++) img_destroy(&b->dead[i]);
    b->ndead = 0;
    for (int i = 0; i < b->ndbuf; i++) { vkDestroyBuffer(dev, b->dbuf[i], NULL); vkFreeMemory(dev, b->dmem[i], NULL); }
    b->ndbuf = 0;
    for (int i = 0; i < b->nsbuf; i++) { vkDestroyBuffer(dev, b->sbuf[i], NULL); vkFreeMemory(dev, b->smem[i], NULL); }
    b->nsbuf = 0;
}

/* PWR_GX_STATS: where a command list's time goes (main.c prints it with the 2 s stats) */
unsigned long long g_prof_hash_ns, g_prof_wb_ns, g_prof_flush_ns, g_prof_draw_ns, g_prof_list_ns, g_prof_fence_ns, g_prof_tex_ns;
static int prof_on = -1;
uint64_t prof_ns(void) {
    if (prof_on < 0) prof_on = getenv("PWR_GX_STATS") != NULL;
    if (!prof_on) return 0;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
/* The same for the measurements every draw makes (GX thread only): on Windows the system's clock costs about 25 ns a
   look, some 2000 times a frame. The processor's own counter, its rate measured against that clock over the first 50 ms
   and more; the clock itself until then and elsewhere (Linux and Android read it without a system call). */
#if defined(_WIN32) && defined(__x86_64__)
#include <x86intrin.h>
static uint64_t prof_quick(void) {
    static uint64_t tsc0, ns0; static double rate;
    const uint64_t tsc = __rdtsc();
    if (rate > 0) return ns0 + (uint64_t)((double)(tsc - tsc0) * rate);
    const uint64_t ns = prof_ns();
    if (!tsc0) { tsc0 = tsc; ns0 = ns; }
    else if (ns - ns0 > 50000000 && tsc > tsc0) rate = (double)(ns - ns0) / (double)(tsc - tsc0);
    return ns;
}
#else
static uint64_t prof_quick(void) { return prof_ns(); }
#endif
static uint64_t hash_mem_(uint32_t addr, uint32_t size);
static uint64_t hash_mem(uint32_t addr, uint32_t size) { uint64_t t0 = prof_ns(), h = hash_mem_(addr, size); g_prof_hash_ns += prof_ns() - t0; return h; }
static uint64_t hash_mem_(uint32_t addr, uint32_t size) {
    /* four independent lanes: one multiply chain was latency-bound (~1.5 bytes per cycle), and every texture and
       target in use is hashed once per command list */
    uint64_t h[4] = { 0x9E3779B97F4A7C15ull ^ size, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull };
    const uint8_t *p = g_mem + addr;
    uint32_t i = 0;
    for (; i + 32 <= size; i += 32)
        for (int l = 0; l < 4; l++) { uint64_t v; memcpy(&v, p + i + 8 * l, 8); h[l] = (h[l] ^ v) * 0x100000001B3ull; h[l] ^= h[l] >> 29; }
    uint64_t r = h[0] ^ (h[1] * 0x9E3779B97F4A7C15ull) ^ (h[2] * 0xC2B2AE3D27D4EB4Full) ^ (h[3] * 0x165667B19E3779F9ull);
    for (; i < size; i++) r = (r ^ p[i]) * 0x100000001B3ull;
    return r;
}

/* ---------------- batch / command buffers ---------------- */
/* a call that can wait, as the GX thread's stage while it runs (gpu.h: the watchdog and the crash report) */
#define GX_WAIT(what, call) do { const char *was_ = stage_set(STAGE_GX, what); call; stage_set(STAGE_GX, was_); } while (0)
static int recording;
static uint32_t g_surf_seq;   /* Surf.draw_seq: what a target holds changed (a draw into it, an upload, a clear) */
static int st_valid;   /* the dynamic state of the open draw command buffer is known (cleared when it begins) */
static int seal_before_draw;   /* set by tex_get: this draw samples a target drawn in the open segment */
static uint32_t lut_uploaded_version = UINT32_MAX; static VkDeviceSize lut_off;   /* LUT copy in this batch's ring */
static uint32_t prog_uploaded_version = UINT32_MAX; static VkDeviceSize prog_off;  /* same for the vertex shader program */
unsigned long long g_vk_draws, g_vk_batches, g_vk_uploads, g_vk_tex_uploads, g_vk_passes, g_vk_gpu_us, g_vk_wait_us, g_vk_flush_us, g_vk_verts, g_vk_idx;
/* the GPU time of passes whose draws use their depth attachment (the scene), of the others (full-screen effects: their
   depth attachment neither loaded nor stored where the device can), and how many of those (main.c's 2 s line) */
unsigned long long g_vk_gpu_depth_us, g_vk_gpu_flat_us, g_vk_passes_flat;
#define PQ_MAX 48
extern int g_vk_attachment_none;   /* video.c: VK_ATTACHMENT_LOAD_OP_NONE and STORE_OP_NONE can be used */
/* one command list's costs, for the "slow list" report in pica_vk_flush (lists of 50 ms and more) */
static struct { double t0, pipe_ms, tex_ms, surf_ms, vs_ms; unsigned pipes, texs, surfs, vss; unsigned long long draws0, passes0; } bs;
static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6; }
static VkQueryPool qpool; static float ts_period;
static uint32_t batch_no, list_no = 1;   /* list_no: bumped at every flush; guest bytes are re-checked once per value */
static void barrier_all(VkCommandBuffer cb, VkPipelineStageFlags src, VkAccessFlags sa, VkPipelineStageFlags dst, VkAccessFlags da) {
    VkMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = sa, .dstAccessMask = da };
    vkCmdPipelineBarrier(cb, src, dst, 0, 1, &b, 0, NULL, 0, NULL);
}
static void to_general(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img, .subresourceRange = { aspect, 0, VK_REMAINING_MIP_LEVELS, 0, 1 } };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
static void begin_batch(void) {
    if (recording) return;
    vbuf.used = ibuf.used = ubuf.used = lbuf.used = upbuf.used = dlbuf.used = abuf.used = pbuf.used = 0;
    lut_uploaded_version = prog_uploaded_version = UINT32_MAX;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    part = 0; cb_up = cb_part[0][0]; cb_draw = cb_part[0][1];
    vkResetCommandBuffer(cb_up, 0); vkBeginCommandBuffer(cb_up, &bi);
    if (sets[cur_set].qp) { vkCmdResetQueryPool(cb_up, sets[cur_set].qp, 0, 2 + 2 * PQ_MAX); vkCmdWriteTimestamp(cb_up, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, sets[cur_set].qp, 0); }
    sets[cur_set].npq = 0;
    vkResetCommandBuffer(cb_draw, 0); vkBeginCommandBuffer(cb_draw, &bi);
    st_valid = 0;
    recording = 1; batch_no++;
    vk_mark(cb_up, VKM_UPLOAD, batch_no); vk_mark(cb_draw, VKM_BATCH, batch_no);   /* (vk_diag.h) */
    memset(&bs, 0, sizeof bs); bs.t0 = now_ms(); bs.draws0 = g_vk_draws; bs.passes0 = g_vk_passes;
}

/* ---------------- render targets ---------------- */
/* Downloads overtaken in part (2026-12-15): Federation Force reuses the top screen's scratch VRAM at 0x1F300000 (the
   scene's depth buffer, its copy of the scene, the glow's targets) all through a frame. A MemoryFill or TextureCopy over
   part of a target whose download had not landed yet made it land first: a wait for the GPU, most of a frame's (a Steam
   Deck spent 11 ms of each frame of a Blast Ball match in such waits). The 8x8 tiles they overwrite are noted on the
   download instead (on a copy's deferred bytes alike) and keep their newer bytes when it lands, which it does only when
   the rest is needed. sup: one bit a tile, in memory order. */
#define SUP_TILES 16384   /* (1024x1024 pixels: the largest PICA target) */
typedef struct { uint32_t addr, w, h; int fmt, depth; Img im; uint64_t hash; int synced; uint32_t dirty_batch, checked_list, last_batch, seg_id; void *seg_color; VkDeviceSize dl_off;
                 int pending_clear; uint8_t clear_px[4], clear_st; Img down; int sub; uint32_t use_seq, frame_last, frames, draw_seq;
                 int read_back;
                 uint32_t drawn_seq, alias_seq;   /* g_surf_seq at its last draw; the alias copy laid over it (alias_overlay) */
                 int wb_pending, wb_set; const uint8_t *wb_ptr; int wb_scale; int sup_any; uint8_t sup[SUP_TILES / 8];
                 uint32_t tile_seq; } Surf;   /* tile_seq: the newest tile copy laid over it (tile_overlay) */   /* wb_scale: a depth download's scale */   /* a download not yet in guest memory: in set wb_set's ring */   /* read_back: a depth target whose bytes the game copies (GX), written back too */   /* clear_px: RGBA8, or float depth; clear_st: stencil;
                                                                          down: guest-size copy for write-back when cur_scale > 1;
                                                                          sub: a depth window into a larger depth target (see depth_window);
                                                                          frames: game frames in a row it was drawn to, up to frame_last */
#define MAX_SURF 64
static Surf surfs[MAX_SURF]; static int nsurf;
static Surf *cur_c, *cur_d;

static const uint8_t mx[8] = { 0, 1, 4, 5, 16, 17, 20, 21 }, my[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
static inline uint32_t fb_off(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t bpp) {
    y = h - 1 - y;
    return (mx[x & 7] + my[y & 7] + (x & ~7u) * 8 + (y & ~7u) * w) * bpp;
}
static uint32_t surf_bpp(const Surf *s) {
    static const uint32_t cb[5] = { 4, 3, 2, 2, 2 }, db[4] = { 2, 3, 3, 4 };
    return s->depth ? db[s->fmt & 3] : cb[s->fmt < 5 ? s->fmt : 0];
}
static uint32_t surf_size(const Surf *s) { return s->w * s->h * surf_bpp(s); }

/* [start, end) noted on a download or copy at base (span bytes, tiles of tb bytes); 0 when it covers part of a tile (the
   rest of that tile is the download's: the caller lands it first) */
static int sup_off(void) { static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_OVERTAKE") != NULL; return off; }   /* A/B: as before */
static int sup_mark(uint8_t *bm, int *any, uint32_t base, uint32_t span, uint32_t tb, uint32_t start, uint32_t end) {
    if (sup_off()) return 0;
    if (start < base) start = base;
    if (end > base + span) end = base + span;
    if (start >= end) return 1;
    if (span % tb || (start - base) % tb || (end - base) % tb || span / tb > SUP_TILES) return 0;
    for (uint32_t t = (start - base) / tb; t < (end - base) / tb; t++) bm[t >> 3] |= (uint8_t)(1u << (t & 7));
    *any = 1;
    return 1;
}
static void sup_unmark(uint8_t *bm, int *any, uint32_t base, uint32_t span, uint32_t tb, uint32_t start, uint32_t end) {
    if (!*any) return;
    if (start < base) start = base;
    if (end > base + span) end = base + span;
    if (start >= end || span / tb > SUP_TILES) return;
    for (uint32_t t = (start - base + tb - 1) / tb; t < (end - base) / tb; t++) bm[t >> 3] &= (uint8_t)~(1u << (t & 7));
    *any = 0;
    for (uint32_t i = 0; i < (span / tb + 7) / 8 && !*any; i++) *any = bm[i] != 0;
}
static int sup_aligned(uint32_t base, uint32_t span, uint32_t tb, uint32_t start, uint32_t end) {
    if (sup_off()) return 0;
    if (start < base) start = base;
    if (end > base + span) end = base + span;
    return start >= end || (!(span % tb) && !((start - base) % tb) && !((end - base) % tb) && span / tb <= SUP_TILES);
}
/* every tile [start, end) touches noted (all = 1), or any of them (all = 0) */
static int sup_test(const uint8_t *bm, int any, uint32_t base, uint32_t span, uint32_t tb, uint32_t start, uint32_t end, int all) {
    if (!any || span / tb > SUP_TILES) return 0;
    if (start < base) start = base;
    if (end > base + span) end = base + span;
    if (start >= end) return all;
    for (uint32_t t = (start - base) / tb; t < (end - base + tb - 1) / tb; t++) if ((bm[t >> 3] >> (t & 7) & 1) != (uint32_t)all) return !all;
    return all;
}
/* the noted tiles' guest bytes put aside (back = 0) and back (1), around a download or copy landing */
static void sup_keep(const uint8_t *bm, uint32_t base, uint32_t span, uint32_t tb, int back) {
    static uint8_t *buf; static size_t cap;
    if (!back && cap < span) { uint8_t *n = realloc(buf, span); if (!n) return; buf = n; cap = span; }
    if (cap < span) return;
    size_t k = 0;
    for (uint32_t t = 0; t < span / tb; t++) if (bm[t >> 3] >> (t & 7) & 1) {
        if (back) memcpy(g_mem + base + t * tb, buf + k, tb); else memcpy(buf + k, g_mem + base + t * tb, tb);
        k += tb;
    }
}
static uint32_t surf_tb(const Surf *s) { return 64 * surf_bpp(s); }
static int surf_sup_mark(Surf *s, uint32_t start, uint32_t end) { return !s->depth && sup_mark(s->sup, &s->sup_any, s->addr, surf_size(s), surf_tb(s), start, end); }
static int surf_sup_aligned(const Surf *s, uint32_t start, uint32_t end) { return !s->depth && sup_aligned(s->addr, surf_size(s), surf_tb(s), start, end); }
static int surf_sup_all(const Surf *s, uint32_t start, uint32_t end) { return sup_test(s->sup, s->sup_any, s->addr, surf_size(s), surf_tb(s), start, end, 1); }
static int surf_sup_some(const Surf *s, uint32_t start, uint32_t end) { return sup_test(s->sup, s->sup_any, s->addr, surf_size(s), surf_tb(s), start, end, 0); }
static void surf_sup_clear(Surf *s) { if (s->sup_any) { memset(s->sup, 0, sizeof s->sup); s->sup_any = 0; } }

static void wb_complete(Surf *s);
static Surf *surf_get(uint32_t addr, uint32_t w, uint32_t h, int fmt, int depth) {
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->addr == addr && s->w == w && s->h == h && s->fmt == fmt && s->depth == depth && !s->sub) return s;
    }
    /* surfaces of different sizes may share an address (the game reuses one depth buffer for several passes); each
       keeps its own image and is kept coherent through the guest bytes' hash. When full, evict the least recently used. */
    Surf *s = NULL;
    if (nsurf < MAX_SURF) s = &surfs[nsurf++];
    else {
        for (int i = 0; i < nsurf; i++) {
            Surf *c = &surfs[i];
            if (c == cur_c || c == cur_d || c->dirty_batch == batch_no) continue;
            if (!s || c->last_batch < s->last_batch) s = c;
        }
        if (!s) return NULL;
        extern char wb_ctx_[];
        if (vtrace) snprintf(wb_ctx_, 96, "evicted for %08x %ux%u", addr, w, h);
        wb_complete(s);
        wb_ctx_[0] = 0;
        img_retire(&s->im); if (s->down.img) img_retire(&s->down);
    }
    memset(s, 0, sizeof *s);
    s->addr = addr; s->w = w; s->h = h; s->fmt = fmt; s->depth = depth;
    uint32_t S = (uint32_t)cur_scale;
    if (!depth && S > 1) {
        img_create(&s->down, w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        to_general(cb_up, s->down.img, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    w *= S; h *= S;   /* the image; s->w/h stay the guest size */
    if (depth) img_create(&s->im, w, h, depth_format, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, ds_aspect);
    else img_create(&s->im, w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    to_general(cb_up, s->im.img, depth ? ds_aspect : VK_IMAGE_ASPECT_COLOR_BIT);
    return s;
}

/* one guest pixel -> RGBA8 (color) or float (depth) */
static void decode_px(const Surf *s, const uint8_t *p, uint8_t *o) {
    uint32_t v;
    if (s->depth) {
        float z = s->fmt == 0 ? (float)(p[0] | p[1] << 8) / 65535.f : (float)(p[0] | p[1] << 8 | p[2] << 16) / 16777215.f;
        memcpy(o, &z, 4); return;
    }
    switch (s->fmt) {
    case 0: o[0] = p[3]; o[1] = p[2]; o[2] = p[1]; o[3] = p[0]; break;
    case 1: o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = 255; break;
    case 2: v = p[0] | p[1] << 8; o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)((v >> 6 & 31) * 255 / 31); o[2] = (uint8_t)((v >> 1 & 31) * 255 / 31); o[3] = (v & 1) ? 255 : 0; break;
    case 3: v = p[0] | p[1] << 8; o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)((v >> 5 & 63) * 255 / 63); o[2] = (uint8_t)((v & 31) * 255 / 31); o[3] = 255; break;
    default: v = p[0] | p[1] << 8; o[0] = (uint8_t)((v >> 12) * 17); o[1] = (uint8_t)((v >> 8 & 15) * 17); o[2] = (uint8_t)((v >> 4 & 15) * 17); o[3] = (uint8_t)((v & 15) * 17); break;
    }
}

/* GX MemoryFill over exactly a known target: the next batch clears the image on the GPU instead of uploading. Its bytes
   are the fill's value (width bytes from start, little-endian), so their hash is made from that only when a check needs
   it (surf_fill_hash, #37): the scene's targets are filled every frame and mostly written back before any check. */
void pica_vk_filled(uint32_t start, uint32_t end, uint32_t value, uint32_t width) {
    GL_FWD_VOID(pica_gl_filled(start, end, value, width));
    if (state != 1) return;
    if (vtrace) fprintf(stderr, "vk: fill %08x-%08x\n", start, end);
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->addr < start || s->addr + surf_size(s) > end) continue;   /* the fill covers the whole surface */
        decode_px(s, g_mem + s->addr, s->clear_px);
        s->clear_st = s->depth && s->fmt == 3 ? g_mem[s->addr + 3] : 0;   /* D24S8: stencil in the top byte */
        s->pending_clear = 1; s->hash = hash_mem(s->addr, surf_size(s)); s->synced = 1;
    }
}

/* space for an upload in this batch: the upload ring, or for a big one (a target at a high internal resolution: 38 MB
   at 10x) a buffer of its own, destroyed once the batch has finished; NULL when the ring is full */
static uint8_t *up_alloc(VkDeviceSize n, VkBuffer *buf, VkDeviceSize *off) {
    if (n <= upbuf.size / 2) {
        *off = ring_alloc(&upbuf, n, 16);
        if (*off == UINT64_MAX) return NULL;
        *buf = upbuf.buf; return upbuf.ptr + *off;
    }
    BatchSet *b = &sets[cur_set];
    if (b->ndbuf == 8) return NULL;
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
    VkBuffer vb; VkDeviceMemory mem; uint8_t *ptr;
    if (vkCreateBuffer(dev, &bi, NULL, &vb)) return NULL;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, vb, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    if (vkAllocateMemory(dev, &ai, NULL, &mem)) { vkDestroyBuffer(dev, vb, NULL); return NULL; }
    if (vkBindBufferMemory(dev, vb, mem, 0) || vkMapMemory(dev, mem, 0, n, 0, (void **)&ptr)) { vkDestroyBuffer(dev, vb, NULL); vkFreeMemory(dev, mem, NULL); return NULL; }
    b->dbuf[b->ndbuf] = vb; b->dmem[b->ndbuf] = mem; b->ndbuf++;
    *buf = vb; *off = 0; return ptr;
}

/* guest bytes -> image, through the upload ring (recorded in cb_up, which runs before cb_draw) */
static int surf_upload_(Surf *s, int only);
static int surf_upload(Surf *s) { double t = now_ms(); int r = surf_upload_(s, 0); bs.surf_ms += now_ms() - t; bs.surfs++; return r; }
/* a target whose own download has not landed, with tiles overwritten since (sup): those tiles from guest memory, the rest
   of its image kept (it is newer than its guest bytes). -2: not done (nothing recorded) */
static int surf_upload_only(Surf *s) { double t = now_ms(); int r = surf_upload_(s, 1); bs.surf_ms += now_ms() - t; bs.surfs++; return r; }
#define SUP_REGIONS 256
/* the noted tiles as blit regions from the 1x image to the target (runs in each tile row; whole rows merged) */
static uint32_t sup_regions(const Surf *s, VkImageBlit *rg, uint32_t S) {
    const uint32_t tw = s->w / 8, th = s->h / 8;
    uint32_t n = 0;
    for (uint32_t r = 0; r < th; r++) for (uint32_t c = 0; c < tw;) {
        uint32_t t = r * tw + c;
        if (!(s->sup[t >> 3] >> (t & 7) & 1)) { c++; continue; }
        uint32_t e = c; while (e < tw && (s->sup[(r * tw + e) >> 3] >> ((r * tw + e) & 7) & 1)) e++;
        /* memory tile row r: image rows h - 8 (r + 1) .. h - 8 r */
        const int y0 = (int)(s->h - 8 * (r + 1)), y1 = (int)(s->h - 8 * r);
        if (n && !c && e == tw && rg[n - 1].srcOffsets[0].x == 0 && rg[n - 1].srcOffsets[1].x == (int)s->w && rg[n - 1].srcOffsets[0].y == y1) {
            rg[n - 1].srcOffsets[0].y = y0; rg[n - 1].dstOffsets[0].y = y0 * (int)S;   /* the row above in memory: below in the image */
        } else {
            if (n == SUP_REGIONS) return SUP_REGIONS + 1;
            rg[n++] = (VkImageBlit){ .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { (int)(c * 8), y0, 0 }, { (int)(e * 8), y1, 1 } },
                                     .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { (int)(c * 8 * S), y0 * (int)S, 0 }, { (int)(e * 8 * S), y1 * (int)S, 1 } } };
        }
        c = e;
    }
    return n;
}
static int surf_upload_(Surf *s, int only) {
    uint32_t w = s->w, h = s->h, bpp = surf_bpp(s);
    if (vtrace) fprintf(stderr, "vk: upload %s %08x %ux%u fmt%d size %x (synced %d)\n", s->depth ? "depth" : "color", s->addr, w, h, s->fmt, surf_size(s), s->synced);
    /* Higher internal resolution: each guest pixel fills S x S image pixels. They are uploaded at the guest's size into the
       surface's 1x image and the GPU stretches them (a nearest blit: the same pixels); copying each one S x S times on the
       CPU (as before, and still where the GPU can't blit the depth format) took most of the GX thread at 9x (2026-11-24,
       the user's 21:9 session at 19-26 FPS: Federation Force re-uploads the targets that share VRAM 0x1F300000 several
       times a frame, 31 MB each for a 240x400 one at 9x). */
    const uint32_t FS = (uint32_t)cur_scale;
    int gpu_scale = FS > 1 && (s->depth ? depth_blit : s->down.img != VK_NULL_HANDLE);
    if (gpu_scale && s->depth && !s->down.img) {
        if (!img_create(&s->down, w, h, depth_format, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, ds_aspect)) to_general(cb_up, s->down.img, ds_aspect);
        else { memset(&s->down, 0, sizeof s->down); gpu_scale = 0; }
    }
    { static int off_ = -1; if (off_ < 0) off_ = getenv("PWR_VK_CPU_UPSCALE") != NULL; if (off_) gpu_scale = 0; }   /* A/B */
    static VkImageBlit only_rg[SUP_REGIONS]; uint32_t only_n = 0;
    if (only) {   /* through the 1x image (made here at 1x too), blitted tile run by tile run */
        if (s->depth || (w & 7) || (h & 7) || (only_n = sup_regions(s, only_rg, FS)) > SUP_REGIONS) return -2;
        if (!s->down.img) {
            if (img_create(&s->down, w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(&s->down, 0, sizeof s->down); return -2; }
            to_general(cb_up, s->down.img, VK_IMAGE_ASPECT_COLOR_BIT);
        }
        gpu_scale = 1;
    }
    VkImage to = gpu_scale ? s->down.img : s->im.img;
    uint32_t S = gpu_scale ? 1 : FS, W = w * S;
    VkBuffer ub; VkDeviceSize off;
    uint8_t *d = up_alloc((VkDeviceSize)w * h * 4 * S * S, &ub, &off);
    if (!d) return -1;
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
        uint8_t px[4]; const uint8_t *p = g_mem + s->addr + fb_off(x, y, w, h, bpp);
        if (s->depth && depth_d24) {   /* D24_UNORM_S8_UINT's depth aspect: 24 bits in 32 (D16's scaled to 24) */
            uint32_t v = s->fmt == 0 ? (uint32_t)(((uint64_t)(p[0] | p[1] << 8) * 16777215u + 32767u) / 65535u) : (uint32_t)(p[0] | p[1] << 8 | p[2] << 16);
            memcpy(px, &v, 4);
        } else decode_px(s, p, px);
        for (uint32_t j = 0; j < S; j++) for (uint32_t i = 0; i < S; i++) memcpy(d + ((size_t)(y * S + j) * W + x * S + i) * 4, px, 4);
    }
    VkBufferImageCopy cp = { .bufferOffset = off, .imageSubresource = { s->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { W, h * S, 1 } };
    if (gpu_scale) barrier_all(cb_up, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);   /* (its 1x image's last use done) */
    vkCmdCopyBufferToImage(cb_up, ub, to, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    if (s->depth && has_stencil) {   /* stencil aspect: the top byte of D24S8 pixels, 0 for the other depth formats */
        VkBuffer sb; VkDeviceSize so;
        uint8_t *sd = up_alloc((VkDeviceSize)w * h * S * S, &sb, &so);
        if (!sd) return -1;
        for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
            uint8_t v = s->fmt == 3 ? g_mem[s->addr + fb_off(x, y, w, h, bpp) + 3] : 0;
            for (uint32_t j = 0; j < S; j++) memset(sd + (size_t)(y * S + j) * W + x * S, v, S);
        }
        VkBufferImageCopy sc = { .bufferOffset = so, .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 }, .imageExtent = { W, h * S, 1 } };
        vkCmdCopyBufferToImage(cb_up, sb, to, VK_IMAGE_LAYOUT_GENERAL, 1, &sc);
    }
    if (gpu_scale) {   /* the 1x image stretched into the target */
        const VkImageAspectFlags asp = s->depth ? ds_aspect : VK_IMAGE_ASPECT_COLOR_BIT;
        barrier_all(cb_up, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageBlit b = { .srcSubresource = { asp, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int32_t)w, (int32_t)h, 1 } },
                          .dstSubresource = { asp, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { (int32_t)(w * FS), (int32_t)(h * FS), 1 } } };
        if (only) { if (only_n) vkCmdBlitImage(cb_up, s->down.img, VK_IMAGE_LAYOUT_GENERAL, s->im.img, VK_IMAGE_LAYOUT_GENERAL, only_n, only_rg, VK_FILTER_NEAREST); }
        else vkCmdBlitImage(cb_up, s->down.img, VK_IMAGE_LAYOUT_GENERAL, s->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
    }
    if (only && vtrace) fprintf(stderr, "vk: target %08x %ux%u: %u runs of tiles from guest memory, the rest of its image kept (its download not landed)\n", s->addr, w, h, only_n);
    s->hash = hash_mem(s->addr, surf_size(s)); s->synced = 1; g_vk_uploads++;
    return 0;
}

/* image (downloaded to dlbuf) -> guest bytes */
/* a download -> the guest's tiled layout at dst (guest memory: to_guest, which also notes its hash) */
static void surf_detile(Surf *s, const uint8_t *src, uint8_t *dst, int to_guest) {
    uint32_t w = s->w, h = s->h, bpp = surf_bpp(s);
    if (s->depth) {   /* depth (a float, or 24 bits in 32: depth_d24) + stencil bytes after it, at the download's scale -> D16 / D24 / D24S8 */
        uint32_t S = (uint32_t)(s->wb_scale > 0 ? s->wb_scale : cur_scale), W = w * S;
        const uint8_t *st = src + (size_t)W * h * S * 4;
        for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
            size_t k = (size_t)y * S * W + (size_t)x * S;
            uint8_t *q = dst + fb_off(x, y, w, h, bpp);
            uint32_t v;
            if (depth_d24) {
                uint32_t d; memcpy(&d, src + k * 4, 4); d &= 0xFFFFFFu;
                v = s->fmt == 0 ? (uint32_t)(((uint64_t)d * 65535u + 8388607u) / 16777215u) : d;
            } else {
                float z; memcpy(&z, src + k * 4, 4);
                z = z < 0 ? 0 : z > 1 ? 1 : z;
                v = (uint32_t)(z * (s->fmt == 0 ? 65535.f : 16777215.f) + .5f);
            }
            q[0] = (uint8_t)v; q[1] = (uint8_t)(v >> 8);
            if (s->fmt != 0) q[2] = (uint8_t)(v >> 16);
            if (s->fmt == 3) q[3] = has_stencil ? st[k] : 0;
        }
        if (to_guest) { s->hash = hash_mem(s->addr, surf_size(s)); s->synced = 1; }
        return;
    }
    {   /* PWR_VK_DUMPSURF=<hex addr>[,<hex addr>] or all (every FCRAM target): write that target to surf_<addr>.ppm (rgb) and _a.pgm (alpha), top row first */
        static char *dl = (char *)1; if (dl == (char *)1) dl = getenv("PWR_VK_DUMPSURF");
        char key[16]; snprintf(key, sizeof key, "%08x", s->addr);
        if (to_guest && dl && (strstr(dl, key) || (!strcmp(dl, "all") && !s->depth && (s->addr < 0x1f000000u)))) {   /* "all": FCRAM targets */
            /* written under a temporary name and renamed, so a run killed mid-write leaves the previous complete dump */
            static int seq_mode = -1; static unsigned seq, seq_cap = 300; if (seq_mode < 0) { const char *e = getenv("PWR_VK_DUMPSURF_SEQ"); seq_mode = e != NULL; if (e && atoi(e) > 1) seq_cap = (unsigned)atoi(e); }   /* every write-back to its own file, up to 300 */
            char fn[80], gn[80], kname[32]; snprintf(kname, sizeof kname, seq_mode ? "%s_%03u_%ux%u" : "%s", key, seq, w, h);
            { extern unsigned g_gsp_top_swaps; static long from = -2; if (from == -2) { const char *e = getenv("PWR_VK_DUMPSURF_FROM"); from = e ? atol(e) : 0; } if ((long)g_gsp_top_swaps < from) goto dump_done; }
            if (seq_mode && seq++ >= seq_cap) goto dump_done;
            snprintf(fn, sizeof fn, "surf_%s.ppm.tmp", kname); FILE *f = fopen(fn, "wb");
            snprintf(gn, sizeof gn, "surf_%s_a.pgm.tmp", kname); FILE *g = fopen(gn, "wb");
            if (f && g) {
                fprintf(f, "P6 %u %u 255\n", w, h); fprintf(g, "P5 %u %u 255\n", w, h);
                for (uint32_t y = h; y-- > 0;) for (uint32_t x = 0; x < w; x++) { fwrite(src + ((size_t)y * w + x) * 4, 1, 3, f); fputc(src[((size_t)y * w + x) * 4 + 3], g); }
            }
            if (f) fclose(f); if (g) fclose(g);
            if (f && g) {
                char d[80]; snprintf(d, sizeof d, "surf_%s.ppm", kname); rename(fn, d);
                snprintf(d, sizeof d, "surf_%s_a.pgm", kname); rename(gn, d);
            }
        }
        dump_done:;
    }
    if (!(w & 7) && !(h & 7) && (s->fmt == 0 || s->fmt == 1)) {
        /* RGBA8/RGB8 targets (the eye and display targets, every frame): walk the guest tiles in memory order with the
           in-tile offsets precomputed, instead of fb_off per pixel */
        static uint8_t ox[64], oy[64];
        if (!oy[63]) for (int i = 0; i < 64; i++) { ox[i] = (uint8_t)((i & 1) | (i >> 1 & 2) | (i >> 2 & 4)); oy[i] = (uint8_t)((i >> 1 & 1) | (i >> 2 & 2) | (i >> 3 & 4)); }
        uint8_t *p = dst;
        for (uint32_t ty = 0; ty < h; ty += 8) for (uint32_t tx = 0; tx < w; tx += 8)
            for (int i = 0; i < 64; i++, p += bpp) {
                const uint8_t *c = src + ((size_t)(h - 1 - (ty + oy[i])) * w + tx + ox[i]) * 4;
                if (bpp == 4) { p[0] = c[3]; p[1] = c[2]; p[2] = c[1]; p[3] = c[0]; }
                else { p[0] = c[2]; p[1] = c[1]; p[2] = c[0]; }
            }
        if (to_guest) { s->hash = hash_mem(s->addr, surf_size(s)); s->synced = 1; }
        return;
    }
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
        const uint8_t *c = src + ((size_t)y * w + x) * 4;
        uint8_t *p = dst + fb_off(x, y, w, h, bpp);
        uint32_t r = c[0], g = c[1], b = c[2], a = c[3], v;
        switch (s->fmt) {
        case 0: p[0] = (uint8_t)a; p[1] = (uint8_t)b; p[2] = (uint8_t)g; p[3] = (uint8_t)r; break;
        case 1: p[0] = (uint8_t)b; p[1] = (uint8_t)g; p[2] = (uint8_t)r; break;
        case 2: v = (r >> 3) << 11 | (g >> 3) << 6 | (b >> 3) << 1 | (a >= 128); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
        case 3: v = (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
        default: v = (r >> 4) << 12 | (g >> 4) << 8 | (b >> 4) << 4 | (a >> 4); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
        }
    }
    if (to_guest) { s->hash = hash_mem(s->addr, surf_size(s)); s->synced = 1; }
}

static void surf_writeback(Surf *s, const uint8_t *src) { surf_detile(s, src, g_mem + s->addr, 1); }
static void download_vs_copies(Surf *s);

/* a target's newest download into guest memory (waiting for its batch first) */
unsigned long long g_prof_wait_why[5];   /* PWR_GX_STATS: GPU waits by cause: 0 texture/target, 1 GX command, 2 set reuse (its write-backs), 3 VBlank, 4 set reuse (fence) */
static int wb_why;
char wb_ctx_[96];   /* (PWR_VK_TRACE: what asked for the bytes) */
#define wb_ctx wb_ctx_
static void wb_complete(Surf *s) {
    if (!s->wb_pending) return;
    uint64_t t0 = prof_ns();
    BatchSet *b = &sets[s->wb_set];
    if (vtrace) fprintf(stderr, "vk: target %08x %ux%u fmt%d%s: its download lands now%s (%s)\n", s->addr, s->w, s->h, s->fmt, s->depth ? " depth" : "",
                        b->in_flight && !gx_fence_done(b->fence) ? ", waiting for the GPU" : "", wb_why == 1 ? "a GX command or the CPU" : wb_why == 2 ? "its set reused" : wb_ctx[0] ? wb_ctx : "a texture or target over its bytes");
    if (b->in_flight) { uint64_t f0 = prof_ns(); GX_WAIT("waiting for the GPU to finish an earlier batch (its set reused)", gx_fence_wait(&b->fence)); uint64_t d = prof_ns() - f0; g_prof_fence_ns += d; g_prof_wait_why[wb_why] += d; }
    s->wb_pending = 0;
    if (s->sup_any) {   /* the tiles overwritten since keep their bytes */
        const uint32_t n = surf_size(s), tb = surf_tb(s);
        sup_keep(s->sup, s->addr, n, tb, 0); surf_writeback(s, s->wb_ptr); sup_keep(s->sup, s->addr, n, tb, 1);
        s->hash = hash_mem(s->addr, n); surf_sup_clear(s);
    } else surf_writeback(s, s->wb_ptr);
    g_prof_wb_ns += prof_ns() - t0;
}
/* every target with bytes not yet in guest memory over [start, end), but `except` */
static int aliases_touch(uint32_t start, uint32_t end);
static void aliases_writeback(uint32_t start, uint32_t end, int can_flush);
static void wb_complete_range(uint32_t start, uint32_t end, const Surf *except) {
    if (!except && aliases_touch(start, end)) aliases_writeback(start, end, 0);   /* (while a draw is recorded: no flush) */   /* (surf_sync: a target is not such a texture) */
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->wb_pending && s != except && start < s->addr + surf_size(s) && s->addr < end && !surf_sup_all(s, start, end)) wb_complete(s);   /* (not when all it holds there was overwritten since) */
    }
}
static int pending_any(void) { for (int i = 0; i < nsurf; i++) if (surfs[i].wb_pending) return 1; return 0; }
/* GX operations done on the GPU only (pica_vk_texture_copy, pica_vk_transfer_gpu): the TextureCopy of a render target into
   the texture the final pass samples, and the bloom chain's downscales of it, run between images at the internal
   resolution, which the textures sample (aliases), so the target's bytes need not reach guest memory for them (that
   wait took 0.3-0.6 ms per copy, 2 ms of a frame at 9x). Such an alias's guest bytes are made from its image only when
   something needs them (alias_writeback: a GX command or another texture over them, a save state), filtered down to
   the guest size. */
static int aliases_touch(uint32_t start, uint32_t end);
static void aliases_writeback(uint32_t start, uint32_t end, int can_flush);
/* gsp.c: a GX command (or the CPU, at the VBlank tick) is about to read or write these guest bytes *//* gsp.c: a GX command (or the CPU, at the VBlank tick) is about to read or write these guest bytes */
void pica_vk_sync_range(uint32_t start, uint32_t end) {
    GL_FWD_VOID(pica_gl_sync_range(start, end));
    if (state != 1) return;
    wb_why = 1;
    if (aliases_touch(start, end)) aliases_writeback(start, end, 1);
    wb_complete_range(start, end, NULL);
    wb_why = 0;
}
void pica_vk_sync_all(void) { GL_FWD_VOID(pica_gl_sync_all()); if (state != 1) return; aliases_writeback(0, 0xFFFFFFFFu, 1); if (pending_any()) wb_complete_range(0, 0xFFFFFFFFu, NULL); }
/* the VBlank tick: the downloads whose batches have finished land; nothing waits for the GPU */
void pica_vk_issue_owed(void) { GL_FWD_VOID(pica_gl_issue_owed()); }
int pica_vk_owed(void) { GL_FWD(pica_gl_owed()); return 0; }
void pica_vk_ask_owed(void) { GL_FWD_VOID(pica_gl_ask_owed()); }
int pica_vk_owed_asked(void) { GL_FWD(pica_gl_owed_asked()); return 0; }
void pica_vk_ask_vblank(void) { GL_FWD_VOID(pica_gl_ask_vblank()); }
void pica_vk_sync_ready(void) {
    GL_FWD_VOID(pica_gl_sync_ready());
    if (state != 1) return;
    if (vtrace) snprintf(wb_ctx, sizeof wb_ctx, "the VBlank tick: its batch done");
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->wb_pending && (!sets[s->wb_set].in_flight || gx_fence_done(sets[s->wb_set].fence))) wb_complete(s);
    }
    wb_ctx[0] = 0;
}
void pica_vk_alias_discard(uint32_t start, uint32_t end);
static void aliases_filled(uint32_t start, uint32_t end);
void pica_vk_discard_range(uint32_t start, uint32_t end) {   /* a fill over the whole target: its download is not needed */
    GL_FWD_VOID(pica_gl_discard_range(start, end));
    if (state != 1) return;
    pica_vk_alias_discard(start, end);
    for (int i = 0; i < nsurf; i++) { Surf *s = &surfs[i]; if (s->wb_pending && s->addr >= start && s->addr + surf_size(s) <= end) { s->wb_pending = 0; surf_sup_clear(s); } }
    /* the ones only partly under it: the tiles it covers noted (SUP_TILES), or landed first when it covers part of a tile */
    aliases_filled(start, end);
    if (vtrace) snprintf(wb_ctx, sizeof wb_ctx, "a fill over part of a tile of it");
    for (int i = 0; i < nsurf; i++) { Surf *s = &surfs[i]; if (s->wb_pending && start < s->addr + surf_size(s) && s->addr < end && !surf_sup_mark(s, start, end)) wb_complete(s); }
    wb_ctx[0] = 0;
}

/* the GPU idle: every set's batch done, its write-backs landed, its images destroyed */
static void sets_idle(void) {
    video_queue_lock(); GX_WAIT("waiting for the GPU to go idle", vk_wait_queue(queue)); video_queue_unlock();
    if (vtrace) snprintf(wb_ctx, sizeof wb_ctx, "the GPU made idle");
    for (int i = 0; i < nsurf; i++) wb_complete(&surfs[i]);
    wb_ctx[0] = 0;
    for (int k = 0; k < NSETS; k++) {
        BatchSet *b = &sets[k];
        if (b->in_flight) { vkResetFences(dev, 1, &b->fence); b->in_flight = 0; }
        set_free_dead(b);
    }
}
/* after a submission: the next set becomes current, once its previous batch has finished */
static void tex_trim(void);
static void set_next(void) {
    for (int k = 0; k < 8; k++) sets[cur_set].rings[k] = *set_ring_ptr[k];
    cur_set = (cur_set + 1) % NSETS;
    set_uses[cur_set]++;
    BatchSet *b = &sets[cur_set];
    if (b->in_flight) {
        wb_why = 2;
        for (int i = 0; i < nsurf; i++) if (surfs[i].wb_pending && surfs[i].wb_set == cur_set) wb_complete(&surfs[i]);   /* its ring is used again */
        wb_why = 0;
        uint64_t f0 = prof_ns(); GX_WAIT("waiting for the GPU to finish a batch (its write-backs)", gx_fence_wait(&b->fence)); uint64_t d = prof_ns() - f0; g_prof_fence_ns += d; g_prof_wait_why[4] += d;
        vkResetFences(dev, 1, &b->fence); b->in_flight = 0;
        uint64_t ts[2 + 2 * PQ_MAX];
        if (b->qp && !vkGetQueryPoolResults(dev, b->qp, 0, 2 + 2u * b->npq, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT) && ts[1] > ts[0]) {
            g_vk_gpu_us += (unsigned long long)((double)(ts[1] - ts[0]) * ts_period / 1000.0);
            for (int q = 0; q < b->npq; q++) if (ts[3 + 2 * q] > ts[2 + 2 * q]) {
                const unsigned long long us = (unsigned long long)((double)(ts[3 + 2 * q] - ts[2 + 2 * q]) * ts_period / 1000.0);
                if (b->pq_depth[q]) g_vk_gpu_depth_us += us; else g_vk_gpu_flat_us += us;
            }
        }
    }
    vk_push_reset(&b->push);   /* its last batch has finished */
    set_free_dead(b);
    for (int k = 0; k < 8; k++) *set_ring_ptr[k] = b->rings[k];
    memcpy(cb_part, b->cb, sizeof cb_part); fence = b->fence;
    tex_trim();
}

/* ---------------- textures ---------------- */
typedef struct { uint32_t addr, w, h; int fmt, levels; Img im; uint64_t hash; uint32_t checked_list, used_batch, last_batch;
                 uint64_t rep_key; Img rep; int rep_extra; int find_pending; unsigned dump_gen;
                 int glyph_sheet; unsigned glyph_ver; uint32_t used_ms; } Tex;   /* glyph_sheet: one of the game's face-button icon sheets (rf/glyphs.cpp) */   /* rep: a texture pack's replacement (rf/textures.cpp), rep_extra
                                                                          more mip levels than the game's (its scale, as a power of two) */
static int tex_lod_extra[3];   /* per unit, for sampler_for: the replacement's extra levels */
static int tex_packed[3];      /* per unit, for sampler_for: a texture pack's replacement is bound (smooth_packs) */
static Tex *texs; static int ntex, cap_tex;   /* (one with no width: a free place) */
static uint32_t tex_ms;   /* the time, as each batch begins (tex_trim) */
/* What the textures may take of the GPU's memory before those not drawn for a while go (rf/textures.cpp): a third of a
   graphics card's, a sixth of the computer's where the GPU shares it. PWR_VK_TEX_LIMIT=<MB> */
static VkDeviceSize tex_limit(void) {
    static VkDeviceSize limit;
    if (limit) return limit;
    extern double host_ram_gb(void);
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(phys, &pp);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    double mb = 0, lo = 1024, hi = 8192;
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++) if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT && (double)mp.memoryHeaps[i].size / 1048576. > mb) mb = (double)mp.memoryHeaps[i].size / 1048576.;
    mb /= 3;
    if (pp.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { mb = host_ram_gb() * 1024. / 6; lo = 640; hi = 3072; }
    if (mb < lo) mb = lo; if (mb > hi) mb = hi;
    const char *e = getenv("PWR_VK_TEX_LIMIT"); if (e && atoi(e) > 0) mb = atoi(e);
    return limit = (VkDeviceSize)mb << 20;
}
static int tex_older(const void *a, const void *b) { const uint32_t x = texs[*(const int *)a].used_ms, y = texs[*(const int *)b].used_ms; return x < y ? -1 : x > y; }
static void tex_trim(void) {   /* (as a batch begins: what goes is destroyed once the GPU has finished with it, img_retire) */
    extern int rf_textures_idle_ms(uint64_t held, uint64_t limit); extern unsigned g_tex_held, g_tex_held_mb, g_tex_limit_mb, g_tex_let_go;
    static uint32_t last; static int *old, cap;
    tex_ms = (uint32_t)now_ms();
    if (tex_ms - last < 250) return;
    last = tex_ms;
    VkDeviceSize held = 0; unsigned count = 0;
    for (int i = 0; i < ntex; i++) if (texs[i].w) { held += texs[i].im.bytes + texs[i].rep.bytes; count++; }
    const VkDeviceSize limit = tex_limit(); const uint32_t idle = (uint32_t)rf_textures_idle_ms(held, limit);
    if (idle) {
        if (cap < ntex) { int *p = realloc(old, (size_t)cap_tex * sizeof *p); if (!p) return; old = p; cap = cap_tex; }
        int n = 0;
        for (int i = 0; i < ntex; i++) if (texs[i].w && tex_ms - texs[i].used_ms >= idle) old[n++] = i;
        qsort(old, (size_t)n, sizeof *old, tex_older);
        const VkDeviceSize to = held > limit ? limit - limit / 8 : 256u << 20;   /* (some room, so it is not every time; short of memory: all it can) */
        for (int i = 0; i < n && i < 128 && held > to; i++) {
            Tex *t = &texs[old[i]];
            held -= t->im.bytes + t->rep.bytes; count--; g_tex_let_go++;
            if (t->im.img) img_retire(&t->im);
            if (t->rep.img) img_retire(&t->rep);
            memset(t, 0, sizeof *t);
        }
    }
    g_tex_held = count; g_tex_held_mb = (unsigned)(held >> 20); g_tex_limit_mb = (unsigned)(limit >> 20);
}
static Img white;

/* bytes of one mip level; levels follow each other in guest memory, level 0 first */
static uint32_t tex_level_size(const Tex *t, int l) { return (t->w >> l) * (t->h >> l) * (uint32_t)pica_tex_bpp[t->fmt] / 8; }

static int tex_upload_(Tex *t);
static int tex_upload(Tex *t) { double t0 = now_ms(); int r = tex_upload_(t); bs.tex_ms += now_ms() - t0; bs.texs++; return r; }
static int tex_upload_(Tex *t) {
    if (vtrace) fprintf(stderr, "vk: tex upload %08x %ux%u fmt%d levels %d\n", t->addr, t->w, t->h, t->fmt, t->levels);
    VkDeviceSize total = 0;
    for (int l = 0; l < t->levels; l++) total += (VkDeviceSize)(t->w >> l) * (t->h >> l) * 4;
    VkDeviceSize off = ring_alloc(&upbuf, total, 16);
    if (off == UINT64_MAX) return -1;
    VkDeviceSize boff = off; uint32_t maddr = t->addr;
    static uint32_t *dec; static size_t cap_dec;   /* decoded in cached memory, then one copy into the (write-combined) ring */
    for (int l = 0; l < t->levels; l++) {
        uint32_t lw = t->w >> l, lh = t->h >> l;
        if (cap_dec < (size_t)lw * lh) { cap_dec = (size_t)lw * lh; free(dec); dec = malloc(cap_dec * 4); if (!dec) { cap_dec = 0; return -1; } }
        uint32_t *d = dec;
        pica_decode_level(maddr, t->fmt, lw, lh, d);   /* image row j = texture coordinate t; memory rows run top-down */
        if (l == 0 && t->glyph_sheet) rf_glyph_patch(t->glyph_sheet, (uint8_t *)d, lw, lh);   /* the device's face-button icons */
        if (l == 0) {   /* PWR_VK_DUMPTEX=<hex va>[,<hex va>] or "all": write each upload of that texture (level 0) to tex_<va>_<n>.pam (RGBA, top row = t 1) */
            static char *dl = (char *)1; if (dl == (char *)1) dl = getenv("PWR_VK_DUMPTEX");
            char key[16]; snprintf(key, sizeof key, "%08x", t->addr);
            static int seq;
            if (dl && (!strcmp(dl, "all") || strstr(dl, key)) && seq < (strcmp(dl, "all") ? 64 : 400)) {
                char fn[64]; snprintf(fn, sizeof fn, "tex_%s_%02d.pam", key, seq++);
                FILE *f = fopen(fn, "wb");
                if (f) {
                    fprintf(f, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", t->w, t->h);
                    for (uint32_t j = t->h; j-- > 0;) fwrite(d + (size_t)j * t->w, 4, t->w, f);
                    fclose(f);
                }
            }
        }
        memcpy(upbuf.ptr + boff, d, (size_t)lw * lh * 4);
        VkBufferImageCopy cp = { .bufferOffset = boff, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)l, 0, 1 }, .imageExtent = { lw, lh, 1 } };
        vkCmdCopyBufferToImage(cb_up, upbuf.buf, t->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        boff += (VkDeviceSize)lw * lh * 4; maddr += tex_level_size(t, l);
    }
    g_vk_tex_uploads++;
    return 0;
}

/* ---------------- render targets copied into textures (GX TextureCopy) at the internal resolution ----------------
   Samus Returns renders its scene into a 240x400 target and TextureCopies it, tile row by tile row, into a 256x512
   texture the final composite samples. gsp.c copies the guest bytes (written back at 1x); this keeps the same copy at
   the internal resolution: the target's image goes into an image shaped like the texture (rows in this cache's order:
   the copied memory rows end up at the top of the texture's image rows), recorded after the draws so far. tex_get uses
   it while the texture's guest bytes still hold what that copy wrote. */
static void seal(void);
typedef struct { uint32_t addr, w, h, fmt, span, checked_list; uint64_t hash; int valid, deferred; uint32_t cw, ch, batch; Img im;
                 uint32_t seq; uint64_t rhash; int rok; int sup_any; uint8_t sup[SUP_TILES / 8]; int tiles; } CopyAlias;   /* sup: tiles of its deferred bytes overwritten since (SUP_TILES); tiles: a copy of raw tiles (texcopy_tiles) */
/* deferred: its guest bytes are not written (only the image has the copy); cw x ch: the part written (a TextureCopy of a
   target: its width, the first ch memory rows), batch: the batch holding the GPU work; seq: g_surf_seq when it was made;
   rhash: the hash of that part's guest bytes as its write-back left them (rok: there was one since it was made) */
#define MAX_ALIAS 40   /* (8 until 2026-12-15: Federation Force's picture chain makes 16 a frame, texcopy_tiles) */
static CopyAlias aliases[MAX_ALIAS];
static unsigned alias_seq;
/* the guest bytes of the part an alias's copy wrote: memory rows 0..ch-1, columns 0..cw-1 (whole tiles: in each tile row,
   its first cw * 8 pixels) */
static int alias_sup_ok(const CopyAlias *a) { return a->fmt == 0 && !(a->w & 7) && a->span && !(a->span % 256); }
static void alias_sup_clear(CopyAlias *a);
static int alias_region_ok(const CopyAlias *a);
/* every tile its copy wrote overtaken: it owes no bytes and stands for none */
static int alias_sup_full(const CopyAlias *a) {
    if (!a->sup_any || !alias_region_ok(a)) return 0;
    const uint32_t tw = a->w / 8;
    for (uint32_t r = 0; r < a->ch / 8; r++) for (uint32_t c = 0; c < a->cw / 8; c++) { const uint32_t t = r * tw + c; if (t >= SUP_TILES || !(a->sup[t >> 3] >> (t & 7) & 1)) return 0; }
    return 1;
}
static int alias_sup_mark(CopyAlias *a, uint32_t start, uint32_t end) {
    if (!alias_sup_ok(a) || !sup_mark(a->sup, &a->sup_any, a->addr, a->span, 256, start, end)) return 0;
    if (alias_sup_full(a)) { a->deferred = 0; a->valid = 0; alias_sup_clear(a); }
    return 1;
}
static int alias_sup_aligned(const CopyAlias *a, uint32_t start, uint32_t end) { return alias_sup_ok(a) && sup_aligned(a->addr, a->span, 256, start, end); }
static int alias_sup_all(const CopyAlias *a, uint32_t start, uint32_t end) { return sup_test(a->sup, a->sup_any, a->addr, a->span, 256, start, end, 1); }
static void alias_sup_clear(CopyAlias *a) { if (a->sup_any) { memset(a->sup, 0, sizeof a->sup); a->sup_any = 0; } }
static int alias_region_ok(const CopyAlias *a) { return a->fmt == 0 && a->cw && a->ch && !(a->cw & 7) && !(a->ch & 7) && a->cw <= a->w; }
static uint64_t alias_region_hash(const CopyAlias *a) {
    uint64_t h = 0;
    for (uint32_t r = 0; r < a->ch / 8; r++) h = (h ^ hash_mem(a->addr + r * a->w * 32u, a->cw * 32u)) * 0x100000001B3ull;
    return h;
}

static VkCommandBuffer cb_mat; static VkFence mat_fence;   /* an alias's write-back (alias_writeback) */
static Img mat_img; static Ring mat_buf;
static int aliases_touch(uint32_t start, uint32_t end) {
    for (int i = 0; i < MAX_ALIAS; i++) { CopyAlias *a = &aliases[i]; if (a->valid && a->deferred && start < a->addr + a->span && a->addr < end && !alias_sup_all(a, start, end)) return 1; }
    return 0;
}
/* an alias's image -> its guest bytes (the texture's tiled RGBA8, the part the GX operation wrote): filtered to the guest
   size on the GPU, then tiled here. Waits for the GPU (rare: nothing reads these bytes in the usual frame). */
static void alias_writeback(CopyAlias *a, int can_flush) {
    if (!a->deferred) return;
    if (vtrace) fprintf(stderr, "vk: write-back of the copy at %08x %ux%u (%s)\n", a->addr, a->w, a->h, wb_why == 1 ? "a GX command or the CPU over its bytes" : wb_why == 2 ? "a texture over them" : "a target's upload over them");
    if (recording && a->batch == batch_no) {   /* its copy is in the batch being recorded */
        if (!can_flush) return;   /* inside a draw: left for later */
        pica_vk_flush();
    }
    a->deferred = 0;
    uint32_t W = a->w, H = a->h, S = (uint32_t)cur_scale;
    if (!mat_img.img || !mat_buf.buf) {
        if (img_create(&mat_img, 1024, 1024, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT) ||
            ring_init(&mat_buf, 1024u * 1024u * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1)) { fprintf(stderr, "pica_vk: alias write-back unavailable\n"); return; }
    }
    if (W > 1024 || H > 1024) return;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkResetCommandBuffer(cb_mat, 0); vkBeginCommandBuffer(cb_mat, &bi);
    { static uint32_t copies; vk_mark(cb_mat, VKM_COPY, ++copies); }
    static int fresh = 1; if (fresh) { to_general(cb_mat, mat_img.img, VK_IMAGE_ASPECT_COLOR_BIT); fresh = 0; }
    barrier_all(cb_mat, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageBlit bl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int)(W * S), (int)(H * S), 1 } },
                       .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { (int)W, (int)H, 1 } } };
    vkCmdBlitImage(cb_mat, a->im.img, VK_IMAGE_LAYOUT_GENERAL, mat_img.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    barrier_all(cb_mat, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy cp = { .bufferOffset = 0, .bufferRowLength = W, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { W, H, 1 } };
    vkCmdCopyImageToBuffer(cb_mat, mat_img.img, VK_IMAGE_LAYOUT_GENERAL, mat_buf.buf, 1, &cp);
    barrier_all(cb_mat, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    vkEndCommandBuffer(cb_mat);
    VkResult r = video_queue_submit(1, &cb_mat, mat_fence);
    if (r) return;
    GX_WAIT("waiting for the GPU to finish a copy", gx_fence_wait(&mat_fence)); vkResetFences(dev, 1, &mat_fence);
    /* image row j = memory row H - 1 - j (tex_upload's order); the copy wrote memory rows 0..ch-1, columns 0..cw-1 */
    static const uint8_t mx2[8] = { 0, 1, 4, 5, 16, 17, 20, 21 }, my2[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
    const uint8_t *src = mat_buf.ptr; uint8_t *base = g_mem + a->addr;
    if (a->sup_any) sup_keep(a->sup, a->addr, a->span, 256, 0);   /* the tiles overwritten since keep their bytes */
    for (uint32_t r2 = 0; r2 < a->ch; r2++) {
        const uint8_t *row = src + (size_t)(H - 1 - r2) * W * 4;
        for (uint32_t x = 0; x < a->cw; x++) {
            uint8_t *q = base + (mx2[x & 7] + my2[r2 & 7] + (x & ~7u) * 8 + (r2 & ~7u) * W) * 4;
            const uint8_t *c = row + (size_t)x * 4;
            q[0] = c[3]; q[1] = c[2]; q[2] = c[1]; q[3] = c[0];   /* RGBA8 in memory: A, B, G, R */
        }
    }
    if (a->sup_any) { sup_keep(a->sup, a->addr, a->span, 256, 1); alias_sup_clear(a); }
    a->hash = hash_mem(a->addr, a->span); a->checked_list = list_no;
    if (alias_region_ok(a)) { a->rhash = alias_region_hash(a); a->rok = 1; }
}
static void aliases_writeback(uint32_t start, uint32_t end, int can_flush) {
    for (int i = 0; i < MAX_ALIAS; i++) { CopyAlias *a = &aliases[i]; if (a->valid && a->deferred && start < a->addr + a->span && a->addr < end && !alias_sup_all(a, start, end)) alias_writeback(a, can_flush); }
}
/* a MemoryFill over part of copies put off (those wholly under it were discarded): its tiles noted, or written back first */
static void aliases_filled(uint32_t start, uint32_t end) {
    for (int i = 0; i < MAX_ALIAS; i++) { CopyAlias *a = &aliases[i]; if (a->valid && a->deferred && start < a->addr + a->span && a->addr < end && !alias_sup_mark(a, start, end)) alias_writeback(a, 0); }
}
/* A GPU copy's destination: chunks of ow bytes every ow + og bytes from out, size bytes in all (gsp.c no longer lands
   what is on its way there first, 2026-12-15). Targets whose downloads have not landed get those tiles noted (or land now
   when a chunk covers part of a tile); copies put off that are only partly under it are written back first, as gsp.c's
   sync did before; then no copy there stands for its bytes any more but keep. */
static void copy_overtakes(uint32_t out, uint32_t size, uint32_t ow, uint32_t og, const CopyAlias *keep) {
    if (!ow || ow > size) ow = size;
    const uint32_t chunks = (size + ow - 1) / ow, step = ow + og, end = out + (chunks - 1) * step + (size - (chunks - 1) * ow);
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *a = &aliases[i];
        if (a == keep || !a->valid || a->addr >= end || out >= a->addr + a->span) continue;
        if (a->deferred) {   /* the tiles written noted on it (it still owes the rest; no texture any more: sup), or its bytes first */
            int ok = 1;
            for (uint32_t k = 0; k < chunks && ok; k++) { const uint32_t cs = out + k * step; ok = alias_sup_aligned(a, cs, cs + (k + 1 < chunks ? ow : size - k * ow)); }
            if (ok) { for (uint32_t k = 0; k < chunks && a->deferred; k++) { const uint32_t cs = out + k * step; alias_sup_mark(a, cs, cs + (k + 1 < chunks ? ow : size - k * ow)); } continue; }
            alias_writeback(a, 1);
        }
        a->valid = 0;
    }
    if (vtrace) snprintf(wb_ctx, sizeof wb_ctx, "a GPU copy over part of a tile of it");
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (!s->wb_pending || s->addr >= end || out >= s->addr + surf_size(s)) continue;
        int ok = 1;
        for (uint32_t k = 0; k < chunks && ok; k++) { const uint32_t cs = out + k * step; ok = surf_sup_aligned(s, cs, cs + (k + 1 < chunks ? ow : size - k * ow)); }
        if (!ok) { wb_complete(s); continue; }
        for (uint32_t k = 0; k < chunks; k++) { const uint32_t cs = out + k * step; surf_sup_mark(s, cs, cs + (k + 1 < chunks ? ow : size - k * ow)); }
    }
    wb_ctx[0] = 0;
}
/* a slot for a copy of span bytes at out: the one there already, a free one, one that owes no bytes (the oldest), else the
   oldest, written back first (before 2026-12-15 any was taken in turn, its bytes lost) */
static CopyAlias *alias_take(uint32_t out, uint32_t span, const CopyAlias *keep) {
    CopyAlias *a = NULL;
    for (int i = 0; i < MAX_ALIAS; i++) { CopyAlias *c = &aliases[i]; if (c != keep && c->im.img && c->addr == out && c->span == span) return c; }
    for (int i = 0; i < MAX_ALIAS; i++) if (!aliases[i].im.img) return &aliases[i];
    for (int i = 0; i < MAX_ALIAS; i++) { CopyAlias *c = &aliases[i]; if (c != keep && (!c->valid || !c->deferred) && (!a || (int32_t)(c->seq - a->seq) < 0)) a = c; }
    if (a) return a;
    for (int i = 0; i < MAX_ALIAS; i++) { CopyAlias *c = &aliases[i]; if (c != keep && (!a || (int32_t)(c->seq - a->seq) < 0)) a = c; }
    if (a) alias_writeback(a, 1);
    return a;
}

/* gsp.c: a GX operation overwrites these bytes: the GPU-only textures wholly inside need never get their bytes */
void pica_vk_covered(uint32_t start, uint32_t end, int nobody) { GL_FWD_VOID(pica_gl_covered(start, end, nobody)); (void)start; (void)end; (void)nobody; }
int pica_vk_shift(uint32_t lo, uint32_t hi, uint32_t by) { GL_FWD(pica_gl_shift(lo, hi, by)); (void)lo; (void)hi; (void)by; return 0; }
void pica_vk_alias_discard(uint32_t start, uint32_t end) {
    GL_FWD_VOID(pica_gl_alias_discard(start, end));
    if (state != 1) return;
    for (int i = 0; i < MAX_ALIAS; i++) { CopyAlias *a = &aliases[i]; if (a->deferred && a->addr >= start && a->addr + a->span <= end) { a->deferred = 0; alias_sup_clear(a); } }
}
/* pica.c (the touch screen's off-screen pictures drawn again for the top screen): what the renderer copied there before
   (the bloom's copies at the same VRAM) no longer stands for those bytes; the target's own image is drawn and sampled */
void pica_vk_alias_invalidate(uint32_t start, uint32_t end) {
    if (state != 1) return;
    for (int i = 0; i < MAX_ALIAS; i++) if (aliases[i].valid && aliases[i].addr < end && start < aliases[i].addr + aliases[i].span) aliases[i].valid = aliases[i].rok = 0;
}
static void aliases_drop(void) { for (int i = 0; i < MAX_ALIAS; i++) { if (aliases[i].im.img) img_retire(&aliases[i].im); memset(&aliases[i], 0, sizeof aliases[i]); } }

/* Federation Force's map (pica.c map_hook, 2026-11-29): the HUD's radar picture as the game shows it on the touch screen,
   kept here. The game draws it into a 256 x 256 target at VRAM 0x1F300000, the top screen's scratch (its depth buffer,
   its copy of the screen, the glow's targets), so the target no longer holds it by the time the top screen's next 2D is
   drawn. Copied at the internal resolution when the game's own quad samples it; draws sample the copy through register
   0x085 = PICA_MAP_TEX (tex_get_). */
static Img map_img; static uint32_t map_w, map_h; static int map_scale, map_valid;
/* The map's visible part (2026-12-11, the user: "the map box is too big. it should fit snuggly"): every 8th keep the
   picture is filtered to its own 1x size and read back in the same batch; once that batch has finished (pica_vk_map_box),
   the texels whose red plus blue (its alpha on the top screen: ff_screen.cpp alpha_from_color) pass 80 (of 510) give its
   extent (the rooms and markers, not the faint ground drawn around them) as texture coordinates (u across, v along the
   image's rows, as the game's quad samples it). PWR_FF_MAP_BOX=1: the extent each time, and the first read-back
   written to map_readback.ppm (2: each one). */
static Img mrb_img; static Ring mrb_buf; static uint32_t mrb_w, mrb_h; static int mrb_pending, mrb_set, mrb_state;
static unsigned mrb_batch, mrb_use, mrb_keeps; static float mrb_uv[4];
static void map_readback(VkImage from, uint32_t w, uint32_t h, uint32_t S) {
    if (mrb_pending || (mrb_keeps++ & 7) || w * h > 512u * 512u) return;
    if (mrb_img.img && (mrb_w != w || mrb_h != h)) img_retire(&mrb_img);
    if (!mrb_img.img) {
        if (img_create(&mrb_img, w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(&mrb_img, 0, sizeof mrb_img); return; }
        to_general(cb_draw, mrb_img.img, VK_IMAGE_ASPECT_COLOR_BIT);
        mrb_w = w; mrb_h = h;
    }
    if (!mrb_buf.buf && ring_init(&mrb_buf, 512 * 512 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1)) { ring_free(&mrb_buf); return; }
    VkImageBlit bl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int)(w * S), (int)(h * S), 1 } },
                       .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { (int)w, (int)h, 1 } } };
    vkCmdBlitImage(cb_draw, from, VK_IMAGE_LAYOUT_GENERAL, mrb_img.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy cp = { .bufferOffset = 0, .bufferRowLength = w, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, h, 1 } };
    vkCmdCopyImageToBuffer(cb_draw, mrb_img.img, VK_IMAGE_LAYOUT_GENERAL, mrb_buf.buf, 1, &cp);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    mrb_pending = 1; mrb_set = cur_set; mrb_batch = batch_no; mrb_use = set_uses[cur_set];
}
/* pica.c (GX thread): the map's visible part as texture coordinates u0 v0 u1 v1; 1 found, 2 nothing visible, 0 not known */
int pica_vk_map_box(float uv[4]) {
    GL_FWD(0);   /* (OpenGL: not known, the whole map's backing) */
    if (state != 1) return 0;
    if (mrb_pending) {
        const BatchSet *b = &sets[mrb_set];
        const int submitted = !(recording && batch_no == mrb_batch);
        if (submitted && (set_uses[mrb_set] != mrb_use || !b->in_flight || gx_fence_done(b->fence))) {
            mrb_pending = 0;
            const uint8_t *p = mrb_buf.ptr;
            int x0 = (int)mrb_w, y0 = (int)mrb_h, x1 = -1, y1 = -1;
            for (uint32_t y = 0; y < mrb_h; y++)
                for (uint32_t x = 0; x < mrb_w; x++) {
                    const uint8_t *t = p + ((size_t)y * mrb_w + x) * 4;
                    if (t[0] + t[2] <= 80) continue;   /* (rooms 80 and up; the faint ground around them under 80) */
                    if ((int)x < x0) x0 = (int)x; if ((int)x > x1) x1 = (int)x; if ((int)y < y0) y0 = (int)y; if ((int)y > y1) y1 = (int)y;
                }
            mrb_state = x1 < 0 ? 2 : 1;
            if (x1 >= 0) { mrb_uv[0] = (float)x0 / mrb_w; mrb_uv[1] = (float)y0 / mrb_h; mrb_uv[2] = (float)(x1 + 1) / mrb_w; mrb_uv[3] = (float)(y1 + 1) / mrb_h; }
            static int log = -1; if (log < 0) log = getenv("PWR_FF_MAP_BOX") ? atoi(getenv("PWR_FF_MAP_BOX")) : 0;
            if (log) {
                fprintf(stderr, "mapbox: what shows of the map: texels %d..%d x %d..%d of %ux%u\n", x0, x1, y0, y1, mrb_w, mrb_h);
                static int dumped;
                FILE *f = dumped++ && log < 2 ? NULL : fopen("map_readback.ppm", "wb");   /* (2: each time) */
                if (f) { fprintf(f, "P6 %u %u 255\n", mrb_w, mrb_h); for (uint32_t i = 0; i < mrb_w * mrb_h; i++) fwrite(p + i * 4, 1, 3, f); fclose(f); }
            }
        }
    }
    if (!mrb_state) return 0;
    memcpy(uv, mrb_uv, sizeof mrb_uv);
    return mrb_state;
}
int pica_vk_map_keep(uint32_t addr, uint32_t w, uint32_t h) {
    GL_FWD(pica_gl_map_keep(addr, w, h));
    if (state != 1) return 0;
    Surf *s = NULL;
    for (int i = 0; i < nsurf && !s; i++) if (!surfs[i].depth && !surfs[i].sub && surfs[i].addr == addr && surfs[i].w == w && surfs[i].h == h && surfs[i].fmt == 0) s = &surfs[i];
    if (!s || !s->im.img) return 0;
    const uint32_t S = (uint32_t)cur_scale;
    int fresh = 0;
    if (!map_img.img || map_w != w || map_h != h || map_scale != (int)S) {
        if (map_img.img) img_retire(&map_img);
        map_valid = 0;
        if (img_create(&map_img, w * S, h * S, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(&map_img, 0, sizeof map_img); return 0; }
        map_w = w; map_h = h; map_scale = (int)S; fresh = 1;
    }
    begin_batch();
    seal();   /* the picture's draws recorded so far reach cb_draw first */
    barrier_all(cb_draw, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    if (fresh) to_general(cb_draw, map_img.img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageCopy ic = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                       .extent = { w * S, h * S, 1 } };
    vkCmdCopyImage(cb_draw, s->im.img, VK_IMAGE_LAYOUT_GENERAL, map_img.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    map_readback(s->im.img, w, h, S);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT);
    map_valid = 1;
    if (vtrace) fprintf(stderr, "vk: the map's picture kept from %08x %ux%u\n", addr, w, h);
    return 1;
}
int pica_vk_map_valid(void) { GL_FWD(pica_gl_map_valid()); return state == 1 && map_valid; }
static void map_drop(void) { if (map_img.img) img_retire(&map_img); memset(&map_img, 0, sizeof map_img); map_valid = 0; }

/* A CPU TextureCopy of one repeated word (a MemoryFill's bytes) into whole tiles of a copy alias: Federation Force's glow
   chain blanks its scene copy's padding columns (240..255 of 256, memory rows 0..399) this way every frame, right before
   halving it. Taken as a write, it invalidated the alias and the whole chain ran on the CPU (read back, halved three
   times, uploaded again: half the GX thread's time on a Steam Deck, 2026-12-15). Done here instead: the guest bytes as
   the CPU would write them, the same rectangle filled on the alias's image (a 1x1 image of that color, blitted), and
   the alias kept. 1 when done. */
static Img fill_img; static int fill_fresh = 1;
static int texcopy_fill_alias(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line) {
    const uint32_t ow = (out_line & 0xffff) * 16, og = (out_line >> 16) * 16, iw = (in_line & 0xffff) * 16, ig = (in_line >> 16) * 16;
    if (!ow || !size || size % ow || (size & 3) || (ow & 3)) return 0;
    CopyAlias *a = NULL;   /* the destination: inside one valid RGBA8 alias */
    const uint32_t chunks = size / ow, last = out + (chunks - 1) * (ow + og) + ow;
    for (int i = 0; i < MAX_ALIAS && !a; i++) { CopyAlias *c = &aliases[i]; if (c->valid && c->fmt == 0 && c->im.img && out >= c->addr && last <= c->addr + c->span) a = c; }
    if (!a) return 0;
    const uint32_t row = a->w * 32, off = out - a->addr;   /* row: one tile row (8 pixel rows) of RGBA8 */
    if (ow + og != row || off % 256 || ow % 256 || (off % row) + ow > row) return 0;
    const uint32_t x0 = (off % row) / 256 * 8, wpx = ow / 256 * 8, r0 = off / row * 8, rows = chunks * 8;
    if (r0 + rows > a->h) return 0;
    /* the source's guest bytes must be current: no copy alias over them, and every target there cleared by a MemoryFill
       since it was last drawn (pending_clear) with no download on its way (a render target's or an alias's bytes read
       as the zeros a fill had left before them, and the scene copy and the last glow step were taken for fills) */
    const uint32_t ispan = iw ? size + (size / iw) * ig : size;
    for (int i = 0; i < MAX_ALIAS; i++) if (aliases[i].valid && in < aliases[i].addr + aliases[i].span && aliases[i].addr < in + ispan) return 0;
    for (int i = 0; i < nsurf; i++) { const Surf *t = &surfs[i]; if (in < t->addr + surf_size(t) && t->addr < in + ispan && (!t->pending_clear || t->wb_pending)) return 0; }
    uint32_t v; memcpy(&v, g_mem + in, 4);   /* the source: one word throughout (its input gaps skipped) */
    for (uint32_t done = 0, p = in; done < size;) {
        const uint32_t run = iw && iw < size - done ? iw : size - done;
        for (uint32_t i = 0; i < run; i += 4) { uint32_t x; memcpy(&x, g_mem + p + i, 4); if (x != v) return 0; }
        done += run; p += run + (iw ? ig : 0);
    }
    if (a->checked_list != list_no) { a->checked_list = list_no; if (hash_mem(a->addr, a->span) != a->hash) { a->valid = 0; return 0; } }
    for (int i = 0; i < MAX_ALIAS; i++) {   /* other copies put off there: noted below (whole tiles), else the CPU's way */
        const CopyAlias *c = &aliases[i];
        if (c == a || !c->valid || !c->deferred || c->addr >= last || out >= c->addr + c->span) continue;
        for (uint32_t k = 0; k < chunks; k++) if (!alias_sup_aligned(c, out + k * (ow + og), out + k * (ow + og) + ow)) return 0;
    }
    /* targets whose downloads have not landed: the tiles written noted on them (copy_overtakes), so landing later keeps
       these bytes (before 2026-12-15 those downloads had always landed before this) */
    copy_overtakes(out, size, ow, og, a);
    for (uint32_t k = 0; k < chunks; k++) sup_unmark(a->sup, &a->sup_any, a->addr, a->span, 256, out + k * (ow + og), out + k * (ow + og) + ow);   /* (current again) */
    if (!fill_img.img) {
        if (img_create(&fill_img, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
        fill_fresh = 1;
    }
    for (uint32_t k = 0; k < chunks; k++) { uint8_t *d = g_mem + out + k * (ow + og); for (uint32_t i = 0; i < ow; i += 4) memcpy(d + i, &v, 4); }
    const uint32_t S = (uint32_t)cur_scale;
    begin_batch();
    seal();   /* after the draws and copies recorded so far */
    barrier_all(cb_draw, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    if (fill_fresh) { to_general(cb_draw, fill_img.img, VK_IMAGE_ASPECT_COLOR_BIT); fill_fresh = 0; }
    const uint8_t *b = (const uint8_t *)&v;   /* RGBA8 in memory: A, B, G, R */
    VkClearColorValue cv = { .float32 = { b[3] / 255.f, b[2] / 255.f, b[1] / 255.f, b[0] / 255.f } };
    VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(cb_draw, fill_img.img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    /* memory rows r0..r0+rows-1: image rows H-r0-rows .. H-r0-1 */
    VkImageBlit bl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { 1, 1, 1 } },
                       .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                       .dstOffsets = { { (int)(x0 * S), (int)((a->h - r0 - rows) * S), 0 }, { (int)((x0 + wpx) * S), (int)((a->h - r0) * S), 1 } } };
    vkCmdBlitImage(cb_draw, fill_img.img, VK_IMAGE_LAYOUT_GENERAL, a->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    a->hash = hash_mem(a->addr, a->span); a->batch = batch_no;
    if (vtrace) fprintf(stderr, "vk: texcopy %08x -> %08x size %x: one word (%08x) into the copy at %08x: x %u..%u, rows %u..%u, on the GPU too\n",
                        in, out, size, v, a->addr, x0, x0 + wpx - 1, r0, r0 + rows - 1);
    return 1;
}

/* The newest GPU image holding the 256 bytes at p (one RGBA8 tile): a target whose bytes have not reached guest memory
   (download not landed, that tile not overwritten since; or drawn in this batch) or a copy put off. 1 found (o: its image
   and the tile's place there, guest pixels), 0 guest memory has them, -1 not on a tile grid (or a depth buffer the game
   reads lies over it, newer): can't. */
typedef struct { VkImage img; uint32_t x, y, seq; } TileOwner;
static int tile_owner(uint32_t p, TileOwner *o) {
    int found = 0;
    for (int i = 0; i < nsurf; i++) {
        const Surf *s = &surfs[i];
        if (s->sub || p < s->addr || p >= s->addr + surf_size(s)) continue;
        const int cur = recording && s->dirty_batch == batch_no;
        if (!s->wb_pending && !cur) continue;
        if (s->depth) continue;   /* (below) */
        if (s->fmt != 0 || (s->w & 7) || (s->h & 7) || (p - s->addr) % 256) return -1;
        if (!cur && surf_sup_some(s, p, p + 256)) continue;   /* overwritten since: guest memory or a copy has it */
        if (found && (int32_t)(s->drawn_seq - o->seq) <= 0) continue;
        const uint32_t t = (p - s->addr) / 256, tw = s->w / 8;
        o->img = s->im.img; o->x = (t % tw) * 8; o->y = s->h - 8 * (t / tw + 1); o->seq = s->drawn_seq; found = 1;
    }
    if (!found) o->seq = 0;
    for (int i = 0; i < MAX_ALIAS; i++) {
        const CopyAlias *a = &aliases[i];
        if (!a->valid || !a->deferred || !a->im.img || p < a->addr || p >= a->addr + a->span || !alias_region_ok(a)) continue;
        if ((p - a->addr) % 256 || (a->w & 7)) return -1;
        const uint32_t t = (p - a->addr) / 256, tw = a->w / 8, r = t / tw, c = t % tw;
        if (r >= a->ch / 8 || c >= a->cw / 8) continue;   /* outside what its copy wrote */
        if (a->sup_any && t < SUP_TILES && (a->sup[t >> 3] >> (t & 7) & 1)) continue;
        if (found && (int32_t)(a->seq - o->seq) <= 0) continue;
        o->img = a->im.img; o->x = c * 8; o->y = a->h - 8 * (r + 1); o->seq = a->seq; found = 1;
    }
    for (int i = 0; i < nsurf; i++) {   /* a depth buffer the game reads back, drawn there later: its bytes (the CPU's way) */
        const Surf *s = &surfs[i];
        if (!s->depth || s->sub || !s->read_back || p < s->addr || p >= s->addr + surf_size(s)) continue;
        if ((s->wb_pending || (recording && s->dirty_batch == batch_no)) && (!found || (int32_t)(s->drawn_seq - o->seq) > 0)) return -1;
    }
    return found;
}

/* records the n tiles at in (their owners: ow_/own, tile_owner) into dst, an image of w x h guest pixels at the internal
   resolution in the textures' row order. Source tile t goes to dst's tile d0 + (t / ct) * cs + t % ct (row-major, w / 8
   tiles a row: runs of ct tiles every cs, for a copy with gaps; ct = n for one run): guest memory's tiles uploaded, the
   GPU's copied, tile runs merged along rows. 0 when the upload buffer is full (nothing usable recorded). */
static Img tup_img; static uint32_t tup_w, tup_h;
static int tiles_record(const Img *dst, int fresh, uint32_t w, uint32_t h, uint32_t in, uint32_t n, const TileOwner *ow_, uint8_t *own, int guest,
                        uint32_t d0, uint32_t ct, uint32_t cs) {
    const uint32_t S = (uint32_t)cur_scale, c = w / 8;
#define TILE_D(t) (d0 + ((t) / ct) * cs + (t) % ct)
    begin_batch();
    seal();   /* after the draws and copies recorded so far */
    barrier_all(cb_draw, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    if (fresh) to_general(cb_draw, dst->img, VK_IMAGE_ASPECT_COLOR_BIT);
    if (guest) {   /* guest memory's tiles at 1x, in their places in a w x h picture, then blitted there run by run */
        VkBuffer ub; VkDeviceSize uo;
        uint8_t *d = up_alloc((VkDeviceSize)w * h * 4, &ub, &uo);
        if (!d) return 0;
        if (!tup_img.img || tup_w < w || tup_h < h) {
            if (tup_img.img) img_retire(&tup_img);
            tup_w = w > tup_w ? w : tup_w; tup_h = h > tup_h ? h : tup_h;
            if (img_create(&tup_img, tup_w, tup_h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(&tup_img, 0, sizeof tup_img); tup_w = tup_h = 0; return 0; }
            to_general(cb_draw, tup_img.img, VK_IMAGE_ASPECT_COLOR_BIT);
        }
        static VkImageBlit gb[1024]; uint32_t ng = 0;
        for (uint32_t t = 0; t < n; t++) {
            if (own[t]) continue;
            const uint8_t *src = g_mem + in + t * 256;
            const uint32_t D = TILE_D(t), X = (D % c) * 8, Y = (D / c) * 8;   /* memory line Y + y: image row h - 1 - (Y + y) */
            for (uint32_t y = 0; y < 8; y++) for (uint32_t x = 0; x < 8; x++) {
                const uint8_t *p = src + (mx[x] + my[y]) * 4; uint8_t *q = d + ((size_t)(h - 1 - (Y + y)) * w + X + x) * 4;
                q[0] = p[3]; q[1] = p[2]; q[2] = p[1]; q[3] = p[0];   /* RGBA8 in memory: A, B, G, R */
            }
            const int y0 = (int)(h - Y - 8);
            VkImageBlit *g = ng ? &gb[ng - 1] : NULL;
            if (g && g->srcOffsets[0].y == y0 && g->srcOffsets[1].x == (int)X) { g->srcOffsets[1].x += 8; g->dstOffsets[1].x += 8 * (int)S; continue; }
            if (ng == 1024) return 0;
            gb[ng++] = (VkImageBlit){ .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { (int)X, y0, 0 }, { (int)X + 8, y0 + 8, 1 } },
                                      .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { (int)(X * S), y0 * (int)S, 0 }, { (int)((X + 8) * S), (y0 + 8) * (int)S, 1 } } };
        }
        VkBufferImageCopy cp = { .bufferOffset = uo, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, h, 1 } };
        vkCmdCopyBufferToImage(cb_draw, ub, tup_img.img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdBlitImage(cb_draw, tup_img.img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, ng, gb, VK_FILTER_NEAREST);
        barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    {   /* the GPU's tiles, image by image (runs along a row merged) */
        static VkImageCopy rg[1024];
        for (uint32_t t0 = 0; t0 < n; t0++) {
            if (!own[t0]) continue;
            const VkImage img = ow_[t0].img; uint32_t nr = 0;
            for (uint32_t t = t0; t < n; t++) {
                if (!own[t] || ow_[t].img != img) continue;
                own[t] = 0;
                const uint32_t D = TILE_D(t);
                const int sx = (int)(ow_[t].x * S), sy = (int)(ow_[t].y * S), dx = (int)((D % c) * 8 * S), dy = (int)((h - 8 * (D / c + 1)) * S);
                VkImageCopy *p = nr ? &rg[nr - 1] : NULL;
                if (p && p->srcOffset.y == sy && p->dstOffset.y == dy && p->srcOffset.x + (int)p->extent.width == sx && p->dstOffset.x + (int)p->extent.width == dx) { p->extent.width += 8 * S; continue; }
                if (nr == 1024) { vkCmdCopyImage(cb_draw, img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, nr, rg); nr = 0; }
                rg[nr++] = (VkImageCopy){ .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffset = { sx, sy, 0 },
                                          .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffset = { dx, dy, 0 }, .extent = { 8 * S, 8 * S, 1 } };
            }
            if (nr) vkCmdCopyImage(cb_draw, img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, nr, rg);
        }
    }
#undef TILE_D
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    return 1;
}

/* A TextureCopy of whole RGBA8 tiles with no gaps between lines: Federation Force moves eight 120x120 pictures on one
   place each at its top screen's scratch VRAM (0x1F300000 + n * 0xE100), twice a frame through stretches of a Blast Ball
   match. On the CPU each chain waited for the glow passes under it to reach guest memory (~8 ms on a Steam Deck,
   2026-12-15). Done on the GPU instead: tile by tile from wherever each one's newest bytes are (tile_owner: a target's or
   a copy's image, else guest memory, uploaded) into a copy of its own at the destination, its bytes put off like the
   other copies'; targets drawn there later take its tiles (tile_overlay). Only when something there is the GPU's (else
   the CPU's copy, as exact and cheap). 1 when done. */
const char *tt_why;   /* (gsp.c PWR_GX_STATS: why the last TextureCopy took the CPU's way) */
static int texcopy_tiles(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line) {
    tt_why = "";
    const uint32_t iw = (in_line & 0xffff) * 16, ig = (in_line >> 16) * 16, ow = (out_line & 0xffff) * 16, og = (out_line >> 16) * 16;
    if (sup_off() || !size || size % 256 || size > 0x100000 || (in & 255) || (out & 255) || (ig && iw < size) || (og && ow < size) ||
        (out < in + size && in < out + size)) { tt_why = "not whole tiles without gaps, or overlapping"; return 0; }
    const uint32_t n = size / 256, S = (uint32_t)cur_scale;
    uint32_t c = 64; while (n % c) c--;
    const uint32_t w = 8 * c, h = 8 * (n / c);
    if (h > 2048) { tt_why = "too tall"; return 0; }
    static TileOwner ow_[4096]; static uint8_t own[4096];
    int gpu = 0, guest = 0;
    for (uint32_t t = 0; t < n; t++) {
        const int r = tile_owner(in + t * 256, &ow_[t]);
        if (r < 0) { tt_why = "a source tile off the grid, or a depth buffer read back over it"; return 0; }
        own[t] = (uint8_t)r; gpu += r; guest += !r;
    }
    int dest = 0;   /* anything of the GPU's at the destination (else the CPU's copy needs no wait) */
    for (int i = 0; i < nsurf && !dest; i++) { const Surf *s = &surfs[i]; dest = (s->wb_pending || (recording && s->dirty_batch == batch_no)) && out < s->addr + surf_size(s) && s->addr < out + size; }
    for (int i = 0; i < MAX_ALIAS && !dest; i++) { const CopyAlias *a = &aliases[i]; dest = a->valid && a->deferred && out < a->addr + a->span && a->addr < out + size; }
    if (!gpu && !dest) { tt_why = "nothing of the GPU's there (the CPU's copy needs no wait)"; return 0; }
    for (int i = 0; i < nsurf; i++) {   /* downloads not landed there: their tiles noted below, so each must be on our grid */
        const Surf *s = &surfs[i];
        if (s->wb_pending && out < s->addr + surf_size(s) && s->addr < out + size && !surf_sup_aligned(s, out, out + size)) { tt_why = "a download not landed at the destination, off its grid"; return 0; }
    }
    for (int i = 0; i < MAX_ALIAS; i++) {
        const CopyAlias *a = &aliases[i];
        if (a->valid && a->deferred && out < a->addr + a->span && a->addr < out + size && !(a->addr >= out && a->addr + a->span <= out + size) && !alias_sup_aligned(a, out, out + size)) { tt_why = "a copy put off at the destination, off its grid"; return 0; }
    }
    CopyAlias *a = alias_take(out, size, NULL);
    if (!a) { tt_why = "no copy slot"; return 0; }
    for (uint32_t t = 0; t < n; t++) if (own[t] && a->im.img && ow_[t].img == a->im.img) { tt_why = "its slot holds the source"; return 0; }
    int fresh = 0;
    if (!a->im.img || a->w != w || a->h != h) {
        if (a->im.img) img_retire(&a->im);
        if (img_create(&a->im, w * S, h * S, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(a, 0, sizeof *a); return 0; }
        fresh = 1;
    }
    if (!tiles_record(&a->im, fresh, w, h, in, n, ow_, own, guest, 0, n, 0)) { tt_why = "upload buffer full"; return 0; }
    /* what it overwrites: downloads not landed (tiles noted), copies put off (wholly under it: owe nothing; else noted),
       copies already in guest memory (stand for nothing there any more) */
    for (int i = 0; i < nsurf; i++) { Surf *s = &surfs[i]; if (s->wb_pending && out < s->addr + surf_size(s) && s->addr < out + size) surf_sup_mark(s, out, out + size); }
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *x = &aliases[i];
        if (x == a || !x->valid || out >= x->addr + x->span || x->addr >= out + size) continue;
        if (!x->deferred) { x->valid = 0; continue; }
        if (x->addr >= out && x->addr + x->span <= out + size) { x->deferred = 0; x->valid = 0; alias_sup_clear(x); }
        else alias_sup_mark(x, out, out + size);
    }
    a->addr = out; a->w = w; a->h = h; a->fmt = 0; a->span = size; a->valid = 1; a->deferred = 1; a->cw = w; a->ch = h; a->batch = batch_no; a->tiles = 1;
    alias_sup_clear(a); a->seq = ++g_surf_seq; a->rok = 0;
    a->hash = hash_mem(out, size); a->checked_list = list_no;
    if (vtrace) fprintf(stderr, "vk: texcopy %08x -> %08x size %x: GPU, tile by tile (%d of %u from the GPU's images)\n", in, out, size, gpu, n);
    return 1;
}

/* A TextureCopy of whole tiles into a copy put off, line by line (gaps between the destination's lines): Federation
   Force fills its scene copy's padding (columns 240..255 of 256, every tile row) from 0x1F05DC00, zeros most of the time
   (texcopy_fill_alias) but in stretches of a Blast Ball match its glow target's pixels: on the CPU, each waited for that
   target and the copy to reach guest memory (~7 ms, every frame there, on a Steam Deck; 2026-12-15). Done on the GPU into
   the copy's own image instead, when the destination is tiles it holds or exactly the columns its copy left (all its
   rows; it then holds those too). 1 when done. */
static int texcopy_into_alias(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line) {
    const uint32_t iw = (in_line & 0xffff) * 16, ig = (in_line >> 16) * 16, ow = (out_line & 0xffff) * 16, og = (out_line >> 16) * 16;
    if (sup_off() || !size || !ow || !og || ow > size || (ig && iw < size) || size % ow || ow % 256 || (ow + og) % 256 || (in & 255) || (out & 255)) { tt_why = "not whole tiles into a copy's lines"; return 0; }
    const uint32_t chunks = size / ow, step = ow + og, last = out + (chunks - 1) * step + ow, n = size / 256, ct = ow / 256;
    if (in < last && out < in + size) { tt_why = "overlapping"; return 0; }
    CopyAlias *A = NULL;
    for (int i = 0; i < MAX_ALIAS && !A; i++) {
        CopyAlias *c = &aliases[i];
        if (c->valid && c->deferred && c->im.img && c->fmt == 0 && !(c->w & 7) && alias_region_ok(c) && out >= c->addr && last <= c->addr + c->span &&
            !((out - c->addr) % 256) && step == c->w * 32) A = c;
    }
    if (!A) { tt_why = "no copy put off there with those lines"; return 0; }
    const uint32_t tw = A->w / 8, r0 = (out - A->addr) / step, c0 = ((out - A->addr) % step) / 256;
    const int inside = c0 + ct <= A->cw / 8 && r0 + chunks <= A->ch / 8;
    const int extend = c0 == A->cw / 8 && c0 + ct == tw && r0 == 0 && chunks == A->ch / 8;
    if (!inside && !extend) { tt_why = "not the tiles a copy holds, nor the columns it left"; return 0; }
    for (int i = 0; i < nsurf; i++) {   /* nothing drawn over the copy since it was made (its tiles are newer than any target's there) */
        const Surf *s = &surfs[i];
        if ((s->wb_pending || (recording && s->dirty_batch == batch_no)) && A->addr < s->addr + surf_size(s) && s->addr < A->addr + A->span && (int32_t)(s->drawn_seq - A->seq) > 0) { tt_why = "a target drawn over the copy since"; return 0; }
    }
    static TileOwner ow_[4096]; static uint8_t own[4096];
    if (n > 4096) { tt_why = "too big"; return 0; }
    int gpu = 0, guest = 0;
    for (uint32_t t = 0; t < n; t++) {
        const int r = tile_owner(in + t * 256, &ow_[t]);
        if (r < 0) { tt_why = "a source tile off the grid, or a depth buffer read back over it"; return 0; }
        if (r && ow_[t].img == A->im.img) { tt_why = "the copy is its own source"; return 0; }
        own[t] = (uint8_t)r; gpu += r; guest += !r;
    }
    for (int i = 0; i < nsurf; i++) {   /* downloads not landed at the destination: noted below, so on our grid */
        const Surf *s = &surfs[i];
        if (!s->wb_pending || s->addr >= last || out >= s->addr + surf_size(s)) continue;
        for (uint32_t k = 0; k < chunks; k++) if (!surf_sup_aligned(s, out + k * step, out + k * step + ow)) { tt_why = "a download not landed at the destination, off its grid"; return 0; }
    }
    for (int i = 0; i < MAX_ALIAS; i++) {
        const CopyAlias *c = &aliases[i];
        if (c == A || !c->valid || !c->deferred || c->addr >= last || out >= c->addr + c->span) continue;
        for (uint32_t k = 0; k < chunks; k++) if (!alias_sup_aligned(c, out + k * step, out + k * step + ow)) { tt_why = "another copy put off at the destination, off its grid"; return 0; }
    }
    if (!tiles_record(&A->im, 0, A->w, A->h, in, n, ow_, own, guest, r0 * tw + c0, ct, tw)) { tt_why = "upload buffer full"; return 0; }
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->wb_pending && s->addr < last && out < s->addr + surf_size(s)) for (uint32_t k = 0; k < chunks; k++) surf_sup_mark(s, out + k * step, out + k * step + ow);
    }
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *c = &aliases[i];
        if (c == A || !c->valid || c->addr >= last || out >= c->addr + c->span) continue;
        if (!c->deferred) { c->valid = 0; continue; }
        for (uint32_t k = 0; k < chunks && c->deferred; k++) alias_sup_mark(c, out + k * step, out + k * step + ow);
    }
    for (uint32_t k = 0; k < chunks; k++) sup_unmark(A->sup, &A->sup_any, A->addr, A->span, 256, out + k * step, out + k * step + ow);
    if (extend) A->cw = A->w;
    A->seq = ++g_surf_seq; A->batch = batch_no; A->rok = 0;   /* (its guest bytes untouched: its hash stands) */
    if (vtrace) fprintf(stderr, "vk: texcopy %08x -> %08x size %x: GPU, into the copy at %08x (%s; %d of %u tiles from the GPU's images)\n",
                        in, out, size, A->addr, extend ? "the columns it left, held from now on" : "tiles it holds", gpu, n);
    return 1;
}

/* gsp.c, before it makes the destination's guest bytes current (which wrote the whole copy back, a wait for the GPU):
   such a fill done here first. 1 when done. */
int pica_vk_texture_copy_fill(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line) {
    static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_GPUCOPY") != NULL;
    GL_FWD(pica_gl_texture_copy_fill(in, out, size, in_line, out_line));
    if (state != 1 || off) return 0;
    return texcopy_fill_alias(in, out, size, in_line, out_line);
}

/* gsp.c: 1 when a TextureCopy done on the GPU notes the tiles it overwrites on downloads not landed (copy_overtakes), so
   they need not land first (the OpenGL renderer and PWR_VK_NO_GPUCOPY=1: they do) */
int pica_vk_copy_overtakes(void) {
    static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_GPUCOPY") != NULL || sup_off();
    GL_FWD(0);
    return state == 1 && !off;
}
int pica_vk_texture_copy(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line) {
    static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_GPUCOPY") != NULL;   /* A/B: the CPU copies as before */
    GL_FWD(pica_gl_texture_copy(in, out, size, in_line, out_line));
    tt_why = "";
    if (state != 1 || off) return 0;
    /* (the copies and downloads at the destination: copy_overtakes, once the copy is sure to be done here) */
    Surf *s = NULL;
    for (int i = 0; i < nsurf; i++) if (!surfs[i].depth && !surfs[i].sub && surfs[i].addr == in && surfs[i].synced && surf_size(&surfs[i]) == size &&
                                        !surf_sup_some(&surfs[i], in, in + size)) { s = &surfs[i]; break; }   /* (its image not stale there) */
    if (!s) {   /* a copy alias of that whole size there, copied as it is (Federation Force's last glow step, 32x64, moved
                   on to the texture its pass samples, every frame: its write-back was a wait for the GPU) */
        const uint32_t iw0 = (in_line & 0xffff) * 16, ig0 = (in_line >> 16) * 16, ow0 = (out_line & 0xffff) * 16, og0 = (out_line >> 16) * 16;
        CopyAlias *src = NULL;
        for (int i = 0; i < MAX_ALIAS && !src; i++)
            if (aliases[i].valid && aliases[i].im.img && aliases[i].addr == in && aliases[i].fmt == 0 && aliases[i].w * aliases[i].h * 4u == size) src = &aliases[i];
        if (src && src->sup_any) src = NULL;   /* (overwritten in part since: its image is stale there) */
        if (src && iw0 == ow0 && !ig0 && !og0 && src->checked_list != list_no) { src->checked_list = list_no; if (hash_mem(in, src->span) != src->hash) { src->valid = 0; src = NULL; } }
        if (src && iw0 == ow0 && !ig0 && !og0) {
            const uint32_t S = (uint32_t)cur_scale;
            CopyAlias *a = alias_take(out, size, src);
            if (a) {
                if (!a->im.img || a->w != src->w || a->h != src->h) {
                    if (a->im.img) img_retire(&a->im);
                    if (img_create(&a->im, src->w * S, src->h * S, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(a, 0, sizeof *a); a = NULL; }
                    else { begin_batch(); seal(); to_general(cb_draw, a->im.img, VK_IMAGE_ASPECT_COLOR_BIT); }
                }
            }
            if (a) {
                copy_overtakes(out, size, ow0, og0, src);
                begin_batch();
                seal();
                barrier_all(cb_draw, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
                VkImageCopy ic = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                   .extent = { src->w * S, src->h * S, 1 } };
                vkCmdCopyImage(cb_draw, src->im.img, VK_IMAGE_LAYOUT_GENERAL, a->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
                barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
                a->addr = out; a->w = src->w; a->h = src->h; a->fmt = 0; a->span = size; a->valid = 1;
                a->deferred = 1; a->cw = src->cw; a->ch = src->ch; a->batch = batch_no; alias_sup_clear(a); a->tiles = src->tiles;
                a->hash = hash_mem(out, size); a->checked_list = list_no;
                a->seq = ++g_surf_seq; a->rok = 0;
                if (vtrace) fprintf(stderr, "vk: texcopy %08x -> %08x size %x: GPU (the copy there, %ux%u)\n", in, out, size, src->w, src->h);
                return 1;
            }
        }
        if (texcopy_tiles(in, out, size, in_line, out_line) || texcopy_into_alias(in, out, size, in_line, out_line)) return 1;
        if (vtrace) fprintf(stderr, "vk: texcopy %08x -> %08x size %x: CPU (no target of that size there; lines %x %x)\n", in, out, size, in_line, out_line);
        return 0;
    }
    uint32_t bpp = surf_bpp(s), iw = (in_line & 0xffff) * 16, ig = (in_line >> 16) * 16, ow = (out_line & 0xffff) * 16, og = (out_line >> 16) * 16;
    if (iw != s->w * 8 * bpp || ig || ow != iw || (iw + og) % (8 * bpp)) {
        if (texcopy_tiles(in, out, size, in_line, out_line) || texcopy_into_alias(in, out, size, in_line, out_line)) return 1;
        if (vtrace) fprintf(stderr, "vk: texcopy %08x -> %08x size %x: CPU (lines %x %x)\n", in, out, size, in_line, out_line);
        return 0;
    }   /* whole tile rows, repacked with a gap */
    uint32_t W = (iw + og) / (8 * bpp), H = 8; while (H < s->h) H <<= 1;   /* the texture's shape: its width from the stride, power-of-two height */
    uint32_t S = (uint32_t)cur_scale, span = (s->h / 8) * (iw + og);
    copy_overtakes(out, size, ow, og, NULL);
    CopyAlias *a = alias_take(out, span, NULL);
    if (!a) return 0;
    int fresh = 0;
    if (!a->im.img || a->w != W || a->h != H) {
        if (a->im.img) img_retire(&a->im);
        if (img_create(&a->im, W * S, H * S, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(a, 0, sizeof *a); return 0; }
        fresh = 1;
    }
    begin_batch();
    seal();   /* the draws recorded so far (the target's) reach cb_draw before the copy */
    barrier_all(cb_draw, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    if (fresh) {
        to_general(cb_draw, a->im.img, VK_IMAGE_ASPECT_COLOR_BIT);
        VkClearColorValue cv = { .float32 = { 0, 0, 0, 0 } }; VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cb_draw, a->im.img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
        barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    VkImageCopy ic = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                       .dstOffset = { 0, (int32_t)((H - s->h) * S), 0 }, .extent = { s->w * S, s->h * S, 1 } };
    vkCmdCopyImage(cb_draw, s->im.img, VK_IMAGE_LAYOUT_GENERAL, a->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT);
    a->addr = out; a->w = W; a->h = H; a->fmt = (uint32_t)s->fmt; a->span = span; a->valid = 1;
    a->deferred = 1; a->cw = s->w; a->ch = s->h; a->batch = batch_no; alias_sup_clear(a); a->tiles = 0;   /* guest bytes made from the image when needed */
    a->hash = hash_mem(out, span); a->checked_list = list_no;
    a->seq = ++g_surf_seq; a->rok = 0;
    if (vtrace) fprintf(stderr, "vk: texcopy %08x -> %08x size %x: GPU (%ux%u)\n", in, out, size, W, H);
    return 1;
}

/* The outputs of scaled (downscaling) DisplayTransfers: Samus Returns' bloom and light-shaft chains (bloom_scale). Both
   paths note them, the GPU's (pica_vk_transfer_gpu) and the CPU's (pica_vk_display_transfer); only the CPU's did before,
   so the Bloom setting missed a chain that never took the CPU's path (the right eye's glow stayed at full strength with
   Bloom at 0). The most recent BLOOM_OUTS, as the game's buffers can move between areas. */
#define BLOOM_OUTS 16
static uint32_t bloom_out[BLOOM_OUTS]; static int nbloom_out, bloom_next;
static void bloom_out_note(uint32_t out, uint32_t flags) {
    if (!((flags >> 24) & 3)) return;
    for (int k = 0; k < nbloom_out; k++) if (bloom_out[k] == out) return;
    bloom_out[bloom_next] = out; bloom_next = (bloom_next + 1) % BLOOM_OUTS;
    if (nbloom_out < BLOOM_OUTS) nbloom_out++;
}

/* GX DisplayTransfer of such an alias, halved (Samus Returns' bloom and light-shaft chains: 256x512 -> 128x256 -> 64x128
   -> 32x64, tiled RGBA8): a linear blit between the aliases at the internal resolution (guest bytes: alias_writeback).
   1 when done here. */
int pica_vk_transfer_gpu(uint32_t in, uint32_t out, uint32_t in_dim, uint32_t out_dim, uint32_t flags) {
    static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_GPUCOPY") != NULL;   /* A/B: the CPU copies as before */
    GL_FWD(pica_gl_transfer_gpu(in, out, in_dim, out_dim, flags));
    if (state != 1 || off) return 0;
    uint32_t iw = in_dim & 0xffff, ih = in_dim >> 16, ow = (out_dim & 0xffff) / 2, oh = (out_dim >> 16) / 2;
    /* scale 2x2, both sides tiled (bit 5 with bit 1 clear), RGBA8 to RGBA8, no flip */
    if (((flags >> 24) & 3) != 2 || !((flags >> 5) & 1) || ((flags >> 1) & 1) || (flags & 1) || ((flags >> 8) & 7) || ((flags >> 12) & 7) || ow * 2 != iw || oh * 2 != ih) {
        if (vtrace) fprintf(stderr, "vk: transfer %08x %ux%u -> %08x %ux%u flags %x: not a GPU halving\n", in, iw, ih, out, out_dim & 0xffff, out_dim >> 16, flags);
        return 0;
    }
    /* the source: a copy at that address as wide, at least as tall (Federation Force's glow chain reads 256x400 of the
       scene's 256x512 copy, then 128x208, 64x112: its buffers' heights rounded up to 16; Samus Returns' are powers of two,
       the same size). Memory rows 0..ih-1 are the copy image's last ih rows. Before 2026-12-15 only the same size was
       taken, and Federation Force's whole chain ran on the CPU every frame (read back, halved three times, uploaded
       again): half the GX thread's time on a Steam Deck. */
    CopyAlias *src = NULL;
    for (int i = 0; i < MAX_ALIAS; i++)
        if (aliases[i].valid && aliases[i].addr == in && aliases[i].w == iw && aliases[i].h >= ih && aliases[i].fmt == 0 && (!src || aliases[i].h == ih)) src = &aliases[i];
    if (!src) { if (vtrace) fprintf(stderr, "vk: transfer %08x %ux%u -> %08x flags %x: no copy of it on the GPU\n", in, iw, ih, out, flags); return 0; }
    if (src->sup_any) { if (vtrace) fprintf(stderr, "vk: transfer %08x -> %08x: its copy overwritten in part since\n", in, out); return 0; }
    if (src->checked_list != list_no) { src->checked_list = list_no; if (hash_mem(in, src->span) != src->hash) { src->valid = 0; return 0; } }
    {   /* what it writes (memory rows 0..oh-1): copies put off wholly under it owe nothing any more, others there are
           overtaken (copy_overtakes: noted, or written back first), as are downloads not landed; the rest of the
           rounded-up rows no longer stand for their textures (as before) */
        const uint32_t wend = out + ow * oh * 4, rend = out + ow * ((oh + 15u) & ~15u) * 4;
        for (int i = 0; i < MAX_ALIAS; i++) { CopyAlias *c = &aliases[i]; if (c != src && c->deferred && c->addr >= out && c->addr + c->span <= wend) { c->deferred = 0; alias_sup_clear(c); } }
        copy_overtakes(out, ow * oh * 4, 0, 0, src);
        for (int i = 0; i < MAX_ALIAS; i++) if (&aliases[i] != src && aliases[i].valid && !aliases[i].deferred && aliases[i].addr < rend && out < aliases[i].addr + aliases[i].span) aliases[i].valid = 0;
    }
    uint32_t S = (uint32_t)cur_scale;
    CopyAlias *a = alias_take(out, ow * ((oh + 15u) & ~15u) * 4, src);
    if (!a) return 0;
    /* its image as tall as the game's buffer there will be: oh rounded up to 16 (rows oh.. clear), so the next halving
       and the texture made of it (32x64 of a 32x56 result) find it */
    const uint32_t OH = (oh + 15u) & ~15u;
    int fresh = 0;
    if (!a->im.img || a->w != ow || a->h != OH) {
        if (a->im.img) img_retire(&a->im);
        if (img_create(&a->im, ow * S, OH * S, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(a, 0, sizeof *a); return 0; }
        fresh = 1;
    }
    begin_batch();
    seal();
    barrier_all(cb_draw, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    if (fresh) {
        to_general(cb_draw, a->im.img, VK_IMAGE_ASPECT_COLOR_BIT);
        if (OH != oh) {
            VkClearColorValue cv = { .float32 = { 0, 0, 0, 0 } }; VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(cb_draw, a->im.img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
            barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        }
    }
    /* memory rows 0..ih-1 of the source: its image's last ih rows; into memory rows 0..oh-1: the last oh of this one */
    VkImageBlit bl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, (int)((src->h - ih) * S), 0 }, { (int)(iw * S), (int)(src->h * S), 1 } },
                       .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { 0, (int)((OH - oh) * S), 0 }, { (int)(ow * S), (int)(OH * S), 1 } } };
    vkCmdBlitImage(cb_draw, src->im.img, VK_IMAGE_LAYOUT_GENERAL, a->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    a->addr = out; a->w = ow; a->h = OH; a->fmt = 0; a->span = ow * OH * 4; a->valid = 1;
    a->deferred = 1; a->cw = ow; a->ch = oh; a->batch = batch_no; alias_sup_clear(a); a->tiles = 0;
    a->hash = hash_mem(out, a->span); a->checked_list = list_no;
    a->seq = ++g_surf_seq; a->rok = 0;
    bloom_out_note(out, flags);
    if (vtrace) fprintf(stderr, "vk: transfer %08x %ux%u -> %08x %ux%u (of %ux%u): GPU\n", in, iw, ih, out, ow, oh, ow, OH);
    return 1;
}

/* tex_get: the texture is such a copy and its guest bytes are still the copy's */
static VkImageView alias_view(uint32_t addr, uint32_t w, uint32_t h, int fmt, int levels) {
    if (levels != 1) return VK_NULL_HANDLE;
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *a = &aliases[i];
        if (!a->valid || a->addr != addr || a->w != w || a->h != h || (int)a->fmt != fmt || a->sup_any) continue;
        if (a->checked_list != list_no) { a->checked_list = list_no; if (hash_mem(addr, a->span) != a->hash) { a->valid = 0; return VK_NULL_HANDLE; } }
        return a->im.view;
    }
    return VK_NULL_HANDLE;
}

/* A texture pack's replacement prepared on a pack worker (rf/textures.cpp), so the GX thread only records its copy:
   its pixels in a staging buffer of its own and its image with the whole mip chain (this cache's view takes the levels
   it needs). On a Steam Deck the GX thread had spent up to 17 ms copying a 4096x4096 PNG into a new buffer and 1-5 ms
   creating its image (2026-11-03). Worker threads: device functions on objects of their own only. */
typedef struct { VkBuffer buf; VkDeviceMemory bmem; VkImage img; VkDeviceMemory imem; uint32_t levels; VkDeviceSize bytes; } Staged;
static void stage_drop(void *p) {
    Staged *st = p; if (!st) return;
    if (st->img) vkDestroyImage(dev, st->img, NULL);
    if (st->imem) vkFreeMemory(dev, st->imem, NULL);
    if (st->buf) vkDestroyBuffer(dev, st->buf, NULL);
    if (st->bmem) vkFreeMemory(dev, st->bmem, NULL);
    free(st);
}
static void *stage_make(const uint8_t *rgba, uint32_t w, uint32_t h) {
    Staged *st = calloc(1, sizeof *st);
    if (!st || !w || !h) { free(st); return NULL; }
    st->levels = 1; while (st->levels < 16 && (w >> st->levels) >= 1 && (h >> st->levels) >= 1) st->levels++;   /* as tex_replace's at most */
    VkDeviceSize n = (VkDeviceSize)w * h * 4; uint8_t *ptr;
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
    if (vkCreateBuffer(dev, &bi, NULL, &st->buf)) goto fail;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, st->buf, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    if (vkAllocateMemory(dev, &ai, NULL, &st->bmem) || vkBindBufferMemory(dev, st->buf, st->bmem, 0) || vkMapMemory(dev, st->bmem, 0, n, 0, (void **)&ptr)) goto fail;
    memcpy(ptr, rgba, (size_t)n);
    vkUnmapMemory(dev, st->bmem);
    VkImageCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { w, h, 1 }, .mipLevels = st->levels, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (vkCreateImage(dev, &ci, NULL, &st->img)) goto fail;
    vkGetImageMemoryRequirements(dev, st->img, &mr);
    VkMemoryAllocateInfo ii = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    if (vkAllocateMemory(dev, &ii, NULL, &st->imem) || vkBindImageMemory(dev, st->img, st->imem, 0)) goto fail;
    st->bytes = mr.size;
    return st;
fail:
    stage_drop(st);
    return NULL;
}

/* A texture pack's replacement, once its PNG has loaded (rf/textures.cpp): its own image, level 0 from the PNG
   (rows already in this cache's order) and mipmaps generated down past the game's own levels, by its scale. Prepared by
   a pack worker (above) when it could be; else through up_alloc: a pack's big textures (the interface atlas at
   4096x2048 is 32 MB, some 4096x4096) don't fit the upload ring and get a buffer of their own (through the ring alone
   they never loaded: the game's own texture showed) */
static void tex_replace(Tex *t) {
    const uint8_t *px; uint32_t rw, rh; void *staged = NULL; int prepared = 0;
    BatchSet *bset = &sets[cur_set];
    if (bset->nsbuf == MAX_SBUF) return;   /* this batch has taken enough of them: the next batch */
    /* the face-button icon sheets get the device's icons drawn into their pixels: uploaded here */
    int r = rf_texture_take(t->rep_key, !t->glyph_sheet, &staged, &px, &rw, &rh);
    if (r < 0) { t->rep_key = 0; return; }
    if (r == 0 || !rw || !rh) { stage_drop(staged); return; }
    int extra = 0; while (extra < 6 && (t->w << (extra + 1)) <= rw && (t->h << (extra + 1)) <= rh) extra++;
    uint32_t levels = 1; while ((int)levels < t->levels + extra && (rw >> levels) >= 1 && (rh >> levels) >= 1) levels++;
    VkBuffer ub; VkDeviceSize off = 0;
    if (staged) {
        Staged *st = staged; prepared = 1;
        if (levels > st->levels) levels = st->levels;
        VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = st->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1 } };
        VkImageView view;
        if (vkCreateImageView(dev, &vi, NULL, &view)) { stage_drop(st); t->rep_key = 0; return; }
        t->rep = (Img){ st->img, st->imem, view, st->bytes };
        bset->sbuf[bset->nsbuf] = st->buf; bset->smem[bset->nsbuf] = st->bmem; bset->nsbuf++;   /* freed after this batch */
        ub = st->buf;
        free(st);
    } else {
        VkDeviceSize n = (VkDeviceSize)rw * rh * 4;
        uint8_t *dst = up_alloc(n, &ub, &off);
        if (!dst) return;   /* the ring is full (or this batch's own buffers are used up): the next batch */
        if (img_create_mip(&t->rep, rw, rh, levels, VK_FORMAT_R8G8B8A8_UNORM,
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            memset(&t->rep, 0, sizeof t->rep); t->rep_key = 0; return;
        }
        memcpy(dst, px, (size_t)n);
        if (t->glyph_sheet) rf_glyph_patch(t->glyph_sheet, dst, rw, rh);   /* the device's face-button icons, at the pack's size */
    }
    rf_texture_done(t->rep_key);
    to_general(cb_up, t->rep.img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkBufferImageCopy cp = { .bufferOffset = off, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { rw, rh, 1 } };
    vkCmdCopyBufferToImage(cb_up, ub, t->rep.img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    for (uint32_t l = 1; l < levels; l++) {
        barrier_all(cb_up, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        int32_t sw = (int32_t)(rw >> (l - 1)), sh = (int32_t)(rh >> (l - 1)), dw = (int32_t)(rw >> l), dh = (int32_t)(rh >> l);
        VkImageBlit b = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l - 1, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { sw ? sw : 1, sh ? sh : 1, 1 } },
                          .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { dw ? dw : 1, dh ? dh : 1, 1 } } };
        vkCmdBlitImage(cb_up, t->rep.img, VK_IMAGE_LAYOUT_GENERAL, t->rep.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_LINEAR);
    }
    t->rep_extra = extra;
    g_vk_tex_uploads++;
    static int trace = -1; if (trace < 0) trace = getenv("PWR_TEXPACK_TRACE") != NULL;
    if (trace) fprintf(stderr, "texpack: %08x %ux%u fmt %d levels %d -> %ux%u (%u levels%s) key %016llX\n", t->addr, t->w, t->h, t->fmt, t->levels, rw, rh, levels,
                       prepared ? ", prepared" : "", (unsigned long long)t->rep_key);
}

/* A texture whose tiles the GPU holds in ways the paths below don't cover: Federation Force's final pass samples its glow
   picture (a 256x416 target, as 256x512) after its picture chain (texcopy_tiles) moved tiles over it, which waited for
   all of them to reach guest memory and uploaded it at 1x (2026-12-15). Assembled tile by tile instead (tile_owner,
   tiles_record), again only for a new list or when an owner there changed. */
typedef struct { uint32_t addr, w, h, list, seq; Img im; unsigned use; } TileTex;
#define MAX_TILETEX 4
static TileTex ttex[MAX_TILETEX]; static unsigned ttex_use;
static VkImageView tex_tiles(uint32_t addr, uint32_t w, uint32_t h, int fmt, int levels) {
    if (sup_off() || fmt != 0 || levels != 1 || (w & 7) || (h & 7) || (addr & 255) || !recording) return VK_NULL_HANDLE;
    const uint32_t n = w * h / 64;
    if (n > 4096) return VK_NULL_HANDLE;
    static TileOwner ow_[4096]; static uint8_t own[4096];
    int gpu = 0, guest = 0; uint32_t sig = 0;
    for (uint32_t t = 0; t < n; t++) {
        const int r = tile_owner(addr + t * 256, &ow_[t]);
        if (r < 0) return VK_NULL_HANDLE;
        own[t] = (uint8_t)r; gpu += r; guest += !r;
        if (r && (int32_t)(ow_[t].seq - sig) > 0) sig = ow_[t].seq;
    }
    if (!gpu) return VK_NULL_HANDLE;
    TileTex *x = NULL;
    for (int i = 0; i < MAX_TILETEX && !x; i++) if (ttex[i].im.img && ttex[i].addr == addr && ttex[i].w == w && ttex[i].h == h) x = &ttex[i];
    if (x && x->list == list_no && x->seq == sig) { x->use = ++ttex_use; return x->im.view; }
    int fresh = 0;
    if (!x) {
        for (int i = 0; i < MAX_TILETEX && !x; i++) if (!ttex[i].im.img) x = &ttex[i];
        if (!x) { x = &ttex[0]; for (int i = 1; i < MAX_TILETEX; i++) if (ttex[i].use < x->use) x = &ttex[i]; img_retire(&x->im); }
        memset(x, 0, sizeof *x);
        const uint32_t S = (uint32_t)cur_scale;
        if (img_create(&x->im, w * S, h * S, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(x, 0, sizeof *x); return VK_NULL_HANDLE; }
        x->addr = addr; x->w = w; x->h = h; fresh = 1;
    }
    if (!tiles_record(&x->im, fresh, w, h, addr, n, ow_, own, guest, 0, n, 0)) return VK_NULL_HANDLE;
    x->list = list_no; x->seq = sig; x->use = ++ttex_use;
    if (vtrace) fprintf(stderr, "vk: texture %08x %ux%u assembled tile by tile on the GPU (%d of %u tiles from its images)\n", addr, w, h, gpu, n);
    return x->im.view;
}

/* image view for a texture unit's current registers; NULL when the upload ring is full (caller flushes) */
/* A texture over a render target of the same width and format but another height (2026-11-24, Federation Force's glow:
   its blur targets 32x56, 64x112, 128x208 and 256x416 are sampled as the power-of-two textures 32x64, 64x128, 128x256
   and 256x512): the target's rows copied on the GPU into an image of the texture's size, at the internal resolution,
   in the textures' row order (as pica_vk_texture_copy places them: memory row m at image row h - 1 - m); rows past the
   target stay black (they hold stale memory on the 3DS too). Before, such a texture flushed the batch and waited for the
   target's pixels to reach guest memory, then uploaded them: several GPU round trips a frame. Copied again only when
   the target changed (draw_seq). PWR_VK_NO_RT_VIEW=1: as before. */
typedef struct { uint32_t addr, w, h, src_seq; const Surf *src; Img im; unsigned use; } RtView;
#define MAX_RTV 12
static RtView rtv[MAX_RTV]; static unsigned rtv_use;
/* (addr: the texture's, at the target's address or whole tile rows into it: Federation Force samples the 32x64 halves
   of its 32x128 glow targets, 2026-12-15) */
static VkImageView rt_view(Surf *s, uint32_t addr, uint32_t w, uint32_t h) {
    static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_RT_VIEW") != NULL;
    if (off || !recording || addr < s->addr || (addr - s->addr) % (w * 32) || (addr - s->addr) / (w * 4) >= s->h) return VK_NULL_HANDLE;
    const uint32_t S = (uint32_t)cur_scale, o = (addr - s->addr) / (w * 4);   /* o: the target's memory rows before it */
    RtView *r = NULL;
    for (int i = 0; i < MAX_RTV && !r; i++) if (rtv[i].im.img && rtv[i].addr == addr && rtv[i].w == w && rtv[i].h == h) r = &rtv[i];
    int fresh = 0;
    if (!r) {
        for (int i = 0; i < MAX_RTV && !r; i++) if (!rtv[i].im.img) r = &rtv[i];
        if (!r) { r = &rtv[0]; for (int i = 1; i < MAX_RTV; i++) if (rtv[i].use < r->use) r = &rtv[i]; img_retire(&r->im); }
        memset(r, 0, sizeof *r);
        if (img_create(&r->im, w * S, h * S, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(r, 0, sizeof *r); return VK_NULL_HANDLE; }
        r->addr = addr; r->w = w; r->h = h; fresh = 1;
    }
    r->use = ++rtv_use;
    if (!fresh && r->src == s && r->src_seq == s->draw_seq) return r->im.view;   /* unchanged since its copy */
    seal();   /* the target's draws recorded so far reach cb_draw first */
    barrier_all(cb_draw, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    if (fresh) {
        to_general(cb_draw, r->im.img, VK_IMAGE_ASPECT_COLOR_BIT);
        VkClearColorValue cv = { .float32 = { 0, 0, 0, 0 } }; VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cb_draw, r->im.img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
        barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    const uint32_t rows = s->h - o < h ? s->h - o : h;   /* its memory rows 0 .. rows-1 (the target's o ..): the target's image rows s->h - o - rows .., the view's h - rows .. */
    VkImageCopy ic = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffset = { 0, (int32_t)((s->h - o - rows) * S), 0 },
                       .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffset = { 0, (int32_t)((h - rows) * S), 0 },
                       .extent = { w * S, rows * S, 1 } };
    vkCmdCopyImage(cb_draw, s->im.img, VK_IMAGE_LAYOUT_GENERAL, r->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT);
    r->src = s; r->src_seq = s->draw_seq;
    if (vtrace) fprintf(stderr, "vk: texture %08x %ux%u from the target %08x %ux%u on the GPU\n", addr, w, h, s->addr, s->w, s->h);
    return r->im.view;
}
/* a texture at whole tile rows into a target, wholly inside it, as wide and in its format (rt_view) */
static int rt_inside(const Surf *s, uint32_t addr, uint32_t w, uint32_t h, int fmt, int levels) {
    return !sup_off() && !s->depth && !s->sub && s->fmt == 0 && fmt == 0 && levels == 1 && s->w == w && addr > s->addr && !((addr - s->addr) % (w * 32)) &&
           addr + w * h * 4 <= s->addr + surf_size(s);
}
static VkImageView tex_get_(int unit, int *full);
static VkImageView tex_get(int unit, int *full) { uint64_t t0 = prof_quick(); VkImageView v = tex_get_(unit, full); g_prof_tex_ns += prof_quick() - t0; return v; }
static VkImageView tex_get_(int unit, int *full) {
    tex_lod_extra[unit] = 0; tex_packed[unit] = 0;
    static const int dimr[3] = { 0x082, 0x092, 0x09A }, addrr[3] = { 0x085, 0x095, 0x09D }, fmtr[3] = { 0x08E, 0x096, 0x09E };
    if ((R(addrr[unit]) & 0x0fffffffu) == PICA_MAP_TEX) return map_valid ? map_img.view : white.view;   /* the map's kept picture */
    uint32_t dim = R(dimr[unit]);
    uint32_t h = dim & 0x7ff, w = (dim >> 16) & 0x7ff, addr = pa_to_va(R(addrr[unit]) << 3);
    int fmt = (int)(R(fmtr[unit]) & 15);
    if (!w || !h || !addr || fmt > 13) return white.view;
    static const int lodr[3] = { 0x084, 0x094, 0x09C };
    static int nomip = -1; if (nomip < 0) nomip = getenv("PWR_VK_NOMIP") != NULL;   /* A/B switch: level 0 only */
    int levels = nomip ? 1 : (int)(R(lodr[unit]) >> 16 & 15) + 1;   /* max level (highest index) + 1 */
    while (levels > 1 && ((w >> (levels - 1)) < 8 || (h >> (levels - 1)) < 8)) levels--;   /* 8x8 is the smallest swizzle tile */
    uint32_t size = 0; for (int l = 0; l < levels; l++) size += (w >> l) * (h >> l) * (uint32_t)pica_tex_bpp[fmt] / 8;
    static long tdbg = -2; if (tdbg == -2) { const char *e = getenv("PWR_VK_TEXDBG"); tdbg = e ? strtol(e, NULL, 16) : -1; }   /* which path a texture takes */
    if (tdbg == (long)addr) {
        static long after = -2; if (after == -2) { const char *e = getenv("PWR_VK_TEXDBG_AFTER"); after = e ? atol(e) : 0; }   /* from that list on */
        static int nt; if ((long)list_no >= after && nt++ < 200) {
            fprintf(stderr, "vk tex %08x %ux%u fmt %d list %u batch %u:", addr, w, h, fmt, list_no, batch_no);
            for (int i = 0; i < nsurf; i++) { Surf *s = &surfs[i];
                if (addr >= s->addr + surf_size(s) || s->addr >= addr + size) continue;
                fprintf(stderr, " [surf %08x %ux%u fmt %d depth %d dirty_batch %u%s]", s->addr, s->w, s->h, s->fmt, s->depth, s->dirty_batch, s == cur_c ? " current" : ""); }
            fprintf(stderr, " recording %d into %08x %ux%u", recording, cur_c ? cur_c->addr : 0, cur_c ? cur_c->w : 0, cur_c ? cur_c->h : 0);
            fputc('\n', stderr); }
    }
    {   /* PWR_TEX_TRACE: each texture (once) sampled by draws into 240x400 or 240x320 targets, with the targets it lies in */
        static int fdbg = -1; if (fdbg < 0) fdbg = getenv("PWR_TEX_TRACE") ? 1 : 0;
        if (fdbg && cur_c) {
            static uint64_t seen[512]; static int nseen; uint64_t k = (uint64_t)addr << 32 ^ (uint64_t)w << 20 ^ (uint64_t)h << 8 ^ (uint64_t)fmt << 4 ^ (uint64_t)cur_c->addr;
            int dup = 0; for (int j = 0; j < nseen; j++) dup |= seen[j] == k;
            if (!dup && nseen < 512) { seen[nseen++] = k;
                fprintf(stderr, "textrace: into %08x %ux%u: tex %08x %ux%u fmt %d levels %d", cur_c->addr, cur_c->w, cur_c->h, addr, w, h, fmt, levels);
                for (int i = 0; i < nsurf; i++) { Surf *s = &surfs[i]; if (addr >= s->addr + surf_size(s) || s->addr >= addr + size) continue;
                    fprintf(stderr, " [target %08x %ux%u fmt %d depth %d dirty %u/%u]", s->addr, s->w, s->h, s->fmt, s->depth, s->dirty_batch, batch_no); }
                fputc('\n', stderr); }
        }
    }
    for (int i = 0; i < nsurf; i++) {   /* render-to-texture */
        Surf *s = &surfs[i];
        if (s->depth || s->dirty_batch != batch_no || !recording || addr >= s->addr + surf_size(s) || s->addr >= addr + size) continue;
        /* the whole target in its own format, and not the target being drawn: sample its image (same row order) */
        if (s->addr == addr && s->w == w && s->h == h && s->fmt == fmt && s != cur_c) { seal_before_draw = 1; return s->im.view; }
        if (s->addr == addr && s->w == w && s->fmt == 0 && fmt == 0 && levels == 1 && s != cur_c) { VkImageView v = rt_view(s, addr, w, h); if (v) return v; }
        if (rt_inside(s, addr, w, h, fmt, levels) && s != cur_c) { VkImageView v = rt_view(s, addr, w, h); if (v) return v; }   /* whole tile rows into it */
        *full = 1; return NULL;   /* otherwise its pixels must reach guest memory first */
    }
    for (int i = 0; i < nsurf; i++) {   /* ...or drawn in an earlier batch, its pixels still on their way to guest memory */
        Surf *s = &surfs[i];
        if (s->depth || !s->wb_pending || s->addr != addr || s->w != w || s->fmt != 0 || fmt != 0 || levels != 1 || s == cur_c) continue;
        if (surf_sup_some(s, addr, addr + size)) continue;   /* its image is stale there (overwritten since): from guest memory */
        VkImageView v = rt_view(s, addr, w, h); if (v) return v;
    }
    {   /* ...whole tile rows into one, the newest there, when nothing newer lies over the texture's bytes */
        Surf *b = NULL;
        for (int i = 0; i < nsurf; i++) {
            Surf *s = &surfs[i];
            if (!s->wb_pending || s == cur_c || !rt_inside(s, addr, w, h, fmt, levels) || surf_sup_some(s, addr, addr + size)) continue;
            if (!b || (int32_t)(s->drawn_seq - b->drawn_seq) > 0) b = s;
        }
        int newer = 0;
        for (int i = 0; b && i < nsurf && !newer; i++) {
            const Surf *s = &surfs[i];
            newer = s != b && s->wb_pending && addr < s->addr + surf_size(s) && s->addr < addr + size && !surf_sup_all(s, addr, addr + size) && (int32_t)(s->drawn_seq - b->drawn_seq) > 0;
        }
        for (int i = 0; b && i < MAX_ALIAS && !newer; i++) {
            const CopyAlias *a = &aliases[i];
            newer = a->valid && a->deferred && addr < a->addr + a->span && a->addr < addr + size && (int32_t)(a->seq - b->drawn_seq) > 0;
        }
        if (b && !newer) { VkImageView v = rt_view(b, addr, w, h); if (v) return v; }
    }
    { VkImageView av = alias_view(addr, w, h, fmt, levels); if (av) return av; }   /* a render target copied here, at the internal resolution */
    { VkImageView tv = tex_tiles(addr, w, h, fmt, levels); if (tv) return tv; }   /* the GPU's tiles otherwise (no wait for them) */
    if (vtrace) snprintf(wb_ctx, sizeof wb_ctx, "the texture %08x %ux%u fmt%d", addr, w, h, fmt);
    wb_complete_range(addr, addr + size, NULL);   /* a target drawn in an earlier batch, or a GPU copy put off: its bytes are the texture's */
    wb_ctx[0] = 0;
    Tex *t = NULL;
    for (int i = 0; i < ntex; i++) if (texs[i].addr == addr && texs[i].w == w && texs[i].h == h && texs[i].fmt == fmt && texs[i].levels == levels) { t = &texs[i]; break; }
    int need = 0;
    if (!t) {
        for (int i = 0; i < ntex && !t; i++) if (!texs[i].w) t = &texs[i];   /* (one let go) */
        if (!t) {
            if (ntex == cap_tex) { cap_tex = cap_tex ? cap_tex * 2 : 256; texs = realloc(texs, (size_t)cap_tex * sizeof *texs); }
            t = &texs[ntex++];
        }
        memset(t, 0, sizeof *t);
        t->addr = addr; t->w = w; t->h = h; t->fmt = fmt; t->levels = levels;
        img_create_mip(&t->im, w, h, (uint32_t)levels, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        to_general(cb_up, t->im.img, VK_IMAGE_ASPECT_COLOR_BIT);
        t->hash = hash_mem(addr, size); t->checked_list = list_no; need = 1;
    } else if (t->checked_list != list_no) {
        t->checked_list = list_no;
        uint64_t hh = hash_mem(addr, size);
        if (hh != t->hash) {
            t->hash = hh; need = 1;
            if (t->used_batch == batch_no) {   /* already sampled in this batch: the new bytes go to a new image */
                img_retire(&t->im);
                img_create_mip(&t->im, w, h, (uint32_t)levels, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                to_general(cb_up, t->im.img, VK_IMAGE_ASPECT_COLOR_BIT);
            }
        }
    }
    if (!need && !t->glyph_sheet && t->glyph_ver != rf_glyph_version()) {   /* not a sheet when it came: one found since? */
        t->glyph_ver = rf_glyph_version();
        if (w >= 64 && h >= 64 && rf_glyph_sheet(g_mem + addr, w, h, fmt)) need = 2;
    }
    if (!need && t->glyph_sheet && t->glyph_ver != rf_glyph_version()) need = 2;   /* another device's face-button icons: again */
    if (need == 2) {
        need = 1;
        if (t->used_batch == batch_no) {
            img_retire(&t->im);
            img_create_mip(&t->im, w, h, (uint32_t)levels, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
            to_general(cb_up, t->im.img, VK_IMAGE_ASPECT_COLOR_BIT);
        }
    }
    if (need) {   /* new bytes: a texture pack may replace them (looked up by their hash, rf/textures.cpp) */
        t->glyph_sheet = rf_glyph_sheet(g_mem + addr, w, h, fmt); t->glyph_ver = rf_glyph_version();
        static int ptrace = -1; if (ptrace < 0) ptrace = getenv("PWR_TEXPACK_TRACE") != NULL;
        if (ptrace && t->rep.img) fprintf(stderr, "texpack: %08x %ux%u fmt %d changed: its replacement dropped\n", addr, w, h, fmt);
        if (t->rep.img) img_retire(&t->rep);
        t->rep_extra = 0;
        t->find_pending = 0;
        t->rep_key = rf_textures_active() ? rf_texture_find(g_mem + addr, w, h, fmt, t->hash, &t->find_pending) : 0;
    } else if (t->find_pending)   /* a pack worker works out its hash: asked again (the game's texture shows meanwhile) */
        t->rep_key = rf_texture_find(g_mem + addr, w, h, fmt, t->hash, &t->find_pending);
    if (g_rf_dump_gen && (need || t->dump_gen != g_rf_dump_gen)) {   /* "Dump game textures": offered once (rf/textures.cpp) */
        t->dump_gen = g_rf_dump_gen; rf_texture_dump(g_mem + addr, w, h, fmt, t->hash);
    }
    if (need && tex_upload(t)) { t->checked_list = 0; t->hash = 0; *full = 1; return NULL; }   /* hash 0: re-upload after the flush */
    if (t->rep_key && !t->rep.img) tex_replace(t);
    t->used_batch = t->last_batch = batch_no; t->used_ms = tex_ms;
    if (t->rep.img) { tex_lod_extra[unit] = t->rep_extra; tex_packed[unit] = 1; return t->rep.view; }
    return t->im.view;
}

/* ---------------- samplers / pipelines ---------------- */
static VkSampler samplers[1 << 16];
void pica_vk_quality(int resolution, int aniso) {
    q_res = resolution < 1 ? 1 : resolution > 10 ? 10 : resolution; q_aniso = aniso < 1 ? 1 : aniso;
#ifdef RF_OPENGL
    pica_gl_quality(resolution, aniso);
#endif
}
static VkSampler sampler_for(int unit) {
    static const int parr[3] = { 0x083, 0x093, 0x09B };
    uint32_t par = R(parr[unit]);
    static const int lodr[3] = { 0x084, 0x094, 0x09C };
    int ws = (int)((par >> 12) & 3), wt = (int)((par >> 8) & 3), mag = (int)((par >> 1) & 1), min = (int)((par >> 2) & 1), mip = (int)((par >> 24) & 1);
    if (tex_packed[unit] && rf_smooth_packs()) mag = min = 1;   /* #51: a pack's texture smooth where the game asks for sharp pixels */
    static int nomip = -1; if (nomip < 0) nomip = getenv("PWR_VK_NOMIP") != NULL;
    int maxl = nomip ? 0 : (int)(R(lodr[unit]) >> 16 & 15);   /* tex_get clamps the image's level count; maxLod beyond it is harmless */
    maxl += tex_lod_extra[unit]; if (maxl > 15) maxl = 15;   /* a pack's larger texture: its extra levels */
    /* border mode: filtering near the edge mixes in the sampler's border color, so it must be the game's (0x081/0x091/0x099;
       the shadow projected onto the water uses white, and transparent black drew dotted dark lines along the projection's edges).
       Core Vulkan has three fixed border colors: the closest one here; the shader returns the exact color outside [0,1] */
    uint32_t bcol = R(unit == 0 ? 0x081 : unit == 1 ? 0x091 : 0x099);
    int bord = (bcol >> 24) < 128 ? 0 : ((bcol & 255) + (bcol >> 8 & 255) + (bcol >> 16 & 255)) >= 384 ? 2 : 1;
    if (ws != 1 && wt != 1) bord = 0;
    /* anisotropic filtering: only for linearly filtered textures, capped at what the device allows */
    static float max_aniso = -1; if (max_aniso < 0) { VkPhysicalDeviceFeatures df; VkPhysicalDeviceProperties dp; vkGetPhysicalDeviceFeatures(phys, &df);
        vkGetPhysicalDeviceProperties(phys, &dp); max_aniso = df.samplerAnisotropy ? dp.limits.maxSamplerAnisotropy : 1; }
    int an = (min || mag) && q_aniso > 1 && max_aniso > 1 ? (q_aniso >= 16 ? 4 : q_aniso >= 8 ? 3 : q_aniso >= 4 ? 2 : 1) : 0;
    int key = ws | wt << 2 | mag << 4 | min << 5 | mip << 6 | maxl << 7 | bord << 11 | an << 13;
    /* The LOD bias (bits 0-12: signed, 8 fractional bits) and the lowest level (bits 24-27), as Azahar applies them
       (unused on Federation Force's title and file select, 2026-11-23). Few distinct values: a small table beside the
       plain samplers. */
    const uint32_t lodw = R(lodr[unit]);
    const int bias = (int)(lodw << 19) >> 19, minl = nomip ? 0 : (int)(lodw >> 24 & 15);
    if (bias || minl) {
        static struct { uint64_t key; VkSampler s; } ext[256]; static int next;
        const uint64_t k = (uint64_t)key | (uint64_t)(bias & 0x1fff) << 16 | (uint64_t)minl << 29;
        for (int i = 0; i < next; i++) if (ext[i].key == k) return ext[i].s;
        if (next < 256) {
            { static int told; if (told++ < 3) fprintf(stderr, "pica_vk: a texture with LOD bias %.2f, levels %d-%d\n", bias / 256.0, minl, maxl); }
            static const VkBorderColor bc[3] = { VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE };
            static const VkSamplerAddressMode am[4] = { VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
                                                        VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT };
            VkSamplerCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                .minFilter = min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST, .mipmapMode = mip ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
                .addressModeU = am[ws], .addressModeV = am[wt], .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                .mipLodBias = bias / 256.0f, .minLod = (float)(minl < maxl ? minl : maxl), .maxLod = (float)maxl,
                .borderColor = bc[bord], .anisotropyEnable = an != 0, .maxAnisotropy = an ? fminf((float)(1 << an), max_aniso) : 1.0f };
            ext[next].key = k; vkCreateSampler(dev, &ci, NULL, &ext[next].s);
            return ext[next++].s;
        }
    }
    if (!samplers[key]) {
        static const VkBorderColor bc[3] = { VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE };
        static const VkSamplerAddressMode am[4] = { VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
                                                    VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT };
        VkSamplerCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
            .minFilter = min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST, .mipmapMode = mip ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = am[ws], .addressModeV = am[wt], .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT, .maxLod = (float)maxl,
            .borderColor = bc[bord], .anisotropyEnable = an != 0, .maxAnisotropy = an ? fminf((float)(1 << an), max_aniso) : 1.0f };
        vkCreateSampler(dev, &ci, NULL, &samplers[key]);
    }
    return samplers[key];
}

/* vs: VkShaderModule. nd: the fragment shader without its depth write. sc: the fragment shader's specialization constants
   (pica.frag SC_*: [0] on, then the 6 TEV stages' sources, operands, combiners, scales, 0x0E0, 0x104, 0x080, lighting, Z-buffer,
   then 30-37 the lighting setup: pica_int.h pica_sc_light, 0 when lighting is off).
   Built with memset so the padding compares equal. ds: the Vulkan 1.1 mode's depth, stencil and culling state (ds_pack),
   dynamic state with Vulkan 1.3, where it stays 0 (in what was the struct's padding). Up to 2.0.8 sc had 30 entries
   (PKey30: pwr_shaders.bin's keys then, read by seed_load as unlit keys; #37 added the lighting setup). */
#define NSC 38
typedef struct { uint64_t vs; uint32_t blend; uint8_t blend_on, cmask, has_depth, gpu_vs, nd, pad[3]; uint32_t sc[NSC]; uint32_t ds; } PKey;
typedef struct { uint64_t vs; uint32_t blend; uint8_t blend_on, cmask, has_depth, gpu_vs, nd, pad[3]; uint32_t sc[30]; uint32_t ds; } PKey30;
_Static_assert(sizeof(PKey) == 176 && sizeof(PKey30) == 144, "PKey's size is in pwr_shaders.bin");
/* a draw's depth, stencil and culling state (draw_ds) */
typedef struct { VkCullModeFlags cull; VkCompareOp dop, sfn; VkStencilOp sop[3]; uint8_t dt, dw, ste, sref, scmask, swmask; } DsState;   /* sop: fail, depth fail, pass */
/* the part of it a Vulkan 1.1 pipeline holds (the stencil reference and masks stay dynamic): the compare op only with the
   depth test on, the stencil function and ops only with the stencil test on, so that fewer pipelines differ */
static uint32_t ds_pack(const DsState *s) {
    uint32_t d = 1u << 31 | (uint32_t)s->cull | (uint32_t)s->dt << 2 | (uint32_t)s->dw << 3 | (uint32_t)s->ste << 7;
    if (s->dt) d |= (uint32_t)s->dop << 4;
    if (s->ste) d |= (uint32_t)s->sfn << 8 | (uint32_t)s->sop[0] << 11 | (uint32_t)s->sop[1] << 14 | (uint32_t)s->sop[2] << 17;
    return d;
}
/* Pipelines: specialized ones are compiled on a worker thread; until one is ready its draws use the generic pipeline for the same
   fixed-function state (sc all 0: the shader reads its configuration from the uniforms), queued ahead of the others when missing;
   while neither is ready the draw is skipped (an object missing for a few frames instead of the game stopping). Skipping is only
   for screen-sized targets (eyes, screens: redrawn every frame) and ones drawn in each of the last 8 frames (shadows, bloom);
   anything else (the profile list's Mii icon, faces, the signature) may be drawn once and kept, so its draws wait for a
   pipeline compiled on the spot. Compiled pipelines are kept in
   pwr_pipelines.bin, so this mostly happens the first time an effect appears. PWR_VK_SYNC_PIPES=1: compile every pipeline when
   first needed, as before.
   A full table takes no new pipeline: a new effect draws with its generic one from then on. pwr_shaders.bin (below) keeps the
   SEED_KEEP most recently used, a quarter of the table, so that a run starts with room (#62: it kept every one, with 4096
   places; once 4096 had been saved, each run started full and every effect not seen before stayed on its generic pipeline). */
typedef struct { PKey k; VkPipeline p; atomic_int ready; VkPipeline sp; uint64_t used; int seeded; } Pipe;   /* sp: compiled on the spot while p is still queued; used: use_clock at its last lookup (0: not in this run); seeded: from pwr_shaders.bin (kept in it while still being built) */
#define MAX_PIPES 16384
#define SEED_KEEP 4096
static Pipe pipes[MAX_PIPES]; static int npipes; static uint64_t use_clock;
static int pipe_hash[2 * MAX_PIPES];   /* open addressing: index + 1 into pipes, 0 = empty */
static VkPipelineCache pcache; static atomic_int pcache_dirty; static double pcache_saved;   /* pwr_pipelines.bin in the working directory */
#define PQ_N (MAX_PIPES + 1)   /* (a ring of N holds N - 1: every pipe can be queued at once) */
static int pq[PQ_N], pq_head, pq_tail; static pthread_mutex_t pq_lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t pq_cond = PTHREAD_COND_INITIALIZER;
static atomic_int pipes_pending;
int pica_vk_npipes(void) { GL_FWD(pica_gl_programs()); return npipes; }
/* (twice a draw: two lanes of eight bytes at a time, not one byte after another) */
static uint32_t pkey_hash(const PKey *k) {
    _Static_assert(sizeof(PKey) % 16 == 0, "pkey_hash reads 16 bytes at a time");
    uint64_t a = 0x9E3779B97F4A7C15ull, b = 0xC2B2AE3D27D4EB4Full;
    for (size_t i = 0; i < sizeof *k; i += 16) {
        uint64_t v[2]; memcpy(v, (const uint8_t *)k + i, 16);
        a = (a ^ v[0]) * 0x100000001B3ull; a ^= a >> 29; b = (b ^ v[1]) * 0x100000001B3ull; b ^= b >> 29;
    }
    a = (a ^ (b * 0x9E3779B97F4A7C15ull)) * 0x100000001B3ull;
    return (uint32_t)(a ^ (a >> 32));
}
static VkBlendFactor bf(uint32_t f) {
    static const VkBlendFactor t[15] = { VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE };
    return f < 15 ? t[f] : VK_BLEND_FACTOR_ONE;
}
static VkBlendOp bop(uint32_t e) {
    static const VkBlendOp t[5] = { VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX };
    return e < 5 ? t[e] : VK_BLEND_OP_ADD;
}
/* a pipeline's state from its key, as one struct (its parts point into it): the whole pipeline and its parts
   (make_pipeline_linked) take the same */
typedef struct {
    VkPipelineShaderStageCreateInfo st[2]; VkSpecializationMapEntry me[NSC]; VkSpecializationInfo spi;
    VkVertexInputBindingDescription vb; VkVertexInputAttributeDescription va[6];
    VkPipelineVertexInputStateCreateInfo vi; VkPipelineInputAssemblyStateCreateInfo ia; VkPipelineViewportStateCreateInfo vp;
    VkPipelineRasterizationStateCreateInfo rs; VkPipelineMultisampleStateCreateInfo ms; VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState ba; VkPipelineColorBlendStateCreateInfo cb; VkPipelineDynamicStateCreateInfo dy;
    VkFormat cf; VkPipelineRenderingCreateInfo ri; VkGraphicsPipelineCreateInfo ci; PKey k;
} PState;
static const VkDynamicState pdyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_CULL_MODE,
    VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
    VK_DYNAMIC_STATE_STENCIL_REFERENCE };
static void pstate_init(PState *P, const PKey *kp) {
    memset(P, 0, sizeof *P);
    P->k = *kp; const PKey *k = &P->k;
    P->st[0] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = (VkShaderModule)(uintptr_t)k->vs, .pName = "main" };
    P->st[1] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = k->nd ? fs_nd_mod : fs_mod, .pName = "main" };
    for (uint32_t i = 0; i < NSC; i++) P->me[i] = (VkSpecializationMapEntry){ i, i * 4, 4 };
    P->spi = (VkSpecializationInfo){ NSC, P->me, sizeof k->sc, k->sc };
    P->st[1].pSpecializationInfo = &P->spi;
    P->vb = (VkVertexInputBindingDescription){ 0, sizeof(Vtx), VK_VERTEX_INPUT_RATE_VERTEX };
    const VkVertexInputAttributeDescription va[6] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vtx, pos) }, { 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vtx, col) },
        { 2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vtx, uv) }, { 3, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vtx, uv[2]) },
        { 4, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vtx, quat) }, { 5, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vtx, view) } };
    memcpy(P->va, va, sizeof va);
    P->vi = (VkPipelineVertexInputStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = k->gpu_vs ? 0 : 1, .pVertexBindingDescriptions = &P->vb, .vertexAttributeDescriptionCount = k->gpu_vs ? 0 : 6, .pVertexAttributeDescriptions = P->va };
    P->ia = (VkPipelineInputAssemblyStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    P->vp = (VkPipelineViewportStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    P->rs = (VkPipelineRasterizationStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1 };
    P->ms = (VkPipelineMultisampleStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    P->ds = (VkPipelineDepthStencilStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    P->ba = (VkPipelineColorBlendAttachmentState){ .blendEnable = k->blend_on,
        .srcColorBlendFactor = bf(k->blend >> 16 & 15), .dstColorBlendFactor = bf(k->blend >> 20 & 15), .colorBlendOp = bop(k->blend & 7),
        .srcAlphaBlendFactor = bf(k->blend >> 24 & 15), .dstAlphaBlendFactor = bf(k->blend >> 28 & 15), .alphaBlendOp = bop(k->blend >> 8 & 7),
        .colorWriteMask = k->cmask };
    P->cb = (VkPipelineColorBlendStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &P->ba };
    P->dy = (VkPipelineDynamicStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = sizeof pdyn / sizeof *pdyn, .pDynamicStates = pdyn };
    P->cf = VK_FORMAT_R8G8B8A8_UNORM;
    P->ri = (VkPipelineRenderingCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &P->cf,
        .depthAttachmentFormat = k->has_depth ? depth_format : VK_FORMAT_UNDEFINED, .stencilAttachmentFormat = k->has_depth && has_stencil ? depth_format : VK_FORMAT_UNDEFINED };
    P->ci = (VkGraphicsPipelineCreateInfo){ .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &P->ri, .stageCount = 2, .pStages = P->st,
        .pVertexInputState = &P->vi, .pInputAssemblyState = &P->ia, .pViewportState = &P->vp, .pRasterizationState = &P->rs, .pMultisampleState = &P->ms,
        .pDepthStencilState = &P->ds, .pColorBlendState = &P->cb, .pDynamicState = &P->dy, .layout = playout };
    /* the depth, stencil and culling state from the key (static_ds: the Vulkan 1.1 mode, ARM's driver); the 1.1 mode's
       pipelines are for a render pass of these formats */
    static const VkDynamicState dyn11[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE };
    if (static_ds) {
        uint32_t d = k->ds;
        P->rs.cullMode = d & 3; P->rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        P->ds.depthTestEnable = d >> 2 & 1; P->ds.depthWriteEnable = d >> 3 & 1; P->ds.depthCompareOp = (VkCompareOp)(d >> 4 & 7);
        P->ds.stencilTestEnable = d >> 7 & 1;
        P->ds.front = P->ds.back = (VkStencilOpState){ .failOp = (VkStencilOp)(d >> 11 & 7), .passOp = (VkStencilOp)(d >> 17 & 7),
                                                       .depthFailOp = (VkStencilOp)(d >> 14 & 7), .compareOp = (VkCompareOp)(d >> 8 & 7) };
        P->dy.dynamicStateCount = sizeof dyn11 / sizeof *dyn11; P->dy.pDynamicStates = dyn11;
    }
    if (g_vk_rp) {
        P->ci.pNext = NULL;
        P->ci.renderPass = vk_rp_get(P->cf, VK_IMAGE_LAYOUT_GENERAL, VK_ATTACHMENT_LOAD_OP_LOAD, k->has_depth ? depth_format : VK_FORMAT_UNDEFINED, has_stencil,
                                     VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE);
    }
}

/* ---------------- pipelines built from parts (VK_EXT_graphics_pipeline_library) ----------------
   On a Steam Deck (RADV) a pipeline using one of the game's translated vertex shaders took 2.6-3.3 s to compile, the
   driver compiling that whole vertex shader again for each pipeline; the mission briefing stood still ~22 s on nine of
   them (2026-12-15). Built from four parts instead, each kept for the run (and in pwr_pipelines.bin): the vertex input
   (two kinds), the vertex shader with the rasterization state (once per shader: the slow part, once), the fragment
   shader with its specialization and depth state (one per material, quick), and the blending with the output formats.
   A pipeline is then their link, without cross-stage optimization: milliseconds. video.c g_vk_gpl: RADV with fast
   linking (PWR_VK_GPL=0|1 chooses); not for the Vulkan 1.1 mode or depth state in the pipelines (static_ds). */
extern int g_vk_gpl;
#ifdef VK_EXT_graphics_pipeline_library
enum { PART_VI, PART_PR, PART_FS, PART_FO };
typedef struct { uint8_t part, len; uint8_t key[168]; VkPipeline p; int state; } GPart;   /* state: 0 being built, 1 ready, -1 failed */
#define GPART_N 8192
static GPart gparts[GPART_N]; static int gparts_used;
static pthread_mutex_t gpart_lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t gpart_cond = PTHREAD_COND_INITIALIZER;
unsigned g_vk_parts_built[4]; double g_vk_parts_ms[4];   /* (PWR_GX_STATS-free: the trace and the 2 s lines can show them) */
static VkPipeline gpart_make(const PKey *kp, int part) {
    PState P; pstate_init(&P, kp);
    static const VkGraphicsPipelineLibraryFlagsEXT fl[4] = { VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT,
        VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT };
    static const VkDynamicState d_pr[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE };
    static const VkDynamicState d_fs[] = { VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE };
    static const VkDynamicState d_fo[] = { VK_DYNAMIC_STATE_BLEND_CONSTANTS };
    VkGraphicsPipelineLibraryCreateInfoEXT li = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, .pNext = &P.ri, .flags = fl[part] };
    VkGraphicsPipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li, .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR };
    switch (part) {
    case PART_VI: ci.pVertexInputState = &P.vi; ci.pInputAssemblyState = &P.ia; break;
    case PART_PR: ci.stageCount = 1; ci.pStages = &P.st[0]; ci.pViewportState = &P.vp; ci.pRasterizationState = &P.rs; ci.layout = playout;
                  P.dy.dynamicStateCount = sizeof d_pr / sizeof *d_pr; P.dy.pDynamicStates = d_pr; ci.pDynamicState = &P.dy; break;
    case PART_FS: ci.stageCount = 1; ci.pStages = &P.st[1]; ci.pDepthStencilState = &P.ds; ci.pMultisampleState = &P.ms; ci.layout = playout;
                  P.dy.dynamicStateCount = sizeof d_fs / sizeof *d_fs; P.dy.pDynamicStates = d_fs; ci.pDynamicState = &P.dy; break;
    default:      ci.pColorBlendState = &P.cb; ci.pMultisampleState = &P.ms;
                  P.dy.dynamicStateCount = sizeof d_fo / sizeof *d_fo; P.dy.pDynamicStates = d_fo; ci.pDynamicState = &P.dy; break;
    }
    VkPipeline p = VK_NULL_HANDLE; double t0 = now_ms();
    if (vkCreateGraphicsPipelines(dev, pcache, 1, &ci, NULL, &p)) { p = VK_NULL_HANDLE; fprintf(stderr, "pica_vk: a pipeline part (%d) could not be built\n", part); }
    g_vk_parts_ms[part] += now_ms() - t0; g_vk_parts_built[part]++;
    static int ptrace = -1; if (ptrace < 0) ptrace = getenv("PWR_VK_PIPE_TRACE") != NULL;
    if (ptrace) { static const char *nm[4] = { "vertex input", "vertex shader", "fragment shader", "blending" };
                  fprintf(stderr, "vk: pipeline part: %s (%.0f ms)%s\n", nm[part], now_ms() - t0, part == PART_PR ? (kp->gpu_vs ? " (a GPU vertex shader)" : "") : ""); }
    return p;
}
/* the part for this key (built here when missing; one another thread is building is waited for); NULL: none */
static VkPipeline gpart_get(const PKey *k, int part) {
    uint8_t key[168]; int n = 0;
    switch (part) {
    case PART_VI: key[n++] = k->gpu_vs; break;
    case PART_PR: memcpy(key, &k->vs, 8); n = 8; key[n++] = k->has_depth; break;   /* (all parts with the same formats: without, 3D came out wrong) */
    case PART_FS: key[n++] = k->nd; key[n++] = k->has_depth; memcpy(key + n, k->sc, sizeof k->sc); n += sizeof k->sc; break;
    default:      memcpy(key, &k->blend, 4); n = 4; key[n++] = k->blend_on; key[n++] = k->cmask; key[n++] = k->has_depth; break;
    }
    uint32_t h = 2166136261u ^ (uint32_t)part; for (int i = 0; i < n; i++) h = (h ^ key[i]) * 16777619u;
    pthread_mutex_lock(&gpart_lock);
    GPart *e = NULL;
    for (uint32_t j = h & (GPART_N - 1);; j = (j + 1) & (GPART_N - 1)) {
        GPart *c = &gparts[j];
        if (!c->len) {   /* not there: taken by this thread to build */
            if (gparts_used >= GPART_N * 3 / 4) { pthread_mutex_unlock(&gpart_lock); return VK_NULL_HANDLE; }   /* full: whole pipelines from now on */
            c->part = (uint8_t)part; c->len = (uint8_t)n; memcpy(c->key, key, (size_t)n); c->state = 0; gparts_used++;
            pthread_mutex_unlock(&gpart_lock);
            VkPipeline p = gpart_make(k, part);
            pthread_mutex_lock(&gpart_lock); c->p = p; c->state = p ? 1 : -1; pthread_cond_broadcast(&gpart_cond); pthread_mutex_unlock(&gpart_lock);
            return p;
        }
        if (c->part == part && c->len == n && !memcmp(c->key, key, (size_t)n)) { e = c; break; }
    }
    while (e->state == 0) pthread_cond_wait(&gpart_cond, &gpart_lock);
    VkPipeline p = e->state > 0 ? e->p : VK_NULL_HANDLE;
    pthread_mutex_unlock(&gpart_lock);
    return p;
}
static VkPipeline make_pipeline_linked(const PKey *k) {
    VkPipeline lib[4];
    for (int i = 0; i < 4; i++) if (!(lib[i] = gpart_get(k, i))) return VK_NULL_HANDLE;
    VkPipelineLibraryCreateInfoKHR li = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .libraryCount = 4, .pLibraries = lib };
    VkGraphicsPipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li, .layout = playout };
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(dev, pcache, 1, &ci, NULL, &p)) { fprintf(stderr, "pica_vk: a pipeline could not be linked from its parts\n"); return VK_NULL_HANDLE; }
    return p;
}
#endif
static int gpl_use(void) {
#ifdef VK_EXT_graphics_pipeline_library
    return g_vk_gpl && !g_vk_rp && !static_ds;
#else
    return 0;
#endif
}

static VkPipeline make_pipeline(const PKey *kp) {
    VkPipeline p = VK_NULL_HANDLE; double t0 = now_ms(); int linked = 0;
#ifdef VK_EXT_graphics_pipeline_library
    if (gpl_use()) linked = (p = make_pipeline_linked(kp)) != VK_NULL_HANDLE;
#endif
    if (!p) {
        PState P; pstate_init(&P, kp);
        if (vkCreateGraphicsPipelines(dev, pcache, 1, &P.ci, NULL, &p)) fprintf(stderr, "pica_vk: pipeline creation failed\n");
    }
    const PKey k = *kp;
    static int ptrace = -1; if (ptrace < 0) ptrace = getenv("PWR_VK_PIPE_TRACE") != NULL;   /* each new pipeline's key, to spot keys that change every frame */
    if (ptrace) { fprintf(stderr, "vk: pipeline (%.0f ms%s) vs %llx blend %x/%u cmask %x depth %u nd %u sc", now_ms() - t0, linked ? ", linked" : "", (unsigned long long)k.vs, k.blend, k.blend_on, k.cmask, k.has_depth, k.nd);
                  for (int i = 0; i < NSC; i++) fprintf(stderr, " %x", k.sc[i]); fputc('\n', stderr); }
    atomic_store(&pcache_dirty, 1);
    return p;
}

static void *pipe_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&pq_lock);
        while (pq_head == pq_tail) pthread_cond_wait(&pq_cond, &pq_lock);
        int i = pq[pq_head]; pq_head = (pq_head + 1) % PQ_N;
        pthread_mutex_unlock(&pq_lock);
        pipes[i].p = make_pipeline(&pipes[i].k);
        atomic_store_explicit(&pipes[i].ready, 1, memory_order_release);
        atomic_fetch_sub(&pipes_pending, 1);
    }
    return NULL;
}

/* ---------------- the shader seed: shaders built at boot ----------------
   pwr_shaders.bin (beside pwr_pipelines.bin) lists every generated vertex shader (its key and SPIR-V) and every pipeline
   (its key, the vertex shader named by kind and key) the game has used. At start-up they are all built again (four
   threads, the pipeline cache making most of them quick), so an effect seen before no longer waits for its shaders the
   first time it appears in a session. The pipelines are written most recently used first, at most SEED_KEEP of them;
   the ones this run did not use keep their order from the file, so an effect no longer seen (or a key an older build
   made) falls off the end in time. The file names the vertex shader generator that wrote it (seed_stamp); another
   generator's is dropped and written again. pica_vk_preload(0) (--preload-shaders=off, the launcher's "Preload shaders") or
   PWR_NO_PRELOAD=1 leaves this out, and the file is left as it is. */
static int preload_on = 1; static atomic_int seed_dirty;
void pica_vk_preload(int on) {
    preload_on = on;
#ifdef RF_OPENGL
    pica_gl_preload(on);   /* (its program cache too) */
#endif
}
void pica_vk_seed_dirty(void) { atomic_store(&seed_dirty, 1); }
int pica_vsgen_lookup(VkShaderModule mod, uint64_t *key);
int pica_vsgen_count(void);
int pica_vsgen_get(int i, uint64_t *key, const uint32_t **spv, size_t *size);
VkShaderModule pica_vsgen_preload(VkDevice dev, uint64_t key, const uint32_t *spv, size_t size);
const char *pica_vsgen_build(void);
#define SEED_MAGIC "MSRSHD01"
/* the vertex shader generator's source: its saved SPIR-V must come from the same generator. Pipeline keys from another
   build of this file are harmless (make_pipeline builds a key with today's code; an outdated one is just never used),
   so a rebuild no longer drops the file (it did until 2026-11-02, and every effect then compiled again in play). */
static void seed_stamp(char out[64]) { memset(out, 0, 64); snprintf(out, 64, "%s%s", pica_vsgen_build(), g_vk_rp ? " vk11" : static_ds ? " ds" : ""); }   /* (the 1.1 mode: its own SPIR-V and keys; static_ds: its own keys) */

typedef struct { uint32_t kind; uint64_t vkey; PKey k; uint64_t used; uint32_t idx; } SeedPipe;   /* (used, idx: for the order; not written) */
static int seed_cmp(const void *a, const void *b) {
    const SeedPipe *x = a, *y = b;
    if (x->used != y->used) return x->used > y->used ? -1 : 1;   /* the most recently used first */
    return x->idx < y->idx ? -1 : x->idx > y->idx;   /* the rest (unused in this run) in the file's order */
}
static void seed_save(SeedPipe *sp, uint32_t np) {
    qsort(sp, np, sizeof *sp, seed_cmp);
    if (np > SEED_KEEP) np = SEED_KEEP;
    FILE *f = fopen("pwr_shaders.bin.tmp", "wb");
    if (!f) return;
    uint32_t pk = sizeof(PKey), nvs = 0; char stamp[64]; seed_stamp(stamp);
    int nc = pica_vsgen_count();
    for (int i = 0; i < nc; i++) { uint64_t k; const uint32_t *s; size_t n; nvs += (uint32_t)pica_vsgen_get(i, &k, &s, &n); }
    fwrite(SEED_MAGIC, 1, 8, f); fwrite(stamp, 1, 64, f); fwrite(&pk, 4, 1, f); fwrite(&nvs, 4, 1, f); fwrite(&np, 4, 1, f);
    uint32_t written = 0;
    for (int i = 0; i < nc && written < nvs; i++) {
        uint64_t k; const uint32_t *s; size_t n;
        if (!pica_vsgen_get(i, &k, &s, &n)) continue;
        uint32_t n32 = (uint32_t)n; fwrite(&k, 8, 1, f); fwrite(&n32, 4, 1, f); fwrite(s, 1, n, f); written++;
    }
    for (uint32_t i = 0; i < np; i++) { fwrite(&sp[i].kind, 4, 1, f); fwrite(&sp[i].vkey, 8, 1, f); fwrite(&sp[i].k, sizeof sp[i].k, 1, f); }
    int ok = !ferror(f) && written == nvs; fclose(f);
    extern int rt_replace_file(const char *tmp, const char *dst);
    if (ok) rt_replace_file("pwr_shaders.bin.tmp", "pwr_shaders.bin"); else remove("pwr_shaders.bin.tmp");
}
/* the pipeline keys worth saving, taken on the GX thread (pipes[] is its); the saver thread writes them */
static SeedPipe *seed_snapshot(uint32_t *np) {
    SeedPipe *sp = malloc((size_t)(npipes ? npipes : 1) * sizeof *sp); uint32_t n = 0;
    if (!sp) { *np = 0; return NULL; }
    for (int i = 0; i < npipes; i++) {
        if ((!atomic_load(&pipes[i].ready) || !pipes[i].p) && !pipes[i].seeded) continue;   /* (a seeded one still being built: kept) */
        PKey k = pipes[i].k; uint32_t kind = 0; uint64_t vkey = 0;
        VkShaderModule m = (VkShaderModule)(uintptr_t)k.vs;
        if (m == vs_mod) kind = 0; else if (m == vsi_mod) kind = 1; else if (pica_vsgen_lookup(m, &vkey)) kind = 2; else continue;
        k.vs = 0; sp[n].kind = kind; sp[n].vkey = vkey; sp[n].k = k; sp[n].used = pipes[i].used; sp[n].idx = (uint32_t)i; n++;
    }
    *np = n; return sp;
}
/* pwr_pipelines.bin: the driver's pipeline cache (VkPipelineCache is internally synchronized: read while pipelines are
   being made) */
static void pcache_save(void) {
    size_t n = 0;
    if (vkGetPipelineCacheData(dev, pcache, &n, NULL) || !n) return;
    void *data = malloc(n); FILE *f;
    if (data && !vkGetPipelineCacheData(dev, pcache, &n, data) && (f = fopen("pwr_pipelines.bin.tmp", "wb"))) {
        int ok = fwrite(data, 1, n, f) == n; fclose(f);
        extern int rt_replace_file(const char *tmp, const char *dst);
        if (ok) rt_replace_file("pwr_pipelines.bin.tmp", "pwr_pipelines.bin"); else remove("pwr_pipelines.bin.tmp");
    }
    free(data);
}
/* The saves run on a thread of their own: on the GX thread they took 30-100 ms (about 21 MB serialized and written) every
   5 s while new pipelines kept appearing, a frame of that length each time (firing in combat). */
static pthread_mutex_t sv_lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t sv_cond = PTHREAD_COND_INITIALIZER;
static int sv_busy, sv_pcache; static SeedPipe *sv_seed; static uint32_t sv_np;
static void *saver(void *arg) {
    (void)arg;
    k_background_thread();
    for (;;) {
        pthread_mutex_lock(&sv_lock);
        while (!sv_busy) pthread_cond_wait(&sv_cond, &sv_lock);
        SeedPipe *sp = sv_seed; uint32_t np = sv_np; int pc = sv_pcache; sv_seed = NULL; sv_pcache = 0;
        pthread_mutex_unlock(&sv_lock);
        double t0 = now_ms();
        if (sp) { seed_save(sp, np); free(sp); }
        double t1 = now_ms();
        if (pc) pcache_save();
        if (getenv("PWR_HITCH")) fprintf(stderr, "saver: shader seed %.1f ms, pipeline cache %.1f ms (at %.0f ms)\n", t1 - t0, now_ms() - t1, t0);
        pthread_mutex_lock(&sv_lock); sv_busy = 0; pthread_cond_broadcast(&sv_cond); pthread_mutex_unlock(&sv_lock);
    }
    return NULL;
}
/* hand the saves to the saver (0: it is still busy with the last ones; try again later) */
static int saves_start(int seed, int pc) {
    static int started;
    pthread_mutex_lock(&sv_lock);
    if (sv_busy) { pthread_mutex_unlock(&sv_lock); return 0; }
    if (!started) { pthread_t th; if (pthread_create(&th, NULL, saver, NULL)) { pthread_mutex_unlock(&sv_lock); return 0; } pthread_detach(th); started = 1; }
    if (seed) sv_seed = seed_snapshot(&sv_np);
    sv_pcache = pc; sv_busy = 1; pthread_cond_broadcast(&sv_cond);
    pthread_mutex_unlock(&sv_lock);
    return 1;
}
/* at exit: the last saves land before the process ends */
void pica_vk_saves_wait(void) {
    GL_FWD_VOID(pica_gl_saves_wait());
    pthread_mutex_lock(&sv_lock);
    while (sv_busy) pthread_cond_wait(&sv_cond, &sv_lock);
    pthread_mutex_unlock(&sv_lock);
}

/* The pipes registered by seed_load, built by threads of their own while the game starts. They had been waited for before
   the first frame: with the driver's own cache empty (a Steam Deck's Game Mode gives each Steam shortcut a cache of its
   own, so the first start there finds nothing) the 310 of a session took minutes at about 4 s each, the screen black, and
   the player took it for a game that does not start (2026-12-15). A draw whose pipeline is still being built uses its
   generic one meanwhile (pipeline_for). */
static int *preload_idx; static int preload_n; static atomic_int preload_next, preload_left; static double preload_t0; static uint32_t preload_vs;
/* The player's Precompile shaders (on unless turned off: rf/settings.cpp, main.c): all of them built before the game draws, as
   the other 3DS ports do, so no effect stutters the first time it shows; the overlay shows how far (src/rf/overlay.cpp,
   DrawShaderBuild), so a long rebuild (after an update whose shaders changed, or a driver update) never looks like a game that
   does not start. Off: built while the game goes on, as below. PWR_VK_PRELOAD_DELAY_US=<us>: each pipeline that much slower
   (a test). */
void k_sleep_ns(int64_t ns);   /* (kernel.c) */
static int preload_wait = 1; static atomic_int preload_done, preload_all;
void pica_vk_preload_wait(int on) { preload_wait = on; }
int pica_vk_preload_progress(int *done, int *all) {   /* (while the game waits for them, after its first second) */
#ifdef RF_OPENGL
    if (video_gl()) return pica_gl_preload_progress(done, all);   /* (the OpenGL renderer's: pica_gl.c) */
#endif
    const int n = atomic_load(&preload_all);
    if (!n || now_ms() - preload_t0 < 1000.0) return 0;
    *done = atomic_load(&preload_done); *all = n;
    return 1;
}
int pica_vk_preloading(void) {   /* (main.c's watchdog: slow, not stuck) */
#ifdef RF_OPENGL
    if (video_gl()) return pica_gl_preloading();
#endif
    return atomic_load(&preload_all) != 0;
}
int pica_vk_preload_each_start(void) {   /* (the overlay's words under the meter) */
#ifdef RF_OPENGL
    if (video_gl()) return pica_gl_preload_each_start();
#endif
    return 0;
}
static void *preload_worker_first(void *arg) {   /* (Precompile shaders: before the game draws) */
    (void)arg;
    static int delay = -1;
    if (delay < 0) { const char *e = getenv("PWR_VK_PRELOAD_DELAY_US"); delay = e ? atoi(e) : 0; }
    for (int i; (i = atomic_fetch_add(&preload_next, 1)) < preload_n;) {
        Pipe *e = &pipes[preload_idx[i]];
        e->p = make_pipeline(&e->k);
        atomic_store_explicit(&e->ready, 1, memory_order_release);
        atomic_fetch_add(&preload_done, 1);
        if (delay > 0) k_sleep_ns((int64_t)delay * 1000);
    }
    return NULL;
}
static void *preload_worker(void *arg) {
    (void)arg;
    k_background_thread();
    for (int i; (i = atomic_fetch_add(&preload_next, 1)) < preload_n;) {
        Pipe *e = &pipes[preload_idx[i]];
        e->p = make_pipeline(&e->k);
        atomic_store_explicit(&e->ready, 1, memory_order_release);
    }
    if (atomic_fetch_sub(&preload_left, 1) == 1)   /* (the last one) */
        fprintf(stderr, "pica_vk: preloaded %u vertex shaders and %d pipelines in %.0f ms (built while the game went on)\n", preload_vs, preload_n, now_ms() - preload_t0);
    return NULL;
}

static void seed_load(void) {
    FILE *f = fopen("pwr_shaders.bin", "rb");
    if (!f) return;
    double t0 = now_ms();
    char magic[8], stamp[64], want[64]; uint32_t pk = 0, nvs = 0, np = 0; seed_stamp(want);
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, SEED_MAGIC, 8) || fread(stamp, 1, 64, f) != 64 || memcmp(stamp, want, 64)) {
        fprintf(stderr, "pica_vk: pwr_shaders.bin is from another build: shaders are built when needed and saved again\n");
        fclose(f); return;
    }
    if (fread(&pk, 4, 1, f) != 1 || (pk != sizeof(PKey) && pk != sizeof(PKey30)) ||
        fread(&nvs, 4, 1, f) != 1 || fread(&np, 4, 1, f) != 1 || nvs > 65536 || np > MAX_PIPES) { fclose(f); return; }
    uint32_t vs_ok = 0;
    for (uint32_t i = 0; i < nvs; i++) {
        uint64_t k; uint32_t n;
        if (fread(&k, 8, 1, f) != 1 || fread(&n, 4, 1, f) != 1 || n > (1u << 24)) { fclose(f); return; }
        uint32_t *s = malloc(n ? n : 4);
        if (!s || fread(s, 1, n, f) != n) { free(s); fclose(f); return; }
        vs_ok += pica_vsgen_preload(dev, k, s, n) != VK_NULL_HANDLE;
        free(s);
    }
    preload_idx = calloc(np ? np : 1, sizeof *preload_idx); preload_n = 0;
    for (uint32_t i = 0; i < np; i++) {
        uint32_t kind; uint64_t vkey; PKey k;
        if (fread(&kind, 4, 1, f) != 1 || fread(&vkey, 8, 1, f) != 1) break;
        if (pk == sizeof(PKey30)) {   /* 2.0.8's keys: the same without the lighting setup, so only the unlit ones still fit */
            PKey30 o;
            if (fread(&o, sizeof o, 1, f) != 1) break;
            if (o.sc[28]) continue;
            memset(&k, 0, sizeof k);
            k.vs = o.vs; k.blend = o.blend; k.blend_on = o.blend_on; k.cmask = o.cmask; k.has_depth = o.has_depth; k.gpu_vs = o.gpu_vs; k.nd = o.nd;
            memcpy(k.sc, o.sc, sizeof o.sc); k.ds = o.ds;
        } else if (fread(&k, sizeof k, 1, f) != 1) break;
        if (!light_spec && k.sc[28] && k.sc[32] < 0x80000000u) continue;   /* (a lighting setup built in: not here) */
        VkShaderModule m = kind == 0 ? vs_mod : kind == 1 ? vsi_mod : pica_vsgen_preload(dev, vkey, NULL, 0);
        if (!m) continue;
        k.vs = (uint64_t)(uintptr_t)m;
        /* registered as pipe_get would (not yet ready), then built by the threads below */
        uint32_t hs = pkey_hash(&k) & (2 * MAX_PIPES - 1), j; int dup = 0;
        for (j = hs; pipe_hash[j]; j = (j + 1) & (2 * MAX_PIPES - 1)) if (!memcmp(&pipes[pipe_hash[j] - 1].k, &k, sizeof k)) { dup = 1; break; }
        if (dup || npipes >= MAX_PIPES) continue;
        Pipe *e = &pipes[npipes]; e->k = k; e->p = e->sp = VK_NULL_HANDLE; e->used = 0; e->seeded = 1; atomic_store(&e->ready, 0);
        pipe_hash[j] = ++npipes;
        preload_idx[preload_n++] = (int)(e - pipes);
    }
    fclose(f);
    if (preload_wait && preload_n > 0) {   /* the player's Precompile shaders: all of them now, on all but one of the processor's threads */
        int cpus = k_cpu_threads() - 1; if (cpus < 4) cpus = 4; if (cpus > 12) cpus = 12;
        pthread_t th[12]; int n = preload_n > 64 ? cpus : 1;
        preload_t0 = t0; atomic_store(&preload_next, 0); atomic_store(&preload_done, 0); atomic_store(&preload_all, preload_n);
        const char *was = stage_set(STAGE_GX, "building the saved shaders (Precompile shaders)");
        for (int i = 0; i < n; i++) if (pthread_create(&th[i], NULL, preload_worker_first, NULL)) { n = i; break; }
        if (!n) preload_worker_first(NULL);
        for (int i = 0; i < n; i++) pthread_join(th[i], NULL);
        atomic_store(&preload_all, 0);
        stage_set(STAGE_GX, was);
        free(preload_idx); preload_idx = NULL;
        fprintf(stderr, "pica_vk: preloaded %u vertex shaders and %d pipelines in %.0f ms on %d threads, before the game drew (Precompile shaders)\n", vs_ok, preload_n, now_ms() - t0, n);
        return;
    }
    int nt = preload_n > 64 ? 4 : preload_n > 0 ? 1 : 0;
    if (nt > 1 && k_cpu_threads() < 8) nt = k_cpu_threads() / 2 > 1 ? k_cpu_threads() / 2 : 1;
    preload_t0 = t0; preload_vs = vs_ok;
    atomic_store(&preload_next, 0); atomic_store(&preload_left, nt);
    fprintf(stderr, "pica_vk: %u vertex shaders made; %d pipelines from earlier sessions being built on %d threads while the game goes on\n", vs_ok, preload_n, nt);
    for (int i = 0; i < nt; i++) { pthread_t th; if (pthread_create(&th, NULL, preload_worker, NULL) == 0) pthread_detach(th); else atomic_fetch_sub(&preload_left, 1); }
    /* (preload_idx stays: the threads read it until they are done) */
}

/* The threads that compile pipelines in play: three; on a Mac the performance cores less two, 3 to 8. A draw whose pipeline
   is still compiling uses its generic one, which Apple's GPUs run about 13 times as long as a specialized pipeline
   (pica.frag GENERIC_SELECTS), and a compile that Metal has not cached takes 30 ms or more, a fifth of them 200-480 ms. On
   an M3 Max at 7x from empty caches (Metal's too, 2026-11-18), the frames' time over 8.3 ms through start-up and a quick
   load: 1.59 s with three, 1.23 s with six, 1.14 s with eight; frames over 50 ms 9-12, then 4-8. The game's threads stay
   ahead of them (k_game_thread). PWR_VK_PIPE_THREADS=<n> sets the number (A/B). */
static int pipe_threads(void) {
    const char *e = getenv("PWR_VK_PIPE_THREADS");
    if (e && atoi(e) > 0) return atoi(e) > 16 ? 16 : atoi(e);
#ifdef __APPLE__
    int p = 0; size_t n = sizeof p;
    if (sysctlbyname("hw.perflevel0.physicalcpu", &p, &n, NULL, 0) || p <= 0) p = k_cpu_threads() / 2;
    return p - 2 < 3 ? 3 : p - 2 > 8 ? 8 : p - 2;
#else
    return 3;   /* (a new area or effect brings dozens) */
#endif
}

/* the pipe for k, created now (sync) or queued for the worker (urgent: ahead of the others); NULL when the table is full */
static Pipe *pipe_get(const PKey *k, int sync, int urgent) {
    static Pipe *last;   /* a draw asks twice (pipe_usable, pipeline_for), and the next draw is often alike (GX thread only) */
    if (last && !memcmp(&last->k, k, sizeof *k)) { last->used = ++use_clock; return last; }
    uint32_t hs = pkey_hash(k) & (2 * MAX_PIPES - 1), j;
    for (j = hs; pipe_hash[j]; j = (j + 1) & (2 * MAX_PIPES - 1))
        if (!memcmp(&pipes[pipe_hash[j] - 1].k, k, sizeof *k)) { Pipe *e = &pipes[pipe_hash[j] - 1]; e->used = ++use_clock; return last = e; }
    if (npipes >= MAX_PIPES) {
        static int told; if (!told) { told = 1; fprintf(stderr, "pica_vk: the pipeline table is full (%d): new effects draw with their generic pipeline\n", MAX_PIPES); }
        return NULL;
    }
    Pipe *e = &pipes[npipes]; e->k = *k; e->p = e->sp = VK_NULL_HANDLE; e->used = ++use_clock; e->seeded = 0; atomic_store(&e->ready, 0);
    pipe_hash[j] = ++npipes;
    atomic_store(&seed_dirty, 1);
    if (sync) {
        double t0 = now_ms(); e->p = make_pipeline(k); bs.pipe_ms += now_ms() - t0; bs.pipes++;
        atomic_store_explicit(&e->ready, 1, memory_order_release);
        if (getenv("PWR_VK_PIPE_TRACE")) fprintf(stderr, "vk: pipeline compiled on the spot for target %08x\n", cur_c ? cur_c->addr : 0);
    } else {
        static pthread_t th; static int started;
        if (!started) {
            started = 1; const int nt = pipe_threads();
            for (int t = 0; t < nt; t++) if (!pthread_create(&th, NULL, pipe_worker, NULL)) pthread_detach(th);
            fprintf(stderr, "pica_vk: %d pipeline compile threads\n", nt);
        }
        atomic_fetch_add(&pipes_pending, 1);
        pthread_mutex_lock(&pq_lock);
        if (urgent) { pq_head = (pq_head + PQ_N - 1) % PQ_N; pq[pq_head] = (int)(e - pipes); }
        else { pq[pq_tail] = (int)(e - pipes); pq_tail = (pq_tail + 1) % PQ_N; }
        pthread_cond_signal(&pq_cond); pthread_mutex_unlock(&pq_lock);
    }
    return e;
}

/* must: the draw cannot be skipped */
static VkPipeline pipeline_for(PKey k, int must) {
    static int sync_all = -1; if (sync_all < 0) sync_all = getenv("PWR_VK_SYNC_PIPES") != NULL;
    Pipe *e = pipe_get(&k, sync_all || must, 0);
    if (e && atomic_load_explicit(&e->ready, memory_order_acquire)) return e->p;
    if (e && must) {
        if (!e->sp) {
            double t0 = now_ms(); GX_WAIT("compiling a pipeline it needs at once", e->sp = make_pipeline(&k)); bs.pipe_ms += now_ms() - t0; bs.pipes++;
            if (getenv("PWR_VK_PIPE_TRACE")) fprintf(stderr, "vk: pipeline compiled on the spot for target %08x\n", cur_c ? cur_c->addr : 0);
        }
        return e->sp;
    }
    if (k.sc[0] == 0) return VK_NULL_HANDLE;   /* a generic pipeline that is still compiling */
    PKey g = k; memset(g.sc, 0, sizeof g.sc);   /* not ready yet: the generic pipeline for the same fixed-function state */
    Pipe *f = pipe_get(&g, 0, 1);
    return f && atomic_load_explicit(&f->ready, memory_order_acquire) ? f->p : VK_NULL_HANDLE;   /* neither: the draw is skipped */
}

/* ---------------- init ---------------- */
static int init(void) {
    if (video_vk(&phys, &dev, &queue, &qfam)) return -1;
    {   /* the phones' drivers' ways (static_ds, no_interp), before the saved pipelines' keys are read */
        const char *e = getenv("PWR_VK_STATIC_DS");
        static_ds = g_vk_rp || (e ? atoi(e) != 0 : g_vk_driver_id == VK_DRIVER_ID_ARM_PROPRIETARY);
#ifdef __ANDROID__
        no_interp = 1;
#endif
        if ((e = getenv("PWR_VK_GPU_INTERP"))) no_interp = !atoi(e);
        if (static_ds && !g_vk_rp) fprintf(stderr, "pica_vk: depth and stencil state in the pipelines (not dynamic state)\n");
        if (no_interp) fprintf(stderr, "pica_vk: vertex shaders not yet translated run on the CPU (no GPU interpreter)\n");
    }
    {   /* the depth format (depth_format, above). PWR_VK_NO_D32S8=1: as a GPU without D32S8 (Adreno 6xx's, #53), on any
           GPU; PWR_VK_DEPTH=d32s8, d24s8 or d32: that format if the GPU has it (A/B) */
        const char *force = getenv("PWR_VK_DEPTH");
        static const struct { VkFormat f; const char *name; int stencil, d24; } fmts[] = {
            { VK_FORMAT_D32_SFLOAT_S8_UINT, "d32s8", 1, 0 }, { VK_FORMAT_D24_UNORM_S8_UINT, "d24s8", 1, 1 }, { VK_FORMAT_D32_SFLOAT, "d32", 0, 0 } };
        depth_format = VK_FORMAT_UNDEFINED;
        for (int i = 0; i < 3 && depth_format == VK_FORMAT_UNDEFINED; i++) {
            if (force && *force && strcmp(force, fmts[i].name)) continue;
            if (i == 0 && getenv("PWR_VK_NO_D32S8")) continue;
            /* (the uploads and write-backs copy it too; asked of the new D24S8 only, the others' check is as in 2.0.8) */
            const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | (fmts[i].d24 ? VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT : 0);
            VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(phys, fmts[i].f, &fp);
            if ((fp.optimalTilingFeatures & need) != need) continue;
            depth_format = fmts[i].f; has_stencil = fmts[i].stencil; depth_d24 = fmts[i].d24;
        }
        if (depth_format == VK_FORMAT_UNDEFINED) { fprintf(stderr, "pica_vk: no depth format for the targets%s\n", force ? " (PWR_VK_DEPTH)" : ""); return -1; }
        if (depth_format == VK_FORMAT_D24_UNORM_S8_UINT) fprintf(stderr, "pica_vk: depth targets in D24_UNORM_S8_UINT%s\n", force ? " (PWR_VK_DEPTH)" : " (no D32_SFLOAT_S8_UINT)");
        if (!has_stencil) fprintf(stderr, "pica_vk: depth targets in D32_SFLOAT: stencil test unavailable\n");
    }
    ds_aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    { VkFormatProperties dp; vkGetPhysicalDeviceFormatProperties(phys, depth_format, &dp);
      depth_blit = (dp.optimalTilingFeatures & (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) == (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT);
      if (getenv("PWR_VK_NO_DEPTH_BLIT")) depth_blit = 0; }   /* PWR_VK_NO_DEPTH_BLIT=1: as a GPU that can't (phones'), on any GPU */
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfam };
    if (vkCreateCommandPool(dev, &pci, NULL, &cpool)) return -1;
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2 * MAX_PARTS };
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    for (int k = 0; k < NSETS; k++) if (vkAllocateCommandBuffers(dev, &cai, &sets[k].cb[0][0]) || vkCreateFence(dev, &fi, NULL, &sets[k].fence)) return -1;
    memcpy(cb_part, sets[0].cb, sizeof cb_part); fence = sets[0].fence; cur_set = 0;
    cb_up = cb_part[0][0]; cb_draw = cb_part[0][1];
    if (vkCreateFence(dev, &fi, NULL, &mat_fence)) return -1;
    for (int k = 0; k < NSCAN_CB; k++) if (vkCreateFence(dev, &fi, NULL, &scan_fences[k])) return -1;
    VkCommandBufferAllocateInfo sai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    if (vkAllocateCommandBuffers(dev, &sai, &cb_mat)) return -1;
    for (int k = 0; k < NSCAN_CB; k++) if (vkAllocateCommandBuffers(dev, &sai, &cb_scans[k])) return -1;
    VkDescriptorSetLayoutBinding b[8] = {
        { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL },
        { 6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL },
        { 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL } };
    VkDescriptorSetLayoutCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = vk_push_layout_flags(), .bindingCount = 8, .pBindings = b };
    if (vkCreateDescriptorSetLayout(dev, &dci, NULL, &dsl)) return -1;
    VkPipelineLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl };
    if (vkCreatePipelineLayout(dev, &lci, NULL, &playout)) return -1;
    vk_push_layout(playout, dsl);
    const int v11 = g_vk_rp;   /* the Vulkan 1.1 mode's SPIR-V */
    VkShaderModuleCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = v11 ? sizeof vert_spv11 : sizeof vert_spv, .pCode = v11 ? vert_spv11 : vert_spv };
    if (vkCreateShaderModule(dev, &sci, NULL, &vs_mod)) return -1;
    sci.codeSize = v11 ? sizeof vs_spv11 : sizeof vs_spv; sci.pCode = v11 ? vs_spv11 : vs_spv;
    if (vkCreateShaderModule(dev, &sci, NULL, &vsi_mod)) return -1;
    sci.codeSize = v11 ? sizeof frag_spv11 : sizeof frag_spv; sci.pCode = v11 ? frag_spv11 : frag_spv;
    if (vkCreateShaderModule(dev, &sci, NULL, &fs_mod)) return -1;
    sci.codeSize = v11 ? sizeof frag_nd_spv11 : sizeof frag_nd_spv; sci.pCode = v11 ? frag_nd_spv11 : frag_nd_spv;
    if (vkCreateShaderModule(dev, &sci, NULL, &fs_nd_mod)) return -1;
    {
        static const char *const dbg_names[] = { "", "scissor", "nodraw", "half", "simplefs", "nolight", "notex", "nofragdepth" };
        const char *e = getenv("PWR_VK_DBG");
        for (int i = 1; e && i < (int)(sizeof dbg_names / sizeof *dbg_names); i++) if (!strcmp(e, dbg_names[i])) vk_dbg = i;
        if (vk_dbg) fprintf(stderr, "pica_vk: PWR_VK_DBG=%s: a GPU cost test, the picture is wrong\n", dbg_names[vk_dbg]);
        if (vk_dbg == DBG_SIMPLEFS) {
            VkShaderModule m;
            sci.codeSize = sizeof frag_simple_spv; sci.pCode = frag_simple_spv;
            if (!vkCreateShaderModule(dev, &sci, NULL, &m)) fs_mod = fs_nd_mod = m;
        }
    }
    {   /* the lighting setup per material (#37), not with Qualcomm's own Adreno driver: in 2.0.9 an Adreno 830's shader
           compiler crashed building it (#37, #58: SIGSEGV in libllvm-qgl.so inside vkCreateGraphicsPipelines at the first
           lit draw, after a "pipeline creation failed"); there lighting reads the registers, as 2.0.8 did. Mesa's Turnip on
           the same GPUs (a GPU driver the player installed: vk_load.c) has a compiler of its own. PWR_VK_LIGHT_SPEC=0|1
           chooses. */
        const char *e = getenv("PWR_VK_LIGHT_SPEC");
        light_spec = e ? atoi(e) != 0 : g_vk_driver_id != VK_DRIVER_ID_QUALCOMM_PROPRIETARY;
        if (!light_spec)
            fprintf(stderr, "pica_vk: lighting read from the registers, not built into each material's shader%s\n",
                    e ? " (PWR_VK_LIGHT_SPEC=0)" : " (Qualcomm's Adreno driver; PWR_VK_LIGHT_SPEC=1 builds it in)");
    }
    {   /* pipelines compiled in earlier runs (the driver checks that the data fits this GPU and driver) */
        size_t n = 0; void *data = NULL; FILE *f = fopen("pwr_pipelines.bin", "rb");
        if (f) { fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET); if (sz > 0 && (data = malloc((size_t)sz)) && fread(data, 1, (size_t)sz, f) == (size_t)sz) n = (size_t)sz; fclose(f); }
        if (n) {   /* another GPU's or driver's (Android: a GPU driver the player switched to, vk_load.c, on the same GPU):
                      not given to this one, whose check of it is then not relied on. The header: size, version, vendor,
                      device (32-bit, least significant byte first), then the cache's UUID. */
            VkPhysicalDeviceProperties dp; vkGetPhysicalDeviceProperties(phys, &dp);
            const uint8_t *h = data; uint32_t hv[4] = { 0 };
            if (n >= 32) for (int i = 0; i < 4; i++) hv[i] = (uint32_t)h[4 * i] | (uint32_t)h[4 * i + 1] << 8 | (uint32_t)h[4 * i + 2] << 16 | (uint32_t)h[4 * i + 3] << 24;
            if (n < 32 || hv[0] < 32 || hv[2] != dp.vendorID || hv[3] != dp.deviceID || memcmp(h + 16, dp.pipelineCacheUUID, VK_UUID_SIZE)) {
                fprintf(stderr, "pica_vk: pwr_pipelines.bin is another GPU's or driver's: its pipelines are compiled again\n");
                n = 0;
            }
        }
        VkPipelineCacheCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = n, .pInitialData = n ? data : NULL };
        if (vkCreatePipelineCache(dev, &pci, NULL, &pcache)) { pci.initialDataSize = 0; pci.pInitialData = NULL; vkCreatePipelineCache(dev, &pci, NULL, &pcache); }
        free(data);
    }
    for (int k = NSETS - 1; k >= 0; k--) {   /* each set's rings (set 0's left current) */
        /* sizes for one batch (a full ring ends it early; a draw must fit an empty one, or it is dropped); a big upload
           gets its own buffer (up_alloc); downloads are at 1x, except a depth target's when its format cannot be blitted
           (dl_size). The twelve sets' rings are host-visible memory, which integrated graphics take from the computer's
           RAM (#70: a laptop with 3.7 GB): about 43 MB a set at 2x until 2.1.0 (500 MB in all), now 32 MB. Measured
           (2026-11-18, the title, two saves in play and the pause map, at 2x) as the most a batch used / the largest single
           allocation: indices 342 / 54 KB (at most 768 KB: 3 x 65536 a draw), uniforms 896 / 2.3 KB, light tables 294 /
           24.5 KB, attributes 1.4 MB / 432 KB, programs 297 / 16.9 KB; each ring keeps at least 2.3x the batch's. Vertices
           (the CPU-shaded draws: shaders not yet translated, Android's interpreter) and downloads are as they were;
           uploads filled their 8 MB while loading. */
        if (ring_init(&vbuf, 4u << 20, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, 0) || ring_init(&ibuf, 1u << 20, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, 0) ||
            ring_init(&ubuf, 2u << 20, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 0) || ring_init(&lbuf, 1u << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0) ||
            ring_init(&upbuf, 8u << 20, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0) || ring_init(&dlbuf, dl_size(cur_scale), VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1) ||
            ring_init(&abuf, 4u << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0) || ring_init(&pbuf, 1u << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0)) return -1;
        for (int r = 0; r < 8; r++) sets[k].rings[r] = *set_ring_ptr[r];
    }
    gpu_vs = getenv("PWR_VK_CPU_VS") == NULL;
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(phys, &pp); ts_period = pp.limits.timestampPeriod;
    VkQueryPoolCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 + 2 * PQ_MAX };
    /* the GPU's time per batch, always (main.c's 2 s load line): two timestamps a batch, and two for each of its first
       PQ_MAX passes, read once its fence is waited for */
    for (int k = 0; k < NSETS; k++) if (!pp.limits.timestampComputeAndGraphics || vkCreateQueryPool(dev, &qi, NULL, &sets[k].qp)) sets[k].qp = VK_NULL_HANDLE;
    /* 1x1 white texture for disabled units */
    begin_batch();
    img_create(&white, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    to_general(cb_up, white.img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkDeviceSize off = ring_alloc(&upbuf, 4, 4); memset(upbuf.ptr + off, 255, 4);
    VkBufferImageCopy cp = { .bufferOffset = off, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 1, 1, 1 } };
    vkCmdCopyBufferToImage(cb_up, upbuf.buf, white.img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    pica_vk_flush();
    rf_textures_set_stager(stage_make, stage_drop);   /* texture packs: uploads prepared on their workers */
    if (preload_on && !getenv("PWR_NO_PRELOAD")) seed_load();
    fprintf(stderr, "pica_vk: hardware renderer on%s\n", g_vk_rp ? " (Vulkan 1.1: render passes, depth and stencil state in the pipelines)" : "");
    return 0;
}

int pica_vk_gpu_vs(void) { GL_FWD(pica_gl_gpu_vs()); return gpu_vs; }

int pica_vk_enabled(void) {
    if (state < 0) {
        const char *e = getenv("PWR_RENDERER");
        vtrace = getenv("PWR_VK_TRACE") != NULL;
#ifdef RF_OPENGL
        if (video_gl()) {   /* presenting with OpenGL: its renderer (pica_gl.c), else the software one */
            state = 0;
            if (!(e && !strcmp(e, "sw")) && pica_gl_init()) fprintf(stderr, "pica_gl: unavailable, using the software renderer\n");
            return pica_gl_on();
        }
#endif
        state = (e && !strcmp(e, "sw")) ? 0 : init() ? 0 : 1;
        if (!state && !(e && !strcmp(e, "sw"))) fprintf(stderr, "pica_vk: unavailable, using the software renderer\n");
    }
    GL_FWD(1);
    return state;
}

/* ---------------- passes ---------------- */
/* ---------------- deferred draws ---------------- */
typedef struct {
    Surf *c, *d; VkPipeline p; VkViewport vp; VkRect2D sc; float bc[4]; VkCullModeFlags cull; VkCompareOp dop;
    uint8_t dt, dw, gpu, ste, sref, scmask, swmask; VkCompareOp sfn; VkStencilOp sop[3];   /* sop: fail, depth fail, pass */
    VkDescriptorBufferInfo b[5]; VkDescriptorImageInfo ii[3]; VkDeviceSize voff, ioff; uint32_t nidx;
} DrawRec;
static DrawRec *recs; static uint32_t nrec, caprec, seg = 1;

static void replay(const DrawRec *r, VkPipeline *bound) {
    static unsigned dn; const int dbg = vk_dbg;   /* (GPU-cost tests: vk_dbg, above) */
    if (dbg == DBG_HALF && (dn++ & 1)) return;
    VkRect2D one = { { 0, 0 }, { 1, 1 } };
    if (r->p != *bound) { vkCmdBindPipeline(cb_draw, VK_PIPELINE_BIND_POINT_GRAPHICS, r->p); *bound = r->p; }
    /* dynamic state: only what changed since the previous draw of this command buffer (st_valid is cleared when a command buffer begins) */
    static VkViewport lvp; static VkRect2D lsc; static float lbc[4]; static VkCullModeFlags lcull; static VkCompareOp ldop; static uint8_t ldt, ldw;
    if (!st_valid || memcmp(&lvp, &r->vp, sizeof lvp)) { vkCmdSetViewport(cb_draw, 0, 1, &r->vp); lvp = r->vp; }
    if (!st_valid || memcmp(&lsc, &r->sc, sizeof lsc)) { vkCmdSetScissor(cb_draw, 0, 1, dbg == DBG_SCISSOR ? &one : &r->sc); lsc = r->sc; }
    if (!st_valid || memcmp(lbc, r->bc, sizeof lbc)) { vkCmdSetBlendConstants(cb_draw, r->bc); memcpy(lbc, r->bc, sizeof lbc); }
    static uint8_t lste, lsref, lscm, lswm; static VkCompareOp lsfn; static VkStencilOp lsop[3];
    if (!static_ds) {   /* (static_ds: in the pipeline) */
        if (!st_valid) vkCmdSetFrontFace(cb_draw, VK_FRONT_FACE_COUNTER_CLOCKWISE);
        if (!st_valid || lcull != r->cull) { vkCmdSetCullMode(cb_draw, r->cull); lcull = r->cull; }
        if (!st_valid || ldt != r->dt) { vkCmdSetDepthTestEnable(cb_draw, r->dt); ldt = r->dt; }
        if (!st_valid || ldw != r->dw) { vkCmdSetDepthWriteEnable(cb_draw, r->dw); ldw = r->dw; }
        if (!st_valid || ldop != r->dop) { vkCmdSetDepthCompareOp(cb_draw, r->dop); ldop = r->dop; }
        if (!st_valid || lste != r->ste) { vkCmdSetStencilTestEnable(cb_draw, r->ste); lste = r->ste; }
    }
    if (r->ste || !st_valid) {
        if (!static_ds && (!st_valid || lsfn != r->sfn || memcmp(lsop, r->sop, sizeof lsop))) {
            vkCmdSetStencilOp(cb_draw, VK_STENCIL_FACE_FRONT_AND_BACK, r->sop[0], r->sop[2], r->sop[1], r->sfn); lsfn = r->sfn; memcpy(lsop, r->sop, sizeof lsop); }
        if (!st_valid || lsref != r->sref) { vkCmdSetStencilReference(cb_draw, VK_STENCIL_FACE_FRONT_AND_BACK, r->sref); lsref = r->sref; }
        if (!st_valid || lscm != r->scmask) { vkCmdSetStencilCompareMask(cb_draw, VK_STENCIL_FACE_FRONT_AND_BACK, r->scmask); lscm = r->scmask; }
        if (!st_valid || lswm != r->swmask) { vkCmdSetStencilWriteMask(cb_draw, VK_STENCIL_FACE_FRONT_AND_BACK, r->swmask); lswm = r->swmask; }
    }
    st_valid = 1;
    VkWriteDescriptorSet w[8];
    static const uint32_t bind[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
    static const VkDescriptorType ty[8] = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER };
    for (int i = 0; i < 8; i++) {
        w[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = bind[i], .descriptorCount = 1, .descriptorType = ty[i] };
        if (i < 2) w[i].pBufferInfo = &r->b[i]; else if (i < 5) w[i].pImageInfo = &r->ii[i - 2]; else w[i].pBufferInfo = &r->b[i - 3];
    }
    vk_push(&sets[cur_set].push, cb_draw, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, r->gpu ? 8 : 5, w);
    if (!r->gpu) vkCmdBindVertexBuffers(cb_draw, 0, 1, &vbuf.buf, &r->voff);
    vkCmdBindIndexBuffer(cb_draw, ibuf.buf, r->ioff, VK_INDEX_TYPE_UINT32);
    if (dbg != DBG_NODRAW) vkCmdDrawIndexed(cb_draw, r->nidx, 1, 0, 0, 0);
}

/* A pass whose draws neither test nor write depth or stencil (the game's full-screen effects: four in five passes, with
   the scene's depth buffer still set) keeps the depth attachment its pipelines were made for, but on a tiled GPU
   (phones) loading and storing it costs a full read and write of the image for nothing: there it is neither loaded nor
   stored (LOAD_OP_NONE and STORE_OP_NONE: its contents stay as they are), where the device has them (VK_KHR/EXT_load_store_op_none). Each pass is timed by its kind (g_vk_gpu_depth_us, g_vk_gpu_flat_us). */
static int pass_q = -1;   /* the open pass's timestamp pair, or -1 */
static void begin_rendering(Surf *c, Surf *d, int depth_used) {
    /* an earlier pass may have written these attachments, or a target this pass samples */
    barrier_all(cb_draw, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
    VkRenderingAttachmentInfo ca = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = c->im.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
    VkRenderingAttachmentInfo da = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = d ? d->im.view : VK_NULL_HANDLE,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
    static int keep_depth = -1; if (keep_depth < 0) keep_depth = getenv("PWR_VK_DEPTH_LOADSTORE") != NULL;   /* A/B: as before */
    if (!depth_used) g_vk_passes_flat++;
    if (d && !depth_used) {
        if (g_vk_attachment_none && !keep_depth) {
            da.loadOp = (VkAttachmentLoadOp)1000400000;     /* VK_ATTACHMENT_LOAD_OP_NONE (KHR, EXT) */
            da.storeOp = (VkAttachmentStoreOp)1000301000;   /* VK_ATTACHMENT_STORE_OP_NONE */
        }
    }
    BatchSet *bt = &sets[cur_set];
    pass_q = -1;
    if (bt->qp && bt->npq < PQ_MAX) {
        pass_q = bt->npq++; bt->pq_depth[pass_q] = (uint8_t)depth_used;
        vkCmdWriteTimestamp(cb_draw, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, bt->qp, 2 + 2 * (uint32_t)pass_q);
    }
    VkExtent2D size = { c->w * (uint32_t)cur_scale, c->h * (uint32_t)cur_scale };
    if (g_vk_rp) {   /* the Vulkan 1.1 mode: a render pass with the same attachments and ops (vk_rp.c) */
        VkRenderPass rp = vk_rp_get(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL, ca.loadOp, d ? depth_format : VK_FORMAT_UNDEFINED, has_stencil, da.loadOp, da.storeOp);
        vk_rp_begin(cb_draw, rp, c->im.view, d ? d->im.view : VK_NULL_HANDLE, size, NULL);
    } else {
        VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, size }, .layerCount = 1,
            .colorAttachmentCount = 1, .pColorAttachments = &ca, .pDepthAttachment = d ? &da : NULL, .pStencilAttachment = d && has_stencil ? &da : NULL };
        vkCmdBeginRendering(cb_draw, &ri);
    }
    g_vk_passes++;
    vk_mark(cb_draw, VKM_PASS, (uint32_t)g_vk_passes);
    if (g_vk_checkpoint) vk_diag_pass((uint32_t)g_vk_passes & 0xFFFFFFu, c->addr, c->w, c->h, c->fmt, d ? d->addr : 0, cur_scale);
    { extern void k_ev(int, uint32_t, uint32_t); k_ev(0x13, c->addr, c->w << 16 | c->h); }
    if (vtrace) fprintf(stderr, "vk: pass %08x %ux%u fmt%d depth %08x\n", c->addr, c->w, c->h, c->fmt, d ? d->addr : 0);
}

static void end_rendering(void) {
    if (g_vk_rp) vkCmdEndRenderPass(cb_draw); else vkCmdEndRendering(cb_draw);
    if (pass_q >= 0) vkCmdWriteTimestamp(cb_draw, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, sets[cur_set].qp, 3 + 2 * (uint32_t)pass_q);
    pass_q = -1;
}
/* whether any draw of the pass starting at recs[j] (color c, depth d: the draws of c from j on, until one with another
   depth) tests or writes depth or stencil */
static int run_uses_depth(const uint8_t *done, uint32_t j, const Surf *c, const Surf *d) {
    if (!d) return 0;
    for (uint32_t k = j; k < nrec; k++) {
        if (recs[k].c != c || done[k]) continue;
        if (recs[k].d != d) break;
        if (recs[k].dt | recs[k].dw | recs[k].ste) return 1;
    }
    return 0;
}
/* emit the open segment's draws grouped by color target (first-use order), one pass per (color, depth) run */
static void seal(void) {
    static uint8_t *done; static uint32_t cap_done;
    if (!nrec) return;
    if (cap_done < nrec) { cap_done = caprec; done = realloc(done, cap_done); }
    memset(done, 0, nrec);
    VkPipeline bound = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < nrec; i++) {
        if (done[i]) continue;
        Surf *c = recs[i].c, *d = NULL; int open = 0;
        for (uint32_t j = i; j < nrec; j++) {
            if (done[j] || recs[j].c != c) continue;
            if (!open || recs[j].d != d) {
                if (open) end_rendering();
                d = recs[j].d; begin_rendering(c, d, run_uses_depth(done, j, c, d)); open = 1; bound = VK_NULL_HANDLE;
            }
            replay(&recs[j], &bound); done[j] = 1;
        }
        if (open) end_rendering();
    }
    nrec = 0; seg++;
}

/* uploads recorded in cb_up must be visible to every later use */
static void end_uploads(void) {
    barrier_all(cb_up, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
}

/* Submit the draws recorded so far without waiting and go on recording the same batch in the next part's command
   buffers, so the GPU works while the CPU prepares the rest of the command list (a frame's list took ~12 ms of CPU
   and ~8 ms of GPU one after the other, more than a 60 Hz frame). Ring space is not reused within a batch, and the
   next part starts with a full barrier, so it runs after this one (uploads included). The batch's fence and
   write-backs stay at its end (pica_vk_flush). PWR_VK_KICK=<draws> per part (default 200, 0 = one part per batch).
   The part goes at a pass boundary: once `every` draws are recorded (kick_due), at the next point where the open
   segment is sealed anyway (a draw sampling a target drawn in it, two color targets sharing a depth buffer:
   kick_at_boundary, pica_vk_draw_); only after 4x `every` without one, where it is. Sealed in the middle of a target's
   draws, its pass ended there and the next part's draws began another: on a phone's tiled GPU the whole target (color
   and depth) stored and loaded once more (#37; 2 more passes a frame in gameplay, 13 for 11). Not where the draws move
   to another color target either: a segment interleaves the scene's two targets, each one pass when sealed. Azahar
   submits after a pass ends (vk_render_manager.cpp). */
static uint32_t kick_draws; static int kick_due;
static void kick_submit(void);
static void kick(void) {
    static int every = -1; if (every < 0) { const char *e = getenv("PWR_VK_KICK"); every = e ? atoi(e) : 200; }
    if (!every || !recording || ++kick_draws < (uint32_t)every || part + 1 >= MAX_PARTS) return;
    if (kick_draws < 4u * (uint32_t)every) { kick_due = 1; return; }
    kick_submit();
}
static void kick_at_boundary(void) { if (kick_due && recording && part + 1 < MAX_PARTS) kick_submit(); }
static void kick_submit(void) {
    kick_draws = 0; kick_due = 0;
    seal();
    end_uploads();
    vk_mark(cb_draw, VKM_BATCH_END, batch_no);
    vkEndCommandBuffer(cb_up); vkEndCommandBuffer(cb_draw);
    VkCommandBuffer cbs[2] = { cb_up, cb_draw };
    VkResult r = video_queue_submit(2, cbs, VK_NULL_HANDLE);
    if (r) fprintf(stderr, "pica_vk: submit failed (%d)\n", r);
    part++; cb_up = cb_part[part][0]; cb_draw = cb_part[part][1];
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkResetCommandBuffer(cb_up, 0); vkBeginCommandBuffer(cb_up, &bi);
    vkResetCommandBuffer(cb_draw, 0); vkBeginCommandBuffer(cb_draw, &bi);
    vk_mark(cb_up, VKM_UPLOAD, batch_no); vk_mark(cb_draw, VKM_BATCH, batch_no);
    barrier_all(cb_up, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    st_valid = 0;
}

static void pica_vk_flush_(void);
void pica_vk_flush(void) { GL_FWD_VOID(pica_gl_flush()); uint64_t t0 = prof_ns(); pica_vk_flush_(); g_prof_flush_ns += prof_ns() - t0; }
static void pica_vk_flush_(void) {
    if (!recording) return;
    kick_draws = 0; kick_due = 0;
    seal();
    barrier_all(cb_draw, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    int depth_wb = 0;
    for (int i = 0; i < nsurf; i++) depth_wb |= surfs[i].depth && surfs[i].read_back && !surfs[i].sub && surfs[i].dirty_batch == batch_no;
    if (depth_wb) barrier_all(cb_draw, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        s->dl_off = UINT64_MAX;
        if (s->dirty_batch != batch_no) continue;
        if (s->depth) {   /* depth (and stencil): from a 1x copy (nearest) when the format blits, else at the internal resolution */
            if (!s->read_back || s->sub) continue;
            VkImage from = s->im.img; uint32_t ds = (uint32_t)cur_scale;
            if (cur_scale > 1 && depth_blit) {
                if (!s->down.img && !img_create(&s->down, s->w, s->h, depth_format, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, ds_aspect))
                    to_general(cb_draw, s->down.img, ds_aspect);
                if (s->down.img) {
                    int S = cur_scale;
                    VkImageBlit b = { .srcSubresource = { ds_aspect, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int)s->w * S, (int)s->h * S, 1 } },
                                      .dstSubresource = { ds_aspect, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { (int)s->w, (int)s->h, 1 } } };
                    vkCmdBlitImage(cb_draw, s->im.img, VK_IMAGE_LAYOUT_GENERAL, s->down.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
                    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                    from = s->down.img; ds = 1;
                }
            }
            VkDeviceSize W = (VkDeviceSize)s->w * ds, H = (VkDeviceSize)s->h * ds;
            s->dl_off = ring_alloc(&dlbuf, W * H * 5, 16);
            if (s->dl_off == UINT64_MAX) { fprintf(stderr, "pica_vk: download ring full, depth %08x not written back\n", s->addr); continue; }
            s->wb_scale = (int)ds;
            VkBufferImageCopy dc = { .bufferOffset = s->dl_off, .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, .imageExtent = { (uint32_t)W, (uint32_t)H, 1 } };
            vkCmdCopyImageToBuffer(cb_draw, from, VK_IMAGE_LAYOUT_GENERAL, dlbuf.buf, 1, &dc);
            if (has_stencil) {
                VkBufferImageCopy sc = { .bufferOffset = s->dl_off + W * H * 4, .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 }, .imageExtent = { (uint32_t)W, (uint32_t)H, 1 } };
                vkCmdCopyImageToBuffer(cb_draw, from, VK_IMAGE_LAYOUT_GENERAL, dlbuf.buf, 1, &sc);
            }
            continue;
        }
        s->dl_off = ring_alloc(&dlbuf, (VkDeviceSize)s->w * s->h * 4, 16);
        if (s->dl_off == UINT64_MAX) { fprintf(stderr, "pica_vk: download ring full, target %08x not written back\n", s->addr); continue; }
        VkImage from = s->im.img;
        if (cur_scale > 1 && s->down.img) {   /* higher internal resolution: filter down to the guest size first */
            int S = cur_scale;
            VkImageBlit b = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int)s->w * S, (int)s->h * S, 1 } },
                              .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { (int)s->w, (int)s->h, 1 } } };
            vkCmdBlitImage(cb_draw, s->im.img, VK_IMAGE_LAYOUT_GENERAL, s->down.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_LINEAR);
            barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            from = s->down.img;
        }
        VkBufferImageCopy cp = { .bufferOffset = s->dl_off, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { s->w, s->h, 1 } };
        vkCmdCopyImageToBuffer(cb_draw, from, VK_IMAGE_LAYOUT_GENERAL, dlbuf.buf, 1, &cp);
    }
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    end_uploads();
    if (sets[cur_set].qp) vkCmdWriteTimestamp(cb_draw, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, sets[cur_set].qp, 1);
    vk_mark(cb_draw, VKM_BATCH_END, batch_no);
    vkEndCommandBuffer(cb_up); vkEndCommandBuffer(cb_draw);
    VkCommandBuffer cbs[2] = { cb_up, cb_draw };
    g_vk_batches++;
    VkResult r = video_queue_submit(2, cbs, fence);
    if (r) fprintf(stderr, "pica_vk: submit failed (%d)\n", r);
    else sets[cur_set].in_flight = 1;
    recording = 0; list_no++;
    {   /* PWR_VK_TRACE_AT=<s>[:<lists>] (a test): PWR_VK_TRACE's lines from that run time on, for that many lists (default 60) */
        static int st = -1; static double at; static int lists = 60; static struct timespec t0;
        if (st < 0) { const char *e = getenv("PWR_VK_TRACE_AT"); st = 0; if (e) { char *x; at = strtod(e, &x); if (*x == ':') lists = atoi(x + 1); st = 1; clock_gettime(CLOCK_MONOTONIC, &t0); } }
        if (st == 1) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); if (ts.tv_sec - t0.tv_sec + (ts.tv_nsec - t0.tv_nsec) * 1e-9 >= at) { st = 2; vtrace = 1; fprintf(stderr, "vk: trace on for %d lists\n", lists); } }
        else if (st == 2 && --lists <= 0) { st = 3; vtrace = 0; fprintf(stderr, "vk: trace off\n"); }
    }
    /* the downloads land in guest memory when something reads there (wb_complete), PWR_VK_SYNC=1: now, as before */
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (r || s->dl_off == UINT64_MAX) continue;
        s->wb_pending = 1; s->wb_set = cur_set; s->wb_ptr = dlbuf.ptr + s->dl_off; surf_sup_clear(s);   /* an older pending download is out of date */
        if (!s->depth) download_vs_copies(s);
    }
    static int sync = -1; if (sync < 0) sync = getenv("PWR_VK_SYNC") != NULL;
    if (sync) for (int i = 0; i < nsurf; i++) wb_complete(&surfs[i]);
    {   /* a list that took 50 ms or more from its first draw to here: where the time went (at most 100 reports) */
        double end = now_ms(), total = end - bs.t0; static int nslow;
        if (total >= 50.0 && nslow++ < 100)
            fprintf(stderr, "pica_vk: slow list %.0f ms: new pipelines %u (%.0f ms), vertex shaders %u (%.0f ms), texture uploads %u (%.0f ms), target uploads %u (%.0f ms), "
                    "draws %llu, passes %llu\n", total, bs.pipes, bs.pipe_ms, bs.vss, bs.vs_ms, bs.texs, bs.tex_ms,
                    bs.surfs, bs.surf_ms, g_vk_draws - bs.draws0, g_vk_passes - bs.passes0);
    }
    set_next();
    cur_c = cur_d = NULL;
    if (atomic_load(&pcache_dirty) || atomic_load(&seed_dirty)) {   /* new pipelines: keep them for the next run, at most every 5 s */
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); double now = (double)ts.tv_sec + ts.tv_nsec * 1e-9;
        if (now - pcache_saved >= 5.0) {
            int seed = atomic_load(&seed_dirty) && preload_on && !getenv("PWR_NO_PRELOAD");
            if (saves_start(seed, 1)) { pcache_saved = now; atomic_store(&pcache_dirty, 0); if (seed) atomic_store(&seed_dirty, 0); }
        }
    }
}

/* internal resolution changed (between batches): drop every target; each is re-created at the new size and re-uploaded
   from guest memory on its next use (color targets are written back after every batch, depth/stencil start over) */
static void scanouts_drop(void);
static void rescale(void) {
    sets_idle();
    for (int i = 0; i < nsurf; i++) { img_retire(&surfs[i].im); if (surfs[i].down.img) img_retire(&surfs[i].down); }
    for (int i = 0; i < MAX_RTV; i++) if (rtv[i].im.img) { img_retire(&rtv[i].im); memset(&rtv[i], 0, sizeof rtv[i]); }   /* (at the old scale) */
    for (int i = 0; i < MAX_TILETEX; i++) if (ttex[i].im.img) { img_retire(&ttex[i].im); memset(&ttex[i], 0, sizeof ttex[i]); }
    sets_idle();
    nsurf = 0; cur_c = cur_d = NULL;
    scanouts_drop();
    aliases_drop();
    map_drop();
    cur_scale = q_res;
    /* the download rings for this resolution (dl_size): every set is idle and its write-backs have landed */
    const VkDeviceSize want = dl_size(cur_scale);
    for (int k = 0; k < 8; k++) sets[cur_set].rings[k] = *set_ring_ptr[k];   /* (the current set's rings, as set_next keeps them) */
    int remade = 0;
    for (int k = 0; k < NSETS; k++) {
        Ring *r = &sets[k].rings[5], n;
        if (r->size == want) continue;
        if (ring_init(&n, want, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1)) { ring_free(&n); continue; }   /* (the old one stays) */
        ring_free(r); *r = n; remade++;
    }
    dlbuf = sets[cur_set].rings[5];
    fprintf(stderr, "pica_vk: 3D resolution %dx", cur_scale);
    if (remade) fprintf(stderr, " (download rings %u MB each%s)", (unsigned)(want >> 20), depth_blit ? "" : ": depth written back at the internal resolution");
    fprintf(stderr, "\n");
}

/* a save state was loaded: every render target and copy is made again from guest memory at its next use (textures are
   checked against guest memory anyway) */
void pica_vk_state_reset(void) {
    GL_FWD_VOID(pica_gl_state_reset());
    if (state != 1) return;
    sets_idle();   /* (gsp_quiesce wrote everything back before the state was saved; a loaded state's targets come from guest memory) */
    for (int i = 0; i < nsurf; i++) { surfs[i].wb_pending = 0; img_retire(&surfs[i].im); if (surfs[i].down.img) img_retire(&surfs[i].down); }
    for (int i = 0; i < MAX_RTV; i++) if (rtv[i].im.img) { img_retire(&rtv[i].im); memset(&rtv[i], 0, sizeof rtv[i]); }
    for (int i = 0; i < MAX_TILETEX; i++) if (ttex[i].im.img) { img_retire(&ttex[i].im); memset(&ttex[i], 0, sizeof ttex[i]); }
    sets_idle();
    nsurf = 0; cur_c = cur_d = NULL;
    scanouts_drop();
    aliases_drop();
    map_drop();
    for (int i = 0; i < ntex; i++) texs[i].checked_list = 0;
    list_no++;
}

/* ---------------- scan-out at the internal resolution ----------------
 * The game copies its display targets into the LCD framebuffers with DisplayTransfer (gsp.c). The transfer copies the
 * target's image into an image kept for that framebuffer address (at any internal resolution, 1x included: the CPU copy
 * would wait for the target's bytes), and video.c presents that image instead of the framebuffer bytes as long as no
 * other GX operation wrote the framebuffer since. The copy has its own small submission after the batch that drew the
 * target; video.c's submission comes later on the same queue. */
/* The bottom screen's pixels for Samus Returns' compositor (it classifies them every frame: video.c bot_px), read back from
   its scan-out copy at 1x without waiting: until 2026-11-02 the bottom screen's CPU copy in guest memory gave them, and it
   waited for the GPU to finish the bottom screen (up to 2.7 ms: a frame missed at 144 FPS) */
static Img rb_img; static Ring rb_buf[NSCAN_CB]; static uint32_t rb_addr[NSCAN_CB]; static int rb_pending[NSCAN_CB];
static uint8_t rb_last[2][240 * 320 * 4]; static uint32_t rb_last_addr[2]; static unsigned rb_last_seq[2], rb_seq;
static void rb_harvest(int sc) {   /* a slot's read-back finished (its fence signaled): kept by framebuffer address (two) */
    if (!rb_pending[sc]) return;
    rb_pending[sc] = 0;
    int k = rb_last_addr[0] == rb_addr[sc] ? 0 : rb_last_addr[1] == rb_addr[sc] ? 1 : rb_last_seq[0] <= rb_last_seq[1] ? 0 : 1;
    memcpy(rb_last[k], rb_buf[sc].ptr, sizeof rb_last[k]); rb_last_addr[k] = rb_addr[sc]; rb_last_seq[k] = ++rb_seq;
}
#define MAX_SCAN 16   /* (8 until 2026-12-15: Federation Force cycles 6 top-screen and 3 bottom-screen buffers; the ninth took the CPU's path, a wait for the GPU) */
static struct { uint32_t addr, end, w, h; int valid; Img im; } scans[MAX_SCAN];
static pthread_mutex_t scan_lock = PTHREAD_MUTEX_INITIALIZER;
static void scanouts_drop(void) {   /* rescale; video.c may have submitted a use of these after the queue went idle: wait again under the lock */
    pthread_mutex_lock(&scan_lock);
    video_queue_lock(); GX_WAIT("waiting for the GPU to go idle", vk_wait_queue(queue)); video_queue_unlock();
    for (int i = 0; i < MAX_SCAN; i++) { if (scans[i].im.img) { vkDestroyImageView(dev, scans[i].im.view, NULL); vkDestroyImage(dev, scans[i].im.img, NULL); vkFreeMemory(dev, scans[i].im.mem, NULL); } memset(&scans[i], 0, sizeof scans[i]); }
    pthread_mutex_unlock(&scan_lock);
}
void pica_vk_gx_reads(uint32_t start, uint32_t end) {   /* a GX operation reads guest bytes in [start, end) */
    GL_FWD_VOID(pica_gl_gx_reads(start, end));
    if (state != 1) return;
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (!s->depth || s->read_back || start >= s->addr + surf_size(s) || s->addr >= end) continue;
        s->read_back = 1;
        if (vtrace) fprintf(stderr, "vk: depth %08x %ux%u is read by the game: written back from now on\n", s->addr, s->w, s->h);
    }
}
void pica_vk_scanout_invalidate(uint32_t start, uint32_t end) {   /* a GX operation wrote guest bytes in [start, end) */
    GL_FWD_VOID(pica_gl_scanout_invalidate(start, end));
    pthread_mutex_lock(&scan_lock);
    for (int i = 0; i < MAX_SCAN; i++) if (scans[i].valid && start < scans[i].end && scans[i].addr < end) scans[i].valid = 0;
    pthread_mutex_unlock(&scan_lock);
}
int pica_vk_display_transfer(uint32_t in, uint32_t out, uint32_t in_dim, uint32_t out_dim, uint32_t flags) {
    GL_FWD(pica_gl_display_transfer(in, out, in_dim, out_dim, flags));
    rf_bottom_frame();   /* a frame was finished: the next bottom-screen draw starts one */
    bloom_out_note(out, flags);
    uint32_t iw = in_dim & 0xffff, ih = in_dim >> 16, ow = out_dim & 0xffff, oh = out_dim >> 16;
    static const uint32_t obpp[8] = { 4, 3, 2, 2, 2, 4, 4, 4 };
    /* exactly the bytes written: the game's two framebuffers sit back to back, and a larger range (4 bytes per RGB8 pixel
       before) invalidated the one on screen, which then showed at guest resolution for a frame (a visible pop at 2x/3x) */
    pica_vk_scanout_invalidate(out, out + ow * oh * obpp[(flags >> 12) & 7]);
    if (state != 1) return 0;
    /* the per-frame scan-out copies only: tiled RGBA8 -> linear RGB8, no flip/scale (see gsp.c display_transfer), the whole
       target or its first oh memory lines (the bottom screen's: 320 of 400) */
    /* (RGB565 too: Federation Force's touch screen in a Blast Ball match, which went through the CPU, a wait for the GPU
       every frame on a Steam Deck, 2026-12-15; its image is the target's, the presenter reads it as it is) */
    const uint32_t ofmt = (flags >> 12) & 7;
    if (((flags >> 8) & 7) != 0 || (ofmt != 1 && ofmt != 2) || (flags & 0x0300000Bu) || iw != ow || !oh || oh > ih) return 0;
    /* the target drawn last at that address that holds those lines: Samus Returns draws its bottom screen as a 240x320
       target at the address of its 240x400 scene (already shown on the top screen) and copies the first 320 of 400 lines.
       Memory line y is image row h - 1 - y (fb_off): the lines are the image's last oh rows. Until 2026-11-02 the bottom
       screen came from guest memory at 1x: its HUD pieces (minimap, icons, counters) were blurry, texture packs too. */
    Surf *src = NULL;
    for (int i = 0; i < nsurf; i++) {
        Surf *c = &surfs[i];
        if (c->depth || c->addr != in || c->w != iw || c->fmt != 0 || !c->synced || c->h < oh || c->h > ih || surf_sup_some(c, in, in + iw * oh * 4)) continue;
        if (!src || c->use_seq > src->use_seq) src = c;
    }
    if (!src) return 0;
    if (recording) pica_vk_flush();   /* the copy's own submission comes after the target's draws */
    pthread_mutex_lock(&scan_lock);
    int k = -1;
    for (int i = 0; i < MAX_SCAN; i++) if (scans[i].addr == out && scans[i].w == ow && scans[i].h == oh) { k = i; break; }
    for (int i = 0; k < 0 && i < MAX_SCAN; i++) if (!scans[i].im.img) k = i;
    if (k < 0) { pthread_mutex_unlock(&scan_lock); return 0; }
    uint32_t W = ow * (uint32_t)cur_scale, H = oh * (uint32_t)cur_scale;
    if (!scans[k].im.img) {
        if (img_create(&scans[k].im, W, H, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT))   /* (the bottom screen's read-back blits from it) */ { memset(&scans[k], 0, sizeof scans[k]); pthread_mutex_unlock(&scan_lock); return 0; }
        scans[k].addr = out; scans[k].w = ow; scans[k].h = oh;
    }
    scans[k].end = out + ow * oh * (ofmt == 1 ? 3u : 2u);
    int sc = scan_next; scan_next = (scan_next + 1) % NSCAN_CB;
    VkCommandBuffer cb_scan = cb_scans[sc]; VkFence scan_fence = scan_fences[sc];   /* (its last use: two frames ago) */
    if (scan_used[sc]) { GX_WAIT("waiting for the GPU to finish a screen read-back", gx_fence_wait(&scan_fence)); rb_harvest(sc); vkResetFences(dev, 1, &scan_fence); scan_used[sc] = 0; }
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkResetCommandBuffer(cb_scan, 0); vkBeginCommandBuffer(cb_scan, &bi);
    { static uint32_t scans; vk_mark(cb_scan, VKM_SCAN, ++scans); }
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,   /* fully overwritten */
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = scans[k].im.img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(cb_scan, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);   /* after earlier reads of it (video.c) */
    VkImageCopy ic = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffset = { 0, (int32_t)((src->h - oh) * (uint32_t)cur_scale), 0 },
                       .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .extent = { W, H, 1 } };
    vkCmdCopyImage(cb_scan, src->im.img, VK_IMAGE_LAYOUT_GENERAL, scans[k].im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    rb_pending[sc] = 0;
    /* the bottom screen (320 lines: the top screen's are 400): also filtered to 1x and read back (pica_vk_bottom_pixels).
       From a taller target (Samus Returns draws its 240x400 and shows the first 320 lines) or one of its own size
       (Federation Force's 240x320: until 2026-11-23 left out, and the single screen read it as black) */
    if (oh <= ih && ow == 240 && oh == 320) {
        int ok = rb_img.img != VK_NULL_HANDLE;
        if (!ok && !img_create(&rb_img, 240, 320, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            to_general(cb_scan, rb_img.img, VK_IMAGE_ASPECT_COLOR_BIT); ok = 1;
        }
        if (ok && !rb_buf[sc].buf && ring_init(&rb_buf[sc], 240 * 320 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1)) ok = 0;
        if (ok) {
            barrier_all(cb_scan, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageBlit bl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int)W, (int)H, 1 } },
                               .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { 240, 320, 1 } } };
            vkCmdBlitImage(cb_scan, scans[k].im.img, VK_IMAGE_LAYOUT_GENERAL, rb_img.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
            barrier_all(cb_scan, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy cp = { .bufferOffset = 0, .bufferRowLength = 240, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 240, 320, 1 } };
            vkCmdCopyImageToBuffer(cb_scan, rb_img.img, VK_IMAGE_LAYOUT_GENERAL, rb_buf[sc].buf, 1, &cp);
            barrier_all(cb_scan, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
            rb_pending[sc] = 1; rb_addr[sc] = out;
        }
    }
    barrier_all(cb_scan, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    vkEndCommandBuffer(cb_scan);
    VkResult r = video_queue_submit(1, &cb_scan, scan_fence);
    scan_used[sc] = r == VK_SUCCESS;
    if (r) rb_pending[sc] = 0;
    scans[k].valid = r == VK_SUCCESS;
    pthread_mutex_unlock(&scan_lock);
    return r == VK_SUCCESS;
}
/* video.c, between pica_vk_scan_lock(1) and (0) (held until its submission, so a rescale cannot free the image first):
   the image for an LCD framebuffer address, stored like the framebuffer (w = 240 lines, h = screen width), layout GENERAL */
void pica_vk_scan_lock(int on) { if (on) pthread_mutex_lock(&scan_lock); else pthread_mutex_unlock(&scan_lock); }
/* video.c (main thread): the bottom screen's pixels as decode_screen makes them from guest memory (320 x 240 RGBA, screen
   x across, y down), from the newest finished read-back of the framebuffer at addr, else of the other one (a frame older);
   0 when there is none (then guest memory has them: the CPU copy ran) */
int pica_vk_bottom_pixels(uint32_t addr, uint8_t *out) {
    pthread_mutex_lock(&scan_lock);
    for (int i = 0; i < NSCAN_CB; i++) if (scan_used[i] && rb_pending[i] && vkGetFenceStatus(dev, scan_fences[i]) == VK_SUCCESS) rb_harvest(i);
    int k = rb_last_addr[0] == addr && rb_last_seq[0] ? 0 : rb_last_addr[1] == addr && rb_last_seq[1] ? 1 : -1;
    if (k < 0) k = rb_last_seq[0] > rb_last_seq[1] ? 0 : rb_last_seq[1] ? 1 : -1;
    if (k >= 0 && rb_last_seq[k]) {
        const uint8_t *b = rb_last[k];   /* image row r = memory line 319 - r, column c = pixel c: screen (x, y) = (row 319 - x, column 239 - y) */
        for (int y = 0; y < 240; y++) for (int x = 0; x < 320; x++) {
            const uint8_t *p = b + ((size_t)(319 - x) * 240 + (size_t)(239 - y)) * 4; uint8_t *d = out + ((size_t)y * 320 + (size_t)x) * 4;
            d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 255;
        }
    }
    pthread_mutex_unlock(&scan_lock);
    return k >= 0;
}
int pica_vk_scanout(uint32_t addr, VkImageView *view, uint32_t *w, uint32_t *h) {
    for (int i = 0; i < MAX_SCAN; i++) if (scans[i].valid && scans[i].addr == addr) { *view = scans[i].im.view; *w = scans[i].w * (uint32_t)cur_scale; *h = scans[i].h * (uint32_t)cur_scale; return 1; }
    return 0;
}

/* A target drawn over the guest bytes a TextureCopy of a render target wrote, which the renderer keeps at the internal
   resolution (an alias): those rows from the alias's image, not from the guest bytes (the copy filtered down to 1x).
   2026-12-02, the user: the game in play showed at 1x whatever the internal resolution. Federation Force copies its
   finished scene into VRAM 0x1F300000 (a 256x512 texture: the alias), then draws its glow into a 256x416 target at that
   address and its last pass, across the whole screen, samples that target: which came from the guest bytes (its glow
   chain's first halving, on the CPU, has the alias written back each frame). Laid over the target (after the upload, in
   cb_draw, after the alias's own copy) while those bytes are the copy's: the alias not yet written back and newer than
   the target's last draw, or the bytes as its write-back left them (rhash) when the target was just made from them.
   PWR_VK_NO_ALIAS_SYNC=1: as before (A/B). */
static CopyAlias *alias_overlay_pick(Surf *t, int uploaded) {
    static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_ALIAS_SYNC") != NULL;
    if (off || t->depth || t->fmt != 0 || !recording || cur_scale < 1) return NULL;
    CopyAlias *best = NULL;
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *a = &aliases[i];
        if (!a->im.img || a->tiles || a->addr != t->addr || a->w != t->w || !alias_region_ok(a) || a->cw > t->w) continue;
        const int owned = a->deferred ? a->valid && (int32_t)(a->seq - t->drawn_seq) > 0 && (uploaded || a->seq != t->alias_seq)
                                      : uploaded && a->rok && alias_region_hash(a) == a->rhash;
        if (owned && (!best || (int32_t)(a->seq - best->seq) > 0)) best = a;
    }
    return best;
}
static void alias_overlay_apply(Surf *t, CopyAlias *best) {
    if (!best) return;
    const uint32_t S = (uint32_t)cur_scale, rows = best->ch < t->h ? best->ch : t->h;
    seal();   /* the draws recorded so far reach cb_draw first */
    barrier_all(cb_draw, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    /* memory row m: the alias's image row h - 1 - m, the target's t->h - 1 - m (each image's last rows) */
    VkImageCopy ic = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffset = { 0, (int32_t)((best->h - rows) * S), 0 },
                       .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffset = { 0, (int32_t)((t->h - rows) * S), 0 },
                       .extent = { best->cw * S, rows * S, 1 } };
    vkCmdCopyImage(cb_draw, best->im.img, VK_IMAGE_LAYOUT_GENERAL, t->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    t->alias_seq = best->seq; t->draw_seq = ++g_surf_seq;
    static int told; if (!told++ && S > 1) fprintf(stderr, "pica_vk: the target %08x %ux%u takes the game's copy of a picture at the internal resolution (%ux%u of it)\n", t->addr, t->w, t->h, best->cw, rows);
    if (vtrace) fprintf(stderr, "vk: target %08x %ux%u: memory rows 0..%u from the copy at the internal resolution (%s)\n", t->addr, t->w, t->h, rows - 1, best->deferred ? "not written back" : "as written back");
}

/* A target's new download and the copies put off over its bytes (2026-12-15): whichever was made later stands for them.
   A copy made before its last draw is overtaken there (its write-back skips those tiles, as the download lands over
   them anyway: no wait for a write-back the download makes moot); a copy made since keeps its tiles (the download's
   landing skips them; before, a copy made after a target's draw could be overwritten by that target's older download) */
static void download_vs_copies(Surf *s) {
    const uint32_t se = s->addr + surf_size(s);
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *a = &aliases[i];
        if (!a->valid || !a->deferred || a->addr >= se || s->addr >= a->addr + a->span) continue;
        if ((int32_t)(a->seq - s->drawn_seq) > 0) {
            if (!alias_region_ok(a)) continue;
            const uint32_t row = a->w * 32, run = a->cw * 32;
            for (uint32_t r = 0; r < a->ch / 8; r++) surf_sup_mark(s, a->addr + r * row, a->addr + r * row + run);
        } else alias_sup_mark(a, s->addr, se);
    }
}

/* A target drawn over others drawn since its own bytes were last current and not yet in guest memory (Federation Force's
   glow: 32x56, then 64x112, then 128x208, all at VRAM 0x1F05DC00, each starting from what the ones before left there;
   2026-12-15): their 8x8 tiles copied into its image on the GPU, oldest first, in place of their downloads landing first
   (two waits for the GPU a frame on a Steam Deck). It is downloaded after this batch whether drawn or not, so their
   bytes reach guest memory with its own. 1 when done; 0: the usual way. PWR_VK_NO_ABSORB=1: as before (A/B). */
static int surf_absorb(Surf *t) {
    static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_ABSORB") != NULL || sup_off();
    if (off || t->depth || t->sub || t->fmt != 0 || (t->w & 7) || (t->h & 7) || !recording || !t->synced) return 0;
    const uint32_t ta = t->addr, te = ta + surf_size(t), ttw = t->w / 8, S = (uint32_t)cur_scale;
    Surf *o[8]; int n = 0;
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s == t || !s->wb_pending || s->addr >= te || ta >= s->addr + surf_size(s) || surf_sup_all(s, ta, te)) continue;
        if (s->depth || s->sub || s->fmt != 0 || s->sup_any || (s->w & 7) || (s->h & 7) || s->addr < ta || s->addr + surf_size(s) > te || (s->addr - ta) % 256 ||
            (!t->pending_clear && (int32_t)(s->drawn_seq - t->draw_seq) <= 0) || n == 8) return 0;
        o[n++] = s;
    }
    if (!n || hash_mem(ta, te - ta) != t->hash) return 0;
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && (int32_t)(o[j]->drawn_seq - o[j - 1]->drawn_seq) < 0; j--) { Surf *x = o[j]; o[j] = o[j - 1]; o[j - 1] = x; }
    static VkImageCopy rg[128]; uint32_t at[9], nr = 0;
    for (int k = 0; k < n; k++) {   /* each tile row of o[k], split where it wraps in t (as depth_window) */
        const Surf *s = o[k]; const uint32_t otw = s->w / 8, t0 = (s->addr - ta) / 256;
        at[k] = nr;
        for (uint32_t r = 0; r < s->h / 8; r++) for (uint32_t j = 0; j < otw;) {
            const uint32_t T = t0 + r * otw + j, col = T % ttw, row = T / ttw, run = otw - j < ttw - col ? otw - j : ttw - col;
            if (nr == 128) return 0;
            rg[nr++] = (VkImageCopy){ .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffset = { (int)(j * 8 * S), (int)((s->h - 8 * (r + 1)) * S), 0 },
                                      .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffset = { (int)(col * 8 * S), (int)((t->h - 8 * (row + 1)) * S), 0 },
                                      .extent = { run * 8 * S, 8 * S, 1 } };
            j += run;
        }
    }
    at[n] = nr;
    if (t->pending_clear) {   /* its MemoryFill first (cb_up runs before cb_draw) */
        VkClearColorValue cv = { .float32 = { t->clear_px[0] / 255.f, t->clear_px[1] / 255.f, t->clear_px[2] / 255.f, t->clear_px[3] / 255.f } };
        VkImageSubresourceRange cr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cb_up, t->im.img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &cr);
        t->pending_clear = 0;
    }
    seal();   /* the draws recorded so far reach cb_draw first */
    for (int k = 0; k < n; k++) {
        barrier_all(cb_draw, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdCopyImage(cb_draw, o[k]->im.img, VK_IMAGE_LAYOUT_GENERAL, t->im.img, VK_IMAGE_LAYOUT_GENERAL, at[k + 1] - at[k], rg + at[k]);
        if (vtrace) fprintf(stderr, "vk: target %08x %ux%u: the target %ux%u drawn there since, copied in on the GPU (its download not needed)\n", ta, t->w, t->h, o[k]->w, o[k]->h);
        o[k]->wb_pending = 0;
    }
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    t->dirty_batch = batch_no; t->draw_seq = ++g_surf_seq;
    return 1;
}

/* The tile copies (texcopy_tiles) put off over a target's bytes and made since its last draw, laid over its image tile
   by tile, oldest first: those older than pivot (the copy alias_overlay lays over it) before that one, the newer after.
   Each once, unless the target was uploaded again (tile_seq). */
static void tile_overlay(Surf *t, int uploaded, const CopyAlias *pivot, int after) {
    if (sup_off() || t->depth || t->sub || t->fmt != 0 || (t->w & 7) || (t->h & 7) || !recording || (after && !pivot)) return;
    const uint32_t te = t->addr + surf_size(t), ttw = t->w / 8, S = (uint32_t)cur_scale;
    CopyAlias *o[MAX_ALIAS]; int n = 0;
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *a = &aliases[i];
        if (!a->tiles || !a->valid || !a->deferred || !a->im.img || a->addr >= te || t->addr >= a->addr + a->span) continue;
        if ((int32_t)(a->seq - t->drawn_seq) <= 0 || (!uploaded && (int32_t)(a->seq - t->tile_seq) <= 0)) continue;
        if (pivot && (after ? (int32_t)(a->seq - pivot->seq) <= 0 : (int32_t)(a->seq - pivot->seq) >= 0)) continue;
        if ((a->addr > t->addr ? a->addr - t->addr : t->addr - a->addr) % 256 || (a->w & 7)) continue;
        o[n++] = a;
    }
    if (!n) return;
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && (int32_t)(o[j]->seq - o[j - 1]->seq) < 0; j--) { CopyAlias *x = o[j]; o[j] = o[j - 1]; o[j - 1] = x; }
    seal();   /* the draws recorded so far reach cb_draw first */
    static VkImageCopy rg[1024];
    for (int k = 0; k < n; k++) {
        const CopyAlias *a = o[k];
        const uint32_t atw = a->w / 8, lo = a->addr > t->addr ? a->addr : t->addr, hi = a->addr + a->span < te ? a->addr + a->span : te;
        uint32_t nr = 0;
        barrier_all(cb_draw, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        for (uint32_t p = lo; p + 256 <= hi; p += 256) {
            const uint32_t i = (p - a->addr) / 256, ar = i / atw, ac = i % atw, j = (p - t->addr) / 256;
            if (ar >= a->ch / 8 || ac >= a->cw / 8 || (a->sup_any && (a->sup[i >> 3] >> (i & 7) & 1))) continue;
            const int sx = (int)(ac * 8 * S), sy = (int)((a->h - 8 * (ar + 1)) * S), dx = (int)((j % ttw) * 8 * S), dy = (int)((t->h - 8 * (j / ttw + 1)) * S);
            VkImageCopy *q = nr ? &rg[nr - 1] : NULL;
            if (q && q->srcOffset.y == sy && q->dstOffset.y == dy && q->srcOffset.x + (int)q->extent.width == sx && q->dstOffset.x + (int)q->extent.width == dx) { q->extent.width += 8 * S; continue; }
            if (nr == 1024) { vkCmdCopyImage(cb_draw, a->im.img, VK_IMAGE_LAYOUT_GENERAL, t->im.img, VK_IMAGE_LAYOUT_GENERAL, nr, rg); nr = 0; }
            rg[nr++] = (VkImageCopy){ .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffset = { sx, sy, 0 },
                                      .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffset = { dx, dy, 0 }, .extent = { 8 * S, 8 * S, 1 } };
        }
        if (nr) vkCmdCopyImage(cb_draw, a->im.img, VK_IMAGE_LAYOUT_GENERAL, t->im.img, VK_IMAGE_LAYOUT_GENERAL, nr, rg);
        if ((int32_t)(a->seq - t->tile_seq) > 0) t->tile_seq = a->seq;
        if (vtrace) fprintf(stderr, "vk: target %08x %ux%u: the tile copy at %08x (%x bytes) laid over it on the GPU\n", t->addr, t->w, t->h, a->addr, a->span);
    }
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    t->draw_seq = ++g_surf_seq;
}
static void alias_overlay(Surf *t, int uploaded) {
    CopyAlias *best = alias_overlay_pick(t, uploaded);
    tile_overlay(t, uploaded, best, 0);
    alias_overlay_apply(t, best);
    tile_overlay(t, uploaded, best, 1);
}

/* guest bytes -> image when they changed since this target was last seen, or a pending MemoryFill clear (in cb_up) */
static void surf_sync(Surf *t) {
    if (t->checked_list == list_no) return;   /* guest bytes only change between command lists (or by our own write-back) */
    t->checked_list = list_no;
    if (vtrace) snprintf(wb_ctx, sizeof wb_ctx, "the target %08x %ux%u being drawn", t->addr, t->w, t->h);
    if (!surf_absorb(t)) wb_complete_range(t->addr, t->addr + surf_size(t), t);   /* another target's (same bytes, another size) still on its way */
    wb_ctx[0] = 0;
    int uploaded = 0;
    if (!t->synced || hash_mem(t->addr, surf_size(t)) != t->hash) {
        /* its own download not landed, tiles of it overwritten since (sup): those from guest memory, the rest of its
           image kept (newer than its guest bytes); else (or when that can't be done) the whole of it */
        int r = t->wb_pending && t->sup_any && !t->depth ? surf_upload_only(t) : -2;
        if (r == -2) { if (t->wb_pending && t->sup_any) { if (vtrace) snprintf(wb_ctx, sizeof wb_ctx, "its own upload"); wb_complete(t); wb_ctx[0] = 0; } r = surf_upload(t); }
        uploaded = r == 0; t->pending_clear = 0; t->draw_seq = ++g_surf_seq;
    }
    if (!t->pending_clear) { alias_overlay(t, uploaded); return; }
    t->pending_clear = 0; t->draw_seq = ++g_surf_seq;
    if (t->depth) {
        VkClearDepthStencilValue dv; memcpy(&dv.depth, t->clear_px, 4); dv.stencil = t->clear_st;
        VkImageSubresourceRange rg = { ds_aspect, 0, 1, 0, 1 };
        vkCmdClearDepthStencilImage(cb_up, t->im.img, VK_IMAGE_LAYOUT_GENERAL, &dv, 1, &rg);
    } else {
        VkClearColorValue cv = { .float32 = { t->clear_px[0] / 255.f, t->clear_px[1] / 255.f, t->clear_px[2] / 255.f, t->clear_px[3] / 255.f } };
        VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cb_up, t->im.img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
        tile_overlay(t, 1, NULL, 0);   /* tile copies made over it since the fill (cb_draw: after the clear) */
    }
}

/* A depth buffer that lies inside a larger depth target: the game measures how much of the sun is visible by pointing an
   8x8 depth buffer at the sun's tile of the scene's depth buffer and drawing a quad with a depth test. Depth targets are
   never written back to guest memory, so the window's pixels are copied from the larger target's image (the most recently
   bound one containing it), after the draws recorded so far. Returns the window surface, or NULL when there is no such
   target or the window is not made of whole tiles. Depth written through the window is not copied back. */
static uint32_t use_seq;
static Surf *depth_window(uint32_t daddr, uint32_t w, uint32_t h, int dfmt) {
    static const uint32_t db[4] = { 2, 3, 3, 4 };
    uint32_t bpp = db[dfmt & 3], tile = 64 * bpp, size = w * h * bpp;
    if ((w & 7) || (h & 7)) return NULL;
    Surf *P = NULL, *W = NULL;
    for (int pass = 0; pass < 2; pass++) {
        P = NULL;
        for (int i = 0; i < nsurf; i++) {
            Surf *s = &surfs[i];
            if (!s->depth || s->sub || s->fmt != dfmt || (s->w <= w && s->h <= h) || daddr <= s->addr || daddr + size > s->addr + surf_size(s)) continue;
            if ((daddr - s->addr) % tile || (s->w & 7)) continue;
            if (!P || s->use_seq > P->use_seq) P = s;
        }
        if (!P || W) break;
        /* one window surface per size, moved to each new address (the sun's tile changes as it moves); creating it can
           evict a surface, so P is looked up again */
        for (int i = 0; i < nsurf && !W; i++) if (surfs[i].sub && surfs[i].w == w && surfs[i].h == h && surfs[i].fmt == dfmt) W = &surfs[i];
        if (W) break;
        W = surf_get(daddr, w, h, dfmt, 1); if (!W) return NULL;
        W->sub = 1;
    }
    if (!P) return NULL;
    W->addr = daddr; W->checked_list = list_no; W->synced = 1; W->pending_clear = 0;
    surf_sync(P);   /* P's own pending clear or guest upload goes first (cb_up) */
    seal();         /* the draws recorded so far (P's included) reach cb_draw before the copy */
    barrier_all(cb_draw, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy rg[64]; uint32_t n = 0, S = (uint32_t)cur_scale, tw = w / 8, ptw = P->w / 8, t0 = (daddr - P->addr) / tile;
    for (uint32_t k = 0; k < h / 8; k++) for (uint32_t j = 0; j < tw;) {   /* tile row k of the window, split where it wraps in P */
        uint32_t T = t0 + k * tw + j, col = T % ptw, row = T / ptw, run = tw - j < ptw - col ? tw - j : ptw - col;
        if (n == 64) break;
        rg[n++] = (VkImageCopy){ .srcSubresource = { ds_aspect, 0, 0, 1 }, .srcOffset = { (int)(col * 8 * S), (int)((P->h - 8 * (row + 1)) * S), 0 },
                                 .dstSubresource = { ds_aspect, 0, 0, 1 }, .dstOffset = { (int)(j * 8 * S), (int)((h - 8 * (k + 1)) * S), 0 },
                                 .extent = { run * 8 * S, 8 * S, 1 } };
        j += run;
    }
    vkCmdCopyImage(cb_draw, P->im.img, VK_IMAGE_LAYOUT_GENERAL, W->im.img, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    return W;
}

/* make (color, depth) from the framebuffer registers the active pass; 0 on success */
static int ensure_pass(void) {
    uint32_t w = R(0x11E) & 0x7ff, h = ((R(0x11E) >> 12) & 0x3ff) + 1;
    uint32_t caddr = pa_to_va((R(0x11D) & 0x0fffffff) << 3), daddr = pa_to_va((R(0x11C) & 0x0fffffff) << 3);
    int cfmt = (int)((R(0x117) >> 16) & 7), dfmt = (int)(R(0x116) & 3);
    if (cfmt > 4) cfmt = 0;
    if (!caddr || !w || !h) return -1;
    if (recording && cur_c && cur_c->addr == caddr && cur_c->w == w && cur_c->h == h && cur_c->fmt == cfmt &&
        ((!daddr && !cur_d) || (cur_d && cur_d->addr == daddr && cur_d->fmt == dfmt))) return 0;
    if (!recording && q_res != cur_scale) rescale();
    begin_batch();
    cur_c = surf_get(caddr, w, h, cfmt, 0);
    static int nowin = -1; if (nowin < 0) nowin = getenv("PWR_VK_NO_DEPTH_WINDOW") != NULL;   /* A/B: depth windows read guest memory */
    cur_d = !daddr ? NULL : (!nowin ? depth_window(daddr, w, h, dfmt) : NULL);
    if (daddr && !cur_d) cur_d = surf_get(daddr, w, h, dfmt, 1);
    if (!cur_c || (daddr && !cur_d)) { cur_c = cur_d = NULL; return -1; }
    cur_c->last_batch = batch_no; cur_c->use_seq = ++use_seq;
    if (cur_d) { cur_d->last_batch = batch_no; cur_d->use_seq = ++use_seq; }
    surf_sync(cur_c);
    /* the depth target is synced at the pass's first draw that tests or writes depth or stencil (below), not here: the
       game leaves the depth register on its scene's depth buffer for passes that never use it (Federation Force's glow
       chain, 32x56 up to 256x416, all at VRAM 0x1F300000, where the glow's own picture also lies), and each such pass
       uploaded a depth image of its size that nothing read (2026-11-24: several a frame, 31 MB each at 9x) */
    static int eager = -1; if (eager < 0) eager = getenv("PWR_VK_DEPTH_EAGER") != NULL;   /* A/B: as before */
    if (cur_d && eager) surf_sync(cur_d);
    return 0;
}

/* ---------------- draws ---------------- */
#define UBO_SIZE 2304   /* 104 + 25 vec4, rounded up to the 256-byte offset alignment */

/* The player's Bloom setting (rf_bloom, 1 = as the game draws it). Samus Returns draws its glow as a full-screen pass
   that samples the scene's copy and the blurred, downscaled one (a scaled DisplayTransfer's output, 32x64) and adds
   them in its combiner: one stage takes the blurred texture times a constant (the area's glow tint, often 2x), a later
   one adds it to the scene. That constant, in this draw's copy of the registers (fsu: registers 0x040 on), is scaled. */
static void bloom_scale(uint8_t *fsu) {
    float k = rf_bloom();
    if (k >= .999f || !nbloom_out) return;
    if (k < 0) k = 0;
    static const int tb[6] = { 0x0C0, 0x0C8, 0x0D0, 0x0D8, 0x0F0, 0x0F8 }, addrr[3] = { 0x085, 0x095, 0x09D };
    uint32_t te = R(0x080);
    for (int u = 0; u < 3; u++) {
        if (!((te >> u) & 1)) continue;
        uint32_t a = pa_to_va(R(addrr[u]) << 3); int blurred = 0;
        for (int i = 0; i < nbloom_out; i++) blurred |= bloom_out[i] == a;
        if (!blurred) continue;
        for (int st = 0; st < 5; st++) {
            uint32_t src = R(tb[st]), s0 = src & 15, s1 = src >> 4 & 15, cmb = R(tb[st] + 2) & 15, next = R(tb[st + 1] + 2) & 15;
            /* texture u modulated by the constant, then added (add, multiply-add, add-multiply) */
            if (cmb != 1 || !((s0 == 3u + (uint32_t)u && s1 == 0xe) || (s0 == 0xe && s1 == 3u + (uint32_t)u)) || (next != 2 && next != 8 && next != 9)) continue;
            uint8_t *c = fsu + (size_t)(tb[st] + 3 - 0x040) * 4;   /* the stage's constant color: R, G, B, A bytes */
            for (int ch = 0; ch < 3; ch++) c[ch] = (uint8_t)((float)c[ch] * k + .5f);
            static int told; if (!told) { told = 1; fprintf(stderr, "pica_vk: bloom at %d%% (glow pass: texture %08x, combiner stage %d)\n", (int)(k * 100.f + .5f), a, st); }
        }
    }
}

#define VS_UBO_SIZE 2048   /* 96 + 5 + 12 + 12 + 1 vec4, rounded up to 256 */
/* the depth, stencil and culling state of the draw about to be made (its targets bound: ensure_pass) */
static void draw_ds(DsState *s) {
    uint32_t om = R(0x107); int depth_on = cur_d && ((R(0x114) & 3) || (R(0x115) & 3));
    memset(s, 0, sizeof *s);
    /* pica_sw.c: cull mode 1 drops triangles with positive window-space area, 2 negative ones; Vulkan calls a
       negative area (in its sign convention) front-facing for COUNTER_CLOCKWISE. Checked on the Mii heads (cull
       mode 1): the other way round drops the face and keeps the inside of the hair */
    int cm = (int)(R(0x040) & 3);
    s->cull = cm == 1 ? VK_CULL_MODE_BACK_BIT : cm == 2 ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;
    { static int nocull = -1; if (nocull < 0) nocull = getenv("PWR_VK_NOCULL") != NULL; if (nocull) s->cull = VK_CULL_MODE_NONE; }
    static const VkCompareOp cmp[8] = { VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_NOT_EQUAL,
                                        VK_COMPARE_OP_LESS, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_GREATER_OR_EQUAL };
    /* PICA writes depth with the test disabled (the game's depth-clearing quads rely on it); Vulkan writes depth only
       while the test is enabled, so a disabled test becomes ALWAYS */
    s->dt = (uint8_t)(depth_on && (om & 1)); s->dw = (uint8_t)(depth_on && ((om >> 12) & 1)); s->dop = cmp[om >> 4 & 7];
    if (s->dw && !s->dt) { s->dt = 1; s->dop = VK_COMPARE_OP_ALWAYS; }
    /* stencil (0x105 test, 0x106 ops; same numbering as Vulkan) only with a D24S8 buffer; writes need 0x115 */
    uint32_t sf = R(0x105), so = R(0x106);
    s->ste = (uint8_t)(has_stencil && depth_on && (sf & 1) && cur_d->fmt == 3);
    s->sfn = cmp[sf >> 4 & 7]; s->sref = (uint8_t)(sf >> 16); s->scmask = (uint8_t)(sf >> 24); s->swmask = (R(0x115) & 3) ? (uint8_t)(sf >> 8) : 0;
    s->sop[0] = (VkStencilOp)(so & 7); s->sop[1] = (VkStencilOp)(so >> 4 & 7); s->sop[2] = (VkStencilOp)(so >> 8 & 7);
}
static void draw_pkey(PKey *k, VkShaderModule vsm, int gpu) {
    /* the pipeline key of the draw about to be made (its targets bound: ensure_pass) */
    uint32_t om = R(0x107), bl = R(0x101);
    int color_on = (R(0x113) & 15) != 0, depth_on = cur_d && ((R(0x114) & 3) || (R(0x115) & 3));
    memset(k, 0, sizeof *k);
    k->vs = (uint64_t)(uintptr_t)vsm; k->blend = (R(0x100) >> 8) & 1 ? bl : 0; k->blend_on = (uint8_t)((R(0x100) >> 8) & 1);
    k->cmask = (uint8_t)(color_on ? (om >> 8) & 15 : 0); k->has_depth = (uint8_t)(cur_d != NULL); k->gpu_vs = (uint8_t)gpu;
    /* the game's usual depth mapping (Z-buffer, scale -1, offset 0) is exactly the rasterizer's depth: no gl_FragDepth write */
    k->nd = (uint8_t)((R(0x06D) & 1) && (R(0x04D) & 0xffffff) == 0xBF0000 && (R(0x04E) & 0x7fffff) == 0);
    if (vk_dbg == DBG_NOFRAGDEPTH) k->nd = 1;
    static int nospec = -1; if (nospec < 0) nospec = getenv("PWR_VK_NOSPEC") != NULL;   /* A/B: one generic fragment shader */
    if (!nospec) {
        static const int tb[6] = { 0x0C0, 0x0C8, 0x0D0, 0x0D8, 0x0F0, 0x0F8 };
        k->sc[0] = 1;
        for (int i = 0; i < 6; i++) { k->sc[1 + i] = R(tb[i]) & 0x0FFF0FFF; k->sc[7 + i] = R(tb[i] + 1) & 0x777FFF; k->sc[13 + i] = R(tb[i] + 2) & 0x000F000F; k->sc[19 + i] = R(tb[i] + 4) & 0x00030003; }
        k->sc[25] = R(0x0E0) & 0x1FF07; k->sc[26] = R(0x104) & 0x71;   /* alpha test enable + function: the animated reference stays a uniform */ k->sc[27] = pica_sc_texen();
        k->sc[28] = (R(0x08F) & 1) && !(R(0x1C6) & 1); k->sc[29] = R(0x06D) & 1;
        if (k->sc[28] && light_spec) pica_sc_light(&k->sc[30]);   /* the material's lighting setup (#37) */
        else if (k->sc[28]) k->sc[32] = 0x80000000u;               /* ...or the registers' (pica.frag L_SPEC) */
        if (vk_dbg == DBG_NOLIGHT) { k->sc[28] = 0; memset(&k->sc[30], 0, 8 * sizeof k->sc[0]); }
        if (vk_dbg == DBG_NOTEX) k->sc[27] = 0;
    }
    if (static_ds) { DsState s; draw_ds(&s); k->ds = ds_pack(&s); }   /* static_ds: in the pipeline */
}
/* the pipeline for k (or its generic one) can be used now; queued for the worker if new */
static int pipe_usable(const PKey *k) {
    Pipe *e = pipe_get(k, 0, 0);
    if (e && atomic_load_explicit(&e->ready, memory_order_acquire)) return 1;
    if (k->sc[0] == 0) return 0;
    PKey g = *k; memset(g.sc, 0, sizeof g.sc);
    Pipe *f = pipe_get(&g, 0, 1);
    return f && atomic_load_explicit(&f->ready, memory_order_acquire);
}
/* no_interp: this draw can have its vertices shaded on the GPU now (its translated shader and a pipeline for it are
   ready; both go on being built in the background), else pica_sw.c shades them on the CPU */
int pica_vk_vs_ready(void) {
    GL_FWD(1);
    if (!no_interp) return 1;
    if (ensure_pass()) return 1;   /* (no target: the draw goes nowhere either way) */
    VkShaderModule g = pica_vsgen_module(dev);
    if (!g) return 0;
    static int sync_pipes = -1; if (sync_pipes < 0) sync_pipes = getenv("PWR_VK_SYNC_PIPES") != NULL;
    PKey t; draw_pkey(&t, g, 1);
    return sync_pipes || pipe_usable(&t);
}
static void pica_vk_draw_(const Vtx *vcache, const uint32_t *vlist_index, const uint32_t *vlist_slot, uint32_t nvlist,
                  const uint32_t *slots, uint32_t n, int topo);
void pica_vk_draw(const Vtx *vcache, const uint32_t *vlist_index, const uint32_t *vlist_slot, uint32_t nvlist,
                  const uint32_t *slots, uint32_t n, int topo) {
    GL_FWD_VOID(pica_gl_draw(vcache, vlist_index, vlist_slot, nvlist, slots, n, topo));
    uint64_t t0 = prof_quick(); pica_vk_draw_(vcache, vlist_index, vlist_slot, nvlist, slots, n, topo); g_prof_draw_ns += prof_quick() - t0;
}
static float world_zrow[2]; static int world_zrow_ok;   /* Federation Force: the world camera's depth row (c2.z, c2.w), from its full-view draws */
static void pica_vk_draw_(const Vtx *vcache, const uint32_t *vlist_index, const uint32_t *vlist_slot, uint32_t nvlist,
                  const uint32_t *slots, uint32_t n, int topo) {
    /* Samus Returns' single screen (rf/compositor.cpp, as the emulator-based build's vk_rasterizer.cpp): the title
       menus' backdrop quads on the bottom screen are left out, and the top screen's world draws (its 240x400
       viewport, depth-tested, not shadows) are squeezed to 16:9 and zoomed in clip space (x runs down the screen) */
    float msx = 1, msy = 1, ucy = 0, udy = 0, udx = 0, uclip = 0;   /* (ucy, udy, uclip: pica_sw.c pica_top_ui_scale's g_ui_*) */
    float near_k = 0, near_w = 0;   /* a further scale for what is nearer than near_w (the vertex shader's xf.z, xf.w) */
    if (rf_single()) {
        uint32_t fw = R(0x11E) & 0x7ff, fh = ((R(0x11E) >> 12) & 0x3ff) + 1;
        if (fw == 240 && fh == 320) {
            uint32_t dim = R(0x082);
            int quad = n == 6 && (R(0x080) & 1) && (dim >> 16 & 0x7ff) == 1024 && (dim & 0x7ff) == 512 && (R(0x08E) & 15) == 7;
            if (rf_skip_bottom_draw(quad)) return;
        } else rf_bottom_frame();
        if (f24(R(0x041)) == 120.f && f24(R(0x043)) == 200.f) {   /* the top screen's viewport */
            /* World draws (depth-tested, not the shadow mode): the widescreen squeeze and the zoom, times the gain the game's
               field of view was widened by for them (rf/camera_fov.cpp: the same picture, and the game culls for the
               zoomed view). Shadow-mode draws made with the camera's projection: the gain alone (as before: not zoomed).
               Draws without depth test (the sky, the post-processing's screen quads) stay as they are: the game sizes them
               for its field of view, wider or not. */
            static float world_px;   /* the camera's projection (x scale) in the last world draw */
            const V4 c3 = pica_vs_cf[3];
            const int camera = c3.x == 0.f && c3.y == 0.f && c3.z == -1.f && c3.w == 0.f, depth = R(0x107) & 1, shadow = (R(0x100) & 3) == 3;
            const float px = -pica_vs_cf[1].x;
            if (depth && !shadow) {
                rf_world_scale(&msx, &msy);
                if (camera) { float g = rf_fov_gain(px); msx *= g; msy *= g; world_px = px; world_zrow[0] = pica_vs_cf[2].z; world_zrow[1] = pica_vs_cf[2].w; world_zrow_ok = 1; }
                {   /* Federation Force's arm cannon and the effects at it: as at the game's field of view (rf/ff_screen.cpp) */
                    extern int g_samus_returns; extern float ff_arm_gain(unsigned shader, float *near_w);
                    if (!g_samus_returns) near_k = ff_arm_gain(R(0x2BA) & 0xffff, &near_w);
                }
            } else if (depth && camera && world_px > 0.f && fabsf(px - world_px) < 1e-3f * world_px) {
                msx = msy = rf_fov_gain(px);
            } else if (!depth && vcache && pica_top_ui()) {
                extern float g_ui_cy, g_ui_dy, g_ui_dx, g_ui_clip;
                pica_top_ui_scale(vcache, vlist_slot, nvlist, &msx, &msy);   /* the game's interface (pica_sw.c) */
                ucy = g_ui_cy; udy = g_ui_dy; udx = g_ui_dx; uclip = g_ui_clip;
            }
        }
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        if (ensure_pass()) return;
        /* indices: lists, strips (alternate winding like pica_sw.c) and fans -> triangle list over the distinct vertices */
        static uint32_t remap[65536], tri_idx[3 * 65536];
        uint32_t nidx = 0;
        #define PUT(a, b, c) (tri_idx[nidx++] = (a), tri_idx[nidx++] = (b), tri_idx[nidx++] = (c))
        if (topo == 1) { for (uint32_t i = 2; i < n; i++) { if (i & 1) PUT(i - 1, i - 2, i); else PUT(i - 2, i - 1, i); } }
        else if (topo == 2) { for (uint32_t i = 2; i < n; i++) PUT(0, i - 1, i); }
        else { for (uint32_t i = 0; i + 2 < n; i += 3) PUT(i, i + 1, i + 2); }
        #undef PUT
        if (!nidx) return;
        for (uint32_t i = 0; i < nvlist; i++) remap[vlist_slot[i]] = i;
        int full = 0, gpu = vcache == NULL;
        uint32_t nattr = (uint32_t)pica_num_attrs();
        VkDeviceSize voff = 0, aoff = 0, vsoff = 0;
        /* uniforms are built in host memory first; a draw whose uniforms equal the previous draw's in this batch reuses
           its copy (most consecutive draws only change vertex data or textures) */
        static uint8_t vsu[VS_UBO_SIZE], fsu[UBO_SIZE], last_vsu[VS_UBO_SIZE], last_fsu[UBO_SIZE];
        static VkDeviceSize last_vsoff, last_uoff; static uint32_t last_ubatch;
        VkShaderModule vsm = vs_mod;
        if (gpu) {   /* the translated shader once it and its pipeline are ready (both are built in the background), the
                        interpreter until then: a new effect never waits for its shaders */
            uint64_t t0 = prof_quick(); VkShaderModule g = pica_vsgen_module(dev); double dt = (double)(prof_quick() - t0) / 1e6;
            if (dt > 0.5) { bs.vs_ms += dt; bs.vss++; }
            static int sync_pipes = -1; if (sync_pipes < 0) sync_pipes = getenv("PWR_VK_SYNC_PIPES") != NULL;
            vsm = vsi_mod;
            if (g) { PKey t; draw_pkey(&t, g, 1); if (sync_pipes || pipe_usable(&t)) vsm = g; }
        }
        /* Attributes for the GPU vertex shader. Translated shaders read the game's vertex bytes themselves (fetch() in
           pica_vsgen.c): each loader's used range of vertices is copied as is, about 5x less work than converting every
           vertex to vec4 on the CPU. The CPU conversion stays for immediate mode, the interpreter shader, unaligned data
           and sparse index ranges; its vec4 layout is described to fetch() the same way (f32 x4, stride nattr * 16). */
        uint32_t *fa = (uint32_t *)(vsu + 101 * 16); float *fdef = (float *)(vsu + 113 * 16);
        struct { uint32_t src, len, roff, used; } ld[12];
        int raw = 0; uint32_t imin = 0; VkDeviceSize asize = (VkDeviceSize)nvlist * nattr * 16;
        static int noraw = -1; if (noraw < 0) noraw = getenv("PWR_VK_CPU_FETCH") != NULL;   /* A/B switch */
        if (gpu && vsm != vsi_mod && !noraw) {
            FetchOp op[48]; V4 def[16];
            int nop = pica_fetch_ops(op, def), ok = nop >= 0 && nattr <= 12;
            uint32_t seen = 0, imax = 0; imin = UINT32_MAX;
            for (uint32_t i = 0; ok && i < nvlist; i++) { if (vlist_index[i] < imin) imin = vlist_index[i]; if (vlist_index[i] > imax) imax = vlist_index[i]; }
            if (ok && nvlist && imax - imin + 1 > 4 * nvlist + 64) ok = 0;   /* sparse: most of the range unused */
            memset(ld, 0, sizeof ld);
            for (int o = 0; ok && o < nop; o++) {
                uint32_t sz = op[o].type < 2 ? 1 : op[o].type == 2 ? 2 : 4, al = sz == 4 ? 3 : sz == 2 ? 1 : 0;
                if ((seen >> op[o].dst & 1) || (op[o].addr & al) || (op[o].stride & al)) { ok = 0; break; }
                seen |= 1u << op[o].dst;
                uint32_t lo = op[o].addr + imin * op[o].stride, hi = op[o].addr + imax * op[o].stride + op[o].n * sz;
                if (!ld[op[o].loader].used) { ld[op[o].loader].used = 1; ld[op[o].loader].src = lo; ld[op[o].loader].len = hi; }
                else { if (lo < ld[op[o].loader].src) ld[op[o].loader].src = lo; if (hi > ld[op[o].loader].len) ld[op[o].loader].len = hi; }
            }
            if (ok) {
                asize = 0;
                for (int l = 0; l < 12; l++) if (ld[l].used) {
                    ld[l].src &= ~3u; ld[l].len = (ld[l].len - ld[l].src + 3) & ~3u;   /* len: from src (word aligned) to the end */
                    ld[l].roff = (uint32_t)asize; asize += ld[l].len;
                }
                for (uint32_t a = 0; a < 12; a++) { fa[4 * a] = fa[4 * a + 1] = fa[4 * a + 2] = fa[4 * a + 3] = 0; memcpy(fdef + 4 * a, a < nattr ? &def[a] : &(V4){ 0, 0, 0, 1 }, 16); }
                for (int o = 0; o < nop; o++) {
                    uint32_t *f = fa + 4 * op[o].dst;
                    f[0] = ld[op[o].loader].roff + (op[o].addr + imin * op[o].stride - ld[op[o].loader].src);
                    f[1] = op[o].stride; f[2] = op[o].type | (uint32_t)op[o].n << 4 | 0x100u;
                }
                raw = 1;
            }
        }
        if (gpu && !raw) {
            for (uint32_t a = 0; a < 12; a++) { fa[4 * a] = a * 16; fa[4 * a + 1] = nattr * 16; fa[4 * a + 2] = 3 | 4 << 4 | 0x100u; fa[4 * a + 3] = 0; memset(fdef + 4 * a, 0, 16); }
            asize = (VkDeviceSize)nvlist * nattr * 16;
        }
        if (gpu) {
            memcpy(vsu, pica_vs_cf, 96 * 16);
            uint32_t *w = (uint32_t *)(vsu + 96 * 16);
            w[0] = R(0x2B0); w[1] = R(0x2BA) & 0xffff; w[2] = R(0x2BD); w[3] = R(0x04F);
            w[4] = R(0x2B1); w[5] = R(0x2B2); w[6] = R(0x2B3); w[7] = R(0x2B4);
            w[8] = R(0x2BB); w[9] = R(0x2BC); w[10] = nattr; w[11] = 0;
            for (int i = 0; i < 7; i++) w[12 + i] = R(0x050 + i);
            w[19] = 0;
            float *xf = (float *)(vsu + 125 * 16); xf[0] = msx; xf[1] = msy; xf[2] = near_k; xf[3] = near_w;   /* clip-space scale (above) */
        }
        {   /* per-draw uniforms: raw registers 0x040-0x1DF + decoded light parameters */
            memcpy(fsu, &pica_regs[0x040], 104 * 16);
            float *lf = (float *)(fsu + 104 * 16);
            for (int l = 0; l < 8; l++) {
                int b = 0x140 + 0x10 * l;
                lf[4 * l + 0] = pica_f16(R(b + 4)); lf[4 * l + 1] = pica_f16(R(b + 4) >> 16); lf[4 * l + 2] = pica_f16(R(b + 5)); lf[4 * l + 3] = 0;
                int sx = (int)(R(b + 6) & 0x1fff), sy = (int)((R(b + 6) >> 16) & 0x1fff), sz = (int)(R(b + 7) & 0x1fff);
                if (sx & 0x1000) sx -= 0x2000; if (sy & 0x1000) sy -= 0x2000; if (sz & 0x1000) sz -= 0x2000;
                lf[32 + 4 * l + 0] = (float)sx / 2047.f; lf[32 + 4 * l + 1] = (float)sy / 2047.f; lf[32 + 4 * l + 2] = (float)sz / 2047.f; lf[32 + 4 * l + 3] = 0;
                lf[64 + 4 * l + 0] = pica_f20(R(b + 0xA)); lf[64 + 4 * l + 1] = pica_f20(R(b + 0xB)); lf[64 + 4 * l + 2] = lf[64 + 4 * l + 3] = 0;
            }
            lf[96] = f24(R(0x04D)); lf[97] = f24(R(0x04E)); lf[98] = lf[99] = 0;
        }
        bloom_scale(fsu);
        int same_batch = recording && last_ubatch == batch_no;
        int vs_new = gpu && !(same_batch && last_vsoff != UINT64_MAX && !memcmp(vsu, last_vsu, sizeof vsu));
        int fs_new = !(same_batch && last_uoff != UINT64_MAX && !memcmp(fsu, last_fsu, sizeof fsu));
        if (gpu) { aoff = ring_alloc(&abuf, asize ? asize : 16, 256); vsoff = vs_new ? ring_alloc(&ubuf, VS_UBO_SIZE, 256) : last_vsoff; if (aoff == UINT64_MAX || vsoff == UINT64_MAX) full = 1; }
        else { voff = ring_alloc(&vbuf, (VkDeviceSize)nvlist * sizeof(Vtx), 16); if (voff == UINT64_MAX) full = 1; }
        VkDeviceSize ioff = ring_alloc(&ibuf, (VkDeviceSize)nidx * 4, 4);
        VkDeviceSize uoff = fs_new ? ring_alloc(&ubuf, UBO_SIZE, 256) : last_uoff;
        if (ioff == UINT64_MAX || uoff == UINT64_MAX) full = 1;
        VkDescriptorImageInfo ii[3];
        uint32_t tex_en = R(0x080);
        for (int u = 0; u < 3 && !full; u++) {
            VkImageView v = (tex_en >> u) & 1 ? tex_get(u, &full) : white.view;
            ii[u] = (VkDescriptorImageInfo){ sampler_for(u), v ? v : white.view, VK_IMAGE_LAYOUT_GENERAL };
        }
        if (!full && lut_uploaded_version != light_lut_version) {
            VkDeviceSize lo = ring_alloc(&lbuf, sizeof light_lut + sizeof fog_lut, 256);
            if (lo == UINT64_MAX) full = 1;
            else { memcpy(lbuf.ptr + lo, light_lut, sizeof light_lut); memcpy(lbuf.ptr + lo + sizeof light_lut, fog_lut, sizeof fog_lut);   /* shader: lut[6144 + i] */
                   lut_off = lo; lut_uploaded_version = light_lut_version; }
        }
        if (!full && gpu && prog_uploaded_version != pica_vs_version) {
            VkDeviceSize po = ring_alloc(&pbuf, sizeof pica_vs_prog, 256);
            if (po == UINT64_MAX) full = 1;
            else { memcpy(pbuf.ptr + po, pica_vs_prog, sizeof pica_vs_prog); prog_off = po; prog_uploaded_version = pica_vs_version; }
        }
        if (full) {
            if (attempt) { fprintf(stderr, "pica_vk: draw does not fit an empty batch, dropped\n"); return; }
            pica_vk_flush(); last_ubatch = 0; continue;
        }
        /* vertices (CPU-shaded) or attributes + vertex shader state (GPU), and indices */
        if (gpu) {
            if (raw) { for (int l = 0; l < 12; l++) if (ld[l].used) memcpy(abuf.ptr + aoff + ld[l].roff, g_mem + ld[l].src, ld[l].len); }
            else {   /* built in cached memory, then one copy into the (write-combined) ring */
                static V4 *stage; static size_t cap_stage;
                if (cap_stage < (size_t)nvlist * nattr) { cap_stage = (size_t)nvlist * nattr; stage = realloc(stage, cap_stage * sizeof(V4)); }
                pica_fetch_attrs_n(vlist_index, nvlist, stage);
                memcpy(abuf.ptr + aoff, stage, (size_t)nvlist * nattr * sizeof(V4));
            }
            if (vs_new) { memcpy(ubuf.ptr + vsoff, vsu, sizeof vsu); memcpy(last_vsu, vsu, sizeof vsu); last_vsoff = vsoff; }
        } else {
            Vtx *vd = (Vtx *)(vbuf.ptr + voff);
            for (uint32_t i = 0; i < nvlist; i++) vd[i] = vcache[vlist_slot[i]];
            if (msx != 1 || msy != 1 || udy != 0 || udx != 0) for (uint32_t i = 0; i < nvlist; i++) {   /* (around ucy, then moved by udy and udx: pica_top_ui_scale) */
                const float w = vd[i].pos.w;
                vd[i].pos.x = vd[i].pos.x * msx + udx * w; vd[i].pos.y = (vd[i].pos.y - ucy * w) * msy + (ucy + udy) * w;
            }
        }
        uint32_t *id = (uint32_t *)(ibuf.ptr + ioff);
        if (raw) for (uint32_t i = 0; i < nidx; i++) id[i] = vlist_index[remap[slots[tri_idx[i]]]] - imin;   /* raw: the vertex's own index */
        else for (uint32_t i = 0; i < nidx; i++) id[i] = remap[slots[tri_idx[i]]];
        if (fs_new) { memcpy(ubuf.ptr + uoff, fsu, sizeof fsu); memcpy(last_fsu, fsu, sizeof fsu); last_uoff = uoff; }
        last_ubatch = batch_no;

        PKey k; draw_pkey(&k, vsm, gpu);
        /* skippable only for screen-sized targets (eyes, screens) and ones drawn in each of the last 8 frames */
        extern unsigned g_gsp_top_swaps; uint32_t fr = g_gsp_top_swaps;
        if (fr != cur_c->frame_last) { cur_c->frames = fr == cur_c->frame_last + 1 ? cur_c->frames + 1 : 1; cur_c->frame_last = fr; }
        VkPipeline p = pipeline_for(k, cur_c->frames < 8 && cur_c->w * cur_c->h < 240 * 320);
        if (!p) return;
        if (seal_before_draw) { seal(); seal_before_draw = 0; kick_at_boundary(); }
        if (cur_d) {   /* two color targets sharing a depth buffer in one segment: keep their interleaving */
            if (cur_d->seg_id == seg && cur_d->seg_color != cur_c) { seal(); kick_at_boundary(); }
            cur_d->seg_id = seg; cur_d->seg_color = cur_c;
        }
        if (nrec == caprec) { caprec = caprec ? caprec * 2 : 4096; recs = realloc(recs, (size_t)caprec * sizeof *recs); }
        DrawRec *rc = &recs[nrec++];
        rc->c = cur_c; rc->d = cur_d; rc->p = p; rc->gpu = (uint8_t)gpu; rc->voff = voff; rc->ioff = ioff; rc->nidx = nidx;
        float vw = f24(R(0x041)), vh = f24(R(0x043));
        int vx = (int)(R(0x068) & 0x3ff), vy = (int)(R(0x068) >> 16 & 0x3ff);
        if (vx & 0x200) vx -= 0x400; if (vy & 0x200) vy -= 0x400;
        float S = (float)cur_scale;
        /* Federation Force's wider view (2026-11-24, the user's 21:9 video: the briefing's and the dialogs' portraits "in the
           wrong spot and over the minimap", their boxes not lining up): a draw into the top screen through a viewport
           smaller than the screen (the speaker's 3D portrait in its box) is pulled toward the screen's middle along its
           width as the game's 2D is (pica_sw.c pica_top_ui): its viewport and scissor squeezed by the same factor around
           the middle (buffer y 200), so it stays in its box at its own shape */
        /* Not the world's own pieces drawn through a viewport fitted to them (2026-12-11, the user's Steam clip: "the door
           texture ... appears and disappears as i move"): the game draws a door through a viewport around its place on the
           screen, with the world camera's projection fitted to it; squeezed, it moved toward the middle, a strip of sky
           down the view's edge where it should have been (12.5 of 400 at 16:9). Told by the world camera's depth row
           (near and far) with depth test on: they stay where the game puts them. */
        float fvy = (float)vy, fvh = vh, sq = 1.f;
        {
            extern int g_samus_returns; float ff_ui_squeeze(void);
            const V4 c2 = pica_vs_cf[2], c3 = pica_vs_cf[3];
            const int world_piece = world_zrow_ok && (R(0x107) & 1) && c3.x == 0.f && c3.y == 0.f && c3.z == -1.f && c3.w == 0.f &&
                                    fabsf(c2.z - world_zrow[0]) <= 1e-4f * fabsf(world_zrow[0]) && fabsf(c2.w - world_zrow[1]) <= 1e-4f * fabsf(world_zrow[1]);
            {   /* PWR_FF_SUBVP_LOG=1 (a test): each kind of draw into part of the top screen, whether it counts as the world's */
                static int on = -1, nseen; static uint32_t seen[64]; if (on < 0) on = getenv("PWR_FF_SUBVP_LOG") != NULL;
                if (on && !g_samus_returns && cur_c->w == 240 && cur_c->h == 400 && !(vw == 120.f && vh == 200.f) && vh > 0.f && vh < 200.f) {
                    const uint32_t key = (R(0x2BA) & 0xffff) | (uint32_t)world_piece << 16 | (R(0x107) & 1) << 17;
                    int dup = 0; for (int i = 0; i < nseen; i++) dup |= seen[i] == key;
                    if (!dup && nseen < 64) { seen[nseen++] = key; fprintf(stderr, "subvp: shader %03x vp %.0fx%.0f at %d,%d depth %u: %s\n", R(0x2BA) & 0xffff, 2 * vw, 2 * vh, vx, vy, R(0x107) & 1, world_piece ? "the world's (kept in place)" : "squeezed"); }
                }
            }
            if (!g_samus_returns && rf_single() && !world_piece && cur_c->w == 240 && cur_c->h == 400 && !(vw == 120.f && vh == 200.f) && vh > 0.f && vh < 200.f) {
                sq = ff_ui_squeeze();
                if (sq < 1.f) { const float c = 200.f + (fvy + vh - 200.f) * sq; fvh = vh * sq; fvy = c - fvh; }
                else sq = 1.f;
            }
        }
        rc->vp = (VkViewport){ (float)vx * S, fvy * S, 2 * vw * S, 2 * fvh * S, 0, 1 };
        rc->sc = (VkRect2D){ { 0, 0 }, { cur_c->w * (uint32_t)cur_scale, cur_c->h * (uint32_t)cur_scale } };
        if (R(0x065) & 3) {
            int ax = (int)(R(0x066) & 0x3ff), ay = (int)(R(0x066) >> 16 & 0x3ff), bx = (int)(R(0x067) & 0x3ff), by = (int)(R(0x067) >> 16 & 0x3ff);
            if (bx >= (int)cur_c->w) bx = (int)cur_c->w - 1; if (by >= (int)cur_c->h) by = (int)cur_c->h - 1;
            if (sq < 1.f) {   /* (the squeezed viewport's scissor too) */
                ay = (int)lroundf(200.f + ((float)ay - 200.f) * sq); by = (int)lroundf(200.f + ((float)by + 1.f - 200.f) * sq) - 1;
            }
            int K = cur_scale;
            rc->sc = (VkRect2D){ { ax * K, ay * K }, { bx >= ax ? (uint32_t)((bx - ax + 1) * K) : 0, by >= ay ? (uint32_t)((by - ay + 1) * K) : 0 } };
        }
        if (uclip > 0.f) {   /* cut where the 3DS screen ends across (pica_top_ui_scale: an interface band across the whole width) */
            const float lo = (1.f + udy - uclip) * vh * S + (float)vy * S, hi = (1.f + udy + uclip) * vh * S + (float)vy * S;
            int32_t a = rc->sc.offset.y, z = rc->sc.offset.y + (int32_t)rc->sc.extent.height;
            if (a < (int32_t)lroundf(lo)) a = (int32_t)lroundf(lo);
            if (z > (int32_t)lroundf(hi)) z = (int32_t)lroundf(hi);
            rc->sc.offset.y = a; rc->sc.extent.height = z > a ? (uint32_t)(z - a) : 0;
        }
        uint32_t kc = R(0x103);
        rc->bc[0] = (kc & 255) / 255.f; rc->bc[1] = (kc >> 8 & 255) / 255.f; rc->bc[2] = (kc >> 16 & 255) / 255.f; rc->bc[3] = (kc >> 24) / 255.f;
        DsState s; draw_ds(&s);
        if (cur_d && (s.dt | s.dw | s.ste)) surf_sync(cur_d);   /* (ensure_pass: synced once a draw uses it) */
        rc->cull = s.cull; rc->dt = s.dt; rc->dw = s.dw; rc->dop = s.dop; rc->ste = s.ste; rc->sfn = s.sfn; rc->sref = s.sref;
        rc->scmask = s.scmask; rc->swmask = s.swmask; memcpy(rc->sop, s.sop, sizeof rc->sop);
        rc->b[0] = (VkDescriptorBufferInfo){ ubuf.buf, uoff, UBO_SIZE };
        rc->b[1] = (VkDescriptorBufferInfo){ lbuf.buf, lut_off, sizeof light_lut + sizeof fog_lut };
        rc->b[2] = (VkDescriptorBufferInfo){ ubuf.buf, vsoff, VS_UBO_SIZE };
        rc->b[3] = (VkDescriptorBufferInfo){ pbuf.buf, prog_off, sizeof pica_vs_prog };
        rc->b[4] = (VkDescriptorBufferInfo){ abuf.buf, aoff, gpu && asize ? asize : 16 };
        memcpy(rc->ii, ii, sizeof ii);
        cur_c->dirty_batch = batch_no; cur_c->draw_seq = cur_c->drawn_seq = ++g_surf_seq;
        g_vk_draws++; g_vk_verts += nvlist; g_vk_idx += nidx;
        kick();
        return;
    }
}

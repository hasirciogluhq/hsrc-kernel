#include <drivers/console/serial.h>
#include <kernel/types/display.h>
#include <kernel/contracts/display_cmd.h>
#include "internal.h"
#include <kernel/contracts/display_kmd.h>
#include <kernel/contracts/display.h>
#include <kernel/log.h>
#include <kernel/heap.h>
#include <kernel/sync.h>
#include <kernel/klock.h>
#include <kernel/mm.h>
#include <kernel/process.h>
#include <kernel/string.h>
#include <kernel/time.h>
#include <kernel/types.h>
#include <kernel/vmm.h>
#include <user/disp.h>

/*
 * DisplayController — resource layer (part of the kernel builtin).
 *
 * Owns every GPU resource handle (buffers, textures, render targets,
 * fences, cross-process tokens) and translates the graphics command stream
 * (DISP_CMD_* + handles) into resolved gpu_cmd_* packets for the active
 * GPU kernel driver. No pixel work happens here.
 *
 * DISP_CMD_* → gpu_cmd_* (resolved views) → KMD submit.
 */

#define DISP_MAX_BUF 256
#define DISP_MAX_TEX 64
#define DISP_MAX_RT 8
#define DISP_MAX_FENCE 16
#define DISP_MAX_EXPORT 64

#define DISP_MAX_TEX_DIM 4096u
#define DISP_MAX_BUF_BYTES (16u * 1024u * 1024u)

typedef struct disp_buf {
  int used;
  uint16_t gen;
  uint32_t owner_pid;
  uint32_t kind;
  uint32_t size;      /* bytes the caller asked for */
  uint32_t alloc_size; /* page-rounded backing (never lets a neighbour page in) */
  uint8_t *data;
  int mapped;
} disp_buf_t;

typedef struct disp_tex {
  int used;
  uint16_t gen;
  uint32_t owner_pid;
  uint32_t format;
  uint32_t width;
  uint32_t height;
  uint32_t levels;
  uint32_t stride; /* bytes */
  uint32_t nbytes;
  uint8_t *data;
  int mapped;
  /* Backing owned by somebody else (registered output framebuffer):
   * the slot is only a read/scanout view, destroy must not kfree it. */
  int external;
} disp_tex_t;

typedef struct disp_rt {
  int used;
  uint16_t gen;
  uint32_t owner_pid;
  uint32_t color_tex; /* packed handle */
  uint32_t depth_tex;
} disp_rt_t;

typedef struct disp_fence {
  int used;
  uint16_t gen;
  uint32_t owner_pid;
  uint32_t state; /* DISP_FENCE_* */
  int      event; /* kevent id: real blocking wait, -1 when none */
} disp_fence_t;

typedef struct disp_export_slot {
  int used;
  uint32_t token;
  uint32_t owner_pid;
  uint32_t kind;   /* 1=buf 2=tex 3=rt */
  uint32_t handle; /* packed local handle of exporter */
} disp_export_slot_t;

static disp_buf_t g_bufs[DISP_MAX_BUF];
static disp_tex_t g_texs[DISP_MAX_TEX];
static disp_rt_t g_rts[DISP_MAX_RT];
static disp_fence_t g_fences[DISP_MAX_FENCE];
static disp_export_slot_t g_exports[DISP_MAX_EXPORT];
static uint32_t g_export_seq = 1;

/* GPU contexts: the 3D entry point (Vulkan device / queue family). */
#define DISP_MAX_CONTEXT 32
typedef struct disp_ctx_slot {
  int used;
  uint16_t gen;
  uint32_t owner_pid;
  uint32_t gpu_id;
  uint32_t engine;
  uint32_t drv_ctx;   /* driver-side context id */
  uint32_t priority;
} disp_ctx_t;
static disp_ctx_t g_ctxs[DISP_MAX_CONTEXT];

/* Surface bus: named handles for cross-process rendezvous (app/rasterizer/WM). */
#define DISP_MAX_PUBLISH 16
typedef struct disp_publish_slot {
  int used;
  uint32_t token;
  uint32_t owner_pid;
  char name[DISP_SURFACE_NAME_MAX];
} disp_publish_slot_t;
static disp_publish_slot_t g_publishes[DISP_MAX_PUBLISH];
static uint32_t pack_handle(uint16_t idx, uint16_t gen) {
  return ((uint32_t)gen << 16) | (uint32_t)idx;
}

static uint16_t handle_idx(uint32_t h) { return (uint16_t)(h & 0xffffu); }

static uint16_t handle_gen(uint32_t h) { return (uint16_t)(h >> 16); }

static uint32_t fmt_bpp(uint32_t format) {
  switch (format) {
  case DISP_FMT_R8:
  case DISP_FMT_A8:
    return 1;
  case DISP_FMT_RG8:
    return 2;
  case DISP_FMT_RGBA8:
    return 4;
  default:
    return 0;
  }
}

static uint32_t pid_count_bufs(uint32_t pid) {
  uint32_t n = 0;
  for (int i = 0; i < DISP_MAX_BUF; i++)
    if (g_bufs[i].used && g_bufs[i].owner_pid == pid)
      n++;
  return n;
}

static uint32_t pid_count_texs(uint32_t pid) {
  uint32_t n = 0;
  for (int i = 0; i < DISP_MAX_TEX; i++)
    if (g_texs[i].used && g_texs[i].owner_pid == pid)
      n++;
  return n;
}

static uint32_t pid_count_rts(uint32_t pid) {
  uint32_t n = 0;
  for (int i = 0; i < DISP_MAX_RT; i++)
    if (g_rts[i].used && g_rts[i].owner_pid == pid)
      n++;
  return n;
}

static uint32_t pid_count_fences(uint32_t pid) {
  uint32_t n = 0;
  for (int i = 0; i < DISP_MAX_FENCE; i++)
    if (g_fences[i].used && g_fences[i].owner_pid == pid)
      n++;
  return n;
}

static disp_buf_t *buf_lookup(uint32_t handle, uint32_t pid) {
  uint16_t idx = handle_idx(handle);
  uint16_t gen = handle_gen(handle);
  disp_buf_t *b;

  if (idx >= DISP_MAX_BUF || gen == 0)
    return NULL;
  b = &g_bufs[idx];
  if (!b->used || b->gen != gen)
    return NULL;
  if (b->owner_pid != pid)
    return NULL;
  return b;
}

static disp_tex_t *tex_lookup(uint32_t handle, uint32_t pid) {
  uint16_t idx = handle_idx(handle);
  uint16_t gen = handle_gen(handle);
  disp_tex_t *t;

  if (idx >= DISP_MAX_TEX || gen == 0)
    return NULL;
  t = &g_texs[idx];
  if (!t->used || t->gen != gen)
    return NULL;
  if (t->owner_pid != pid)
    return NULL;
  return t;
}

static disp_rt_t *rt_lookup(uint32_t handle, uint32_t pid) {
  uint16_t idx = handle_idx(handle);
  uint16_t gen = handle_gen(handle);
  disp_rt_t *r;

  if (idx >= DISP_MAX_RT || gen == 0)
    return NULL;
  r = &g_rts[idx];
  if (!r->used || r->gen != gen)
    return NULL;
  if (r->owner_pid != pid)
    return NULL;
  return r;
}

static disp_fence_t *fence_lookup(uint32_t handle, uint32_t pid) {
  uint16_t idx = handle_idx(handle);
  uint16_t gen = handle_gen(handle);
  disp_fence_t *f;

  if (idx >= DISP_MAX_FENCE || gen == 0)
    return NULL;
  f = &g_fences[idx];
  if (!f->used || f->gen != gen)
    return NULL;
  if (f->owner_pid != pid)
    return NULL;
  return f;
}

static int buf_data_refs(const void *data) {
  int n = 0;
  if (!data)
    return 0;
  for (int i = 0; i < DISP_MAX_BUF; i++) {
    if (g_bufs[i].used && g_bufs[i].data == data)
      n++;
  }
  return n;
}

/*
 * Drop the owner's user mapping before the backing memory goes back to the
 * heap.
 *
 * B2 root cause: these buffers are mapped into the owner at their *identity*
 * VA with U=1 (vmm_map_buf_user). Freeing the backing without unmapping left a
 * live user mapping pointing at memory that was later handed to someone else -
 * in practice to other threads' kernel stacks, so ring-3 pixel writes silently
 * rewrote kernel stacks.
 */
static void buf_unmap_owner(disp_buf_t *b) {
  process_t *p;
  uint32_t lo, hi, bytes;

  if (!b || !b->data || !b->mapped || !b->owner_pid)
    return;
  p = process_get((pid_t)b->owner_pid);
  if (!p || !p->as)
    return;
  bytes = b->alloc_size ? b->alloc_size : b->size;
  lo = (uint32_t)(uintptr_t)b->data & ~4095u;
  hi = ((uint32_t)(uintptr_t)b->data + bytes + 4095u) & ~4095u;
  if (hi > lo)
    vmm_unmap_pages(p->as, lo, (size_t)((hi - lo) / 4096u));
}

static void buf_free_slot(disp_buf_t *b) {
  void *data;
  if (!b || !b->used)
    return;
  buf_unmap_owner(b);
  data = b->data;
  b->data = NULL;
  b->used = 0;
  b->mapped = 0;
  b->gen++;
  if (b->gen == 0)
    b->gen = 1;
  /* Aliased backings (bundle binds / imports) stay alive for their owners. */
  if (data && buf_data_refs(data) == 0)
    kfree(data);
}

static int tex_data_refs(const void *data) {
  int n = 0;
  if (!data)
    return 0;
  for (int i = 0; i < DISP_MAX_TEX; i++) {
    if (g_texs[i].used && g_texs[i].data == data)
      n++;
  }
  return n;
}

static void tex_free_slot(disp_tex_t *t) {
  void *data;
  int external;
  if (!t || !t->used)
    return;
  data = t->data;
  external = t->external;
  t->data = NULL;
  t->used = 0;
  t->mapped = 0;
  t->external = 0;
  t->gen++;
  if (t->gen == 0)
    t->gen = 1;
  /* Shared import aliases: free backing only when last reference drops.
   * External backing (output framebuffer) is never freed here. */
  if (data && !external && tex_data_refs(data) == 0)
    kfree(data);
}

static void rt_free_slot(disp_rt_t *r) {
  if (!r || !r->used)
    return;
  r->used = 0;
  r->color_tex = 0;
  r->depth_tex = 0;
  r->gen++;
  if (r->gen == 0)
    r->gen = 1;
}

static void fence_free_slot(disp_fence_t *f) {
  if (!f || !f->used)
    return;
  if (f->event >= 0) {
    (void)kevent_destroy(f->event);
    f->event = -1;
  }
  f->used = 0;
  f->state = DISP_FENCE_CONSUMED;
  f->gen++;
  if (f->gen == 0)
    f->gen = 1;
}

static long op_info(disp_info *out) {
  if (!out)
    return -1;
  memset(out, 0, sizeof(*out));
  {
    long rc = display_controller_op_info(out);
    static uint32_t seen;
    if (rc == 0 && seen < 2u) {
      seen++;
      kdbg("[DisplayController] info %ux%u caps=0x%x\n", out->width,
               out->height, out->caps);
    }
    return rc;
  }
}

static long op_buffer_create(disp_buffer_create *a, uint32_t pid) {
  int free_i = -1;
  disp_buf_t *b;
  uint8_t *mem;
  uint32_t alloc_sz;

  if (!a || a->size == 0 || a->size > DISP_MAX_BUF_BYTES)
    return -1;
  if (a->kind < DISP_BUF_VERTEX || a->kind > DISP_BUF_COLOR)
    return -1;
  if (pid_count_bufs(pid) >= DISP_MAX_BUF)
    return -1;

  for (int i = 0; i < DISP_MAX_BUF; i++) {
    if (!g_bufs[i].used) {
      free_i = i;
      break;
    }
  }
  if (free_i < 0)
    return -1;

  /*
   * Page-rounded, page-aligned backing.
   *
   * vmm_map_buf_user() maps WHOLE pages at the buffer's identity VA, so a
   * buffer that ends in the middle of a page hands its neighbours in that page
   * to ring 3. Rounding the allocation up to a page boundary makes the mapped
   * range exactly the buffer's own pages - no neighbour leak (this is how a
   * kernel stack can end up inside user-mapped memory).
   */
  alloc_sz = (a->size + 4095u) & ~4095u;
  mem = (uint8_t *)kmalloc_aligned(alloc_sz, 4096);
  if (!mem)
    return -1;
  memset(mem, 0, alloc_sz);

  b = &g_bufs[free_i];
  if (b->gen == 0)
    b->gen = 1;
  b->used = 1;
  b->owner_pid = pid;
  b->kind = a->kind;
  b->size = a->size;
  b->alloc_size = alloc_sz;
  b->data = mem;
  b->mapped = 0;
  a->handle = pack_handle((uint16_t)free_i, b->gen);
  return 0;
}

static long op_buffer_destroy(disp_handle_arg *a, uint32_t pid) {
  disp_buf_t *b;
  if (!a)
    return -1;
  b = buf_lookup(a->handle, pid);
  if (!b)
    return -1;
  buf_free_slot(b);
  return 0;
}

static int map_disp_buf_for_caller(void *ptr, size_t len) {
  process_t *p = process_leader(process_current());
  if (!p || !p->as || !ptr || len == 0)
    return -1;
  /*
   * vmm_map_buf_user() maps WHOLE pages at the buffer's identity VA, so the
   * guard must use the page-rounded range - a buffer that merely *ends* next
   * to a kernel stack still maps the page that contains it. (B2: this rounding
   * is how ring-3 pixel writes landed on a kernel stack.)
   */
  {
    uint32_t lo = (uint32_t)(uintptr_t)ptr & ~4095u;
    uint32_t hi = ((uint32_t)(uintptr_t)ptr + (uint32_t)len + 4095u) & ~4095u;

    if (process_kstack_overlaps(lo, (size_t)(hi - lo))) {
      KLOG_ERR("disp", "buffer 0x%x+%u (pages 0x%x..0x%x) overlaps a kernel "
                        "stack - refused\n",
               (uint32_t)(uintptr_t)ptr, (uint32_t)len, lo, hi);
      return -1;
    }
  }
  return vmm_map_buf_user(p->as, ptr, len);
}

static long op_buffer_map(disp_buffer_map *a, uint32_t pid) {
  disp_buf_t *b;
  if (!a)
    return -1;
  b = buf_lookup(a->handle, pid);
  if (!b || !b->data)
    return -1;
  if (map_disp_buf_for_caller(b->data, b->alloc_size ? b->alloc_size : b->size) < 0)
    return -1;
  b->mapped = 1;
  a->ptr = b->data;
  a->size = b->size;
  return 0;
}

static long op_buffer_unmap(disp_handle_arg *a, uint32_t pid) {
  disp_buf_t *b;
  if (!a)
    return -1;
  b = buf_lookup(a->handle, pid);
  if (!b)
    return -1;
  b->mapped = 0;
  return 0;
}

static long op_buffer_update(disp_buffer_update *a, uint32_t pid) {
  disp_buf_t *b;
  if (!a || !a->data)
    return -1;
  b = buf_lookup(a->handle, pid);
  if (!b || !b->data)
    return -1;
  if ((uint64_t)a->offset + (uint64_t)a->len > (uint64_t)b->size)
    return -1;
  /* Caller (syscall layer) already copied into kernel arg; data is kptr. */
  memcpy(b->data + a->offset, a->data, a->len);
  return 0;
}

static long op_texture_create(disp_texture_create *a, uint32_t pid) {
  int free_i = -1;
  disp_tex_t *t;
  uint32_t bpp, stride, nbytes;
  uint8_t *mem;

  if (!a || a->width == 0 || a->height == 0)
    return -1;
  if (a->width > DISP_MAX_TEX_DIM || a->height > DISP_MAX_TEX_DIM)
    return -1;
  if (a->levels == 0)
    a->levels = 1;
  bpp = fmt_bpp(a->format);
  if (bpp == 0)
    return -1;
  if (pid_count_texs(pid) >= DISP_MAX_TEX)
    return -1;

  for (int i = 0; i < DISP_MAX_TEX; i++) {
    if (!g_texs[i].used) {
      free_i = i;
      break;
    }
  }
  if (free_i < 0)
    return -1;

  stride = a->width * bpp;
  nbytes = stride * a->height; /* level 0 only for v1 */
  if (nbytes == 0 || nbytes > DISP_MAX_BUF_BYTES)
    return -1;

  /* Page-align so virtio-gpu ATTACH_BACKING / PRESENT works (splash path). */
  mem = (uint8_t *)kmalloc_aligned(nbytes, 4096);
  if (!mem)
    return -1;
  memset(mem, 0, nbytes);

  t = &g_texs[free_i];
  if (t->gen == 0)
    t->gen = 1;
  t->used = 1;
  t->owner_pid = pid;
  t->format = a->format;
  t->width = a->width;
  t->height = a->height;
  t->levels = a->levels;
  t->stride = stride;
  t->nbytes = nbytes;
  t->data = mem;
  t->mapped = 0;
  a->handle = pack_handle((uint16_t)free_i, t->gen);
  return 0;
}

static long op_texture_destroy(disp_handle_arg *a, uint32_t pid) {
  disp_tex_t *t;
  if (!a)
    return -1;
  t = tex_lookup(a->handle, pid);
  if (!t)
    return -1;
  tex_free_slot(t);
  return 0;
}

static long op_texture_upload(disp_texture_upload *a, uint32_t pid) {
  disp_tex_t *t;
  if (!a || !a->data)
    return -1;
  t = tex_lookup(a->handle, pid);
  if (!t || !t->data)
    return -1;
  if (a->level != 0)
    return -1; /* mip upload v1.1 */
  if (a->len != t->nbytes)
    return -1; /* exact level-0 size; no partial */
  memcpy(t->data, a->data, a->len);
  return 0;
}

static long op_texture_map(disp_texture_map *a, uint32_t pid) {
  disp_tex_t *t;
  if (!a)
    return -1;
  t = tex_lookup(a->handle, pid);
  if (!t || !t->data)
    return -1;
  if (map_disp_buf_for_caller(t->data, t->nbytes) < 0)
    return -1;
  t->mapped = 1;
  a->ptr = t->data;
  a->width = t->width;
  a->height = t->height;
  a->stride = t->stride;
  a->format = t->format;
  return 0;
}

static long op_rt_create(disp_rt_create *a, uint32_t pid) {
  int free_i = -1;
  disp_tex_t *color;
  disp_rt_t *r;

  if (!a)
    return -1;
  color = tex_lookup(a->color_tex, pid);
  if (!color || color->format != DISP_FMT_RGBA8)
    return -1;
  if (a->depth_tex) {
    if (!tex_lookup(a->depth_tex, pid))
      return -1;
  }
  if (pid_count_rts(pid) >= DISP_MAX_RT)
    return -1;

  for (int i = 0; i < DISP_MAX_RT; i++) {
    if (!g_rts[i].used) {
      free_i = i;
      break;
    }
  }
  if (free_i < 0)
    return -1;

  r = &g_rts[free_i];
  if (r->gen == 0)
    r->gen = 1;
  r->used = 1;
  r->owner_pid = pid;
  r->color_tex = a->color_tex;
  r->depth_tex = a->depth_tex;
  a->handle = pack_handle((uint16_t)free_i, r->gen);
  return 0;
}

static long op_rt_destroy(disp_handle_arg *a, uint32_t pid) {
  disp_rt_t *r;
  if (!a)
    return -1;
  r = rt_lookup(a->handle, pid);
  if (!r)
    return -1;
  rt_free_slot(r);
  return 0;
}

static long op_fence_create(disp_fence_create *a, uint32_t pid) {
  int free_i = -1;
  disp_fence_t *f;

  if (!a)
    return -1;
  if (pid_count_fences(pid) >= DISP_MAX_FENCE)
    return -1;
  for (int i = 0; i < DISP_MAX_FENCE; i++) {
    if (!g_fences[i].used) {
      free_i = i;
      break;
    }
  }
  if (free_i < 0)
    return -1;

  f = &g_fences[free_i];
  if (f->gen == 0)
    f->gen = 1;
  f->used = 1;
  f->owner_pid = pid;
  f->state = DISP_FENCE_UNSIGNALED;
  f->event = kevent_create(); /* real blocking wait, signaled on completion */
  a->handle = pack_handle((uint16_t)free_i, f->gen);
  return 0;
}

static long op_fence_destroy(disp_handle_arg *a, uint32_t pid) {
  disp_fence_t *f;
  if (!a)
    return -1;
  f = fence_lookup(a->handle, pid);
  if (!f)
    return -1;
  fence_free_slot(f);
  return 0;
}

static long op_fence_signal(disp_handle_arg *a, uint32_t pid) {
  disp_fence_t *f;
  if (!a)
    return -1;
  f = fence_lookup(a->handle, pid);
  if (!f)
    return -1;
  if (f->state != DISP_FENCE_UNSIGNALED)
    return -1; /* double-signal */
  f->state = DISP_FENCE_SIGNALED;
  if (f->event >= 0)
    (void)kevent_signal(f->event);
  return 0;
}

static long op_fence_wait(disp_fence_wait *a, uint32_t pid) {
  disp_fence_t *f;
  long rc;

  if (!a)
    return -1;
  f = fence_lookup(a->handle, pid);
  if (!f)
    return -1;
  if (f->state == DISP_FENCE_CONSUMED)
    return -1; /* double-wait */
  if (f->state == DISP_FENCE_UNSIGNALED) {
    if (a->timeout_ticks == 0)
      return -1; /* would block: caller asked for try-only */
    if (f->event < 0)
      return -1;
    /* Real block: the process sleeps until the GPU driver signals. */
    rc = kevent_wait(f->event, a->timeout_ticks);
    if (rc < 0)
      return -1;
    if (f->state == DISP_FENCE_UNSIGNALED)
      return -1;
  }
  f->state = DISP_FENCE_CONSUMED;
  return 0;
}

static const uint32_t *scanout_pixels(uint32_t handle, uint32_t pid,
                                      uint32_t *out_w, uint32_t *out_h,
                                      uint32_t *out_stride_px) {
  disp_buf_t *b;
  disp_tex_t *t;
  disp_rt_t *r;

  b = buf_lookup(handle, pid);
  if (b && b->kind == DISP_BUF_COLOR && b->data) {
    /* COLOR buffers for scanout require implicit screen-sized layout;
     * Clients pass texture/RT handles preferred. */
    return NULL;
  }

  t = tex_lookup(handle, pid);
  if (t && t->format == DISP_FMT_RGBA8 && t->data) {
    *out_w = t->width;
    *out_h = t->height;
    *out_stride_px = t->stride / 4u;
    return (const uint32_t *)t->data;
  }

  r = rt_lookup(handle, pid);
  if (r) {
    t = tex_lookup(r->color_tex, pid);
    if (t && t->format == DISP_FMT_RGBA8 && t->data) {
      *out_w = t->width;
      *out_h = t->height;
      *out_stride_px = t->stride / 4u;
      return (const uint32_t *)t->data;
    }
  }

  /* COLOR buffer: must match the active sink geometry (implicit layout). */
  if (b && b->kind == DISP_BUF_COLOR && b->data) {
    display_sink_info_t sink;
    if (display_controller_sink(&sink) != DISPLAY_SINK_NONE && sink.width &&
        sink.height) {
      uint32_t need = sink.width * sink.height * 4u;
      if (b->size >= need) {
        *out_w = sink.width;
        *out_h = sink.height;
        *out_stride_px = sink.width;
        return (const uint32_t *)b->data;
      }
    }
  }
  return NULL;
}

void display_resource_init(void) {
  memset(g_bufs, 0, sizeof(g_bufs));
  memset(g_texs, 0, sizeof(g_texs));
  memset(g_rts, 0, sizeof(g_rts));
  for (int i = 0; i < DISP_MAX_FENCE; i++) {
    memset(&g_fences[i], 0, sizeof(g_fences[i]));
    g_fences[i].event = -1;
  }
  memset(g_exports, 0, sizeof(g_exports));
  memset(g_publishes, 0, sizeof(g_publishes));
  memset(g_ctxs, 0, sizeof(g_ctxs));
  g_export_seq = 1;
}

/* ---- resource access for the core / kms -------------------------------- */

const uint32_t *display_resource_pixels(uint32_t handle, uint32_t pid,
                                        uint32_t *w, uint32_t *h,
                                        uint32_t *stride_px) {
  return scanout_pixels(handle, pid, w, h, stride_px);
}

int display_resource_alias(uint32_t pid, void *mem, uint32_t width,
                           uint32_t height, uint32_t stride_bytes,
                           uint32_t *handle_out) {
  disp_tex_t *t;
  int free_i = -1;

  if (!mem || !width || !height || !handle_out)
    return -1;
  if (pid_count_texs(pid) >= DISP_MAX_TEX)
    return -1;
  for (int i = 0; i < DISP_MAX_TEX; i++) {
    if (!g_texs[i].used) {
      free_i = i;
      break;
    }
  }
  if (free_i < 0)
    return -1;

  t = &g_texs[free_i];
  if (t->gen == 0)
    t->gen = 1;
  t->used = 1;
  t->owner_pid = pid;
  t->format = DISP_FMT_RGBA8;
  t->width = width;
  t->height = height;
  t->levels = 1;
  t->stride = stride_bytes ? stride_bytes : width * 4u;
  t->nbytes = t->stride * height;
  t->data = (uint8_t *)mem;
  t->mapped = 0;
  t->external = 1; /* backing belongs to the display engine, never freed here */
  *handle_out = pack_handle((uint16_t)free_i, t->gen);
  return 0;
}

static long op_scanout(disp_scanout *a, uint32_t pid) {
  const uint32_t *src;
  uint32_t sw, sh, stride;
  static uint32_t seen;
  static uint32_t failed;
  long rc;

  if (!a)
    return -1;
  src = scanout_pixels(a->handle, pid, &sw, &sh, &stride);
  if (!src) {
    if (failed < 2u) {
      failed++;
      kerr("[DisplayController] scanout: no pixels handle=0x%x\n",
               a->handle);
    }
    return -1;
  }
  rc = display_controller_present(src, sw, sh, stride, a->x, a->y, a->w, a->h);
  if (seen < 2u || (rc < 0 && failed < 2u)) {
    if (rc < 0)
      failed++;
    else
      seen++;
    if (rc < 0)
    kerr("[DisplayController] scanout %ux%u failed\n", sw, sh);
  else
    kdbg("[DisplayController] scanout %ux%u ok\n", sw, sh);
  }
  return rc;
}

static long op_export(disp_export *a, uint32_t pid) {
  int free_i = -1;
  uint32_t kind = 0;

  if (!a)
    return -1;
  if (buf_lookup(a->handle, pid))
    kind = 1;
  else if (tex_lookup(a->handle, pid))
    kind = 2;
  else if (rt_lookup(a->handle, pid))
    kind = 3;
  else
    return -1;

  for (int i = 0; i < DISP_MAX_EXPORT; i++) {
    if (!g_exports[i].used) {
      free_i = i;
      break;
    }
  }
  if (free_i < 0)
    return -1;

  g_exports[free_i].used = 1;
  g_exports[free_i].token = g_export_seq++;
  if (g_export_seq == 0)
    g_export_seq = 1;
  g_exports[free_i].owner_pid = pid;
  g_exports[free_i].kind = kind;
  g_exports[free_i].handle = a->handle;
  a->token = g_exports[free_i].token;
  return 0;
}

static long op_import(disp_import *a, uint32_t pid) {
  disp_export_slot_t *ex = NULL;
  /* Import grants the importer a local alias handle to the same object
   * by transferring ownership metadata — for v1 we duplicate tex/buf slots
   * by sharing the underlying pointer (refcount deferred; single-consumer). */
  if (!a || a->token == 0)
    return -1;

  for (int i = 0; i < DISP_MAX_EXPORT; i++) {
    if (g_exports[i].used && g_exports[i].token == a->token) {
      ex = &g_exports[i];
      break;
    }
  }
  if (!ex)
    return -1;

  if (ex->kind == 2) {
    disp_tex_t *src = tex_lookup(ex->handle, ex->owner_pid);
    int free_i = -1;
    disp_tex_t *t;
    if (!src)
      return -1;
    if (pid_count_texs(pid) >= DISP_MAX_TEX)
      return -1;
    for (int i = 0; i < DISP_MAX_TEX; i++) {
      if (!g_texs[i].used) {
        free_i = i;
        break;
      }
    }
    if (free_i < 0)
      return -1;
    t = &g_texs[free_i];
    if (t->gen == 0)
      t->gen = 1;
    *t = *src;
    t->owner_pid = pid;
    t->mapped = 0;
    /* Share backing with exporter — do NOT steal/free the source slot. */
    ex->used = 0;
    a->handle = pack_handle((uint16_t)free_i, t->gen);
    return 0;
  }

  if (ex->kind == 1) {
    disp_buf_t *src = buf_lookup(ex->handle, ex->owner_pid);
    int free_i = -1;
    disp_buf_t *b;
    if (!src)
      return -1;
    for (int i = 0; i < DISP_MAX_BUF; i++) {
      if (!g_bufs[i].used) {
        free_i = i;
        break;
      }
    }
    if (free_i < 0)
      return -1;
    b = &g_bufs[free_i];
    if (b->gen == 0)
      b->gen = 1;
    *b = *src;
    b->owner_pid = pid;
    b->mapped = 0;
    src->data = NULL;
    buf_free_slot(src);
    ex->used = 0;
    a->handle = pack_handle((uint16_t)free_i, b->gen);
    return 0;
  }

  return -1;
}

static long op_stats(disp_stats *a, uint32_t pid) {
  uint32_t bytes = 0;
  if (!a)
    return -1;
  memset(a, 0, sizeof(*a));
  a->buffers = pid_count_bufs(pid);
  a->textures = pid_count_texs(pid);
  a->render_targets = pid_count_rts(pid);
  a->fences = pid_count_fences(pid);
  for (int i = 0; i < DISP_MAX_BUF; i++)
    if (g_bufs[i].used && g_bufs[i].owner_pid == pid)
      bytes += g_bufs[i].size;
  for (int i = 0; i < DISP_MAX_TEX; i++)
    if (g_texs[i].used && g_texs[i].owner_pid == pid)
      bytes += g_texs[i].nbytes;
  a->bytes_live = bytes;
  return 0;
}

/* Connector / mode / commit / fb-open: all delegated to kms.c and bo.c. */

/* Scratch for DISP_CMD_* → gpu_cmd_* under klock_disp (single-threaded). */
static uint8_t g_gpu_cmd_scratch[GPU_CMD_MAX_BYTES];

static int tex_view_from_handle(uint32_t handle, uint32_t pid,
                                gpu_tex_view_t *out) {
  disp_tex_t *t = tex_lookup(handle, pid);
  if (!t || !t->data || !out)
    return -1;
  out->data = t->data;
  out->width = t->width;
  out->height = t->height;
  out->stride = t->stride;
  out->format = t->format;
  return 0;
}

static int rt_color_view(uint32_t rt_handle, uint32_t pid,
                         gpu_tex_view_t *out) {
  disp_rt_t *r = rt_lookup(rt_handle, pid);
  if (!r || !r->color_tex)
    return -1;
  return tex_view_from_handle(r->color_tex, pid, out);
}

static int buf_view_from_handle(uint32_t handle, uint32_t pid,
                                gpu_buf_view_t *out) {
  disp_buf_t *b = buf_lookup(handle, pid);
  if (!b || !b->data || !out)
    return -1;
  out->data = b->data;
  out->size = b->size;
  return 0;
}

static int emit_gpu(uint8_t *dst, uint32_t *off, uint32_t cap, const void *pkt,
                    uint32_t sz) {
  uint32_t n = (sz + 3u) & ~3u;
  if (!pkt || sz < sizeof(gpu_cmd_hdr_t) || *off + n > cap)
    return -1;
  memcpy(dst + *off, pkt, sz);
  if (n > sz)
    memset(dst + *off + sz, 0, n - sz);
  *off += n;
  return 0;
}

/*
 * Translate DISP_CMD_* (handles) → gpu_cmd_* (ready buffers).
 * No pixel work — only resolve + repack for the provider.
 */
static long translate_cmds(const void *cmds, uint32_t size, uint32_t pid,
                                void *out, uint32_t out_cap,
                                uint32_t *out_size) {
  const uint8_t *p = (const uint8_t *)cmds;
  const uint8_t *end;
  uint32_t off = 0;

  if (!cmds || !out || !out_size || size < sizeof(disp_cmd_hdr))
    return -1;
  end = p + size;
  *out_size = 0;

  while (p + sizeof(disp_cmd_hdr) <= end) {
    const disp_cmd_hdr *h = (const disp_cmd_hdr *)p;
    uint32_t psz;

    if (h->size < sizeof(disp_cmd_hdr) || (h->size & 3u))
      return -1;
    psz = h->size;
    if (p + psz > end)
      return -1;

    switch (h->op) {
    case DISP_CMD_BIND_PIPELINE: {
      const disp_cmd_bind_pipeline *c = (const disp_cmd_bind_pipeline *)p;
      gpu_cmd_bind_pipeline_t g;
      if (psz < sizeof(*c))
        return -1;
      memset(&g, 0, sizeof(g));
      g.hdr.op = GPU_CMD_BIND_PIPELINE;
      g.hdr.size = (uint16_t)sizeof(g);
      g.topology = c->topology;
      g.cull = c->cull;
      g.blend = c->blend;
      g.shade = c->shade;
      g.depth_test = c->depth_test;
      g.depth_write = c->depth_write;
      if (emit_gpu(out, &off, out_cap, &g, sizeof(g)) < 0)
        return -1;
      break;
    }
    case DISP_CMD_BIND_VB: {
      const disp_cmd_bind_handle *c = (const disp_cmd_bind_handle *)p;
      gpu_cmd_bind_vb_t g;
      if (psz < sizeof(*c))
        return -1;
      memset(&g, 0, sizeof(g));
      g.hdr.op = GPU_CMD_BIND_VB;
      g.hdr.size = (uint16_t)sizeof(g);
      if (buf_view_from_handle(c->handle, pid, &g.vb) < 0)
        return -1;
      if (emit_gpu(out, &off, out_cap, &g, sizeof(g)) < 0)
        return -1;
      break;
    }
    case DISP_CMD_BIND_IB: {
      const disp_cmd_bind_handle *c = (const disp_cmd_bind_handle *)p;
      gpu_cmd_bind_ib_t g;
      if (psz < sizeof(*c))
        return -1;
      memset(&g, 0, sizeof(g));
      g.hdr.op = GPU_CMD_BIND_IB;
      g.hdr.size = (uint16_t)sizeof(g);
      if (buf_view_from_handle(c->handle, pid, &g.ib) < 0)
        return -1;
      if (emit_gpu(out, &off, out_cap, &g, sizeof(g)) < 0)
        return -1;
      break;
    }
    case DISP_CMD_BIND_TEX: {
      const disp_cmd_bind_tex *c = (const disp_cmd_bind_tex *)p;
      gpu_cmd_bind_tex_t g;
      if (psz < sizeof(*c))
        return -1;
      memset(&g, 0, sizeof(g));
      g.hdr.op = GPU_CMD_BIND_TEX;
      g.hdr.size = (uint16_t)sizeof(g);
      g.slot = c->slot;
      g.wrap = c->wrap;
      g.filter = c->filter;
      if (tex_view_from_handle(c->handle, pid, &g.tex) < 0)
        return -1;
      if (emit_gpu(out, &off, out_cap, &g, sizeof(g)) < 0)
        return -1;
      break;
    }
    case DISP_CMD_BIND_RT: {
      const disp_cmd_bind_handle *c = (const disp_cmd_bind_handle *)p;
      gpu_cmd_bind_rt_t g;
      if (psz < sizeof(*c))
        return -1;
      memset(&g, 0, sizeof(g));
      g.hdr.op = GPU_CMD_BIND_RT;
      g.hdr.size = (uint16_t)sizeof(g);
      if (rt_color_view(c->handle, pid, &g.color) < 0)
        return -1;
      if (emit_gpu(out, &off, out_cap, &g, sizeof(g)) < 0)
        return -1;
      break;
    }
    case DISP_CMD_SET_UNIFORM: {
      const disp_cmd_set_uniform *c = (const disp_cmd_set_uniform *)p;
      gpu_cmd_set_uniform_t g;
      if (psz < sizeof(*c))
        return -1;
      memset(&g, 0, sizeof(g));
      g.hdr.op = GPU_CMD_SET_UNIFORM;
      g.hdr.size = (uint16_t)sizeof(g);
      memcpy(&g.u, &c->u,
             sizeof(g.u) < sizeof(c->u) ? sizeof(g.u) : sizeof(c->u));
      if (emit_gpu(out, &off, out_cap, &g, sizeof(g)) < 0)
        return -1;
      break;
    }
    case DISP_CMD_SET_VIEWPORT: {
      const disp_cmd_set_viewport *c = (const disp_cmd_set_viewport *)p;
      gpu_cmd_set_viewport_t g;
      if (psz < sizeof(*c))
        return -1;
      memset(&g, 0, sizeof(g));
      g.hdr.op = GPU_CMD_SET_VIEWPORT;
      g.hdr.size = (uint16_t)sizeof(g);
      g.x = c->x;
      g.y = c->y;
      g.w = c->w;
      g.h = c->h;
      g.min_depth = c->min_depth;
      g.max_depth = c->max_depth;
      if (emit_gpu(out, &off, out_cap, &g, sizeof(g)) < 0)
        return -1;
      break;
    }
    case DISP_CMD_SET_SCISSOR: {
      const disp_cmd_set_scissor *c = (const disp_cmd_set_scissor *)p;
      gpu_cmd_set_scissor_t g;
      if (psz < sizeof(*c))
        return -1;
      memset(&g, 0, sizeof(g));
      g.hdr.op = GPU_CMD_SET_SCISSOR;
      g.hdr.size = (uint16_t)sizeof(g);
      g.x = c->x;
      g.y = c->y;
      g.w = c->w;
      g.h = c->h;
      if (emit_gpu(out, &off, out_cap, &g, sizeof(g)) < 0)
        return -1;
      break;
    }
    case DISP_CMD_CLEAR: {
      const disp_cmd_clear *c = (const disp_cmd_clear *)p;
      gpu_cmd_clear_t g;
      if (psz < sizeof(*c))
        return -1;
      memset(&g, 0, sizeof(g));
      g.hdr.op = GPU_CMD_CLEAR;
      g.hdr.size = (uint16_t)sizeof(g);
      g.color_rgba = c->color_rgba;
      g.depth = c->depth;
      if (emit_gpu(out, &off, out_cap, &g, sizeof(g)) < 0)
        return -1;
      break;
    }
    case DISP_CMD_DRAW: {
      const disp_cmd_draw *c = (const disp_cmd_draw *)p;
      gpu_cmd_draw_t g;
      if (psz < sizeof(*c))
        return -1;
      memset(&g, 0, sizeof(g));
      g.hdr.op = GPU_CMD_DRAW;
      g.hdr.size = (uint16_t)sizeof(g);
      g.count = c->count;
      g.first = c->first;
      if (emit_gpu(out, &off, out_cap, &g, sizeof(g)) < 0)
        return -1;
      break;
    }
    case DISP_CMD_DRAW_INDEXED: {
      const disp_cmd_draw_indexed *c = (const disp_cmd_draw_indexed *)p;
      gpu_cmd_draw_indexed_t g;
      if (psz < sizeof(*c))
        return -1;
      memset(&g, 0, sizeof(g));
      g.hdr.op = GPU_CMD_DRAW_INDEXED;
      g.hdr.size = (uint16_t)sizeof(g);
      g.count = c->count;
      g.first_index = c->first_index;
      g.base_vertex = c->base_vertex;
      if (emit_gpu(out, &off, out_cap, &g, sizeof(g)) < 0)
        return -1;
      break;
    }
    case DISP_CMD_BLIT: {
      const disp_cmd_blit *c = (const disp_cmd_blit *)p;
      gpu_cmd_blit_t g;
      if (psz < sizeof(*c))
        return -1;
      memset(&g, 0, sizeof(g));
      g.hdr.op = GPU_CMD_BLIT;
      g.hdr.size = (uint16_t)sizeof(g);
      if (tex_view_from_handle(c->src_tex, pid, &g.src) < 0)
        return -1;
      if (rt_color_view(c->dst_rt, pid, &g.dst) < 0)
        return -1;
      g.dst_x = c->dst_x;
      g.dst_y = c->dst_y;
      g.src_x = c->src_x;
      g.src_y = c->src_y;
      g.src_w = c->src_w;
      g.src_h = c->src_h;
      g.blend = c->blend;
      if (emit_gpu(out, &off, out_cap, &g, sizeof(g)) < 0)
        return -1;
      break;
    }
    default:
      return -1;
    }
    p += psz;
  }

  *out_size = off;
  return 0;
}

static long op_submit(disp_submit *a, uint32_t pid) {
  uint32_t gpu_size = 0;
  uint32_t drv_fence = 0;
  int rc;

  if (!a || !a->cmds || a->size == 0 || a->size > DISP_MAX_SUBMIT_BYTES) {
    kdbg("submit: bad args pid=%u size=%u\n", pid, a ? a->size : 0);
    return -1;
  }
  if (!display_controller_gpu_active() ||
      !display_controller_gpu_active()->submit) {
    kdbg("submit: no gpu driver with submit pid=%u\n", pid);
    return -1;
  }

  if (translate_cmds(a->cmds, a->size, pid, g_gpu_cmd_scratch,
                          sizeof(g_gpu_cmd_scratch), &gpu_size) < 0) {
    kerr("submit: translate failed pid=%u bytes=%u\n", pid, a->size);
    return -1;
  }
  if (gpu_size == 0) {
    ktrace("submit: empty gpu stream pid=%u\n", pid);
    return 0;
  }

  rc = display_gpu_submit(g_gpu_cmd_scratch, gpu_size, &drv_fence);
  if (rc < 0)
    return rc;
  if (a->fence) {
    disp_handle_arg f;
    f.handle = a->fence;
    (void)op_fence_signal(&f, pid);
  }
  return 0;
}

static long op_publish(disp_publish *a, uint32_t pid) {
  int free_i = -1;

  if (!a || !a->handle || !a->name[0])
    return -1;

  /* Export the handle first: the token is what crosses the process boundary. */
  {
    disp_export tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.handle = a->handle;
    if (op_export(&tmp, pid) < 0)
      return -1;
    a->token = tmp.token;
  }

  for (int i = 0; i < DISP_MAX_PUBLISH; i++) {
    if (g_publishes[i].used && strcmp(g_publishes[i].name, a->name) == 0 &&
        g_publishes[i].owner_pid == pid) {
      g_publishes[i].token = a->token;
      return 0;
    }
    if (!g_publishes[i].used && free_i < 0)
      free_i = i;
  }
  if (free_i < 0)
    return -1;
  g_publishes[free_i].used = 1;
  g_publishes[free_i].token = a->token;
  g_publishes[free_i].owner_pid = pid;
  strncpy(g_publishes[free_i].name, a->name, DISP_SURFACE_NAME_MAX - 1);
  g_publishes[free_i].name[DISP_SURFACE_NAME_MAX - 1] = '\0';
  return 0;
}

static long op_lookup(disp_lookup *a) {
  if (!a)
    return -1;
  a->token = 0;
  for (int i = 0; i < DISP_MAX_PUBLISH; i++) {
    if (g_publishes[i].used && strcmp(g_publishes[i].name, a->name) == 0) {
      a->token = g_publishes[i].token;
      return 0;
    }
  }
  return 0; /* 0 = not published yet; caller retries */
}

static disp_ctx_t *ctx_lookup(uint32_t handle, uint32_t pid) {
  uint16_t idx = handle_idx(handle);
  uint16_t gen = handle_gen(handle);
  disp_ctx_t *c;

  if (idx >= DISP_MAX_CONTEXT || gen == 0)
    return NULL;
  c = &g_ctxs[idx];
  if (!c->used || c->gen != gen || c->owner_pid != pid)
    return NULL;
  return c;
}

static long op_context(disp_context *a, uint32_t pid) {
  gpu_driver_ops_t *drv = display_controller_gpu_active();

  if (!a)
    return -1;
  if (a->op == DISP_CONTEXT_CREATE) {
    gpu_context_desc_t desc;
    disp_ctx_t *c = NULL;
    uint32_t drv_ctx = 0;
    int free_i = -1;

    if (a->priority > DISP_CONTEXT_MAX_PRIO)
      a->priority = DISP_CONTEXT_MAX_PRIO;
    for (int i = 0; i < DISP_MAX_CONTEXT; i++) {
      if (!g_ctxs[i].used) {
        free_i = i;
        break;
      }
    }
    if (free_i < 0)
      return -1;

    memset(&desc, 0, sizeof(desc));
    desc.engine = a->engine;
    desc.priority = a->priority;
    strncpy(desc.name, "client", sizeof(desc.name) - 1);
    /* A driver without 3D engines still gets an implicit context id 0. */
    if (drv && drv->create_context &&
        drv->create_context(drv, &desc, &drv_ctx) < 0)
      return -1;

    c = &g_ctxs[free_i];
    if (c->gen == 0)
      c->gen = 1;
    c->used = 1;
    c->owner_pid = pid;
    c->gpu_id = drv ? drv->gpu_id : 0;
    c->engine = a->engine;
    c->drv_ctx = drv_ctx;
    c->priority = a->priority;
    a->id = pack_handle((uint16_t)free_i, c->gen);
    return 0;
  }

  if (a->op == DISP_CONTEXT_DESTROY) {
    disp_ctx_t *c = ctx_lookup(a->id, pid);
    if (!c)
      return -1;
    if (drv && drv->destroy_context && c->drv_ctx)
      (void)drv->destroy_context(drv, c->drv_ctx);
    c->used = 0;
    c->gen++;
    if (c->gen == 0)
      c->gen = 1;
    return 0;
  }
  return -1;
}

/*
 * Queue submit — the 3D path. Wait fence first (real blocking wait), then
 * hand the translated command stream to the driver on the context.
 */
static long op_queue_submit(disp_queue_submit *a, uint32_t pid) {
  disp_ctx_t *ctx;
  uint32_t gpu_size = 0;
  uint32_t drv_fence = 0;
  int rc;

  if (!a || !a->cmds || a->size == 0 || a->size > DISP_MAX_SUBMIT_BYTES)
    return -1;
  ctx = ctx_lookup(a->ctx_id, pid);
  if (!ctx)
    return -1;

  if (a->wait_fence) {
    disp_fence_wait w;
    memset(&w, 0, sizeof(w));
    w.handle = a->wait_fence;
    w.timeout_ticks = -1;
    if (op_fence_wait(&w, pid) < 0)
      return -1;
  }

  if (translate_cmds(a->cmds, a->size, pid, g_gpu_cmd_scratch,
                     sizeof(g_gpu_cmd_scratch), &gpu_size) < 0)
    return -1;
  if (gpu_size == 0)
    return 0;

  rc = display_gpu_submit_ctx(ctx->gpu_id, ctx->drv_ctx, g_gpu_cmd_scratch,
                              gpu_size, &drv_fence);
  if (rc < 0)
    return rc;
  if (a->signal_fence) {
    disp_handle_arg f;
    f.handle = a->signal_fence;
    (void)op_fence_signal(&f, pid);
  }
  return 0;
}

/* ---- render bundles ----------------------------------------------------
 *
 * A bundle is the transportable form of the command IR: a resource table of
 * exported tokens + commands that reference slots. The kernel resolves tokens
 * into caller-owned aliases so the same stream can run on the GPU path here
 * and be read by another process (the CPU rasterizer) through BIND.
 */

typedef struct bundle_slots {
  uint32_t handle[DISP_MAX_BUNDLE_SLOTS];
  uint32_t used;
} bundle_slots_t;

static int alias_texture(const disp_tex_t *src, uint32_t pid, uint32_t *out) {
  disp_tex_t *t;
  int free_i = -1;

  if (!src || !src->data || pid_count_texs(pid) >= DISP_MAX_TEX)
    return -1;
  for (int i = 0; i < DISP_MAX_TEX; i++) {
    if (!g_texs[i].used) {
      free_i = i;
      break;
    }
  }
  if (free_i < 0)
    return -1;
  t = &g_texs[free_i];
  *t = *src;
  t->owner_pid = pid;
  t->mapped = 0;
  t->external = 0; /* refcounted: freeing waits for the last alias */
  if (t->gen == 0)
    t->gen = 1;
  *out = pack_handle((uint16_t)free_i, t->gen);
  return 0;
}

static int alias_buffer(const disp_buf_t *src, uint32_t pid, uint32_t *out) {
  disp_buf_t *b;
  int free_i = -1;

  if (!src || !src->data)
    return -1;
  for (int i = 0; i < DISP_MAX_BUF; i++) {
    if (!g_bufs[i].used) {
      free_i = i;
      break;
    }
  }
  if (free_i < 0)
    return -1;
  b = &g_bufs[free_i];
  *b = *src;
  b->owner_pid = pid;
  b->mapped = 0;
  if (b->gen == 0)
    b->gen = 1;
  *out = pack_handle((uint16_t)free_i, b->gen);
  return 0;
}

static int alias_rt(const disp_rt_t *src, uint32_t pid, uint32_t *out) {
  disp_rt_t *r;
  disp_tex_t *ctex;
  uint32_t color_alias = 0;
  int free_i = -1;

  if (!src || !src->color_tex)
    return -1;
  ctex = tex_lookup(src->color_tex, src->owner_pid);
  if (!ctex)
    return -1;
  if (alias_texture(ctex, pid, &color_alias) < 0)
    return -1;
  for (int i = 0; i < DISP_MAX_RT; i++) {
    if (!g_rts[i].used) {
      free_i = i;
      break;
    }
  }
  if (free_i < 0) {
    disp_tex_t *t = tex_lookup(color_alias, pid);
    if (t)
      tex_free_slot(t);
    return -1;
  }
  r = &g_rts[free_i];
  r->used = 1;
  if (r->gen == 0)
    r->gen = 1;
  r->owner_pid = pid;
  r->color_tex = color_alias;
  r->depth_tex = 0; /* depth alias is not needed for the 2D/CPU path */
  *out = pack_handle((uint16_t)free_i, r->gen);
  return 0;
}

/* Resolve an export token into a caller-local handle without consuming it. */
static int alias_token(uint32_t token, uint32_t pid, uint32_t *out) {
  disp_export_slot_t *ex = NULL;
  disp_buf_t *b;
  disp_tex_t *t;
  disp_rt_t *r;

  for (int i = 0; i < DISP_MAX_EXPORT; i++) {
    if (g_exports[i].used && g_exports[i].token == token) {
      ex = &g_exports[i];
      break;
    }
  }
  if (!ex || !out)
    return -1;

  if (ex->kind == 1) {
    b = buf_lookup(ex->handle, ex->owner_pid);
    return b ? alias_buffer(b, pid, out) : -1;
  }
  if (ex->kind == 2) {
    t = tex_lookup(ex->handle, ex->owner_pid);
    return t ? alias_texture(t, pid, out) : -1;
  }
  if (ex->kind == 3) {
    r = rt_lookup(ex->handle, ex->owner_pid);
    return r ? alias_rt(r, pid, out) : -1;
  }
  return -1;
}

static long op_rt_info(disp_rt_info *a, uint32_t pid) {
  disp_rt_t *r;

  if (!a)
    return -1;
  r = rt_lookup(a->handle, pid);
  if (!r)
    return -1;
  a->color_tex = r->color_tex;
  a->depth_tex = r->depth_tex;
  return 0;
}

long display_controller_op_bundle_bind(disp_bundle_bind *a, uint32_t pid) {
  if (!a || !a->token)
    return -1;
  return alias_token(a->token, pid, &a->handle);
}

/* Rewrite slot references in the kernel copy into resolved handles. */
static int bundle_patch(uint8_t *cmds, uint32_t len, const bundle_slots_t *slots) {
  uint8_t *p = cmds;
  uint8_t *end = cmds + len;

  while (p + sizeof(disp_cmd_hdr) <= end) {
    disp_cmd_hdr *h = (disp_cmd_hdr *)p;
    uint32_t psz = h->size;

    if (psz < sizeof(disp_cmd_hdr) || (psz & 3u) || p + psz > end)
      return -1;

    switch (h->op) {
    case DISP_CMD_BIND_VB:
    case DISP_CMD_BIND_IB:
    case DISP_CMD_BIND_RT: {
      disp_cmd_bind_handle *c = (disp_cmd_bind_handle *)p;
      if (psz < sizeof(*c) || c->handle >= slots->used || !slots->handle[c->handle])
        return -1;
      c->handle = slots->handle[c->handle];
      break;
    }
    case DISP_CMD_BIND_TEX: {
      disp_cmd_bind_tex *c = (disp_cmd_bind_tex *)p;
      if (psz < sizeof(*c) || c->handle >= slots->used || !slots->handle[c->handle])
        return -1;
      c->handle = slots->handle[c->handle];
      break;
    }
    case DISP_CMD_BLIT: {
      disp_cmd_blit *c = (disp_cmd_blit *)p;
      if (psz < sizeof(*c) || c->src_tex >= slots->used ||
          c->dst_rt >= slots->used || !slots->handle[c->src_tex] ||
          !slots->handle[c->dst_rt])
        return -1;
      c->src_tex = slots->handle[c->src_tex];
      c->dst_rt = slots->handle[c->dst_rt];
      break;
    }
    default:
      break; /* no resource references */
    }
    p += psz;
  }
  return 0;
}

static void bundle_release(bundle_slots_t *slots, uint32_t pid) {
  for (uint32_t i = 0; i < slots->used && i < DISP_MAX_BUNDLE_SLOTS; i++) {
    uint32_t h = slots->handle[i];
    disp_buf_t *b;
    disp_tex_t *t;
    disp_rt_t *r;

    if (!h)
      continue;
    b = buf_lookup(h, pid);
    if (b) {
      buf_free_slot(b);
      slots->handle[i] = 0;
      continue;
    }
    t = tex_lookup(h, pid);
    if (t) {
      tex_free_slot(t);
      slots->handle[i] = 0;
      continue;
    }
    r = rt_lookup(h, pid);
    if (r) {
      uint32_t color = r->color_tex;
      rt_free_slot(r);
      t = tex_lookup(color, pid);
      if (t)
        tex_free_slot(t);
      slots->handle[i] = 0;
    }
  }
}

/* DISP_OP_BUNDLE — GPU path: resolve, patch, translate, submit. */
static long op_bundle_submit(disp_bundle_submit *a, uint32_t pid) {
  const uint8_t *buf;
  const disp_bundle_header *hdr;
  const disp_bundle_res *res;
  uint8_t *cmds;
  uint32_t cmd_off, expect, gpu_size = 0, drv_fence = 0;
  bundle_slots_t slots;
  long rc = -1;

  if (!a || !a->bundle || a->size < sizeof(disp_bundle_header)) {
    kdbg("bundle: bad args\n");
    return -1;
  }
  buf = (const uint8_t *)a->bundle;
  hdr = (const disp_bundle_header *)buf;
  if (hdr->magic != DISP_BUNDLE_MAGIC || hdr->version != DISP_BUNDLE_VERSION) {
    kerr("bundle: bad header magic=0x%x version=%u\n", hdr->magic,
         hdr->version);
    return -1;
  }
  if (hdr->res_count > DISP_MAX_BUNDLE_SLOTS || hdr->cmd_len == 0)
    return -1;
  cmd_off = sizeof(*hdr) + hdr->res_count * (uint32_t)sizeof(disp_bundle_res);
  expect = cmd_off + hdr->cmd_len;
  if (expect > a->size)
    return -1;

  if (!display_controller_gpu_active() ||
      !display_controller_gpu_active()->submit) {
    kdbg("bundle: no gpu driver with submit\n");
    return -1;
  }

  memset(&slots, 0, sizeof(slots));
  slots.used = hdr->res_count;
  res = (const disp_bundle_res *)(buf + sizeof(*hdr));
  for (uint32_t i = 0; i < hdr->res_count; i++) {
    if (res[i].slot >= DISP_MAX_BUNDLE_SLOTS)
      goto out;
    if (alias_token(res[i].token, pid, &slots.handle[res[i].slot]) < 0)
      goto out;
  }

  /* The command stream lives in the kernel copy: patch it in place. */
  cmds = (uint8_t *)(uintptr_t)(buf + cmd_off);
  if (bundle_patch(cmds, hdr->cmd_len, &slots) < 0)
    goto out;

  if (a->wait_fence) {
    disp_fence_wait w;
    memset(&w, 0, sizeof(w));
    w.handle = a->wait_fence;
    w.timeout_ticks = -1;
    if (op_fence_wait(&w, pid) < 0)
      goto out;
  }

  if (translate_cmds(cmds, hdr->cmd_len, pid, g_gpu_cmd_scratch,
                     sizeof(g_gpu_cmd_scratch), &gpu_size) < 0)
    goto out;
  if (gpu_size == 0) {
    rc = 0;
    goto out;
  }
  rc = display_gpu_submit(g_gpu_cmd_scratch, gpu_size, &drv_fence);
  if (rc == 0 && a->signal_fence) {
    disp_handle_arg f;
    f.handle = a->signal_fence;
    (void)op_fence_signal(&f, pid);
  }

out:
  bundle_release(&slots, pid);
  return rc;
}

/* One line per op the first time a client reaches it: a boot tracer that
 * answers "which call did the compositor stop at?" without a debugger. */
static void op_trace(uint32_t op, uint32_t pid) {
  static uint32_t traced;

  if (pid < 6u) /* boot/kernel callers are already known */
    return;
  if (traced++ > 40u)
    return;
  kdbg("[DisplayController] op=%u pid=%u\n", op, pid);
}

long display_controller_call(uint32_t op, void *arg, uint32_t owner_pid) {
  op_trace(op, owner_pid);
  switch (op) {
  case DISP_OP_INFO:
    return op_info((disp_info *)arg);
  case DISP_OP_BUFFER_CREATE:
    return op_buffer_create((disp_buffer_create *)arg, owner_pid);
  case DISP_OP_BUFFER_DESTROY:
    return op_buffer_destroy((disp_handle_arg *)arg, owner_pid);
  case DISP_OP_BUFFER_MAP:
    return op_buffer_map((disp_buffer_map *)arg, owner_pid);
  case DISP_OP_BUFFER_UNMAP:
    return op_buffer_unmap((disp_handle_arg *)arg, owner_pid);
  case DISP_OP_BUFFER_UPDATE:
    return op_buffer_update((disp_buffer_update *)arg, owner_pid);
  case DISP_OP_TEXTURE_CREATE:
    return op_texture_create((disp_texture_create *)arg, owner_pid);
  case DISP_OP_TEXTURE_DESTROY:
    return op_texture_destroy((disp_handle_arg *)arg, owner_pid);
  case DISP_OP_TEXTURE_UPLOAD:
    return op_texture_upload((disp_texture_upload *)arg, owner_pid);
  case DISP_OP_TEXTURE_MAP:
    return op_texture_map((disp_texture_map *)arg, owner_pid);
  case DISP_OP_RT_CREATE:
    return op_rt_create((disp_rt_create *)arg, owner_pid);
  case DISP_OP_RT_DESTROY:
    return op_rt_destroy((disp_handle_arg *)arg, owner_pid);
  case DISP_OP_FENCE_CREATE:
    return op_fence_create((disp_fence_create *)arg, owner_pid);
  case DISP_OP_FENCE_DESTROY:
    return op_fence_destroy((disp_handle_arg *)arg, owner_pid);
  case DISP_OP_FENCE_WAIT:
    return op_fence_wait((disp_fence_wait *)arg, owner_pid);
  case DISP_OP_FENCE_SIGNAL:
    return op_fence_signal((disp_handle_arg *)arg, owner_pid);
  case DISP_OP_SCANOUT:
    return op_scanout((disp_scanout *)arg, owner_pid);
  case DISP_OP_EXPORT:
    return op_export((disp_export *)arg, owner_pid);
  case DISP_OP_IMPORT:
    return op_import((disp_import *)arg, owner_pid);
  case DISP_OP_STATS:
    return op_stats((disp_stats *)arg, owner_pid);
  case DISP_OP_SUBMIT:
    return op_submit((disp_submit *)arg, owner_pid);
  case DISP_OP_CONNECTOR:
    return display_controller_op_connector((disp_connector_query *)arg);
  case DISP_OP_MODES:
    return display_controller_op_modes((disp_mode_query *)arg);
  case DISP_OP_COMMIT:
    return display_controller_op_commit((disp_commit *)arg, owner_pid);
  case DISP_OP_FB_OPEN:
    return display_controller_op_fb_open((disp_fb_open *)arg, owner_pid);
  case DISP_OP_PUBLISH:
    return op_publish((disp_publish *)arg, owner_pid);
  case DISP_OP_LOOKUP:
    return op_lookup((disp_lookup *)arg);
  case DISP_OP_CONTEXT:
    return op_context((disp_context *)arg, owner_pid);
  case DISP_OP_QUEUE:
    return op_queue_submit((disp_queue_submit *)arg, owner_pid);
  case DISP_OP_BUNDLE:
    return op_bundle_submit((disp_bundle_submit *)arg, owner_pid);
  case DISP_OP_BUNDLE_BIND:
    return display_controller_op_bundle_bind((disp_bundle_bind *)arg,
                                             owner_pid);
  case DISP_OP_RT_INFO:
    return op_rt_info((disp_rt_info *)arg, owner_pid);
  default:
    return -1;
  }
}

void display_controller_cleanup_pid(uint32_t pid) {
  for (int i = 0; i < DISP_MAX_PUBLISH; i++) {
    if (g_publishes[i].used && g_publishes[i].owner_pid == pid)
      g_publishes[i].used = 0;
  }
  for (int i = 0; i < DISP_MAX_EXPORT; i++) {
    if (g_exports[i].used && g_exports[i].owner_pid == pid)
      g_exports[i].used = 0;
  }
  for (int i = 0; i < DISP_MAX_FENCE; i++) {
    if (g_fences[i].used && g_fences[i].owner_pid == pid)
      fence_free_slot(&g_fences[i]);
  }
  for (int i = 0; i < DISP_MAX_RT; i++) {
    if (g_rts[i].used && g_rts[i].owner_pid == pid)
      rt_free_slot(&g_rts[i]);
  }
  for (int i = 0; i < DISP_MAX_TEX; i++) {
    if (g_texs[i].used && g_texs[i].owner_pid == pid)
      tex_free_slot(&g_texs[i]);
  }
  for (int i = 0; i < DISP_MAX_BUF; i++) {
    if (g_bufs[i].used && g_bufs[i].owner_pid == pid)
      buf_free_slot(&g_bufs[i]);
  }
}


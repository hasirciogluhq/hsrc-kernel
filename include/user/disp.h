#ifndef USER_DISP_H
#define USER_DISP_H

#include <kernel/types.h>

/*
 * Userspace ABI for SYS_DISP_CALL (DisplayController (REED)).
 * Reed is the only intended client; apps use Reed/Kilim, not this directly.
 */

/* SYS_DISP_CALL a1 = opcode, a2 = &disp_* args (or 0). */
#define DISP_OP_INFO              1
#define DISP_OP_BUFFER_CREATE     2
#define DISP_OP_BUFFER_DESTROY    3
#define DISP_OP_BUFFER_MAP        4
#define DISP_OP_BUFFER_UNMAP      5
#define DISP_OP_BUFFER_UPDATE      6
#define DISP_OP_TEXTURE_CREATE    7
#define DISP_OP_TEXTURE_DESTROY   8
#define DISP_OP_TEXTURE_UPLOAD    9
#define DISP_OP_TEXTURE_MAP       10
#define DISP_OP_RT_CREATE         11
#define DISP_OP_RT_DESTROY        12
#define DISP_OP_FENCE_CREATE      13
#define DISP_OP_FENCE_DESTROY     14
#define DISP_OP_FENCE_WAIT        15
#define DISP_OP_FENCE_SIGNAL      16
#define DISP_OP_SCANOUT           17
#define DISP_OP_EXPORT            18
#define DISP_OP_IMPORT            19
#define DISP_OP_STATS             20
#define DISP_OP_SUBMIT            21  /* Reed command stream → display → GpuProvider */
#define DISP_OP_CONNECTOR     22  /* query connector by index (ids only) */
#define DISP_OP_MODES         23  /* query a connector's mode list */
#define DISP_OP_COMMIT        24  /* atomic commit: mode + framebuffer flip */
#define DISP_OP_FB_OPEN       25  /* framebuffer id → handle (compositor read) */
#define DISP_OP_PUBLISH       26  /* export a handle under a name (surface bus) */
#define DISP_OP_LOOKUP        27  /* resolve a published name to a token */
#define DISP_OP_CONTEXT       28  /* create/destroy a GPU context            */
#define DISP_OP_QUEUE         29  /* submit a command buffer on a context   */
#define DISP_OP_BUNDLE        30  /* submit a render bundle (GPU path)      */
#define DISP_OP_BUNDLE_BIND   31  /* resolve a bundle token locally (CPU)   */
#define DISP_OP_RT_INFO       32  /* render target → colour/depth textures  */

/* Execution engines a context can be bound to. */
#define DISP_ENGINE_3D        0
#define DISP_ENGINE_COPY      1
#define DISP_ENGINE_COMPUTE   2

#define DISP_CONTEXT_CREATE    1
#define DISP_CONTEXT_DESTROY   2
#define DISP_CONTEXT_MAX_PRIO  15

typedef struct disp_context {
    uint32_t op;        /* in  DISP_CONTEXT_CREATE / DISP_CONTEXT_DESTROY */
    uint32_t engine;    /* in  DISP_ENGINE_* */
    uint32_t priority;  /* in  0..DISP_CONTEXT_MAX_PRIO */
    uint32_t id;        /* out (create) / in (destroy) */
} disp_context;

/*
 * DISP_OP_QUEUE — submit a command buffer on a context.
 *
 * This is the 3D entry point: exactly the shape a Vulkan queue submit needs
 * (context + command stream + wait fence + signal fence).
 */
typedef struct disp_queue_submit {
    uint32_t    ctx_id;        /* in  context handle */
    const void *cmds;          /* in  command stream */
    uint32_t    size;          /* in  bytes */
    uint32_t    wait_fence;    /* in  fence to wait for before submit (0=none) */
    uint32_t    signal_fence;  /* in  fence to signal on completion (0=none) */
} disp_queue_submit;

#define DISP_BUF_VERTEX    1
#define DISP_BUF_INDEX     2
#define DISP_BUF_UNIFORM   3
#define DISP_BUF_STAGING   4
#define DISP_BUF_COLOR     5  /* RGBA8 linear for RT / scanout */

#define DISP_FMT_R8     1
#define DISP_FMT_RG8    2
#define DISP_FMT_RGBA8  3
#define DISP_FMT_A8     4

#define DISP_FENCE_UNSIGNALED 0
#define DISP_FENCE_SIGNALED   1
#define DISP_FENCE_CONSUMED   2

typedef struct disp_info {
    uint32_t width;
    uint32_t height;
    uint32_t bpp;
    uint32_t caps;              /* GPU_CAP_* mirror */
    uint32_t max_texture_size;
    uint32_t max_draw_calls_per_frame;
    uint32_t hw_accel_available; /* 0/1 */
} disp_info;

typedef struct disp_buffer_create {
    uint32_t kind;   /* DISP_BUF_* */
    uint32_t size;   /* bytes */
    uint32_t handle; /* out */
} disp_buffer_create;

typedef struct disp_handle_arg {
    uint32_t handle;
} disp_handle_arg;

typedef struct disp_buffer_map {
    uint32_t  handle;
    void     *ptr;    /* out — CPU mapping (identity AS) */
    uint32_t  size;   /* out */
} disp_buffer_map;

typedef struct disp_buffer_update {
    uint32_t    handle;
    uint32_t    offset;
    uint32_t    len;
    const void *data;
} disp_buffer_update;

typedef struct disp_texture_create {
    uint32_t format; /* DISP_FMT_* */
    uint32_t width;
    uint32_t height;
    uint32_t levels; /* mip count, min 1 */
    uint32_t handle; /* out */
} disp_texture_create;

typedef struct disp_texture_upload {
    uint32_t    handle;
    uint32_t    level;
    uint32_t    len;
    const void *data;
} disp_texture_upload;

typedef struct disp_texture_map {
    uint32_t  handle;
    void     *ptr;    /* out */
    uint32_t  width;  /* out */
    uint32_t  height; /* out */
    uint32_t  stride; /* out — bytes per row */
    uint32_t  format; /* out */
} disp_texture_map;

typedef struct disp_rt_create {
    uint32_t color_tex;   /* texture handle (RGBA8) */
    uint32_t depth_tex;   /* 0 = none */
    uint32_t handle;      /* out */
} disp_rt_create;

typedef struct disp_fence_create {
    uint32_t handle; /* out */
} disp_fence_create;

typedef struct disp_fence_wait {
    uint32_t handle;
    int32_t  timeout_ticks; /* <0 forever, 0 try */
} disp_fence_wait;

typedef struct disp_scanout {
    uint32_t handle; /* COLOR buffer or RGBA8 texture or RT */
    uint32_t x, y, w, h; /* 0,0,0,0 = full */
} disp_scanout;

typedef struct disp_export {
    uint32_t handle;      /* in */
    uint32_t token;       /* out — opaque cross-process token */
} disp_export;

typedef struct disp_import {
    uint32_t token;       /* in */
    uint32_t handle;      /* out — local handle */
} disp_import;

typedef struct disp_stats {
    uint32_t buffers;
    uint32_t textures;
    uint32_t render_targets;
    uint32_t fences;
    uint32_t bytes_live;
} disp_stats;

/*
 * DISP_OP_SUBMIT — Reed command stream.
 * DisplayController (REED) resolves handles → gpu_cmd_*, then GpuProvider ring path.
 * Userspace never rasterizes. Provider must not CPU-raster either.
 */
typedef struct disp_submit {
    const void *cmds;   /* packed disp_cmd_* packets */
    uint32_t    size;   /* bytes */
    uint32_t    fence;  /* optional fence handle; 0 = none */
} disp_submit;

#define DISP_MAX_SUBMIT_BYTES     (2u * 1024u * 1024u)
#define DISP_MAX_DRAW_PER_FRAME   4096u

#define DISP_CMD_BIND_PIPELINE  1
#define DISP_CMD_BIND_VB        2
#define DISP_CMD_BIND_IB        3
#define DISP_CMD_BIND_TEX       4
#define DISP_CMD_BIND_RT        5
#define DISP_CMD_SET_UNIFORM    6
#define DISP_CMD_SET_VIEWPORT   7
#define DISP_CMD_SET_SCISSOR    8
#define DISP_CMD_CLEAR          9
#define DISP_CMD_DRAW           10
#define DISP_CMD_DRAW_INDEXED   11
#define DISP_CMD_BLIT           12

typedef struct disp_cmd_hdr {
    uint16_t op;
    uint16_t size; /* total packet bytes incl. hdr; 4-aligned */
} disp_cmd_hdr;

typedef struct disp_cmd_bind_pipeline {
    disp_cmd_hdr hdr;
    uint32_t topology;
    uint32_t cull;
    uint32_t blend;
    uint32_t shade;
    uint8_t  depth_test;
    uint8_t  depth_write;
    uint8_t  _pad[2];
} disp_cmd_bind_pipeline;

typedef struct disp_cmd_bind_handle {
    disp_cmd_hdr hdr;
    uint32_t handle;
} disp_cmd_bind_handle;

typedef struct disp_cmd_bind_tex {
    disp_cmd_hdr hdr;
    uint32_t slot;
    uint32_t handle;
    uint32_t wrap;   /* 0=clamp 1=repeat */
    uint32_t filter; /* 0=nearest 1=bilinear */
} disp_cmd_bind_tex;

typedef struct disp_light {
    float    x, y, z;
    float    intensity;
    uint32_t color;
    uint32_t directional;
} disp_light;

typedef struct disp_uniforms {
    float     model[16];
    float     view[16];
    float     proj[16];
    disp_light lights[4];
    uint32_t  light_count;
    uint32_t  color;
    float     tint[4];
    float     blur_radius;
} disp_uniforms;

typedef struct disp_cmd_set_uniform {
    disp_cmd_hdr   hdr;
    disp_uniforms  u;
} disp_cmd_set_uniform;

typedef struct disp_cmd_set_viewport {
    disp_cmd_hdr hdr;
    float x, y, w, h;
    float min_depth, max_depth;
} disp_cmd_set_viewport;

typedef struct disp_cmd_set_scissor {
    disp_cmd_hdr hdr;
    int32_t x, y, w, h;
} disp_cmd_set_scissor;

typedef struct disp_cmd_clear {
    disp_cmd_hdr hdr;
    uint32_t color_rgba;
    float    depth;
} disp_cmd_clear;

typedef struct disp_cmd_draw {
    disp_cmd_hdr hdr;
    uint32_t count;
    uint32_t first;
} disp_cmd_draw;

typedef struct disp_cmd_draw_indexed {
    disp_cmd_hdr hdr;
    uint32_t count;
    uint32_t first_index;
    int32_t  base_vertex;
} disp_cmd_draw_indexed;

typedef struct disp_cmd_blit {
    disp_cmd_hdr hdr;
    uint32_t src_tex;   /* RGBA8 texture handle */
    uint32_t dst_rt;    /* render-target handle */
    int32_t  dst_x, dst_y;
    int32_t  src_x, src_y, src_w, src_h; /* src_w/h <=0 → full */
    uint32_t blend;     /* 0=opaque 1=alpha 2=premul */
} disp_cmd_blit;

typedef struct disp_vertex {
    float    x, y, z;
    float    nx, ny, nz;
    float    u, v;
    uint32_t color;
} disp_vertex;

/*
 * Connectors, modes and atomic commit.
 *
 * Framebuffers never reach userspace as addresses. A client renders into a
 * texture (or opens a scanout framebuffer by id) and commits it; the
 * DisplayController validates and programs the GPU driver.
 */

typedef enum disp_connector_type {
    DISP_CONNECTOR_UNKNOWN = 0,
    DISP_CONNECTOR_VGA,
    DISP_CONNECTOR_DVI,
    DISP_CONNECTOR_HDMI,
    DISP_CONNECTOR_DISPLAYPORT,
    DISP_CONNECTOR_EDP,
    DISP_CONNECTOR_VIRTUAL
} disp_connector_type;

typedef struct disp_connector {
    uint32_t connector_id;   /* 0 = no more connectors */
    uint32_t connected;
    uint32_t type;           /* disp_connector_type */
    uint32_t mode_count;
    uint32_t crtc_id;        /* bound CRTC, 0 = none */
    uint32_t fb_id;          /* current scanout framebuffer, 0 = dark */
    uint32_t mm_width;
    uint32_t mm_height;
    char     name[16];
} disp_connector;

/* DISP_OP_CONNECTOR — ask slot `index`; out.connector_id == 0 means "end". */
typedef struct disp_connector_query {
    uint32_t       index;
    disp_connector out;
} disp_connector_query;

#define DISP_MODE_PREFERRED (1u << 0)
#define DISP_MODE_INTERLACE (1u << 1)
#define DISP_MODE_FROM_EDID (1u << 2)

typedef struct disp_mode {
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;   /* milli-Hz: 60000 = 60.000 Hz */
    uint32_t flags;         /* DISP_MODE_* */
} disp_mode;

/* DISP_OP_MODES — mode `index` of connector; out.width == 0 means "end". */
typedef struct disp_mode_query {
    uint32_t  connector_id;
    uint32_t  index;
    disp_mode out;
} disp_mode_query;

#define DISP_COMMIT_TEST_ONLY  (1u << 0) /* validate only, do not touch HW */
#define DISP_COMMIT_NONBLOCK   (1u << 1) /* return fence, don't wait */

#define DISP_COMMIT_OK        0
#define DISP_COMMIT_EINVAL    1
#define DISP_COMMIT_ENODEV    2
#define DISP_COMMIT_ENOMODE   3
#define DISP_COMMIT_ENOENT    4
#define DISP_COMMIT_EBUSY     5

/*
 * DISP_OP_COMMIT — the single way to change what is on screen.
 *   fb_id == 0      → turn the connector off
 *   mode_index == 0xffffffff → keep the current mode, just flip
 */
typedef struct disp_commit {
    uint32_t connector_id;  /* in  */
    uint32_t fb_id;         /* in  */
    uint32_t mode_index;    /* in  */
    uint32_t flags;         /* in  DISP_COMMIT_* */
    uint32_t fence_id;      /* out flip fence, 0 = completed synchronously */
    uint32_t status;        /* out DISP_COMMIT_* */
} disp_commit;

/*
 * Surface bus: a named rendezvous for handles (cross-process, by name).
 *   app        publishes  "scene.<app>"      -> token
 *   rasterizer looks up   "scene.<app>", rasterizes into its own surface
 *   rasterizer publishes  "surface.<app>"    -> token
 *   WM         looks up   "surface.<app>", imports and composites
 */
#define DISP_SURFACE_NAME_MAX 24

typedef struct disp_publish {
    uint32_t handle;                       /* in  */
    char     name[DISP_SURFACE_NAME_MAX];  /* in  */
    uint32_t token;                        /* out */
} disp_publish;

typedef struct disp_lookup {
    char     name[DISP_SURFACE_NAME_MAX];  /* in  */
    uint32_t token;                        /* out: 0 = not published */
} disp_lookup;

/* -------------------------------------------------------------------------
 * Render bundles — the transportable form of the command IR.
 *
 * A raw command stream references process-local handles, so it cannot cross a
 * process boundary. A bundle adds a resource table of *exported tokens* and
 * commands that reference resource *slots* instead of handles:
 *
 *   bundle = header | res[res_count] | cmds[cmd_len]
 *
 * Both backends take the same bundle:
 *   GPU path: DISP_OP_BUNDLE       — kernel resolves tokens, translates slots
 *                                    and submits to the active GPU driver.
 *   CPU path: DISP_OP_BUNDLE_BIND  — any process (the rasterizer) resolves a
 *                                    token into its own handle and reads it.
 * The compositor never sees a command stream: only the finished surface.
 * ------------------------------------------------------------------------ */

#define DISP_BUNDLE_MAGIC      0x31424452u /* 'RDB1' */
#define DISP_BUNDLE_VERSION    1u
#define DISP_MAX_BUNDLE_SLOTS  32u

#define DISP_RES_BUFFER        1u
#define DISP_RES_TEXTURE       2u
#define DISP_RES_RT            3u

typedef struct disp_bundle_header {
    uint32_t magic;      /* DISP_BUNDLE_MAGIC */
    uint32_t version;    /* DISP_BUNDLE_VERSION */
    uint32_t generation; /* producer bumps it whenever it rewrites the bundle */
    uint32_t res_count;  /* <= DISP_MAX_BUNDLE_SLOTS */
    uint32_t cmd_len;    /* bytes of disp_cmd_* after the resource table */
} disp_bundle_header;

typedef struct disp_bundle_res {
    uint32_t slot;   /* constant referenced by the commands */
    uint32_t kind;   /* DISP_RES_* */
    uint32_t token;  /* export token (DISP_OP_EXPORT / DISP_OP_PUBLISH) */
} disp_bundle_res;

typedef struct disp_bundle_submit {
    const void *bundle;        /* in  header | res[] | cmds[] */
    uint32_t    size;          /* in  total bytes */
    uint32_t    ctx_id;        /* in  0 = implicit context */
    uint32_t    wait_fence;    /* in  0 = none */
    uint32_t    signal_fence;  /* in  0 = none */
} disp_bundle_submit;

typedef struct disp_bundle_bind {
    uint32_t token;   /* in  */
    uint32_t handle;  /* out caller-local alias handle */
} disp_bundle_bind;

/* DISP_OP_RT_INFO — colour/depth texture handles behind a render target. */
typedef struct disp_rt_info {
    uint32_t handle;    /* in  render-target handle */
    uint32_t color_tex; /* out */
    uint32_t depth_tex; /* out, 0 = none */
} disp_rt_info;

/* DISP_OP_FB_OPEN — open a framebuffer by id (RGBA8 texture handle out). */
typedef struct disp_fb_open {
    uint32_t fb_id;   /* in  */
    uint32_t handle;  /* out — DISP_FMT_RGBA8 texture handle (read/scanout) */
} disp_fb_open;

#endif

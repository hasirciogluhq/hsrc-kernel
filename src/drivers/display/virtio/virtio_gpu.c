#include "virtio_gpu.h"
#include "virtio_virgl.h"
#include <kernel/types/display.h>
#include <kernel/contracts/display_cmd.h>
#include <drivers/driver.h>
#include <drivers/console/serial.h>
#include <kernel/contracts/display.h>
#include <kernel/contracts/display_kmd.h>
#include <kernel/heap.h>
#include <kernel/string.h>

/*
 * App/Reed → DisplayController (REED) → VirtIO-GPU Driver (this)
 *   → Renderer Backend: VirGL (hardware only; no kernel CPU raster)
 *   → Present (ring TRANSFER/FLUSH)
 */

#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO        0x0100
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D      0x0101
#define VIRTIO_GPU_CMD_SET_SCANOUT             0x0103
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH          0x0104
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D     0x0105
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106
#define VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING 0x0107

#define VIRTIO_GPU_RESP_OK_NODATA       0x1100
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO 0x1101
#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM 1
#define VIRTIO_GPU_MAX_SCANOUTS          16
#define VIRTIO_GPU_DEFAULT_W             1920
#define VIRTIO_GPU_DEFAULT_H             1080

typedef struct virtio_gpu_ctrl_hdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t  ring_idx;
    uint8_t  padding[3];
} __attribute__((packed)) virtio_gpu_ctrl_hdr_t;

typedef struct virtio_gpu_rect {
    uint32_t x, y, width, height;
} __attribute__((packed)) virtio_gpu_rect_t;

typedef struct virtio_gpu_resource_create_2d {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} __attribute__((packed)) virtio_gpu_resource_create_2d_t;

typedef struct virtio_gpu_mem_entry {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_mem_entry_t;

typedef struct virtio_gpu_resource_attach_backing {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
} __attribute__((packed)) virtio_gpu_resource_attach_backing_t;

typedef struct virtio_gpu_resource_detach_backing {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_resource_detach_backing_t;

typedef struct virtio_gpu_set_scanout {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint32_t scanout_id;
    uint32_t resource_id;
} __attribute__((packed)) virtio_gpu_set_scanout_t;

typedef struct virtio_gpu_transfer_to_host_2d {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_transfer_to_host_2d_t;

typedef struct virtio_gpu_resource_flush {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_resource_flush_t;

typedef struct virtio_gpu_display_one {
    virtio_gpu_rect_t r;
    uint32_t enabled;
    uint32_t flags;
} __attribute__((packed)) virtio_gpu_display_one_t;

typedef struct virtio_gpu_resp_display_info {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_display_one_t pmodes[VIRTIO_GPU_MAX_SCANOUTS];
} __attribute__((packed)) virtio_gpu_resp_display_info_t;

typedef struct attach_req {
    virtio_gpu_resource_attach_backing_t ab;
    virtio_gpu_mem_entry_t entry;
} __attribute__((packed)) attach_req_t;

static void hdr_init(virtio_gpu_ctrl_hdr_t *h, uint32_t type)
{
    memset(h, 0, sizeof(*h));
    h->type = type;
}

static int ring_cmd(virtio_ring_t *ring, const void *req, uint32_t req_len,
                    void *resp, uint32_t resp_len)
{
    virtio_gpu_ctrl_hdr_t *rh;
    if (virtio_ring_submit(ring, req, req_len, resp, resp_len) < 0)
        return -1;
    rh = (virtio_gpu_ctrl_hdr_t *)resp;
    if (rh->type < VIRTIO_GPU_RESP_OK_NODATA || rh->type >= 0x1200)
        return -1;
    return 0;
}

static int ring_cmd_nodata(virtio_ring_t *ring, const void *req, uint32_t req_len)
{
    virtio_gpu_ctrl_hdr_t resp;
    memset(&resp, 0, sizeof(resp));
    if (ring_cmd(ring, req, req_len, &resp, sizeof(resp)) < 0)
        return -1;
    return (resp.type == VIRTIO_GPU_RESP_OK_NODATA) ? 0 : -1;
}

int virtio_gpu_get_display_size(virtio_ring_t *ring, uint32_t *w, uint32_t *h)
{
    virtio_gpu_ctrl_hdr_t req;
    virtio_gpu_resp_display_info_t resp;
    int i;

    hdr_init(&req, VIRTIO_GPU_CMD_GET_DISPLAY_INFO);
    memset(&resp, 0, sizeof(resp));
    if (ring_cmd(ring, &req, sizeof(req), &resp, sizeof(resp)) < 0)
        return -1;
    if (resp.hdr.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO)
        return -1;
    for (i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
        if (resp.pmodes[i].enabled && resp.pmodes[i].r.width && resp.pmodes[i].r.height) {
            *w = resp.pmodes[i].r.width;
            *h = resp.pmodes[i].r.height;
            return 0;
        }
    }
    *w = VIRTIO_GPU_DEFAULT_W;
    *h = VIRTIO_GPU_DEFAULT_H;
    return 0;
}

static int attach_backing(virtio_scanout_t *so, void *ptr, uint32_t bytes)
{
    attach_req_t attach;
    virtio_gpu_resource_detach_backing_t det;

    if (so->attach_ptr) {
        memset(&det, 0, sizeof(det));
        hdr_init(&det.hdr, VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING);
        det.resource_id = so->resource_id;
        (void)ring_cmd_nodata(so->ring, &det, sizeof(det));
        so->attach_ptr = NULL;
    }

    memset(&attach, 0, sizeof(attach));
    hdr_init(&attach.ab.hdr, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
    attach.ab.resource_id = so->resource_id;
    attach.ab.nr_entries = 1;
    attach.entry.addr = (uint64_t)(uintptr_t)ptr;
    attach.entry.length = bytes;
    if (ring_cmd_nodata(so->ring, &attach, sizeof(attach)) < 0)
        return -1;
    so->attach_ptr = ptr;
    so->attach_bytes = bytes;
    return 0;
}

static int transfer_flush(virtio_scanout_t *so, uint32_t x, uint32_t y,
                          uint32_t w, uint32_t h)
{
    virtio_gpu_transfer_to_host_2d_t xfer;
    virtio_gpu_resource_flush_t flush;

    if (w == 0 || h == 0)
        return 0;

    memset(&xfer, 0, sizeof(xfer));
    hdr_init(&xfer.hdr, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    xfer.r.x = x;
    xfer.r.y = y;
    xfer.r.width = w;
    xfer.r.height = h;
    xfer.offset = ((uint64_t)y * so->width + x) * 4u;
    xfer.resource_id = so->resource_id;
    if (ring_cmd_nodata(so->ring, &xfer, sizeof(xfer)) < 0)
        return -1;

    memset(&flush, 0, sizeof(flush));
    hdr_init(&flush.hdr, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    flush.r.x = x;
    flush.r.y = y;
    flush.r.width = w;
    flush.r.height = h;
    flush.resource_id = so->resource_id;
    return ring_cmd_nodata(so->ring, &flush, sizeof(flush));
}

int virtio_gpu_setup_scanout(virtio_scanout_t *so, void *fb, uint32_t bytes,
                             uint32_t width, uint32_t height)
{
    virtio_gpu_resource_create_2d_t create;
    virtio_gpu_set_scanout_t scan;

    if (!so || !so->ring || !fb)
        return -1;
    if (bytes < width * height * 4u)
        return -1;

    if (!so->resource_id)
        so->resource_id = 1;
    so->width = width;
    so->height = height;
    so->fb = fb;
    so->fb_bytes = bytes;
    so->attach_ptr = NULL;

    hdr_init(&create.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
    create.resource_id = so->resource_id;
    create.format = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
    create.width = width;
    create.height = height;
    if (ring_cmd_nodata(so->ring, &create, sizeof(create)) < 0) {
        klog("virtio: CREATE_2D failed\n");
        return -1;
    }

    if (attach_backing(so, fb, bytes) < 0) {
        klog("virtio: ATTACH_BACKING failed\n");
        return -1;
    }

    memset(&scan, 0, sizeof(scan));
    hdr_init(&scan.hdr, VIRTIO_GPU_CMD_SET_SCANOUT);
    scan.r.x = 0;
    scan.r.y = 0;
    scan.r.width = width;
    scan.r.height = height;
    scan.scanout_id = 0;
    scan.resource_id = so->resource_id;
    if (ring_cmd_nodata(so->ring, &scan, sizeof(scan)) < 0) {
        klog("virtio: SET_SCANOUT failed\n");
        return -1;
    }
    return transfer_flush(so, 0, 0, width, height);
}

int virtio_gpu_present(virtio_scanout_t *so, void *data, uint32_t width,
                       uint32_t height, uint32_t stride_bytes,
                       uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t row;
    uint8_t *dst;
    const uint8_t *src;

    if (!so || !so->ring || !data || !so->fb)
        return -1;
    if (width != so->width || height != so->height)
        return -1;
    /* Guest pitch must match scanout; virtio 2D has no pitch convert. */
    if (stride_bytes != so->width * 4u)
        return -1;

    if (w == 0 || h == 0) {
        x = 0;
        y = 0;
        w = width;
        h = height;
    }
    if (x >= width || y >= height)
        return -1;
    if (x + w > width)
        w = width - x;
    if (y + h > height)
        h = height - y;

    /*
     * Always present via the permanent scanout backing (splash path).
     * Re-attaching to a transient RT made the host show empty memory after
     * the guest moved on; copy RT → g_fb, keep ATTACH on g_fb, TRANSFER/FLUSH.
     */
    dst = (uint8_t *)so->fb;
    src = (const uint8_t *)data;
    if (data != so->fb) {
        for (row = 0; row < h; row++) {
            uint32_t off = ((y + row) * width + x) * 4u;
            memcpy(dst + off, src + off, w * 4u);
        }
    }
    if (so->attach_ptr != so->fb) {
        if (attach_backing(so, so->fb, so->fb_bytes) < 0)
            return -1;
    }
    return transfer_flush(so, x, y, w, h);
}

int virtio_gpu_submit(virtio_scanout_t *so, const void *gpu_cmds, uint32_t size)
{
    const uint8_t *p = (const uint8_t *)gpu_cmds;
    const uint8_t *end;
    const uint8_t *batch;
    uint32_t batch_size;

    if (!so || !gpu_cmds || size < sizeof(gpu_cmd_hdr_t))
        return -1;
    end = p + size;

    while (p + sizeof(gpu_cmd_hdr_t) <= end) {
        const gpu_cmd_hdr_t *h = (const gpu_cmd_hdr_t *)p;
        uint32_t psz;

        if (h->size < sizeof(gpu_cmd_hdr_t) || (h->size & 3u))
            return -1;
        psz = h->size;
        if (p + psz > end)
            return -1;

        if (h->op == GPU_CMD_PRESENT) {
            const gpu_cmd_present_t *c = (const gpu_cmd_present_t *)p;
            if (psz < sizeof(*c) || !c->color.data)
                return -1;
            if (virtio_gpu_present(so, c->color.data, c->color.width, c->color.height,
                                   c->color.stride, c->x, c->y, c->w, c->h) < 0)
                return -1;
            p += psz;
            continue;
        }

        /* Collect a contiguous non-PRESENT run for the renderer backend. */
        batch = p;
        batch_size = 0;
        while (p + sizeof(gpu_cmd_hdr_t) <= end) {
            const gpu_cmd_hdr_t *hh = (const gpu_cmd_hdr_t *)p;
            uint32_t psz2;
            if (hh->size < sizeof(gpu_cmd_hdr_t) || (hh->size & 3u))
                return -1;
            psz2 = hh->size;
            if (p + psz2 > end)
                return -1;
            if (hh->op == GPU_CMD_PRESENT)
                break;
            batch_size += psz2;
            p += psz2;
        }
        if (batch_size == 0)
            return -1;
        /*
         * 3D work goes to the hardware engine only. This driver has no
         * software fallback: a submit it cannot run is rejected, and the
         * caller decides what to do about it.
         */
        if (virtio_virgl_ready()) {
            if (virtio_virgl_exec(batch, batch_size) == 0)
                continue;
        }
        return -1;
    }
    return 0;
}

/* --- display_virtio kmod (GPU driver) --- */

static virtio_ring_t    g_ring;
static virtio_scanout_t g_scan;
static display_mode_t   g_mode;
static uint32_t        *g_fb;
static uint32_t         g_fb_bytes;
static int              g_ready;
static int              g_host_connected; /* last host I/O result (hotplug) */
static int              g_device_present;
static pci_device_t     g_pci;

static int virtio_present(const uint32_t *src, uint32_t src_stride_px)
{
    int rc;
    if (!g_ready || !src)
        return -1;
    rc = virtio_gpu_present(&g_scan, (void *)src, g_mode.width, g_mode.height,
                            src_stride_px * 4u, 0, 0, 0, 0);
    g_host_connected = (rc == 0) ? 1 : 0;
    return rc;
}

static uint32_t g_host_w, g_host_h; /* last host-announced mode */

static int virtio_detach_backing(void)
{
    virtio_gpu_resource_detach_backing_t det;

    if (!g_scan.resource_id)
        return -1;
    hdr_init(&det.hdr, VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING);
    det.resource_id = g_scan.resource_id;
    return ring_cmd_nodata(&g_ring, &det, sizeof(det));
}

static int virtio_bringup(void)
{
    uint32_t width = VIRTIO_GPU_DEFAULT_W, height = VIRTIO_GPU_DEFAULT_H;
    uint32_t host_w = 0, host_h = 0;

    if (virtio_ring_init(&g_ring, &g_pci) < 0)
        return -1;
    if (virtio_ring_setup_queue(&g_ring, VIRTIO_GPU_QUEUE_CONTROL, 64) < 0) {
        klog("virtio: controlq failed\n");
        return -1;
    }
    virtio_ring_set_status(&g_ring,
                           (uint8_t)(virtio_ring_get_status(&g_ring) | VIRTIO_STATUS_DRIVER_OK));

    /* Host-announced mode is the truth; scanout follows it. */
    if (virtio_gpu_get_display_size(&g_ring, &host_w, &host_h) == 0 && host_w &&
        host_h) {
        g_host_w = host_w;
        g_host_h = host_h;
        width = host_w;
        height = host_h;
    }

    g_fb_bytes = width * height * 4u;
    g_fb = (uint32_t *)kmalloc_aligned(g_fb_bytes, 4096);
    if (!g_fb)
        return -1;
    memset(g_fb, 0, g_fb_bytes); /* zeroed scanout: no stale pixels at boot */

    memset(&g_scan, 0, sizeof(g_scan));
    g_scan.ring = &g_ring;
    if (virtio_gpu_setup_scanout(&g_scan, g_fb, g_fb_bytes, width, height) < 0)
        return -1;

    /* VirGL is for draw submit only. Scanout/present must work without it. */
    if (virtio_virgl_init(&g_ring, &g_scan) < 0)
        klog("virtio: VirGL init failed (2D scanout only)\n");

    memset(&g_mode, 0, sizeof(g_mode));
    g_mode.addr = (uint8_t *)g_fb;
    g_mode.width = width;
    g_mode.height = height;
    g_mode.bpp = 32;
    g_mode.bytes_per_pixel = 4;
    g_mode.pitch = width * 4;
    g_host_connected = 1;
    g_ready = 1;
    klog(virtio_virgl_ready() ? "virtio: scanout+VirGL ready\n"
                                   : "virtio: scanout ready (2D)\n");
    return 0;
}

/* ---- GPU kernel driver (KMD) contract ---------------------------------- */

static int virtio_kmd_caps(gpu_driver_ops_t *self, uint32_t *caps_out,
                           uint32_t *vram_bytes)
{
    (void)self;
    if (caps_out) {
        *caps_out = GPU_CAP_SCANOUT | GPU_CAP_PRESENT_RECT | GPU_CAP_SUBMIT;
        if (virtio_virgl_ready())
            *caps_out |= GPU_CAP_HW_SUBMIT;
    }
    if (vram_bytes)
        *vram_bytes = 0; /* host memory, no VRAM aperture reported */
    return 0;
}

static int virtio_kmd_port_count(gpu_driver_ops_t *self, uint32_t *count)
{
    (void)self;
    if (count)
        *count = 1; /* scanout 0 */
    return 0;
}

static int virtio_kmd_probe_port(gpu_driver_ops_t *self, uint32_t port,
                                 gpu_port_state_t *out)
{
    (void)self;
    if (!out || port != 0)
        return -1;
    memset(out, 0, sizeof(*out));
    out->connected = (g_ready && g_host_connected) ? 1u : 0u;
    out->type = GPU_CONNECTOR_VIRTUAL;
    out->edid_len = 0; /* virtio-gpu 2D exposes no EDID */
    strncpy(out->name, "virtio-0", sizeof(out->name) - 1);
    return 0;
}

static int virtio_kmd_read_edid(gpu_driver_ops_t *self, uint32_t port,
                                uint8_t *buf, uint32_t cap, uint32_t *len)
{
    (void)self;
    (void)port;
    (void)buf;
    (void)cap;
    if (len)
        *len = 0;
    return -1;
}

/* Sizes this device can scan; the host-announced mode is the native one. */
static const uint32_t g_virtio_sizes[][2] = {
    { 1920, 1080 }, { 1280, 720 }, { 1024, 768 }, { 800, 600 }, { 640, 480 },
};

static int virtio_kmd_port_modes(gpu_driver_ops_t *self, uint32_t port,
                                 gpu_mode_desc_t *out, uint32_t max,
                                 uint32_t *count)
{
    uint32_t n = 0;

    (void)self;
    if (!out || !count || port != 0)
        return -1;

    if (g_host_w && g_host_h) {
        out[n].width = g_host_w;
        out[n].height = g_host_h;
        out[n].flags = GPU_MODE_NATIVE;
        n++;
    } else if (g_ready) {
        out[n].width = g_mode.width;
        out[n].height = g_mode.height;
        out[n].flags = GPU_MODE_NATIVE;
        n++;
    }
    for (uint32_t i = 0; i < sizeof(g_virtio_sizes) / sizeof(g_virtio_sizes[0]) &&
                        n < max; i++) {
        if (n && g_virtio_sizes[i][0] == out[0].width &&
            g_virtio_sizes[i][1] == out[0].height)
            continue;
        out[n].width = g_virtio_sizes[i][0];
        out[n].height = g_virtio_sizes[i][1];
        out[n].flags = 0;
        n++;
    }
    *count = n;
    return n ? 0 : -1;
}

static int virtio_kmd_set_mode(gpu_driver_ops_t *self, uint32_t crtc,
                               const display_timing_t *t)
{
    uint32_t w, h, nbytes;
    uint32_t *fb;

    (void)self;
    if (!g_ready || crtc != 0 || !t)
        return -1;
    w = t->hactive;
    h = t->vactive;
    if (!w || !h || w > 4096 || h > 4096)
        return -1;
    if (w == g_mode.width && h == g_mode.height)
        return 0;

    nbytes = w * h * 4u;
    fb = (uint32_t *)kmalloc_aligned(nbytes, 4096);
    if (!fb)
        return -1;
    memset(fb, 0, nbytes);

    (void)virtio_detach_backing();
    g_scan.resource_id++; /* fresh host resource for the new size */
    if (virtio_gpu_setup_scanout(&g_scan, fb, nbytes, w, h) < 0) {
        kfree(fb);
        return -1;
    }
    if (g_fb)
        kfree(g_fb);
    g_fb = fb;
    g_fb_bytes = nbytes;
    g_mode.addr = (uint8_t *)fb;
    g_mode.width = w;
    g_mode.height = h;
    g_mode.pitch = w * 4u;
    return 0;
}

static int virtio_kmd_flip(gpu_driver_ops_t *self, uint32_t crtc,
                           const uint32_t *src, uint32_t width, uint32_t height,
                           uint32_t stride_px, uint32_t x, uint32_t y,
                           uint32_t w, uint32_t h, uint32_t *fence_token)
{
    (void)self;
    if (fence_token)
        *fence_token = 0;
    if (!g_ready || crtc != 0 || !src)
        return -1;
    /* Full-frame flip on the live mode takes the fast path. */
    if ((w == 0 || h == 0) && width == g_mode.width && height == g_mode.height)
        return virtio_present(src, stride_px);
    return virtio_gpu_present(&g_scan, (void *)src, width, height,
                              stride_px * 4u, x, y, w, h);
}

static int virtio_kmd_submit(gpu_driver_ops_t *self, uint32_t ctx,
                             const void *cmds, uint32_t size,
                             uint32_t *fence_token)
{
    (void)self;
    (void)ctx; /* one submit queue today; VirGL contexts come with 3D */
    if (fence_token)
        *fence_token = 0;
    if (!g_ready || !cmds || !size)
        return -1;
    return virtio_gpu_submit(&g_scan, cmds, size);
}

/*
 * Contexts: expose the engine/priority bookkeeping even though this KMD has a
 * single hardware queue. When VirGL gains real contexts these hooks become
 * the place that programs them; the controller ABI does not change.
 */
static int virtio_kmd_create_context(gpu_driver_ops_t *self,
                                     const gpu_context_desc_t *desc,
                                     uint32_t *ctx_out)
{
    static uint32_t s_next_ctx = 1;

    (void)self;
    if (!desc || !ctx_out)
        return -1;
    if (desc->engine != GPU_ENGINE_3D && desc->engine != GPU_ENGINE_COPY &&
        desc->engine != GPU_ENGINE_COMPUTE)
        return -1;
    *ctx_out = s_next_ctx++;
    return 0;
}

static int virtio_kmd_destroy_context(gpu_driver_ops_t *self, uint32_t ctx)
{
    (void)self;
    (void)ctx;
    return 0;
}

static uint32_t virtio_kmd_irq_poll(gpu_driver_ops_t *self)
{
    (void)self;
    return 0; /* this driver has no interrupt wired yet; polled instead */
}

static gpu_driver_ops_t g_driver = {
    .name = "virtio_gpu",
    .gpu_id = 0x1AF40001u,
    .caps = virtio_kmd_caps,
    .port_count = virtio_kmd_port_count,
    .probe_port = virtio_kmd_probe_port,
    .read_edid = virtio_kmd_read_edid,
    .port_modes = virtio_kmd_port_modes,
    .set_mode = virtio_kmd_set_mode,
    .flip = virtio_kmd_flip,
    .create_context = virtio_kmd_create_context,
    .destroy_context = virtio_kmd_destroy_context,
    .submit = virtio_kmd_submit,
    .irq_poll = virtio_kmd_irq_poll,
    .priv = NULL,
};

static int virtio_drv_probe(driver_t *drv, void *ctx)
{
    (void)drv;
    (void)ctx;
    if (virtio_ring_probe_gpu(&g_pci) == 0) {
        g_device_present = 1;
        return 0;
    }
    g_device_present = 0;
    return 0;
}

static int virtio_drv_init(driver_t *drv, void *ctx)
{
    (void)drv;
    (void)ctx;

    if (!g_device_present) {
        klog("virtio: not present\n");
        return 0;
    }
    if (virtio_bringup() < 0) {
        klog("virtio: bringup failed\n");
        g_ready = 0;
        return 0;
    }
    /* Stable hardware identity: packed PCI bus/slot/func. */
    g_driver.gpu_id = ((uint32_t)g_pci.bus << 16) | ((uint32_t)g_pci.slot << 8) |
                      (uint32_t)g_pci.func;
    if (!g_driver.gpu_id)
        g_driver.gpu_id = 0x1AF40001u;
    return display_controller_gpu_register(&g_driver, GPU_PRIO_VIRTIO);
}

int kmod_init(void)
{
    driver_t d;
    memset(&d, 0, sizeof(d));
    strncpy(d.name, "display_virtio", DRIVER_NAME_MAX - 1);
    strncpy(d.version, "2.0", DRIVER_VERSION_MAX - 1);
    d.kind = DRIVER_KIND_CUSTOM;
    d.class = DRIVER_CLASS_DISPLAY;
    d.flags = 0;
    d.priority = 20;
    d.probe = virtio_drv_probe;
    d.init = virtio_drv_init;

    if (driver_register(&d) < 0)
        return -1;
    if (driver_load("display_virtio", NULL) < 0)
        return -1;
    return 0;
}

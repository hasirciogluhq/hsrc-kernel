#include "bga.h"
#include "bga_cmd.h"
#include <kernel/types/display.h>
#include <drivers/driver.h>
#include <kernel/contracts/display.h>
#include <kernel/log.h>
#include <kernel/contracts/display_kmd.h>
#include <drivers/bus/pci.h>
#include <drivers/console/serial.h>
#include <arch/x86/io.h>
#include <kernel/string.h>
#include <kernel/vmm.h>

#define BGA_DEFAULT_W   1920
#define BGA_DEFAULT_H   1080
#define BGA_DEFAULT_BPP 32

#define VBE_DISPI_IOPORT_INDEX  0x01CE
#define VBE_DISPI_IOPORT_DATA   0x01CF
#define VBE_DISPI_INDEX_ID      0x0
#define VBE_DISPI_INDEX_XRES    0x1
#define VBE_DISPI_INDEX_YRES    0x2
#define VBE_DISPI_INDEX_BPP     0x3
#define VBE_DISPI_INDEX_ENABLE  0x4
#define VBE_DISPI_INDEX_BANK    0x5
#define VBE_DISPI_INDEX_VIRT_WIDTH  0x6
#define VBE_DISPI_INDEX_VIRT_HEIGHT 0x7
#define VBE_DISPI_INDEX_X_OFFSET    0x8
#define VBE_DISPI_INDEX_Y_OFFSET    0x9
#define VBE_DISPI_DISABLED      0x00
#define VBE_DISPI_ENABLED       0x01
#define VBE_DISPI_LFB_ENABLED   0x40
#define VBE_DISPI_ID_MAGIC      0xB0C0
#define VBE_DISPI_ID_MASK       0xFFF0

#define PCI_VENDOR_BOCHS 0x1234
#define PCI_DEVICE_BGA   0x1111

static display_mode_t g_mode;
static int g_ready;
static int g_flip_ok;          /* virt-height double buffer available */
static int g_front_page;       /* 0 or 1 - currently scanned out */

static void bga_write(uint16_t index, uint16_t value)
{
    outw(VBE_DISPI_IOPORT_INDEX, index);
    outw(VBE_DISPI_IOPORT_DATA, value);
}

static uint16_t bga_read(uint16_t index)
{
    outw(VBE_DISPI_IOPORT_INDEX, index);
    return inw(VBE_DISPI_IOPORT_DATA);
}

static uint32_t bga_find_lfb(void)
{
    pci_device_t dev;
    if (pci_find(PCI_VENDOR_BOCHS, PCI_DEVICE_BGA, &dev) == 0)
        return pci_bar_addr(dev.bar[0]);
    return 0xE0000000u;
}

static volatile uint32_t *bga_page_ptr(int page)
{
    uint32_t stride = g_mode.pitch / 4u;
    return (volatile uint32_t *)g_mode.addr +
           (uint32_t)page * g_mode.height * stride;
}

static void bga_flip_to(int page)
{
    bga_write(VBE_DISPI_INDEX_Y_OFFSET, (uint16_t)(page * g_mode.height));
    g_front_page = page;
}

static int bga_set_mode(uint32_t width, uint32_t height, uint32_t bpp)
{
    uint16_t id = bga_read(VBE_DISPI_INDEX_ID);
    uint32_t lfb;
    uint16_t virt_h;

    if ((id & VBE_DISPI_ID_MASK) != VBE_DISPI_ID_MAGIC)
        return -1;

    bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    bga_write(VBE_DISPI_INDEX_XRES, (uint16_t)width);
    bga_write(VBE_DISPI_INDEX_YRES, (uint16_t)height);
    bga_write(VBE_DISPI_INDEX_BPP, (uint16_t)bpp);
    /* Double-height virtual FB for Y_OFFSET page flip (tear-free present). */
    bga_write(VBE_DISPI_INDEX_VIRT_WIDTH, (uint16_t)width);
    bga_write(VBE_DISPI_INDEX_VIRT_HEIGHT, (uint16_t)(height * 2u));
    bga_write(VBE_DISPI_INDEX_X_OFFSET, 0);
    bga_write(VBE_DISPI_INDEX_Y_OFFSET, 0);
    bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);

    lfb = bga_find_lfb();
    if (!lfb)
        return -1;
    /* LFB is typically above RAM — identity-map enough for double-buffered 32bpp. */
    (void)vmm_identity_map_range(lfb, (size_t)width * (size_t)height * 4u * 2u);

    memset(&g_mode, 0, sizeof(g_mode));
    g_mode.addr = (uint8_t *)(uintptr_t)lfb;
    g_mode.width = width;
    g_mode.height = height;
    g_mode.bpp = bpp;
    g_mode.bytes_per_pixel = bpp / 8;
    g_mode.pitch = width * g_mode.bytes_per_pixel;
    g_front_page = 0;
    g_ready = 1;

    virt_h = bga_read(VBE_DISPI_INDEX_VIRT_HEIGHT);
    g_flip_ok = (bpp == 32 && virt_h >= (uint16_t)(height * 2u)) ? 1 : 0;

    kinfo("[bga] mode %ux%u lfb=0x%x flip=%s\n", width, height, lfb,
             g_flip_ok ? "y" : "n");

    /* Leave a dark canvas: whoever owns the screen decides what is on it. */
    if (g_mode.bytes_per_pixel == 4) {
        volatile uint32_t *px = bga_page_ptr(0);
        uint32_t n = width * height;
        uint32_t i;
        for (i = 0; i < n; i++)
            px[i] = 0xFF141518u;
        if (g_flip_ok) {
            px = bga_page_ptr(1);
            for (i = 0; i < n; i++)
                px[i] = 0xFF141518u;
        }
    }
    return 0;
}

static void copy_page_from_src(volatile uint32_t *dst, const uint32_t *src,
                               uint32_t src_stride_px)
{
    uint32_t y, x;
    uint32_t dst_stride = g_mode.pitch / 4u;

    for (y = 0; y < g_mode.height; y++) {
        volatile uint32_t *drow = dst + y * dst_stride;
        const uint32_t *srow = src + y * src_stride_px;
        for (x = 0; x < g_mode.width; x++)
            drow[x] = srow[x];
    }
}

static int bga_present(const uint32_t *src, uint32_t src_stride_px)
{
    uint32_t y, x;
    if (!g_ready || !src)
        return -1;

    if (g_mode.bytes_per_pixel == 4 && g_flip_ok) {
        int back = 1 - g_front_page;
        copy_page_from_src(bga_page_ptr(back), src, src_stride_px);
        /* Atomic scanout switch - eliminates tearing vs mid-blit LFB writes. */
        bga_flip_to(back);
        return 0;
    }

    /* Fallback: direct LFB copy (no virt-height flip on this device). */
    if (g_mode.bytes_per_pixel == 4) {
        volatile uint32_t *dst = (volatile uint32_t *)g_mode.addr;
        uint32_t dst_stride = g_mode.pitch / 4u;
        for (y = 0; y < g_mode.height; y++) {
            const uint32_t *srow = src + y * src_stride_px;
            volatile uint32_t *drow = dst + y * dst_stride;
            for (x = 0; x < g_mode.width; x++)
                drow[x] = srow[x];
        }
        return 0;
    }

    for (y = 0; y < g_mode.height; y++) {
        const uint32_t *srow = src + y * src_stride_px;
        uint8_t *drow = g_mode.addr + y * g_mode.pitch;
        for (x = 0; x < g_mode.width; x++) {
            uint32_t c = srow[x];
            uint8_t *p = drow + x * 3;
            p[0] = (uint8_t)(c & 0xFF);
            p[1] = (uint8_t)((c >> 8) & 0xFF);
            p[2] = (uint8_t)((c >> 16) & 0xFF);
        }
    }
    return 0;
}

/*
 * Partial / drag updates write the *visible* front page so the pointer stays
 * live between full flips. Full frames use bga_present() + flip.
 */
static void bga_copy_rect(const uint32_t *src, uint32_t src_stride_px,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t row;

    for (row = 0; row < h; row++) {
        const uint32_t *srow = src + (y + row) * src_stride_px + x;
        if (g_mode.bytes_per_pixel == 4) {
            volatile uint32_t *base = g_flip_ok ? bga_page_ptr(g_front_page)
                                                : (volatile uint32_t *)g_mode.addr;
            uint32_t dst_stride = g_mode.pitch / 4u;
            volatile uint32_t *drow = base + (y + row) * dst_stride + x;
            uint32_t col = 0;
            for (; col + 4 <= w; col += 4) {
                drow[col] = srow[col];
                drow[col + 1] = srow[col + 1];
                drow[col + 2] = srow[col + 2];
                drow[col + 3] = srow[col + 3];
            }
            for (; col < w; col++)
                drow[col] = srow[col];
        } else {
            uint8_t *drow = g_mode.addr + (y + row) * g_mode.pitch +
                            x * g_mode.bytes_per_pixel;
            uint32_t col;
            for (col = 0; col < w; col++) {
                uint32_t c = srow[col];
                uint8_t *p = drow + col * 3;
                p[0] = (uint8_t)(c & 0xFF);
                p[1] = (uint8_t)((c >> 8) & 0xFF);
                p[2] = (uint8_t)((c >> 16) & 0xFF);
            }
        }
    }
}

static int bga_clip_rect(uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h)
{
    if (*w == 0 || *h == 0)
        return -1;
    if (*x >= g_mode.width || *y >= g_mode.height)
        return -1;
    if (*x + *w > g_mode.width)
        *w = g_mode.width - *x;
    if (*y + *h > g_mode.height)
        *h = g_mode.height - *y;
    return (*w == 0 || *h == 0) ? -1 : 0;
}

static int bga_present_rect(const uint32_t *src, uint32_t src_stride_px,
                            uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (!g_ready || !src)
        return -1;
    if (bga_clip_rect(&x, &y, &w, &h) < 0)
        return -1;
    bga_copy_rect(src, src_stride_px, x, y, w, h);
    return 0;
}

static int bga_gpu_submit(const void *cmd, uint32_t size)
{
    return bga_cmd_submit_gpu(cmd, size);
}

int bga_present_from_cmd(void *data, uint32_t width, uint32_t height,
                         uint32_t stride_bytes, uint32_t x, uint32_t y,
                         uint32_t w, uint32_t h)
{
    uint32_t stride_px;

    if (!g_ready || !data)
        return -1;
    if (width != g_mode.width || height != g_mode.height)
        return -1;
    if (stride_bytes == 0 || (stride_bytes % 4u) != 0)
        return -1;
    stride_px = stride_bytes / 4u;

    if (w == 0 || h == 0)
        return bga_present((const uint32_t *)data, stride_px);
    return bga_present_rect((const uint32_t *)data, stride_px, x, y, w, h);
}

/* ---- GPU kernel driver (KMD) contract ---------------------------------- */

static int bga_kmd_caps(gpu_driver_ops_t *self, uint32_t *caps_out,
                        uint32_t *vram_bytes)
{
    (void)self;
    if (caps_out)
        *caps_out = GPU_CAP_SCANOUT | GPU_CAP_PRESENT_RECT | GPU_CAP_SUBMIT;
    if (vram_bytes)
        *vram_bytes = 0; /* LFB aperture, not managed VRAM */
    return 0;
}

static int bga_kmd_port_count(gpu_driver_ops_t *self, uint32_t *count)
{
    (void)self;
    if (count)
        *count = 1;
    return 0;
}

static int bga_kmd_probe_port(gpu_driver_ops_t *self, uint32_t port,
                              gpu_port_state_t *out)
{
    (void)self;
    if (!out || port != 0)
        return -1;
    memset(out, 0, sizeof(*out));
    out->connected = (g_ready && g_mode.addr) ? 1u : 0u;
    out->type = GPU_CONNECTOR_VGA;
    out->edid_len = 0; /* Bochs VBE has no DDC/EDID */
    strncpy(out->name, "VGA-0", sizeof(out->name) - 1);
    return 0;
}

static int bga_kmd_read_edid(gpu_driver_ops_t *self, uint32_t port, uint8_t *buf,
                             uint32_t cap, uint32_t *len)
{
    (void)self;
    (void)port;
    (void)buf;
    (void)cap;
    if (len)
        *len = 0;
    return -1;
}

/* Sizes this VBE device can scan. Timings and preference are controller
 * business — the driver only knows which modes the hardware accepts. */
static const uint32_t g_bga_sizes[][2] = {
    { 1920, 1080 }, { 1600, 900 }, { 1280, 1024 },
    { 1024, 768 },  { 800, 600 },  { 640, 480 },
};

static int bga_kmd_port_modes(gpu_driver_ops_t *self, uint32_t port,
                              gpu_mode_desc_t *out, uint32_t max,
                              uint32_t *count)
{
    uint32_t n = 0;

    (void)self;
    if (!out || !count || port != 0)
        return -1;
    for (uint32_t i = 0; i < sizeof(g_bga_sizes) / sizeof(g_bga_sizes[0]) &&
                        n < max; i++) {
        out[n].width = g_bga_sizes[i][0];
        out[n].height = g_bga_sizes[i][1];
        out[n].flags = (n == 0) ? GPU_MODE_NATIVE : 0u;
        n++;
    }
    *count = n;
    return n ? 0 : -1;
}

static int bga_kmd_set_mode(gpu_driver_ops_t *self, uint32_t crtc,
                            const display_timing_t *t)
{
    (void)self;
    if (!t || crtc != 0 || !t->hactive || !t->vactive)
        return -1;
    if (bga_set_mode(t->hactive, t->vactive, 32) < 0)
        return -1;
    return 0;
}

static int bga_kmd_flip(gpu_driver_ops_t *self, uint32_t crtc,
                        const uint32_t *src, uint32_t width, uint32_t height,
                        uint32_t stride_px, uint32_t x, uint32_t y, uint32_t w,
                        uint32_t h, uint32_t *fence_token)
{
    (void)self;
    (void)crtc;
    if (fence_token)
        *fence_token = 0;
    if (!g_ready || !src)
        return -1;
    if (width != g_mode.width || height != g_mode.height) {
        /* Client framebuffer larger than the live mode: flip the visible
         * rectangle only. */
        if (x >= g_mode.width || y >= g_mode.height)
            return -1;
        if (w == 0 || h == 0) {
            w = g_mode.width;
            h = g_mode.height;
        }
        if (x + w > g_mode.width)
            w = g_mode.width - x;
        if (y + h > g_mode.height)
            h = g_mode.height - y;
    }
    if (w == 0 || h == 0)
        return bga_present(src, stride_px);
    return bga_present_rect(src, stride_px, x, y, w, h);
}

static int bga_kmd_submit(gpu_driver_ops_t *self, uint32_t ctx,
                          const void *cmds, uint32_t size,
                          uint32_t *fence_token)
{
    (void)self;
    (void)ctx;
    if (fence_token)
        *fence_token = 0;
    if (!g_ready || !cmds || !size)
        return -1;
    return bga_gpu_submit(cmds, size);
}

static uint32_t bga_kmd_irq_poll(gpu_driver_ops_t *self)
{
    (void)self;
    return 0; /* no interrupt source on Bochs VBE */
}

static gpu_driver_ops_t g_driver = {
    .name = "bga",
    .gpu_id = 0xB6A00001u,
    .caps = bga_kmd_caps,
    .port_count = bga_kmd_port_count,
    .probe_port = bga_kmd_probe_port,
    .read_edid = bga_kmd_read_edid,
    .port_modes = bga_kmd_port_modes,
    .set_mode = bga_kmd_set_mode,
    .flip = bga_kmd_flip,
    .submit = bga_kmd_submit,
    .irq_poll = bga_kmd_irq_poll,
    .priv = NULL,
};

static int bga_drv_probe(driver_t *drv, void *ctx)
{
    (void)drv;
    (void)ctx;
    /* Bochs VBE: probe the PCI id, but also allow the LFB fallback. */
    return 0;
}

static int bga_drv_init(driver_t *drv, void *ctx)
{
    (void)drv;
    (void)ctx;
    if (bga_set_mode(BGA_DEFAULT_W, BGA_DEFAULT_H, BGA_DEFAULT_BPP) < 0)
        return -1;
    return display_controller_gpu_register(&g_driver, GPU_PRIO_BGA);
}

int kmod_init(void)
{
    driver_t d;
    memset(&d, 0, sizeof(d));
    strncpy(d.name, "display_bga", DRIVER_NAME_MAX - 1);
    strncpy(d.version, "2.0", DRIVER_VERSION_MAX - 1);
    d.kind = DRIVER_KIND_CUSTOM;
    d.class = DRIVER_CLASS_DISPLAY;
    d.flags = 0;
    d.priority = 10;
    d.probe = bga_drv_probe;
    d.init = bga_drv_init;

    if (driver_register(&d) < 0)
        return -1;
    if (driver_load("display_bga", NULL) < 0)
        return -1;
    return 0;
}

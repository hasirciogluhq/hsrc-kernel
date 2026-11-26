#include <drivers/console/serial.h>
#include <kernel/contracts/display.h>
#include <kernel/log.h>
#include "internal.h"
#include <kernel/contracts/display_kmd.h>
#include <kernel/heap.h>
#include <kernel/klock.h>
#include <kernel/string.h>
#include <kernel/time.h>
#include <kernel/types.h>
#include <user/disp.h>

/*
 * DisplayController — core (kernel builtin).
 *
 * Owns the API slot, the sink decision, the boot framebuffer, the boot dump
 * and the deferred work entry. Object model lives in kms.c, handles and the
 * graphics command stream in resource.c, EDID parsing in edid.c.
 *
 * pixel rule: nothing here rasterizes or composites. Frames are presented
 * through the GPU driver's flip (or a linear row copy into the boot
 * framebuffer, which is scanout, not drawing).
 */

typedef struct core_sink {
    display_sink_kind_t kind;
    const char         *name;
    uint32_t            connector_id;
    uint32_t            crtc_id;
    uint32_t            width;
    uint32_t            height;
    uint32_t            pitch;
    uint32_t            bpp;
    uint32_t            refresh_mhz;
    const uint32_t     *fb; /* only for BOOT_FB */
} core_sink_t;

static core_sink_t g_boot_sink;
static int         g_boot_ready;
static core_sink_t g_sink;

/* Console hold keeps its buffer alive: a flip may be asynchronous. */
static uint32_t *g_console_fb;
static uint32_t  g_console_fb_px;

/* ---- small helpers ----------------------------------------------------- */

static void sink_log(const core_sink_t *s, const char *why)
{
    if (!s || !s->name)
        return;
    if (s->refresh_mhz)
        kinfo("[DisplayController] sink=%s %ux%u@%uHz%s%s%s\n", s->name,
                 s->width, s->height, s->refresh_mhz / 1000u, why ? " (" : "",
                 why ? why : "", why ? ")" : "");
    else
        kinfo("[DisplayController] sink=%s %ux%u%s%s%s\n", s->name, s->width,
                 s->height, why ? " (" : "", why ? why : "",
                 why ? ")" : "");
}

static int sink_from_scanout(core_sink_t *out)
{
    uint32_t connector_id = 0, crtc_id = 0, w = 0, h = 0, pitch = 0, r = 0;
    const uint32_t *fb = NULL;

    if (display_kms_active_scanout(&connector_id, &crtc_id, &fb, &w, &h,
                                   &pitch, &r) < 0)
        return -1;
    memset(out, 0, sizeof(*out));
    out->kind = DISPLAY_SINK_CRTC;
    out->connector_id = connector_id;
    out->crtc_id = crtc_id;
    out->width = w;
    out->height = h;
    out->pitch = pitch * 4u;
    out->bpp = 32;
    out->refresh_mhz = r;
    out->fb = fb;
    out->name = display_kms_connector_find(connector_id)
                    ? display_kms_connector_find(connector_id)->name
                    : "crtc";
    return 0;
}

/* ---- API --------------------------------------------------------------- */

int display_controller_boot_sink(const void *fb, uint32_t width, uint32_t height,
                                 uint32_t pitch, uint32_t bpp)
{
    if (!fb || !width || !height || !pitch || bpp != 32)
        return -1;
    memset(&g_boot_sink, 0, sizeof(g_boot_sink));
    g_boot_sink.kind = DISPLAY_SINK_BOOT_FB;
    g_boot_sink.name = "bootfb";
    g_boot_sink.width = width;
    g_boot_sink.height = height;
    g_boot_sink.pitch = pitch;
    g_boot_sink.bpp = bpp;
    g_boot_sink.fb = (const uint32_t *)fb;
    g_boot_ready = 1;

    if (g_sink.kind == DISPLAY_SINK_NONE || g_sink.kind == DISPLAY_SINK_BOOT_FB) {
        g_sink = g_boot_sink;
        sink_log(&g_sink, "boot");
    }
    return 0;
}

int display_controller_sink_reselect(void)
{
    core_sink_t next;

    if (sink_from_scanout(&next) == 0) {
        if (g_sink.kind == DISPLAY_SINK_CRTC && g_sink.crtc_id == next.crtc_id &&
            g_sink.width == next.width && g_sink.height == next.height &&
            g_sink.refresh_mhz == next.refresh_mhz) {
            g_sink = next; /* same CRTC, refreshed pointers */
            return 0;
        }
        g_sink = next;
        sink_log(&g_sink, "switch");
        return 0;
    }
    if (g_boot_ready) {
        g_sink = g_boot_sink;
        return 0;
    }
    memset(&g_sink, 0, sizeof(g_sink));
    g_sink.kind = DISPLAY_SINK_NONE;
    return -1;
}

display_sink_kind_t display_controller_sink(display_sink_info_t *out)
{
    if (out) {
        memset(out, 0, sizeof(*out));
        out->kind = g_sink.kind;
        out->name = g_sink.name;
        out->connector_id = g_sink.connector_id;
        out->crtc_id = g_sink.crtc_id;
        out->width = g_sink.width;
        out->height = g_sink.height;
        out->pitch = g_sink.pitch;
        out->refresh_mhz = g_sink.refresh_mhz;
        out->connected = g_sink.kind != DISPLAY_SINK_NONE ? 1u : 0u;
    }
    return g_sink.kind;
}

int display_controller_sink_mode(uint32_t *w, uint32_t *h, uint32_t *pitch,
                                 uint32_t *refresh_mhz, uint32_t *bpp)
{
    if (g_sink.kind == DISPLAY_SINK_NONE)
        return -1;
    if (w)
        *w = g_sink.width;
    if (h)
        *h = g_sink.height;
    if (pitch)
        *pitch = g_sink.pitch;
    if (refresh_mhz)
        *refresh_mhz = g_sink.refresh_mhz;
    if (bpp)
        *bpp = g_sink.bpp;
    return 0;
}

/* ---- present ----------------------------------------------------------- */

static long copy_rows_into(uint8_t *dst, uint32_t dst_w, uint32_t dst_h,
                           uint32_t dst_pitch, const uint32_t *src,
                           uint32_t sw, uint32_t sh, uint32_t stride_px,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t cw, ch, row;

    if (!dst || !src || !dst_pitch)
        return -1;
    if (w == 0 || h == 0) {
        x = 0;
        y = 0;
        w = sw;
        h = sh;
    }
    if (x >= dst_w || y >= dst_h)
        return -1;
    cw = w;
    ch = h;
    if (x + cw > dst_w)
        cw = dst_w - x;
    if (y + ch > dst_h)
        ch = dst_h - y;
    if (cw > sw)
        cw = sw;
    if (ch > sh)
        ch = sh;
    dst += (size_t)y * dst_pitch + (size_t)x * 4u;
    for (row = 0; row < ch; row++)
        memcpy(dst + (size_t)row * dst_pitch, src + (size_t)row * stride_px + x,
               (size_t)cw * 4u);
    return 0;
}

long display_controller_present(const uint32_t *src, uint32_t width,
                                uint32_t height, uint32_t stride_px,
                                uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (!src)
        return -1;
    (void)display_controller_sink_reselect();

    if (g_sink.kind == DISPLAY_SINK_CRTC) {
        gpu_driver_ops_t *drv;
        uint32_t crtc_index = 0;

        drv = display_kms_crtc_driver(g_sink.crtc_id, &crtc_index);
        if (drv && drv->flip) {
            uint32_t token = 0;
            int rc = drv->flip(drv, crtc_index, src, width, height, stride_px, x,
                               y, w, h, &token);
            (void)token;
            if (rc == 0)
                return 0;
        }
    }
    if (g_boot_ready && g_boot_sink.fb)
        return copy_rows_into((uint8_t *)(uintptr_t)g_boot_sink.fb,
                              g_boot_sink.width, g_boot_sink.height,
                              g_boot_sink.pitch, src, width, height, stride_px,
                              x, y, w, h);
    return -1;
}

/* ---- DISP_OP_INFO body ------------------------------------------------- */

int display_controller_op_info(disp_info *out)
{
    gpu_driver_ops_t *drv = display_controller_gpu_active();

    if (!out)
        return -1;
    memset(out, 0, sizeof(*out));
    if (display_controller_sink_reselect() < 0)
        return -1;

    out->width = g_sink.width;
    out->height = g_sink.height;
    out->bpp = g_sink.bpp;
    out->caps = GPU_CAP_SCANOUT;
    out->hw_accel_available = 0;
    if (drv) {
        out->caps = 0;
        if (drv->caps)
            (void)drv->caps(drv, &out->caps, NULL);
        if (!out->caps)
            out->caps = GPU_CAP_SCANOUT;
        out->hw_accel_available =
            (out->caps & GPU_CAP_HW_SUBMIT) ? 1u : 0u;
    }
    out->max_texture_size = 4096;
    out->max_draw_calls_per_frame = DISP_MAX_DRAW_PER_FRAME;
    return 0;
}

/* ---- console hold (no GUI boot) ---------------------------------------- */

void display_console_hold(uint32_t argb)
{
    uint32_t npx, i;

    (void)display_controller_sink_reselect();
    if (g_sink.kind == DISPLAY_SINK_NONE || !g_sink.width || !g_sink.height)
        return;

    npx = g_sink.width * g_sink.height;
    if (g_sink.kind == DISPLAY_SINK_BOOT_FB && g_boot_sink.fb) {
        uint8_t *fb = (uint8_t *)(uintptr_t)g_boot_sink.fb;
        for (uint32_t y = 0; y < g_boot_sink.height; y++) {
            uint32_t *row = (uint32_t *)(fb + (size_t)y * g_boot_sink.pitch);
            for (i = 0; i < g_boot_sink.width; i++)
                row[i] = argb;
        }
        return;
    }

    /* CRTC sink: keep one buffer alive (a flip may be asynchronous). */
    if (!g_console_fb || g_console_fb_px < npx) {
        if (g_console_fb)
            kfree(g_console_fb);
        g_console_fb = (uint32_t *)kmalloc((size_t)npx * 4u);
        g_console_fb_px = g_console_fb ? npx : 0;
        if (!g_console_fb)
            return;
    }
    for (i = 0; i < npx; i++)
        g_console_fb[i] = argb;
    (void)display_controller_present(g_console_fb, g_sink.width, g_sink.height,
                                     g_sink.width, 0, 0, g_sink.width,
                                     g_sink.height);
}

/* ---- deferred work ----------------------------------------------------- */

void display_controller_tick(void)
{
    static uint64_t last_ns;

    uint64_t now = time_mono_nsec_now();

    if (last_ns && now - last_ns < 1000000000ull)
        return;
    last_ns = now;
    /* Polled drivers: ask for a rescan; it is drained in process context. */
    display_kms_irq(GPU_IRQ_HOTPLUG);
}

/* ---- boot dump --------------------------------------------------------- */

static const char *connector_type_name(display_connector_type_t t)
{
    switch (t) {
    case DISPLAY_CONNECTOR_VGA:         return "vga";
    case DISPLAY_CONNECTOR_DVI:         return "dvi";
    case DISPLAY_CONNECTOR_HDMI:        return "hdmi";
    case DISPLAY_CONNECTOR_DISPLAYPORT: return "dp";
    case DISPLAY_CONNECTOR_EDP:         return "edp";
    case DISPLAY_CONNECTOR_VIRTUAL:     return "virt";
    default:                            return "?";
    }
}

void display_controller_boot_log(void)
{
    display_sink_info_t active;
    uint32_t n = 0;

    klog("[DisplayController] -------- screens --------\n");

    if (g_boot_ready) {
        kinfo("[DisplayController] screen[%u] bootfb %ux%u pitch=%u%s "
                 "(boot framebuffer)\n",
                 n++, g_boot_sink.width, g_boot_sink.height, g_boot_sink.pitch,
                 g_sink.kind == DISPLAY_SINK_BOOT_FB ? " active" : " standby");
    }

    for (uint32_t i = 0; i < DISPLAY_MAX_CONNECTORS; i++) {
        display_connector_info_t ci;
        if (i >= (uint32_t)display_kms_connector_count())
            break;
        if (display_kms_connector_get(i, &ci) < 0)
            continue;
        {
            char crtc[40];
            char edid[24];

            if (ci.crtc_id)
                ksnprintf(crtc, sizeof(crtc), " crtc=%u fb_id=%u", ci.crtc_id,
                          ci.fb_id);
            else
                crtc[0] = 0;
            if (ci.edid_len)
                ksnprintf(edid, sizeof(edid), " edid=%uB", ci.edid_len);
            else
                edid[0] = 0;
            kinfo("[DisplayController] screen[%u] %s %s%s modes=%u%s%s%s\n",
                  n++, ci.name, connector_type_name(ci.type),
                  ci.connected ? " connected" : " disconnected",
                  ci.mode_count, crtc, edid,
                  (g_sink.kind == DISPLAY_SINK_CRTC &&
                   g_sink.connector_id == ci.connector_id) ? " *sink*" : "");
        }
    }

    {
        int nc = display_kms_crtc_count();
        for (int i = 0; i < nc; i++) {
            display_crtc_info_t cr;
            if (display_kms_crtc_get((uint32_t)i, &cr) < 0)
                continue;
            if (cr.enabled)
                kdbg("[DisplayController] crtc[%d] id=%u enabled %ux%u@%uHz\n",
                     i, cr.crtc_id, cr.timing.hactive, cr.timing.vactive,
                     display_timing_refresh_mhz(&cr.timing) / 1000u);
            else
                kdbg("[DisplayController] crtc[%d] id=%u off\n", i,
                     cr.crtc_id);
        }
    }

    if (n == 0) {
        klog("[DisplayController] (no screen: no boot FB, no connector)\n");
        return;
    }
    (void)display_controller_sink(&active);
    if (active.kind == DISPLAY_SINK_CRTC)
        kinfo("[DisplayController] screens=%u active sink=%s %ux%u@%uHz\n", n,
              active.name ? active.name : "<none>", active.width,
              active.height, active.refresh_mhz / 1000u);
    else
        kinfo("[DisplayController] screens=%u active sink=%s\n", n,
              active.name ? active.name : "<none>");
}

/* ---- API slot ---------------------------------------------------------- */

static const display_controller_api_t g_api = {
    .call = display_controller_call,
    .cleanup_pid = display_controller_cleanup_pid,
};

static const display_controller_api_t *g_raw;
static display_controller_api_t        g_wrap;
static int                             g_wrap_ready;

static long w_call(uint32_t op, void *arg, uint32_t owner_pid)
{
    long r;
    if (!g_raw || !g_raw->call)
        return -1;
    klock_acquire(&klock_disp);
    r = g_raw->call(op, arg, owner_pid);
    klock_release(&klock_disp);
    return r;
}

static void w_cleanup_pid(uint32_t pid)
{
    if (!g_raw || !g_raw->cleanup_pid)
        return;
    klock_acquire(&klock_disp);
    g_raw->cleanup_pid(pid);
    klock_release(&klock_disp);
}

void display_controller_api_register(const display_controller_api_t *api)
{
    g_raw = api;
    g_wrap.call = w_call;
    g_wrap.cleanup_pid = w_cleanup_pid;
    g_wrap_ready = api ? 1 : 0;
}

const display_controller_api_t *display_controller_api_get(void)
{
    return g_wrap_ready ? &g_wrap : NULL;
}

int display_controller_ready(void)
{
    return g_wrap_ready;
}

int display_controller_init(void)
{
    memset(&g_sink, 0, sizeof(g_sink));
    g_sink.kind = DISPLAY_SINK_NONE;
    memset(&g_boot_sink, 0, sizeof(g_boot_sink));
    g_boot_ready = 0;
    g_console_fb = NULL;
    g_console_fb_px = 0;

    display_kms_init();
    display_resource_init();
    display_controller_api_register(&g_api);
    (void)display_controller_sink_reselect();
    klog("[DisplayController] ready (v" DISPLAY_CONTROLLER_VERSION ")\n");
    return 0;
}

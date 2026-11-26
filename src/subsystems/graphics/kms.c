#include <drivers/console/serial.h>
#include <kernel/contracts/display.h>
#include <kernel/log.h>
#include "internal.h"
#include <kernel/contracts/display_kmd.h>
#include <kernel/contracts/display.h>
#include <kernel/string.h>
#include <kernel/time.h>
#include <kernel/types.h>
#include <user/disp.h>

/*
 * DisplayController KMS core: GPU drivers, connectors, CRTCs, atomic commit.
 *
 * Interrupt discipline:
 *   IRQ  -> display_kms_irq(): record bits only (no driver calls, no alloc).
 *   work -> display_kms_service(): rescan ports, drop dead CRTCs. Called from
 *           process context (syscall / boot), never from the timer.
 */

#define KMS_MAX_GPUS      4u
#define KMS_CRTC_PER_GPU  4u
#define KMS_HOTPLUG_SCAN_NS 1000000000ull

typedef struct kms_gpu {
    gpu_driver_ops_t *drv;
    int               priority;
    uint32_t          caps;
    uint32_t          vram_bytes;
    uint32_t          port_count;
    uint32_t          crtc_count;
} kms_gpu_t;

typedef struct kms_connector {
    uint32_t                used;
    uint32_t                connector_id;
    uint32_t                gpu_index;
    uint32_t                port_index;
    char                    name[DISPLAY_CONNECTOR_NAME_MAX];
    display_connector_type_t type;
    uint32_t                connected;
    uint32_t                mm_width;
    uint32_t                mm_height;
    uint32_t                edid_len;
    uint8_t                 edid[DISPLAY_EDID_MAX];
    uint32_t                mode_count;
    display_timing_t        modes[DISPLAY_MAX_TIMINGS];
    uint32_t                crtc_id;
    uint32_t                fb_id;
} kms_connector_t;

typedef struct kms_crtc {
    uint32_t         used;
    uint32_t         crtc_id;
    uint32_t         gpu_index;
    uint32_t         index;      /* CRTC index inside the GPU */
    uint32_t         enabled;
    uint32_t         connector_id;
    uint32_t         fb_id;
    display_timing_t timing;
    const uint32_t  *fb_px;
    uint32_t         fb_w;
    uint32_t         fb_h;
    uint32_t         fb_pitch_px;
} kms_crtc_t;

static kms_gpu_t       g_gpus[KMS_MAX_GPUS];
static uint32_t        g_gpu_count;
static kms_connector_t g_conns[DISPLAY_MAX_CONNECTORS];
static kms_crtc_t      g_crtcs[DISPLAY_MAX_CRTCS];
static uint32_t        g_conn_seq = 1;

static volatile uint32_t g_hotplug_pending;
static uint32_t          g_last_scan_ms;
static int               g_in_scan;

/* ---- lookup helpers ---------------------------------------------------- */

static kms_gpu_t *gpu_at_index(uint32_t index)
{
    if (index >= g_gpu_count)
        return NULL;
    return &g_gpus[index];
}

static kms_connector_t *connector_by_id(uint32_t id)
{
    for (uint32_t i = 0; i < DISPLAY_MAX_CONNECTORS; i++)
        if (g_conns[i].used && g_conns[i].connector_id == id)
            return &g_conns[i];
    return NULL;
}

static kms_connector_t *connector_by_port(uint32_t gpu_index, uint32_t port)
{
    for (uint32_t i = 0; i < DISPLAY_MAX_CONNECTORS; i++) {
        kms_connector_t *c = &g_conns[i];
        if (c->used && c->gpu_index == gpu_index && c->port_index == port)
            return c;
    }
    return NULL;
}

static kms_crtc_t *crtc_by_id(uint32_t id)
{
    for (uint32_t i = 0; i < DISPLAY_MAX_CRTCS; i++)
        if (g_crtcs[i].used && g_crtcs[i].crtc_id == id)
            return &g_crtcs[i];
    return NULL;
}

static kms_crtc_t *crtc_alloc(uint32_t gpu_index, uint32_t index)
{
    for (uint32_t i = 0; i < DISPLAY_MAX_CRTCS; i++) {
        if (g_crtcs[i].used && g_crtcs[i].gpu_index == gpu_index &&
            g_crtcs[i].index == index)
            return &g_crtcs[i];
    }
    for (uint32_t i = 0; i < DISPLAY_MAX_CRTCS; i++) {
        if (!g_crtcs[i].used) {
            kms_crtc_t *c = &g_crtcs[i];
            memset(c, 0, sizeof(*c));
            c->used = 1;
            c->gpu_index = gpu_index;
            c->index = index;
            /* stable id: nonzero, per-GPU block */
            c->crtc_id = (gpu_index + 1u) * KMS_CRTC_PER_GPU + index;
            return c;
        }
    }
    return NULL;
}

static void crtc_disable(kms_crtc_t *crtc)
{
    if (!crtc)
        return;
    crtc->enabled = 0;
    crtc->fb_px = NULL;
    crtc->fb_id = 0;
    crtc->connector_id = 0;
}

static uint32_t timing_equal(const display_timing_t *a, const display_timing_t *b)
{
    return a->clock_khz == b->clock_khz && a->hactive == b->hactive &&
           a->vactive == b->vactive && a->hfront == b->hfront &&
           a->hsync == b->hsync && a->hback == b->hback &&
           a->vfront == b->vfront && a->vsync == b->vsync &&
           a->vback == b->vback;
}

static void connector_log(const kms_connector_t *c, const char *why)
{
    if (!c || !c->name[0])
        return;
    klog("[DisplayController] connector=");
    klog(c->name);
    klog(c->connected ? " connected " : " disconnected ");
    if (c->connected) {
        serial_print_uint(c->mode_count);
        klog(" modes");
        if (c->mode_count) {
            const display_timing_t *t = &c->modes[0];
            klog(" (native ");
            serial_print_uint(t->hactive);
            klog("x");
            serial_print_uint(t->vactive);
            klog("@");
            serial_print_uint(display_timing_refresh_mhz(t) / 1000u);
            klog("Hz)");
        }
    }
    if (why) {
        klog(" (");
        klog(why);
        klog(")");
    }
    klog("\n");
}

/* ---- connector scan ---------------------------------------------------- */

static void connector_refresh_modes(kms_connector_t *c, kms_gpu_t *gpu)
{
    uint8_t edid[DISPLAY_EDID_MAX];
    uint32_t edid_len = 0;
    uint32_t mm_w = 0, mm_h = 0;
    uint32_t n = 0;

    c->mode_count = 0;
    c->edid_len = 0;

    if (!c->connected || !gpu || !gpu->drv)
        return;

    if (gpu->drv->read_edid &&
        gpu->drv->read_edid(gpu->drv, c->port_index, edid, sizeof(edid),
                            &edid_len) == 0 &&
        edid_len >= 128) {
        if (edid_len > DISPLAY_EDID_MAX)
            edid_len = DISPLAY_EDID_MAX;
        memcpy(c->edid, edid, edid_len);
        c->edid_len = edid_len;
        if (display_edid_parse(c->edid, edid_len, c->modes,
                               DISPLAY_MAX_TIMINGS, &n, &mm_w, &mm_h) == 0) {
            c->mm_width = mm_w;
            c->mm_height = mm_h;
        }
    }

    /*
     * No EDID (VGA, virtio 2D, panels without DDC): the driver reports what
     * its hardware can scan, and this is where capability becomes a timing.
     * Porch/clock derivation and the preferred-mode choice are controller
     * policy — the driver never computes them.
     */
    if (n == 0 && gpu->drv->port_modes) {
        gpu_mode_desc_t desc[DISPLAY_MAX_TIMINGS];
        uint32_t dcount = 0;

        if (gpu->drv->port_modes(gpu->drv, c->port_index, desc,
                                 DISPLAY_MAX_TIMINGS, &dcount) == 0 &&
            dcount > 0) {
            for (uint32_t i = 0; i < dcount && n < DISPLAY_MAX_TIMINGS; i++) {
                display_timing_t t;

                if (!desc[i].width || !desc[i].height)
                    continue;
                if (display_timing_dmt(desc[i].width, desc[i].height, &t) < 0)
                    continue;
                if (desc[i].flags & GPU_MODE_NATIVE)
                    t.flags |= DISPLAY_TIMING_PREFERRED;
                c->modes[n++] = t;
            }
            if (n > 0 && !(c->modes[0].flags & DISPLAY_TIMING_PREFERRED))
                c->modes[0].flags |= DISPLAY_TIMING_PREFERRED;
        }
    }
    c->mode_count = n;
}

static void connector_upsert(uint32_t gpu_index, uint32_t port,
                             const gpu_port_state_t *ps, kms_gpu_t *gpu)
{
    kms_connector_t *c = connector_by_port(gpu_index, port);
    int fresh = 0;

    if (ps->connected) {
        if (!c) {
            for (uint32_t i = 0; i < DISPLAY_MAX_CONNECTORS; i++) {
                if (!g_conns[i].used) {
                    c = &g_conns[i];
                    break;
                }
            }
            if (!c)
                return;
            memset(c, 0, sizeof(*c));
            c->used = 1;
            c->connector_id = g_conn_seq++;
            if (g_conn_seq == 0)
                g_conn_seq = 1;
            c->gpu_index = gpu_index;
            c->port_index = port;
            fresh = 1;
        }
        c->type = (display_connector_type_t)ps->type;
        if (ps->name[0]) {
            strncpy(c->name, ps->name, sizeof(c->name) - 1);
            c->name[sizeof(c->name) - 1] = '\0';
        }
        if (!c->name[0]) {
            strncpy(c->name, "out", sizeof(c->name) - 1);
            c->name[3] = (char)('0' + (port % 10));
        }
        c->connected = 1;
        c->mm_width = ps->mm_width;
        c->mm_height = ps->mm_height;
        connector_refresh_modes(c, gpu);
        connector_log(c, fresh ? "new" : NULL);
        return;
    }

    /* Disconnected: drop any CRTC that was driving it. */
    if (c && c->connected) {
        c->connected = 0;
        c->mode_count = 0;
        c->edid_len = 0;
        if (c->crtc_id) {
            crtc_disable(crtc_by_id(c->crtc_id));
            c->crtc_id = 0;
        }
        c->fb_id = 0;
        connector_log(c, "unplugged");
    }
}

void display_kms_scan(const char *why)
{
    if (g_in_scan)
        return;
    g_in_scan = 1;
    g_hotplug_pending = 0;
    g_last_scan_ms = (uint32_t)(time_mono_nsec_now() / 1000000ull);

    for (uint32_t gi = 0; gi < g_gpu_count; gi++) {
        kms_gpu_t *gpu = &g_gpus[gi];
        gpu_driver_ops_t *d = gpu->drv;
        uint32_t ports = gpu->port_count;

        if (!d)
            continue;
        if (!ports && d->port_count)
            (void)d->port_count(d, &ports);
        gpu->port_count = ports;

        for (uint32_t p = 0; p < ports; p++) {
            gpu_port_state_t ps;
            memset(&ps, 0, sizeof(ps));
            if (d->probe_port && d->probe_port(d, p, &ps) < 0)
                continue;
            connector_upsert(gi, p, &ps, gpu);
        }
    }
    g_in_scan = 0;
    if (why && why[0]) {
        klog("[DisplayController] scan: ");
        klog(why);
        klog("\n");
    }
}

void display_kms_service(void)
{
    if (!g_hotplug_pending)
        return;
    display_kms_scan("hotplug");
    (void)display_kms_auto_enable();
    (void)display_controller_sink_reselect();
}

/*
 * Boot bring-up: a GPU with a connected connector must not leave the system
 * without a sink just because no bootloader framebuffer was handed over
 * (-vga none, firmware-less boards). Program the preferred mode once so the
 * controller owns a live CRTC and the GUI stack can start.
 */
int display_kms_auto_enable(void)
{
    kms_connector_t *best = NULL;
    kms_gpu_t *gpu = NULL;
    kms_crtc_t *crtc;
    display_timing_t timing;
    uint32_t pick = 0;

    for (uint32_t i = 0; i < DISPLAY_MAX_CRTCS; i++)
        if (g_crtcs[i].used && g_crtcs[i].enabled)
            return 0; /* something is already scanning out */

    for (uint32_t i = 0; i < DISPLAY_MAX_CONNECTORS; i++) {
        kms_connector_t *c = &g_conns[i];
        if (!c->used || !c->connected || !c->mode_count)
            continue;
        if (c->gpu_index >= g_gpu_count || !g_gpus[c->gpu_index].drv ||
            !g_gpus[c->gpu_index].drv->set_mode)
            continue;
        best = c;
        break;
    }
    if (!best)
        return -1;
    gpu = &g_gpus[best->gpu_index];

    pick = 0;
    for (uint32_t i = 0; i < best->mode_count; i++) {
        if (best->modes[i].flags & DISPLAY_TIMING_PREFERRED) {
            pick = i;
            break;
        }
    }
    timing = best->modes[pick];
    if (!timing.hactive || !timing.vactive)
        return -1;

    crtc = best->crtc_id ? crtc_by_id(best->crtc_id) : NULL;
    if (!crtc)
        crtc = crtc_alloc(best->gpu_index, 0);
    if (!crtc)
        return -1;

    if (gpu->drv->set_mode(gpu->drv, crtc->index, &timing) < 0) {
        kerr("[DisplayController] auto mode %ux%u rejected by driver\n",
                 timing.hactive, timing.vactive);
        return -1;
    }

    crtc->enabled = 1;
    crtc->timing = timing;
    crtc->connector_id = best->connector_id;
    crtc->fb_px = NULL; /* the driver owns the scanout backing */
    crtc->fb_w = timing.hactive;
    crtc->fb_h = timing.vactive;
    crtc->fb_pitch_px = timing.hactive;
    best->crtc_id = crtc->crtc_id;
    best->fb_id = 0;

    kinfo("[DisplayController] auto mode %ux%u on %s\n", timing.hactive,
             timing.vactive, best->name);
    return 0;
}

void display_kms_irq(uint32_t irq_bits)
{
    if (irq_bits & GPU_IRQ_HOTPLUG)
        g_hotplug_pending = 1;
}

/* ---- GPU driver registry ----------------------------------------------- */

int display_controller_gpu_register(gpu_driver_ops_t *drv, int priority)
{
    kms_gpu_t *slot = NULL;
    uint32_t caps = 0, vram = 0, ports = 0, crtcs = 1;

    if (!drv || !drv->name || !drv->flip)
        return -1;
    if (g_gpu_count >= KMS_MAX_GPUS)
        return -1;
    for (uint32_t i = 0; i < g_gpu_count; i++)
        if (g_gpus[i].drv == drv)
            return -1;

    slot = &g_gpus[g_gpu_count];
    memset(slot, 0, sizeof(*slot));
    slot->drv = drv;
    slot->priority = priority;

    if (drv->caps && drv->caps(drv, &caps, &vram) == 0) {
        slot->caps = caps;
        slot->vram_bytes = vram;
    } else {
        slot->caps = GPU_CAP_SCANOUT;
    }
    if (drv->port_count)
        (void)drv->port_count(drv, &ports);
    slot->port_count = ports;
    slot->crtc_count = crtcs;
    g_gpu_count++;

    klog("[DisplayController] gpu driver=");
    klog(drv->name);
    klog(" id=");
    serial_print_hex(drv->gpu_id);
    klog(" caps=");
    serial_print_hex(slot->caps);
    klog(" ports=");
    serial_print_uint(ports);
    klog("\n");

    display_kms_scan("driver register");
    (void)display_kms_auto_enable();
    (void)display_controller_sink_reselect();
    return 0;
}

void display_controller_gpu_unregister(gpu_driver_ops_t *drv)
{
    for (uint32_t i = 0; i < g_gpu_count; i++) {
        if (g_gpus[i].drv != drv)
            continue;
        /* Drop connectors and CRTCs owned by this driver. */
        for (uint32_t k = 0; k < DISPLAY_MAX_CONNECTORS; k++) {
            if (g_conns[k].used && g_conns[k].gpu_index == i) {
                if (g_conns[k].crtc_id)
                    crtc_disable(crtc_by_id(g_conns[k].crtc_id));
                memset(&g_conns[k], 0, sizeof(g_conns[k]));
            }
        }
        for (uint32_t k = 0; k < DISPLAY_MAX_CRTCS; k++)
            if (g_crtcs[k].used && g_crtcs[k].gpu_index == i)
                memset(&g_crtcs[k], 0, sizeof(g_crtcs[k]));
        for (uint32_t k = i; k + 1 < g_gpu_count; k++)
            g_gpus[k] = g_gpus[k + 1];
        memset(&g_gpus[g_gpu_count - 1], 0, sizeof(g_gpus[0]));
        g_gpu_count--;
        break;
    }
    (void)display_controller_sink_reselect();
}

gpu_driver_ops_t *display_controller_gpu_active(void)
{
    kms_gpu_t *best = NULL;

    for (uint32_t i = 0; i < g_gpu_count; i++) {
        if (!best || g_gpus[i].priority > best->priority)
            best = &g_gpus[i];
    }
    return best ? best->drv : NULL;
}

int display_controller_gpu_count(void)
{
    return (int)g_gpu_count;
}

gpu_driver_ops_t *display_controller_gpu_at(int index)
{
    if (index < 0 || (uint32_t)index >= g_gpu_count)
        return NULL;
    return g_gpus[index].drv;
}

void display_controller_gpu_irq(uint32_t irq_bits)
{
    display_kms_irq(irq_bits);
}

/* ---- command submission ------------------------------------------------ */

int display_gpu_submit_ctx(uint32_t gpu_id, uint32_t drv_ctx,
                           const void *cmds, uint32_t size,
                           uint32_t *fence_out)
{
    gpu_driver_ops_t *drv = NULL;

    if (fence_out)
        *fence_out = 0;
    /* Prefer the driver that owns the context; fall back to the active one. */
    for (uint32_t i = 0; i < g_gpu_count; i++) {
        if (g_gpus[i].drv && g_gpus[i].drv->gpu_id == gpu_id) {
            drv = g_gpus[i].drv;
            break;
        }
    }
    if (!drv)
        drv = display_controller_gpu_active();
    if (!drv || !drv->submit || !cmds || size == 0)
        return -1;
    return drv->submit(drv, drv_ctx, cmds, size, fence_out);
}

int display_gpu_submit(const void *cmds, uint32_t size, uint32_t *fence_out)
{
    gpu_driver_ops_t *drv = display_controller_gpu_active();
    int rc = display_gpu_submit_ctx(drv ? drv->gpu_id : 0, 0, cmds, size,
                                    fence_out);

    /* First submit failures explain a black screen faster than guesswork. */
    if (rc < 0) {
        static uint32_t logged;
        if (logged < 4u) {
            logged++;
            kerr("[DisplayController] submit failed drv=%s bytes=%u\n",
                     drv && drv->name ? drv->name : "?", size);
        }
    }
    return rc;
}

/* ---- queries ----------------------------------------------------------- */

int display_kms_connector_count(void)
{
    int n = 0;
    for (uint32_t i = 0; i < DISPLAY_MAX_CONNECTORS; i++)
        if (g_conns[i].used)
            n++;
    return n;
}

static kms_connector_t *connector_at_index(uint32_t index)
{
    uint32_t seen = 0;

    for (uint32_t i = 0; i < DISPLAY_MAX_CONNECTORS; i++) {
        if (!g_conns[i].used)
            continue;
        if (seen++ == index)
            return &g_conns[i];
    }
    return NULL;
}

static void connector_fill(const kms_connector_t *c, display_connector_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->connector_id = c->connector_id;
    out->gpu_id = g_gpus[c->gpu_index].drv ? g_gpus[c->gpu_index].drv->gpu_id : 0;
    out->port_index = c->port_index;
    memcpy(out->name, c->name, sizeof(out->name));
    out->name[sizeof(out->name) - 1] = '\0';
    out->type = c->type;
    out->connected = c->connected;
    out->mode_count = c->mode_count;
    out->crtc_id = c->crtc_id;
    out->fb_id = c->fb_id;
    out->mm_width = c->mm_width;
    out->mm_height = c->mm_height;
    out->edid_len = c->edid_len;
}

int display_kms_connector_get(uint32_t index, display_connector_info_t *out)
{
    kms_connector_t *c;
    display_kms_service();
    c = connector_at_index(index);
    if (!c || !out)
        return -1;
    connector_fill(c, out);
    return 0;
}

int display_kms_connector_count_public(void)
{
    display_kms_service();
    return display_kms_connector_count();
}

const display_connector_info_t *display_kms_connector_find(uint32_t id)
{
    static display_connector_info_t info;
    kms_connector_t *c = connector_by_id(id);

    if (!c)
        return NULL;
    connector_fill(c, &info);
    return &info;
}

int display_kms_connector_modes(uint32_t id, display_timing_t *out, uint32_t max)
{
    kms_connector_t *c;

    display_kms_service();
    c = connector_by_id(id);
    if (!c || !out)
        return -1;
    if (max > c->mode_count)
        max = c->mode_count;
    for (uint32_t i = 0; i < max; i++)
        out[i] = c->modes[i];
    return (int)max;
}

int display_controller_connector_count(void)
{
    return display_kms_connector_count_public();
}

int display_controller_connector_get(uint32_t index, display_connector_info_t *out)
{
    return display_kms_connector_get(index, out);
}

const display_connector_info_t *display_controller_connector_find(uint32_t id)
{
    return display_kms_connector_find(id);
}

int display_controller_connector_modes(uint32_t connector_id,
                                       display_timing_t *out, uint32_t max)
{
    return display_kms_connector_modes(connector_id, out, max);
}

int display_kms_active_scanout(uint32_t *connector_id, uint32_t *crtc_id,
                               const uint32_t **fb, uint32_t *w, uint32_t *h,
                               uint32_t *pitch_px, uint32_t *refresh_mhz)
{
    for (uint32_t i = 0; i < DISPLAY_MAX_CRTCS; i++) {
        kms_crtc_t *c = &g_crtcs[i];
        /* An enabled CRTC is a sink: present() drives it through the driver's
         * flip, so a userspace fb pointer is optional here. */
        if (!c->used || !c->enabled)
            continue;
        if (connector_id)
            *connector_id = c->connector_id;
        if (crtc_id)
            *crtc_id = c->crtc_id;
        if (fb)
            *fb = c->fb_px;
        if (w)
            *w = c->fb_w;
        if (h)
            *h = c->fb_h;
        if (pitch_px)
            *pitch_px = c->fb_pitch_px;
        if (refresh_mhz)
            *refresh_mhz = display_timing_refresh_mhz(&c->timing);
        return 0;
    }
    return -1;
}

gpu_driver_ops_t *display_kms_crtc_driver(uint32_t crtc_id,
                                          uint32_t *crtc_index)
{
    kms_crtc_t *c = crtc_by_id(crtc_id);
    kms_gpu_t *g;

    if (!c)
        return NULL;
    g = gpu_at_index(c->gpu_index);
    if (crtc_index)
        *crtc_index = c->index;
    return g ? g->drv : NULL;
}

int display_kms_crtc_count(void)
{
    int n = 0;
    for (uint32_t i = 0; i < DISPLAY_MAX_CRTCS; i++)
        if (g_crtcs[i].used)
            n++;
    return n;
}

int display_kms_crtc_get(uint32_t index, display_crtc_info_t *out)
{
    uint32_t seen = 0;

    if (!out)
        return -1;
    for (uint32_t i = 0; i < DISPLAY_MAX_CRTCS; i++) {
        kms_crtc_t *c = &g_crtcs[i];
        if (!c->used)
            continue;
        if (seen++ != index)
            continue;
        memset(out, 0, sizeof(*out));
        out->crtc_id = c->crtc_id;
        out->gpu_id = g_gpus[c->gpu_index].drv ? g_gpus[c->gpu_index].drv->gpu_id : 0;
        out->index = c->index;
        out->enabled = c->enabled;
        out->connector_id = c->connector_id;
        out->fb_id = c->fb_id;
        out->timing = c->timing;
        return 0;
    }
    return -1;
}

/* ---- atomic commit ----------------------------------------------------- */

static kms_crtc_t *crtc_for_connector(kms_connector_t *conn)
{
    const kms_gpu_t *gpu;
    kms_crtc_t *crtc;

    if (conn->crtc_id) {
        crtc = crtc_by_id(conn->crtc_id);
        if (crtc)
            return crtc;
    }
    gpu = gpu_at_index(conn->gpu_index);
    if (!gpu)
        return NULL;
    /* One primary CRTC per connector today; index 0 of that GPU. */
    return crtc_alloc(conn->gpu_index, 0);
}

long display_kms_commit(disp_commit *c, uint32_t pid)
{
    kms_connector_t *conn;
    kms_crtc_t *crtc;
    const kms_gpu_t *gpu;
    const uint32_t *px = NULL;
    uint32_t pw = 0, ph = 0, pstride = 0;
    display_timing_t timing;

    if (!c)
        return -1;
    c->fence_id = 0;
    c->status = DISP_COMMIT_EINVAL;

    display_kms_service();
    conn = connector_by_id(c->connector_id);
    if (!conn) {
        kwarn("commit: connector=%u not found\n", c->connector_id);
        c->status = DISP_COMMIT_ENODEV;
        return -1;
    }
    if (!conn->connected) {
        kwarn("commit: connector=%u disconnected\n", c->connector_id);
        c->status = DISP_COMMIT_ENODEV;
        return -1;
    }

    /* Disable output. */
    if (c->fb_id == 0) {
        if (conn->crtc_id)
            crtc_disable(crtc_by_id(conn->crtc_id));
        conn->crtc_id = 0;
        conn->fb_id = 0;
        c->status = DISP_COMMIT_OK;
        (void)display_controller_sink_reselect();
        return 0;
    }

    /* The framebuffer must be an RGBA8 handle owned by the caller. */
    px = display_resource_pixels(c->fb_id, pid, &pw, &ph, &pstride);
    if (!px) {
        kerr("commit: fb_id=%u has no pixels for pid=%u\n", c->fb_id, pid);
        c->status = DISP_COMMIT_ENOENT;
        return -1;
    }

    if (!conn->mode_count) {
        kwarn("commit: connector=%u has no modes\n", c->connector_id);
        c->status = DISP_COMMIT_ENOMODE;
        return -1;
    }
    if (c->mode_index == 0xFFFFFFFFu) {
        crtc = conn->crtc_id ? crtc_by_id(conn->crtc_id) : NULL;
        if (crtc && crtc->enabled)
            timing = crtc->timing;
        else
            timing = conn->modes[0];
    } else if (c->mode_index < conn->mode_count) {
        timing = conn->modes[c->mode_index];
    } else {
        c->status = DISP_COMMIT_ENOMODE;
        return -1;
    }
    if (pw < timing.hactive || ph < timing.vactive) {
        c->status = DISP_COMMIT_EINVAL; /* framebuffer smaller than the mode */
        return -1;
    }

    if (c->flags & DISP_COMMIT_TEST_ONLY) {
        c->status = DISP_COMMIT_OK;
        return 0;
    }

    gpu = gpu_at_index(conn->gpu_index);
    if (!gpu || !gpu->drv) {
        c->status = DISP_COMMIT_ENODEV;
        return -1;
    }
    crtc = crtc_for_connector(conn);
    if (!crtc) {
        c->status = DISP_COMMIT_EBUSY;
        return -1;
    }

    if (!crtc->enabled || !timing_equal(&crtc->timing, &timing)) {
        if (!gpu->drv->set_mode ||
            gpu->drv->set_mode(gpu->drv, crtc->index, &timing) < 0) {
            kerr("commit: set_mode %ux%u failed (drv=%s crtc=%u)\n",
                 timing.hactive, timing.vactive,
                 gpu->drv->name ? gpu->drv->name : "?", crtc->index);
            c->status = DISP_COMMIT_ENODEV;
            return -1;
        }
        crtc->timing = timing;
        crtc->enabled = 1;
    }

    if (gpu->drv->flip) {
        uint32_t token = 0;
        int rc = gpu->drv->flip(gpu->drv, crtc->index, px, pw, ph, pstride, 0, 0,
                                timing.hactive, timing.vactive, &token);
        if (rc < 0) {
            kerr("commit: flip %ux%u failed (drv=%s)\n", pw, ph,
                 gpu->drv->name ? gpu->drv->name : "?");
            c->status = DISP_COMMIT_EINVAL;
            return -1;
        }
        /* Drivers that complete asynchronously report a token; the flip
         * fence is only handed out once the driver exposes completion. */
        (void)token;
    }

    crtc->fb_px = px;
    crtc->fb_w = pw;
    crtc->fb_h = ph;
    crtc->fb_pitch_px = pstride;
    crtc->fb_id = c->fb_id;
    crtc->connector_id = conn->connector_id;
    conn->crtc_id = crtc->crtc_id;
    conn->fb_id = c->fb_id;

    c->status = DISP_COMMIT_OK;
    (void)display_controller_sink_reselect();
    return 0;
}

long display_controller_op_commit(disp_commit *c, uint32_t pid)
{
    return display_kms_commit(c, pid);
}

/* ---- userspace op bodies ----------------------------------------------- */

long display_controller_op_connector(disp_connector_query *q)
{
    kms_connector_t *c;

    if (!q)
        return -1;
    memset(&q->out, 0, sizeof(q->out));
    display_kms_service();
    c = connector_at_index(q->index);
    if (!c)
        return 0; /* out.connector_id == 0: end of list */
    q->out.connector_id = c->connector_id;
    q->out.connected = c->connected ? 1u : 0u;
    q->out.type = (uint32_t)c->type;
    q->out.mode_count = c->mode_count;
    q->out.crtc_id = c->crtc_id;
    q->out.fb_id = c->fb_id;
    q->out.mm_width = c->mm_width;
    q->out.mm_height = c->mm_height;
    memcpy(q->out.name, c->name, sizeof(q->out.name));
    q->out.name[sizeof(q->out.name) - 1] = '\0';
    return 0;
}

long display_controller_op_modes(disp_mode_query *q)
{
    kms_connector_t *c;

    if (!q)
        return -1;
    memset(&q->out, 0, sizeof(q->out));
    display_kms_service();
    c = connector_by_id(q->connector_id);
    if (!c || q->index >= c->mode_count)
        return 0; /* out.width == 0: end of list */
    q->out.width = c->modes[q->index].hactive;
    q->out.height = c->modes[q->index].vactive;
    q->out.refresh_mhz = display_timing_refresh_mhz(&c->modes[q->index]);
    if (c->modes[q->index].flags & DISPLAY_TIMING_PREFERRED)
        q->out.flags |= DISP_MODE_PREFERRED;
    if (c->modes[q->index].flags & DISPLAY_TIMING_INTERLACE)
        q->out.flags |= DISP_MODE_INTERLACE;
    if (c->modes[q->index].flags & DISPLAY_TIMING_FROM_EDID)
        q->out.flags |= DISP_MODE_FROM_EDID;
    return 0;
}

long display_controller_op_fb_open(disp_fb_open *a, uint32_t pid)
{
    kms_crtc_t *crtc = NULL;

    if (!a || !a->fb_id)
        return -1;
    display_kms_service();
    for (uint32_t i = 0; i < DISPLAY_MAX_CRTCS; i++) {
        if (g_crtcs[i].used && g_crtcs[i].enabled &&
            g_crtcs[i].fb_id == a->fb_id && g_crtcs[i].fb_px) {
            crtc = &g_crtcs[i];
            break;
        }
    }
    if (!crtc)
        return -1;
    if (display_resource_alias(pid, (void *)crtc->fb_px, crtc->fb_w,
                               crtc->fb_h, crtc->fb_pitch_px * 4u,
                               &a->handle) < 0)
        return -1;
    return 0;
}

/* ---- init -------------------------------------------------------------- */

int display_kms_init(void)
{
    memset(g_gpus, 0, sizeof(g_gpus));
    memset(g_conns, 0, sizeof(g_conns));
    memset(g_crtcs, 0, sizeof(g_crtcs));
    g_gpu_count = 0;
    g_conn_seq = 1;
    g_hotplug_pending = 0;
    g_last_scan_ms = 0;
    g_in_scan = 0;
    return 0;
}

void display_kms_scan_throttled(void)
{
    uint32_t now_ms = (uint32_t)(time_mono_nsec_now() / 1000000ull);

    if (g_last_scan_ms && now_ms - g_last_scan_ms < 1000u)
        return;
    display_kms_scan("poll");
    (void)display_controller_sink_reselect();
}

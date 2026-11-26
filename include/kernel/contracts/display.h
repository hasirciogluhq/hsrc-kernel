#ifndef KERNEL_CONTRACTS_DISPLAY_H
#define KERNEL_CONTRACTS_DISPLAY_H

#include <kernel/types.h>

/*
 * DisplayController — kernel builtin (not a module, like the allocator).
 *
 * Object model (KMS-style, one level simpler than Linux DRM):
 *
 *   framebuffer (fb_id)      memory the client rendered into
 *        -> plane            one primary plane per CRTC (cursor/overlay later)
 *        -> CRTC             timing generator: clocks out one mode
 *        -> connector        physical port; modes come from EDID or the KMD
 *        -> GPU driver (KMD) hardware: set_mode / flip / submit
 *
 * Policy lives here: connector selection, mode validation, atomic commit,
 * hotplug handling, fences, and the framebuffer id namespace. Mechanism
 * lives in the GPU drivers (see <kernel/contracts/display_kmd.h>).
 *
 * Userspace never sees a kernel address: it gets fb_id / connector_id /
 * crtc_id / fence_id and asks for a mapping explicitly.
 */

#define DISPLAY_CONTROLLER_NAME     "DisplayController"
#define DISPLAY_CONTROLLER_VERSION  "2.0"

#define DISPLAY_CONNECTOR_NAME_MAX 16
#define DISPLAY_MAX_CONNECTORS     16
#define DISPLAY_MAX_CRTCS          8
#define DISPLAY_MAX_TIMINGS        32
#define DISPLAY_EDID_MAX           256

/* ---- Video timing (EDID / KMD) ---------------------------------------- */

#define DISPLAY_TIMING_PHSYNC     (1u << 0)
#define DISPLAY_TIMING_NHSYNC     (1u << 1)
#define DISPLAY_TIMING_PVSYNC     (1u << 2)
#define DISPLAY_TIMING_NVSYNC     (1u << 3)
#define DISPLAY_TIMING_INTERLACE  (1u << 4)
#define DISPLAY_TIMING_PREFERRED  (1u << 5)
#define DISPLAY_TIMING_FROM_EDID  (1u << 6)

typedef struct display_timing {
    uint32_t clock_khz;   /* pixel clock */
    uint32_t hactive;
    uint32_t hfront;
    uint32_t hsync;
    uint32_t hback;
    uint32_t vactive;
    uint32_t vfront;
    uint32_t vsync;
    uint32_t vback;
    uint32_t flags;       /* DISPLAY_TIMING_* */
} display_timing_t;

static inline uint32_t display_timing_htotal(const display_timing_t *t)
{
    return t ? t->hactive + t->hfront + t->hsync + t->hback : 0;
}

static inline uint32_t display_timing_vtotal(const display_timing_t *t)
{
    return t ? t->vactive + t->vfront + t->vsync + t->vback : 0;
}

/* Standard timing for a resolution (VESA DMT table + CVT-RB fallback). */
int display_timing_dmt(uint32_t width, uint32_t height, display_timing_t *out);

/* Refresh rate in milli-Hz (60000 = 60.000 Hz). 0 when clock is unknown. */
static inline uint32_t display_timing_refresh_mhz(const display_timing_t *t)
{
    uint32_t ht, vt;
    if (!t || t->clock_khz == 0)
        return 0;
    ht = display_timing_htotal(t);
    vt = display_timing_vtotal(t);
    if (!ht || !vt)
        return 0;
    /* 64-bit: clock_khz * 1e6 overflows 32 bits for any real mode. */
    return (uint32_t)(((uint64_t)t->clock_khz * 1000000ull) /
                      ((uint64_t)ht * (uint64_t)vt));
}

/* ---- Connector / CRTC state ------------------------------------------- */

typedef enum display_connector_type {
    DISPLAY_CONNECTOR_UNKNOWN = 0,
    DISPLAY_CONNECTOR_VGA,
    DISPLAY_CONNECTOR_DVI,
    DISPLAY_CONNECTOR_HDMI,
    DISPLAY_CONNECTOR_DISPLAYPORT,
    DISPLAY_CONNECTOR_EDP,
    DISPLAY_CONNECTOR_VIRTUAL
} display_connector_type_t;

typedef struct display_connector_info {
    uint32_t connector_id;   /* 0 = no such connector */
    uint32_t gpu_id;
    uint32_t port_index;
    char     name[DISPLAY_CONNECTOR_NAME_MAX];
    display_connector_type_t type;
    uint32_t connected;
    uint32_t mode_count;
    uint32_t crtc_id;        /* bound CRTC, 0 = none */
    uint32_t fb_id;          /* current scanout framebuffer, 0 = dark */
    uint32_t mm_width;
    uint32_t mm_height;
    uint32_t edid_len;
} display_connector_info_t;

typedef struct display_crtc_info {
    uint32_t crtc_id;
    uint32_t gpu_id;
    uint32_t index;          /* CRTC index inside the GPU */
    uint32_t enabled;
    uint32_t connector_id;
    uint32_t fb_id;
    display_timing_t timing;
} display_crtc_info_t;

/* ---- Sink (where the finished frame is presented) --------------------- */

typedef enum display_sink_kind {
    DISPLAY_SINK_NONE = 0,
    DISPLAY_SINK_BOOT_FB,   /* linear framebuffer handed over at boot */
    DISPLAY_SINK_CRTC       /* primary plane of an enabled CRTC */
} display_sink_kind_t;

typedef struct display_sink_info {
    display_sink_kind_t kind;
    const char         *name;
    uint32_t            connector_id;
    uint32_t            crtc_id;
    uint32_t            width;
    uint32_t            height;
    uint32_t            refresh_mhz;
    uint32_t            pitch;
    uint32_t            connected;
} display_sink_info_t;

/* ---- API slot published to the kernel core (SYS_DISP_CALL) ------------- */

typedef struct display_controller_api {
    long (*call)(uint32_t op, void *arg, uint32_t owner_pid);
    void (*cleanup_pid)(uint32_t pid);
} display_controller_api_t;

void                            display_controller_api_register(
                                    const display_controller_api_t *api);
const display_controller_api_t *display_controller_api_get(void);
int                             display_controller_ready(void);

/* Builtin runtime entry: reset objects, publish the API, scan connectors. */
int display_controller_init(void);

/* ---- connectors / modes ----------------------------------------------- */

int  display_controller_connector_count(void);
int  display_controller_connector_get(uint32_t index,
                                      display_connector_info_t *out);
const display_connector_info_t *display_controller_connector_find(
                                      uint32_t connector_id);
int  display_controller_connector_modes(uint32_t connector_id,
                                        display_timing_t *out, uint32_t max);

/* ---- boot framebuffer sink (before any driver exists) ------------------ */

int display_controller_boot_sink(const void *fb, uint32_t width, uint32_t height,
                                 uint32_t pitch, uint32_t bpp);

/* ---- sink -------------------------------------------------------------- */

int                 display_controller_sink_reselect(void);
display_sink_kind_t display_controller_sink(display_sink_info_t *out);

/* Present a finished frame through the active sink (scanout path). */
long display_controller_present(const uint32_t *src, uint32_t width,
                                uint32_t height, uint32_t stride_px,
                                uint32_t x, uint32_t y, uint32_t w,
                                uint32_t h);

/* ---- hotplug / deferred work ------------------------------------------ */

/* Deferred work: hotplug rescans, pending atomic commits, fence progress.
 * Called from the timer path; never blocks. */
void display_controller_tick(void);

/* Boot dump: every known screen/connector/CRTC (boot FB included). */
void display_controller_boot_log(void);

/* Fill the screen with one colour through the active sink (no GUI boot). */
void display_console_hold(uint32_t argb);

#endif /* KERNEL_CONTRACTS_DISPLAY_H */

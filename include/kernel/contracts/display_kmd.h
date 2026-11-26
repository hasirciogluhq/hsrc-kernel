#ifndef KERNEL_CONTRACTS_DISPLAY_KMD_H
#define KERNEL_CONTRACTS_DISPLAY_KMD_H

#include <kernel/contracts/display.h>
#include <kernel/types.h>

/*
 * GPU kernel driver (KMD) contract.
 *
 * A GPU driver is a DRIVER: it lives as its own module, owns its hardware
 * (PCI, MMIO, IRQ, VRAM, connectors) and registers itself with the
 * DisplayController here. The DisplayController owns policy and objects
 * (connectors, CRTCs, planes, framebuffers, fences); it never touches
 * hardware registers.
 *
 * Upcalls   (driver -> controller): registration, connector/hotplug state,
 *                                   IRQ events.
 * Downcalls (controller -> driver): probe_port, read_edid, set_mode, flip,
 *                                   submit — pure mechanism.
 */

#define GPU_DRIVER_NAME_MAX 24

/* Registration priority: higher wins when several GPUs are present. */
#define GPU_PRIO_BGA     10
#define GPU_PRIO_VIRTIO  20
#define GPU_PRIO_DGPU    40

/* Static capabilities (reported once at registration). */
#define GPU_CAP_SCANOUT       (1u << 0) /* has a display engine */
#define GPU_CAP_PRESENT_RECT  (1u << 1) /* partial flip supported */
#define GPU_CAP_SUBMIT        (1u << 2) /* accepts command streams */
#define GPU_CAP_HW_SUBMIT     (1u << 3) /* 3D engine / real accel */
#define GPU_CAP_EDID          (1u << 4) /* can read EDID/DDC */
#define GPU_CAP_HOTPLUG_IRQ   (1u << 5) /* raises hotplug interrupts */
#define GPU_CAP_VRAM          (1u << 6) /* dedicated video memory */

/* Modes a port's hardware can scan: capability, never timing math. */
#define GPU_MODE_NATIVE   (1u << 0) /* hardware/host native, controller prefers */

typedef struct gpu_mode_desc {
    uint32_t width;
    uint32_t height;
    uint32_t flags; /* GPU_MODE_* */
} gpu_mode_desc_t;

/* Execution engines (mirror of DISP_ENGINE_*, kernel side). */
#define GPU_ENGINE_3D       0
#define GPU_ENGINE_COPY     1
#define GPU_ENGINE_COMPUTE  2

#define GPU_MAX_CONTEXT_PRIO 15

/* Context = an isolated GPU execution state (Vulkan device+queue family). */
typedef struct gpu_context_desc {
    uint32_t engine;      /* GPU_ENGINE_* */
    uint32_t priority;    /* 0..GPU_MAX_CONTEXT_PRIO */
    char     name[16];
} gpu_context_desc_t;

/* IRQ event bits returned by irq_poll(). */
#define GPU_IRQ_HOTPLUG (1u << 0)
#define GPU_IRQ_VBLANK  (1u << 1)

typedef enum gpu_connector_type {
    GPU_CONNECTOR_UNKNOWN = 0,
    GPU_CONNECTOR_VGA,
    GPU_CONNECTOR_DVI,
    GPU_CONNECTOR_HDMI,
    GPU_CONNECTOR_DISPLAYPORT,
    GPU_CONNECTOR_EDP,
    GPU_CONNECTOR_VIRTUAL
} gpu_connector_type_t;

/* Per-port state the driver reports (no kernel pointers). */
typedef struct gpu_port_state {
    uint32_t connected;
    gpu_connector_type_t type;
    uint32_t edid_len;      /* 0 = no EDID on this port */
    uint32_t mm_width;      /* physical size, mm (EDID) */
    uint32_t mm_height;
    char     name[DISPLAY_CONNECTOR_NAME_MAX];
} gpu_port_state_t;

struct gpu_driver_ops;

typedef struct gpu_driver_ops {
    /* Identity (set by the driver before registration). */
    const char *name;
    uint32_t    gpu_id;          /* stable id, e.g. packed PCI bdf */

    /* --- static capabilities --- */
    int (*caps)(struct gpu_driver_ops *self, uint32_t *caps_out,
                uint32_t *vram_bytes);

    /* --- connectors ------------------------------------------------------ */
    int (*port_count)(struct gpu_driver_ops *self, uint32_t *count);
    int (*probe_port)(struct gpu_driver_ops *self, uint32_t port,
                      gpu_port_state_t *out);
    /* EDID block for a port; returns 0 and *len <= cap when present. */
    int (*read_edid)(struct gpu_driver_ops *self, uint32_t port, uint8_t *buf,
                     uint32_t cap, uint32_t *len);
    /*
     * Modes the driver's hardware supports on a port (VBE mode list, host
     * announced mode, firmware table). Used when EDID is absent.
     *
     * The driver reports *capability only* — size, optional refresh, and
     * whether the mode is the hardware/host native one. Deriving VESA/CVT
     * timing (porches, pixel clock) and picking a preferred mode is controller
     * policy, not hardware knowledge.
     */
    int (*port_modes)(struct gpu_driver_ops *self, uint32_t port,
                      gpu_mode_desc_t *out, uint32_t max, uint32_t *count);

    /* --- display engine -------------------------------------------------- */
    /* Program CRTC timing. Returns 0 when the timing is now live. */
    int (*set_mode)(struct gpu_driver_ops *self, uint32_t crtc,
                    const display_timing_t *timing);
    /*
     * Scan out `src` (RGBA8, stride_px) on `crtc`. May be called from
     * process context only. Returns a driver fence token (>0) or 0 when
     * the flip completed synchronously.
     */
    int (*flip)(struct gpu_driver_ops *self, uint32_t crtc,
                const uint32_t *src, uint32_t width, uint32_t height,
                uint32_t stride_px, uint32_t x, uint32_t y, uint32_t w,
                uint32_t h, uint32_t *fence_token);
    /*
     * Contexts. A driver without real 3D engines may leave these NULL; the
     * controller then tracks a single implicit context and every submit runs
     * on the driver's default queue (2D scanout class hardware).
     */
    int (*create_context)(struct gpu_driver_ops *self,
                          const gpu_context_desc_t *desc, uint32_t *ctx_out);
    int (*destroy_context)(struct gpu_driver_ops *self, uint32_t ctx);

    /* Submit a gpu_cmd_* stream on a context. Returns fence token or 0. */
    int (*submit)(struct gpu_driver_ops *self, uint32_t ctx, const void *cmds,
                  uint32_t size, uint32_t *fence_token);

    /* --- interrupt bottom half (IRQ-safe, no allocation, no locks) -------- */
    /* Return GPU_IRQ_* bits; the controller defers real work to a work item. */
    uint32_t (*irq_poll)(struct gpu_driver_ops *self);

    /* Optional driver-private state. */
    void *priv;
} gpu_driver_ops_t;

/* Registration (driver side, from kmod_init). */
int                display_controller_gpu_register(gpu_driver_ops_t *drv,
                                                   int priority);
void               display_controller_gpu_unregister(gpu_driver_ops_t *drv);
gpu_driver_ops_t  *display_controller_gpu_active(void);
int                display_controller_gpu_count(void);
gpu_driver_ops_t  *display_controller_gpu_at(int index);
void               display_controller_gpu_irq(uint32_t irq_bits);

#endif /* KERNEL_CONTRACTS_DISPLAY_KMD_H */

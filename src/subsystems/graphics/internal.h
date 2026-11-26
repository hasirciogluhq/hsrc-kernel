#ifndef KERNEL_DISPLAY_INTERNAL_H
#define KERNEL_DISPLAY_INTERNAL_H

#include <kernel/contracts/display.h>
#include <kernel/contracts/display_kmd.h>
#include <kernel/types.h>
#include <user/disp.h>

/*
 * DisplayController internals — the seam between the four parts:
 *
 *   display.c   core: API slot, sinks, present, tick, boot dump
 *   kms.c       object model: GPU drivers, connectors, CRTCs, atomic commit
 *   resource.c  handles: buffers/textures/RT/fences/tokens + command stream
 *   edid.c      EDID/CEA parsing into display_timing_t
 */

/* ---- display.c / resource.c ------------------------------------------- */

/* Reset the resource tables (buffers, textures, RTs, fences, tokens). */
void display_resource_init(void);

/* SYS_DISP_CALL dispatch + per-process cleanup (resource.c). */
long display_controller_call(uint32_t op, void *arg, uint32_t owner_pid);
void display_controller_cleanup_pid(uint32_t pid);

/* Active driver of a CRTC: who to flip through. */
gpu_driver_ops_t *display_kms_crtc_driver(uint32_t crtc_id,
                                          uint32_t *crtc_index);

/* ---- resource.c -> core/kms ------------------------------------------- */

/* Pixels behind a handle (texture, render target or COLOR buffer). */
const uint32_t *display_resource_pixels(uint32_t handle, uint32_t pid,
                                        uint32_t *w, uint32_t *h,
                                        uint32_t *stride_px);

/* External view: alias kernel scanout memory as an RGBA8 texture handle. */
int display_resource_alias(uint32_t pid, void *mem, uint32_t width,
                           uint32_t height, uint32_t stride_bytes,
                           uint32_t *handle_out);

/* ---- core (display.c) -------------------------------------------------- */

/* DISP_OP_INFO body; lives with the sink because geometry comes from there. */
int display_controller_op_info(disp_info *out);

/* Current sink geometry (0 when no sink). */
int display_controller_sink_mode(uint32_t *w, uint32_t *h, uint32_t *pitch,
                                 uint32_t *refresh_mhz, uint32_t *bpp);

/* Submit resolved gpu_cmd_* packets to the active GPU driver (kms.c). */
int display_gpu_submit(const void *cmds, uint32_t size, uint32_t *fence_out);

/* Same, on a specific driver context (3D queue path). */
int display_gpu_submit_ctx(uint32_t gpu_id, uint32_t drv_ctx, const void *cmds,
                           uint32_t size, uint32_t *fence_out);

/* ---- kms.c ------------------------------------------------------------- */

int  display_kms_init(void);

/* Re-probe every GPU driver's ports; safe in process context only. */
void display_kms_scan(const char *why);

/* IRQ bottom half (safe in interrupt context): record events only. */
void display_kms_irq(uint32_t irq_bits);

/* Drain pending hotplug work. Process context only (may call drivers). */
void display_kms_service(void);

/* Atomic commit implementation (mode set + flip). */
long display_kms_commit(disp_commit *c, uint32_t pid);

int  display_kms_connector_count(void);
int  display_kms_connector_get(uint32_t index, display_connector_info_t *out);
const display_connector_info_t *display_kms_connector_find(uint32_t id);
int  display_kms_connector_modes(uint32_t id, display_timing_t *out,
                                 uint32_t max);
int  display_kms_crtc_count(void);
int  display_kms_crtc_get(uint32_t index, display_crtc_info_t *out);
void display_kms_scan_throttled(void);

/* Boot bring-up: program the preferred mode when no CRTC is scanning out. */
int display_kms_auto_enable(void);

/* The live scanout: connector of the active CRTC and its framebuffer. */
int display_kms_active_scanout(uint32_t *connector_id, uint32_t *crtc_id,
                               const uint32_t **fb, uint32_t *w, uint32_t *h,
                               uint32_t *pitch_px, uint32_t *refresh_mhz);

/* Userspace-facing op bodies (kms.c). */
long display_controller_op_connector(disp_connector_query *q);
long display_controller_op_modes(disp_mode_query *q);
long display_controller_op_commit(disp_commit *c, uint32_t pid);
long display_controller_op_fb_open(disp_fb_open *a, uint32_t pid);
long display_controller_op_bundle_bind(disp_bundle_bind *a, uint32_t pid);

/* ---- edid.c ------------------------------------------------------------ */

int display_edid_parse(const uint8_t *edid, uint32_t len,
                       display_timing_t *out, uint32_t max, uint32_t *count,
                       uint32_t *mm_width, uint32_t *mm_height);

#endif /* KERNEL_DISPLAY_INTERNAL_H */

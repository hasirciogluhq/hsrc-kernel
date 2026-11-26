#ifndef KERNEL_TYPES_DISPLAY_H
#define KERNEL_TYPES_DISPLAY_H

#include <kernel/types.h>

/*
 * Display data types (modes and rectangles). Pure data, no API.
 *
 * The display contracts live in <kernel/contracts/>:
 *   display.h       DisplayController objects + userspace-facing API
 *   display_kmd.h   GPU kernel driver (KMD) contract
 *   display_cmd.h   resolved command IR between the controller and a KMD
 */

typedef struct display_mode {
    uint8_t *addr;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t bytes_per_pixel;
} display_mode_t;

typedef struct display_rect {
    uint32_t x, y, w, h;
} display_rect_t;

#endif /* KERNEL_TYPES_DISPLAY_H */

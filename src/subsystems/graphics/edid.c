#include <kernel/contracts/display.h>
#include "internal.h"
#include <kernel/string.h>
#include <kernel/types.h>

/*
 * EDID 1.x base block + CEA-861 extension detailed timing parsing.
 *
 * Produces display_timing_t entries the mode-validation path can use:
 * pixel clock, sync offsets/pulses, blanking, interlace and polarities are
 * all real; the preferred (native) timing is flagged.
 */

#define EDID_BASE_LEN      128
#define EDID_DTD_LEN       18
#define EDID_DTD_COUNT     4
#define EDID_DTD_OFF       54
#define EDID_MAGIC0        0x00
#define EDID_MAGIC1        0xFF

#define EDID_MAX_HACTIVE   8192
#define EDID_MAX_VACTIVE   8192

static void timing_from_dtd(const uint8_t *d, display_timing_t *t)
{
    uint32_t hblank, vblank, hoff, hpulse, voff, vpulse;

    memset(t, 0, sizeof(*t));
    t->clock_khz = ((uint32_t)d[1] << 8 | d[0]) * 10u;
    if (t->clock_khz == 0)
        return;

    t->hactive = (uint32_t)d[2] | ((uint32_t)(d[4] & 0xF0) << 4);
    hblank = (uint32_t)d[3] | ((uint32_t)(d[4] & 0x0F) << 8);
    t->vactive = (uint32_t)d[5] | ((uint32_t)(d[7] & 0xF0) << 4);
    vblank = (uint32_t)d[6] | ((uint32_t)(d[7] & 0x0F) << 8);

    hoff = (uint32_t)d[8] | ((uint32_t)(d[11] & 0xC0) << 2);
    hpulse = (uint32_t)d[9] | ((uint32_t)(d[11] & 0x30) << 4);
    voff = ((uint32_t)d[10] >> 4) | ((uint32_t)(d[11] & 0x0C) << 2);
    vpulse = ((uint32_t)d[10] & 0x0F) | ((uint32_t)(d[11] & 0x03) << 4);

    t->hfront = hoff;
    t->hsync = hpulse;
    t->hback = (hblank > hoff + hpulse) ? hblank - hoff - hpulse : 0;
    t->vfront = voff;
    t->vsync = vpulse;
    t->vback = (vblank > voff + vpulse) ? vblank - voff - vpulse : 0;

    if (d[17] & 0x80)
        t->flags |= DISPLAY_TIMING_INTERLACE;
    switch ((d[17] >> 1) & 0x3) {
    case 0x1:
        t->flags |= DISPLAY_TIMING_PHSYNC | DISPLAY_TIMING_PVSYNC;
        break;
    case 0x2:
        t->flags |= DISPLAY_TIMING_NHSYNC | DISPLAY_TIMING_NVSYNC;
        break;
    case 0x3:
        t->flags |= DISPLAY_TIMING_PHSYNC | DISPLAY_TIMING_NVSYNC;
        break;
    default:
        break;
    }

    if (!t->hactive || !t->vactive || t->hactive > EDID_MAX_HACTIVE ||
        t->vactive > EDID_MAX_VACTIVE) {
        t->clock_khz = 0; /* reject bogus descriptor */
    }
}

static int timing_dup(const display_timing_t *list, uint32_t n,
                      const display_timing_t *t)
{
    for (uint32_t i = 0; i < n; i++) {
        if (list[i].hactive == t->hactive && list[i].vactive == t->vactive &&
            display_timing_refresh_mhz(&list[i]) ==
                display_timing_refresh_mhz(t))
            return 1;
    }
    return 0;
}

static uint32_t add_timing(display_timing_t *out, uint32_t max, uint32_t n,
                           const display_timing_t *t, uint32_t from_edid)
{
    display_timing_t copy = *t;

    if (!copy.clock_khz || !copy.hactive || !copy.vactive)
        return n;
    if (timing_dup(out, n, &copy))
        return n;
    if (n >= max)
        return n;
    if (from_edid)
        copy.flags |= DISPLAY_TIMING_FROM_EDID;
    out[n] = copy;
    return n + 1;
}

int display_edid_parse(const uint8_t *edid, uint32_t len,
                       display_timing_t *out, uint32_t max, uint32_t *count,
                       uint32_t *mm_width, uint32_t *mm_height)
{
    uint32_t n = 0;
    uint32_t i;

    if (!edid || len < EDID_BASE_LEN || !out || !max)
        return -1;
    if (edid[0] != EDID_MAGIC0 || edid[1] != EDID_MAGIC1 ||
        edid[2] != EDID_MAGIC1 || edid[3] != EDID_MAGIC1 ||
        edid[4] != EDID_MAGIC1 || edid[5] != EDID_MAGIC1 ||
        edid[6] != EDID_MAGIC1 || edid[7] != EDID_MAGIC0)
        return -1;

    if (mm_width)
        *mm_width = (uint32_t)edid[21] * 10u;
    if (mm_height)
        *mm_height = (uint32_t)edid[22] * 10u;

    /* Base block detailed timing descriptors. */
    for (i = 0; i < EDID_DTD_COUNT; i++) {
        const uint8_t *d = edid + EDID_DTD_OFF + i * EDID_DTD_LEN;
        display_timing_t t;

        if (d[0] == 0 && d[1] == 0)
            continue; /* monitor descriptor, not a timing */
        timing_from_dtd(d, &t);
        if (i == 0 && t.clock_khz)
            t.flags |= DISPLAY_TIMING_PREFERRED;
        n = add_timing(out, max, n, &t, 1);
    }

    /* CEA-861 extension: more DTDs after the data block collection. */
    for (i = EDID_BASE_LEN; i + 4 <= len; i += EDID_BASE_LEN) {
        const uint8_t *ext = edid + i;
        uint32_t dtd_off;

        if (ext[0] != 0x02)
            break; /* not a CEA extension */
        dtd_off = 4u + (uint32_t)ext[2];
        if (dtd_off + EDID_DTD_LEN > EDID_BASE_LEN)
            break;
        for (uint32_t k = dtd_off; k + EDID_DTD_LEN <= EDID_BASE_LEN;
             k += EDID_DTD_LEN) {
            const uint8_t *d = ext + k;
            display_timing_t t;

            if (d[0] == 0 && d[1] == 0)
                break; /* padding / terminator */
            timing_from_dtd(d, &t);
            n = add_timing(out, max, n, &t, 1);
        }
    }

    if (count)
        *count = n;
    return n ? 0 : -1;
}

/* ---- standard timings (VESA DMT / CEA), for drivers without EDID -------- */

typedef struct dmt_entry {
    uint32_t hactive, vactive;
    uint32_t clock_khz;
    uint16_t hfront, hsync, hback;
    uint16_t vfront, vsync, vback;
} dmt_entry_t;

static const dmt_entry_t g_dmt[] = {
    { 640,  480,  25175, 16,  96,  48,  10, 2,  33 },
    { 800,  600,  40000, 40, 128,  88,   1, 4,  23 },
    { 1024, 768,  65000, 24, 136, 160,   3, 6,  29 },
    { 1280, 720,  74250, 110, 40, 220,   5, 5,  20 },
    { 1280, 1024, 108000, 48, 112, 248,  1, 3,  38 },
    { 1600, 900,  108000, 24,  80,  96,   1, 3,  96 },
    { 1920, 1080, 148500, 88,  44, 148,   4, 5,  36 },
    { 2560, 1440, 241500,  8,  32,  40,   1, 5,  33 },
};

int display_timing_dmt(uint32_t width, uint32_t height, display_timing_t *out)
{
    const dmt_entry_t *e = NULL;

    if (!out || !width || !height)
        return -1;
    for (uint32_t i = 0; i < sizeof(g_dmt) / sizeof(g_dmt[0]); i++) {
        if (g_dmt[i].hactive == width && g_dmt[i].vactive == height) {
            e = &g_dmt[i];
            break;
        }
    }
    memset(out, 0, sizeof(*out));
    if (!e) {
        /* Unknown size: derive a CVT-reduced-blanking style timing. */
        out->hactive = width;
        out->vactive = height;
        out->hfront = 24;
        out->hsync = 32;
        out->hback = 40;
        out->vfront = 1;
        out->vsync = 5;
        out->vback = 33;
        out->clock_khz = (width + 96u) * (height + 39u) * 60u / 1000u;
        out->flags = DISPLAY_TIMING_PHSYNC | DISPLAY_TIMING_NVSYNC;
        return out->clock_khz ? 0 : -1;
    }

    out->hactive = e->hactive;
    out->vactive = e->vactive;
    out->clock_khz = e->clock_khz;
    out->hfront = e->hfront;
    out->hsync = e->hsync;
    out->hback = e->hback;
    out->vfront = e->vfront;
    out->vsync = e->vsync;
    out->vback = e->vback;
    out->flags = DISPLAY_TIMING_PHSYNC | DISPLAY_TIMING_NVSYNC;
    return 0;
}

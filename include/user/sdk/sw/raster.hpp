#pragma once

#include <kernel/types.h>

/* Shared userspace software raster core (see docs/graphics-3d-plan.md). */

/*
 * Software rasterizer core (userspace).
 *
 * This is the CPU path of the graphics stack:
 *
 *   app → rasterizer (this) → window manager (compositor) → display driver
 *
 * It owns a plain RGBA8 surface, clips geometry, rasterizes triangles with a
 * depth buffer, alpha-blends and fills rectangles. It never talks to a GPU:
 * the finished surface is handed to the compositor through the surface bus
 * (name → token), exactly like a GPU-rendered surface.
 */

namespace sw {

struct Rect {
    int x, y, w, h;

    bool empty() const { return w <= 0 || h <= 0; }
    Rect intersect(const Rect &o) const;
};

struct Surface {
    uint32_t *px;
    int       width;
    int       height;
    int       stride_px;
};

struct Vertex {
    float    x, y, z;   /* window space, z in [0,1] */
    float    u, v;      /* texture coords */
    uint32_t color;     /* ARGB */
};

/* Maximum surface the rasterizer core accepts (depth buffer is static). */
#define SW_MAX_WIDTH  800
#define SW_MAX_HEIGHT 600

class Rasterizer {
public:
    bool   bind(const Surface &s);
    void   set_clip(int x, int y, int w, int h);
    Rect   clip() const { return clip_; }
    void   clear(uint32_t argb);
    void   fill_rect(int x, int y, int w, int h, uint32_t argb);
    /* Premultiplied-not; straight alpha src-over. */
    void   blend_px(int x, int y, uint32_t argb);
    /* Triangle with per-vertex colour / uv / z, clipped to the clip rect. */
    void   draw_tri(const Vertex &a, const Vertex &b, const Vertex &c,
                    const Surface *tex = nullptr, bool depth_write = true);
    void   reset_stats();
    uint32_t triangles() const { return tris_; }
    uint32_t pixels() const { return px_drawn_; }

private:
    void   tri_scan(const Vertex &a, const Vertex &b, const Vertex &c,
                    const Surface *tex, bool depth_write);
    bool   in_bounds(int x, int y) const;

    Surface  s_{};
    Rect     clip_{};
    float    zbuf_[SW_MAX_WIDTH * SW_MAX_HEIGHT];
    uint32_t tris_ = 0;
    uint32_t px_drawn_ = 0;
};

uint32_t argb_blend(uint32_t dst, uint32_t src);

} /* namespace sw */

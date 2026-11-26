#include <user/sdk/sw/raster.hpp>

#include <kernel/string.h>

namespace sw {

Rect Rect::intersect(const Rect &o) const
{
    int x0 = x > o.x ? x : o.x;
    int y0 = y > o.y ? y : o.y;
    int x1 = (x + w) < (o.x + o.w) ? (x + w) : (o.x + o.w);
    int y1 = (y + h) < (o.y + o.h) ? (y + h) : (o.y + o.h);
    Rect r;
    r.x = x0;
    r.y = y0;
    r.w = x1 - x0;
    r.h = y1 - y0;
    if (r.w < 0)
        r.w = 0;
    if (r.h < 0)
        r.h = 0;
    return r;
}

uint32_t argb_blend(uint32_t dst, uint32_t src)
{
    uint32_t sa = src >> 24;
    if (sa == 255)
        return src;
    if (sa == 0)
        return dst;

    uint32_t ia = 255u - sa;
    uint32_t sr = (src >> 16) & 0xFFu, sg = (src >> 8) & 0xFFu, sb = src & 0xFFu;
    uint32_t dr = (dst >> 16) & 0xFFu, dg = (dst >> 8) & 0xFFu, db = dst & 0xFFu;

    uint32_t r = (sr * sa + dr * ia) / 255u;
    uint32_t g = (sg * sa + dg * ia) / 255u;
    uint32_t b = (sb * sa + db * ia) / 255u;
    uint32_t a = sa + (dst >> 24) * ia / 255u;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

bool Rasterizer::in_bounds(int x, int y) const
{
    return x >= clip_.x && y >= clip_.y && x < clip_.x + clip_.w &&
           y < clip_.y + clip_.h;
}

bool Rasterizer::bind(const Surface &s)
{
    if (!s.px || s.width <= 0 || s.height <= 0)
        return false;
    if (s.width > SW_MAX_WIDTH || s.height > SW_MAX_HEIGHT)
        return false;
    s_ = s;
    clip_.x = 0;
    clip_.y = 0;
    clip_.w = s.width;
    clip_.h = s.height;
    for (int i = 0; i < s.width * s.height; i++)
        zbuf_[i] = 1.0f;
    return true;
}

void Rasterizer::set_clip(int x, int y, int w, int h)
{
    Rect r;
    r.x = x;
    r.y = y;
    r.w = w;
    r.h = h;
    Rect screen;
    screen.x = 0;
    screen.y = 0;
    screen.w = s_.width;
    screen.h = s_.height;
    clip_ = r.intersect(screen);
}

void Rasterizer::clear(uint32_t argb)
{
    for (int y = clip_.y; y < clip_.y + clip_.h; y++) {
        uint32_t *row = s_.px + (size_t)y * s_.stride_px + clip_.x;
        for (int x = 0; x < clip_.w; x++)
            row[x] = argb;
    }
    for (int y = 0; y < s_.height; y++)
        for (int x = 0; x < s_.width; x++)
            zbuf_[(size_t)y * s_.width + x] = 1.0f;
}

void Rasterizer::blend_px(int x, int y, uint32_t argb)
{
    if (!in_bounds(x, y))
        return;
    uint32_t *p = s_.px + (size_t)y * s_.stride_px + x;
    *p = argb_blend(*p, argb);
    px_drawn_++;
}

void Rasterizer::fill_rect(int x, int y, int w, int h, uint32_t argb)
{
    Rect r;
    r.x = x;
    r.y = y;
    r.w = w;
    r.h = h;
    r = r.intersect(clip_);
    for (int yy = r.y; yy < r.y + r.h; yy++)
        for (int xx = r.x; xx < r.x + r.w; xx++)
            blend_px(xx, yy, argb);
}

void Rasterizer::reset_stats()
{
    tris_ = 0;
    px_drawn_ = 0;
}

/*
 * Clip a triangle against the clip rectangle (4 half-planes) and rasterize
 * the resulting polygon as a fan. This keeps every scanline inside bounds
 * without per-pixel reject branches.
 */
void Rasterizer::draw_tri(const Vertex &a, const Vertex &b, const Vertex &c,
                          const Surface *tex, bool depth_write)
{
    Vertex poly[8];
    Vertex out[8];
    int n = 3;

    poly[0] = a;
    poly[1] = b;
    poly[2] = c;

    struct Plane {
        float nx, ny, d; /* nx*x + ny*y >= d keeps the vertex */
    };
    const Plane planes[4] = {
        { 1.0f, 0.0f, (float)clip_.x },
        { -1.0f, 0.0f, (float)-(clip_.x + clip_.w) },
        { 0.0f, 1.0f, (float)clip_.y },
        { 0.0f, -1.0f, (float)-(clip_.y + clip_.h) },
    };

    for (int p = 0; p < 4; p++) {
        int m = 0;
        for (int i = 0; i < n; i++) {
            const Vertex &cur = poly[i];
            const Vertex &nxt = poly[(i + 1) % n];
            float dc = planes[p].nx * cur.x + planes[p].ny * cur.y - planes[p].d;
            float dn = planes[p].nx * nxt.x + planes[p].ny * nxt.y - planes[p].d;

            if (dc >= 0.0f)
                out[m++] = cur;
            if ((dc >= 0.0f) != (dn >= 0.0f)) {
                float t = dc / (dc - dn);
                Vertex v;
                v.x = cur.x + (nxt.x - cur.x) * t;
                v.y = cur.y + (nxt.y - cur.y) * t;
                v.z = cur.z + (nxt.z - cur.z) * t;
                v.u = cur.u + (nxt.u - cur.u) * t;
                v.v = cur.v + (nxt.v - cur.v) * t;
                v.color = cur.color; /* colour not interpolated through clip */
                out[m++] = v;
            }
            if (m >= 7)
                break;
        }
        n = m;
        for (int i = 0; i < n; i++)
            poly[i] = out[i];
        if (n < 3)
            return;
    }

    for (int i = 1; i + 1 < n; i++)
        tri_scan(poly[0], poly[i], poly[i + 1], tex, depth_write);
}

void Rasterizer::tri_scan(const Vertex &a, const Vertex &b, const Vertex &c,
                          const Surface *tex, bool depth_write)
{
    float area = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
    if (area > -0.0001f && area < 0.0001f)
        return;

    int minx = (int)(a.x < b.x ? (a.x < c.x ? a.x : c.x) : (b.x < c.x ? b.x : c.x));
    int maxx = (int)(a.x > b.x ? (a.x > c.x ? a.x : c.x) : (b.x > c.x ? b.x : c.x)) + 1;
    int miny = (int)(a.y < b.y ? (a.y < c.y ? a.y : c.y) : (b.y < c.y ? b.y : c.y));
    int maxy = (int)(a.y > b.y ? (a.y > c.y ? a.y : c.y) : (b.y > c.y ? b.y : c.y)) + 1;

    if (minx < clip_.x)
        minx = clip_.x;
    if (miny < clip_.y)
        miny = clip_.y;
    if (maxx > clip_.x + clip_.w)
        maxx = clip_.x + clip_.w;
    if (maxy > clip_.y + clip_.h)
        maxy = clip_.y + clip_.h;

    float inv = 1.0f / area;
    tris_++;

    for (int y = miny; y < maxy; y++) {
        float py = (float)y + 0.5f;
        for (int x = minx; x < maxx; x++) {
            float px = (float)x + 0.5f;
            float w0 = ((b.x - px) * (c.y - py) - (c.x - px) * (b.y - py)) * inv;
            float w1 = ((c.x - px) * (a.y - py) - (a.x - px) * (c.y - py)) * inv;
            float w2 = ((a.x - px) * (b.y - py) - (b.x - px) * (a.y - py)) * inv;
            if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f)
                continue;

            float z = w0 * a.z + w1 * b.z + w2 * c.z;
            size_t zi = (size_t)y * s_.width + x;
            if (z < 0.0f || z > 1.0f)
                continue;
            if (z >= zbuf_[zi])
                continue;
            if (depth_write)
                zbuf_[zi] = z;

            uint32_t color = a.color;
            if (tex && tex->px) {
                float u = w0 * a.u + w1 * b.u + w2 * c.u;
                float v = w0 * a.v + w1 * b.v + w2 * c.v;
                int tx = (int)(u * (float)tex->width);
                int ty = (int)(v * (float)tex->height);
                if (tx < 0)
                    tx = 0;
                if (ty < 0)
                    ty = 0;
                if (tx >= tex->width)
                    tx = tex->width - 1;
                if (ty >= tex->height)
                    ty = tex->height - 1;
                color = tex->px[(size_t)ty * tex->stride_px + tx];
            } else {
                /* gouraud-ish: blend the per-vertex colours by coverage */
                uint32_t ca = a.color, cb = b.color, cc = c.color;
                uint32_t r = (uint32_t)(w0 * ((ca >> 16) & 0xFF) + w1 * ((cb >> 16) & 0xFF) +
                                        w2 * ((cc >> 16) & 0xFF));
                uint32_t g = (uint32_t)(w0 * ((ca >> 8) & 0xFF) + w1 * ((cb >> 8) & 0xFF) +
                                        w2 * ((cc >> 8) & 0xFF));
                uint32_t bl = (uint32_t)(w0 * (ca & 0xFF) + w1 * (cb & 0xFF) +
                                         w2 * (cc & 0xFF));
                uint32_t al = (uint32_t)(w0 * (ca >> 24) + w1 * (cb >> 24) +
                                         w2 * (cc >> 24));
                color = (al << 24) | (r << 16) | (g << 8) | bl;
            }

            blend_px(x, y, color);
        }
    }
}

} /* namespace sw */

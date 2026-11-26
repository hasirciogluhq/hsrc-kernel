#include <user/sdk/sw/exec.hpp>

#include <kernel/string.h>
#include <user/disp.h>

namespace sw {

namespace {

struct State {
    Rasterizer        *rast;
    Surface            bound_tex;
    const disp_vertex *vb;
    uint32_t           vb_count;
    const uint32_t    *ib;
    uint32_t           ib_count;
    int                depth_write;
    ResolveFn          resolve;
    void              *ctx;
};

bool fetch(State &st, uint32_t handle, uint32_t kind, ResView &v)
{
    memset(&v, 0, sizeof(v));
    return st.resolve && st.resolve(st.ctx, handle, kind, &v) == 0 && v.ok;
}

void vertex_from(const disp_vertex &src, Vertex &dst)
{
    dst.x = src.x;
    dst.y = src.y;
    dst.z = src.z;
    dst.u = src.u;
    dst.v = src.v;
    dst.color = src.color;
}

} /* namespace */

ExecStats exec(const uint8_t *cmds, uint32_t len, const Surface &fallback,
               ResolveFn resolve, void *ctx, Rasterizer &rast)
{
    ExecStats stats;
    State st;
    const uint8_t *p = cmds;
    const uint8_t *end = cmds + len;

    Surface fb = fallback; /* mutable head for blits without a target slot */

    memset(&stats, 0, sizeof(stats));
    memset(&st, 0, sizeof(st));
    st.rast = &rast;
    st.depth_write = 1;
    st.resolve = resolve;
    st.ctx = ctx;

    rast.bind(fb);
    rast.set_clip(0, 0, fb.width, fb.height);
    rast.reset_stats();

    while (p + sizeof(disp_cmd_hdr) <= end) {
        const disp_cmd_hdr *h = (const disp_cmd_hdr *)p;
        uint32_t psz = h->size;

        if (psz < sizeof(disp_cmd_hdr) || (psz & 3u) || p + psz > end) {
            stats.rejected = 1;
            break;
        }
        stats.cmds++;

        switch (h->op) {
        case DISP_CMD_BIND_PIPELINE: {
            const disp_cmd_bind_pipeline *c = (const disp_cmd_bind_pipeline *)p;
            if (psz >= sizeof(*c)) {
                st.depth_write = c->depth_write ? 1 : 0;
            }
            break;
        }
        case DISP_CMD_BIND_VB:
        case DISP_CMD_BIND_IB: {
            const disp_cmd_bind_handle *c = (const disp_cmd_bind_handle *)p;
            ResView v;

            if (psz < sizeof(*c) || !fetch(st, c->handle, kResBuffer, v))
                break;
            if (h->op == DISP_CMD_BIND_VB) {
                st.vb = (const disp_vertex *)v.data;
                st.vb_count = v.bytes / (uint32_t)sizeof(disp_vertex);
            } else {
                st.ib = (const uint32_t *)v.data;
                st.ib_count = v.bytes / 4u;
            }
            break;
        }
        case DISP_CMD_BIND_TEX: {
            const disp_cmd_bind_tex *c = (const disp_cmd_bind_tex *)p;
            ResView v;

            if (psz < sizeof(*c) || !fetch(st, c->handle, kResTexture, v))
                break;
            st.bound_tex = v.view;
            break;
        }
        case DISP_CMD_BIND_RT: {
            const disp_cmd_bind_handle *c = (const disp_cmd_bind_handle *)p;
            ResView v;

            if (psz < sizeof(*c) || !fetch(st, c->handle, kResRt, v))
                break;
            if (v.view.px) {
                rast.bind(v.view);
                rast.set_clip(0, 0, v.view.width, v.view.height);
            }
            break;
        }
        case DISP_CMD_SET_SCISSOR: {
            const disp_cmd_set_scissor *c = (const disp_cmd_set_scissor *)p;
            if (psz >= sizeof(*c))
                rast.set_clip(c->x, c->y, c->w, c->h);
            break;
        }
        case DISP_CMD_SET_VIEWPORT:
        case DISP_CMD_SET_UNIFORM:
            /* v1 IR: producers emit window-space vertices and baked colours. */
            break;
        case DISP_CMD_CLEAR: {
            const disp_cmd_clear *c = (const disp_cmd_clear *)p;
            if (psz >= sizeof(*c))
                rast.clear(c->color_rgba);
            break;
        }
        case DISP_CMD_DRAW: {
            const disp_cmd_draw *c = (const disp_cmd_draw *)p;
            uint32_t last;

            if (psz < sizeof(*c) || !st.vb)
                break;
            last = c->first + c->count;
            if (last > st.vb_count)
                last = st.vb_count;
            for (uint32_t i = c->first; i + 2 < last; i += 3) {
                Vertex a, b, cc;
                vertex_from(st.vb[i], a);
                vertex_from(st.vb[i + 1], b);
                vertex_from(st.vb[i + 2], cc);
                rast.draw_tri(a, b, cc,
                              st.bound_tex.px ? &st.bound_tex : nullptr,
                              st.depth_write != 0);
            }
            break;
        }
        case DISP_CMD_DRAW_INDEXED: {
            const disp_cmd_draw_indexed *c = (const disp_cmd_draw_indexed *)p;
            uint32_t last;

            if (psz < sizeof(*c) || !st.vb || !st.ib)
                break;
            last = c->first_index + c->count;
            if (last > st.ib_count)
                last = st.ib_count;
            for (uint32_t i = c->first_index; i + 2 < last; i += 3) {
                uint32_t idx[3];
                Vertex v[3];
                int bad = 0;

                for (int k = 0; k < 3; k++) {
                    int32_t s = (int32_t)st.ib[i + (uint32_t)k] + c->base_vertex;
                    if (s < 0 || (uint32_t)s >= st.vb_count) {
                        bad = 1;
                        break;
                    }
                    idx[k] = (uint32_t)s;
                }
                if (bad)
                    continue;
                for (int k = 0; k < 3; k++)
                    vertex_from(st.vb[idx[k]], v[k]);
                rast.draw_tri(v[0], v[1], v[2],
                              st.bound_tex.px ? &st.bound_tex : nullptr,
                              st.depth_write != 0);
            }
            break;
        }
        case DISP_CMD_BLIT: {
            const disp_cmd_blit *c = (const disp_cmd_blit *)p;
            ResView srcv, dstv;
            Surface *src = nullptr;
            Surface *dst = nullptr;
            int sw_, sh_;

            if (psz < sizeof(*c))
                break;
            if (fetch(st, c->src_tex, kResTexture, srcv) && srcv.view.px)
                src = &srcv.view;
            if (fetch(st, c->dst_rt, kResRt, dstv) && dstv.view.px)
                dst = &dstv.view;
            if (!src)
                break;
            if (!dst)
                dst = &fb;

            sw_ = c->src_w > 0 ? c->src_w : src->width - c->src_x;
            sh_ = c->src_h > 0 ? c->src_h : src->height - c->src_y;
            if (sw_ > src->width - c->src_x)
                sw_ = src->width - c->src_x;
            if (sh_ > src->height - c->src_y)
                sh_ = src->height - c->src_y;

            for (int y = 0; y < sh_; y++) {
                int dy = c->dst_y + y;

                if (dy < 0 || dy >= dst->height)
                    continue;
                for (int x = 0; x < sw_; x++) {
                    int dx = c->dst_x + x;
                    size_t si, di;
                    uint32_t px;

                    if (dx < 0 || dx >= dst->width)
                        continue;
                    si = (size_t)(c->src_y + y) * (size_t)src->stride_px +
                         (size_t)(c->src_x + x);
                    di = (size_t)dy * (size_t)dst->stride_px + (size_t)dx;
                    px = src->px[si];
                    if (c->blend == 0)
                        dst->px[di] = px;
                    else if ((px >> 24) == 0xFFu)
                        dst->px[di] = px;
                    else if ((px >> 24) != 0u)
                        dst->px[di] = argb_blend(dst->px[di], px);
                }
            }
            break;
        }
        default:
            break;
        }
        p += psz;
    }

    stats.tris = rast.triangles();
    stats.pixels = rast.pixels();
    return stats;
}

} /* namespace sw */

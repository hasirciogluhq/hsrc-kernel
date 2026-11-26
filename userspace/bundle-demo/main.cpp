/*
 * bundle-demo — the producer half of the CPU 3D path.
 *
 *   this app: geometry + disp_cmd_* → render bundle → publish("bundle.0")
 *        → rasterizer (other process) resolves the tokens and draws with the
 *          CPU core into *this* app's render target
 *        → window manager composites the target's window surface
 *
 * It never draws a pixel itself: that is exactly the point.
 */

#include <kernel/string.h>
#include <kernel/syscall.h>
#include <user/disp.h>
#include <user/sdk/reed.hpp>
#include <user/sdk/syscall.hpp>
#include <user/sdk/wm.hpp>

namespace {

constexpr int kW = 320;
constexpr int kH = 320;
constexpr uint32_t kMaxVerts = 3 * 12; /* 12 triangles for a cube */
constexpr uint32_t kBundleCap = 16u * 1024u;

reed::Device      g_dev;
reed::Buffer      g_vb;
reed::Buffer      g_bundle;
reed::RenderTarget g_rt;
wm::Window        g_win;
disp_vertex      *g_verts;
uint8_t          *g_bundle_mem;
uint32_t          g_vb_token;
uint32_t          g_rt_token;
uint32_t          g_nverts;

float fsin(float a)
{
    const float kPi = 3.14159265f;
    while (a > kPi)
        a -= 2.0f * kPi;
    while (a < -kPi)
        a += 2.0f * kPi;
    float a2 = a * a;
    return a * (1.0f - (a2 / 6.0f) * (1.0f - (a2 / 20.0f) * (1.0f - a2 / 42.0f)));
}
float fcos(float a) { return fsin(a + 1.57079633f); }

/* 8 cube corners, 12 triangles, rotated and perspective-projected by hand. */
void build_cube(float t, int cx, int cy, float scale)
{
    static const int faces[12][3] = {
        {0, 1, 2}, {0, 2, 3}, {4, 6, 5}, {4, 7, 6}, {0, 4, 5}, {0, 5, 1},
        {1, 5, 6}, {1, 6, 2}, {2, 6, 7}, {2, 7, 3}, {3, 7, 4}, {3, 4, 0},
    };
    static const uint32_t face_color[6] = {
        0xFFE05555u, 0xFF55C46Bu, 0xFF4C7BF0u,
        0xFFE0A93Fu, 0xFFB05CE0u, 0xFF3FC6C6u,
    };
    float ca = fcos(t), sa = fsin(t);
    float cb = fcos(t * 0.7f), sb = fsin(t * 0.7f);
    float px[8], py[8], pz[8];

    for (int i = 0; i < 8; i++) {
        float x = (i & 1) ? 1.0f : -1.0f;
        float y = (i & 2) ? 1.0f : -1.0f;
        float z = (i & 4) ? 1.0f : -1.0f;

        /* Y then X rotation. */
        float x1 = x * ca + z * sa;
        float z1 = -x * sa + z * ca;
        float y1 = y * cb - z1 * sb;
        float z2 = y * sb + z1 * cb;

        float d = z2 + 3.2f;
        float inv = d > 0.2f ? 1.0f / d : 5.0f;
        px[i] = (float)cx + x1 * scale * inv;
        py[i] = (float)cy + y1 * scale * inv;
        pz[i] = (d - 2.0f) * 0.3f;
    }

    g_nverts = 0;
    for (int f = 0; f < 12; f++) {
        for (int k = 0; k < 3; k++) {
            int i = faces[f][k];
            disp_vertex *v = &g_verts[g_nverts++];
            memset(v, 0, sizeof(*v));
            v->x = px[i];
            v->y = py[i];
            v->z = pz[i] < 0.0f ? 0.0f : (pz[i] > 0.99f ? 0.99f : pz[i]);
            v->color = face_color[f / 2];
        }
    }
}

} /* namespace */

extern "C" void exec_main(void)
{
    while (g_dev.init() < 0)
        hsrc::sdk::sleep(100);

    while (!g_rt.valid()) {
        g_rt = g_dev.create_render_target(kW, kH, false);
        if (!g_rt.valid())
            hsrc::sdk::sleep(100);
    }

    wm::WindowOptions opts;
    opts.x = 520;
    opts.y = 150;
    opts.w = kW;
    opts.h = kH;
    opts.resizable = false;
    opts.set_title("CPU 3D (bundle)");
    opts.set_class_name("bundle-demo");
    while (!g_win.create(opts))
        hsrc::sdk::sleep(100);
    while (!g_win.map_surface(g_dev, g_rt))
        hsrc::sdk::sleep(100);

    g_vb = g_dev.create_buffer(reed::BufferKind::Vertex,
                               kMaxVerts * (uint32_t)sizeof(disp_vertex));
    while (!g_vb.valid())
        g_vb = g_dev.create_buffer(reed::BufferKind::Vertex,
                                   kMaxVerts * (uint32_t)sizeof(disp_vertex));
    while (!g_bundle.valid())
        g_bundle = g_dev.create_buffer(reed::BufferKind::Vertex, kBundleCap);

    while (!(g_verts = (disp_vertex *)g_vb.map()))
        hsrc::sdk::sleep(100);
    while (!(g_bundle_mem = (uint8_t *)g_bundle.map()))
        hsrc::sdk::sleep(100);

    while (g_dev.export_handle(g_vb.handle(), &g_vb_token) < 0 ||
           g_dev.export_handle(g_rt.handle(), &g_rt_token) < 0)
        hsrc::sdk::sleep(100);

    build_cube(0.0f, kW / 2, kH / 2, 190.0f);

    /* Commands reference resource *slots*, never process-local handles. */
    uint8_t cmds[256];
    uint32_t len = 0;

    disp_cmd_bind_handle *bind_rt = (disp_cmd_bind_handle *)(cmds + len);
    bind_rt->hdr.op = DISP_CMD_BIND_RT;
    bind_rt->hdr.size = (uint16_t)sizeof(*bind_rt);
    bind_rt->handle = 1; /* slot 1 = render target */
    len += sizeof(*bind_rt);

    disp_cmd_clear *clr = (disp_cmd_clear *)(cmds + len);
    clr->hdr.op = DISP_CMD_CLEAR;
    clr->hdr.size = (uint16_t)sizeof(*clr);
    clr->color_rgba = 0xFF10141Cu;
    clr->depth = 1.0f;
    len += sizeof(*clr);

    disp_cmd_bind_handle *bind_vb = (disp_cmd_bind_handle *)(cmds + len);
    bind_vb->hdr.op = DISP_CMD_BIND_VB;
    bind_vb->hdr.size = (uint16_t)sizeof(*bind_vb);
    bind_vb->handle = 0; /* slot 0 = vertex buffer */
    len += sizeof(*bind_vb);

    disp_cmd_draw *draw = (disp_cmd_draw *)(cmds + len);
    draw->hdr.op = DISP_CMD_DRAW;
    draw->hdr.size = (uint16_t)sizeof(*draw);
    draw->count = g_nverts;
    draw->first = 0;
    len += sizeof(*draw);

    reed::Device::BundleResource res[2];
    res[0].slot = 0;
    res[0].kind = DISP_RES_BUFFER;
    res[0].token = g_vb_token;
    res[1].slot = 1;
    res[1].kind = DISP_RES_RT;
    res[1].token = g_rt_token;

    if (g_dev.build_bundle(g_bundle_mem, kBundleCap, res, 2, cmds, len) < 0)
        hsrc::sdk::exit(1);

    uint32_t token = 0;
    if (g_dev.publish("bundle.0", g_bundle.handle(), &token) < 0)
        hsrc::sdk::exit(1);

    disp_bundle_header *hdr = (disp_bundle_header *)g_bundle_mem;
    float t = 0.0f;

    for (;;) {
        build_cube(t, kW / 2, kH / 2, 190.0f);
        (void)g_vb.update(0, g_verts, g_nverts * (uint32_t)sizeof(disp_vertex));

        /* Same commands, fresh vertices: bump the generation so the CPU
         * backend knows there is new work. */
        hdr->generation++;

        (void)g_win.damage();
        t += 0.045f;
        hsrc::sdk::sleep(33);
    }
}

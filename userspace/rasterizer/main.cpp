/*
 * CPU rasterizer — userspace terminal of the graphics stack.
 *
 *   app ──bundle──► rasterizer (this): clip + raster + depth, CPU pixels
 *                        │
 *                        ▼  window surface (Reed RT colour texture)
 *                   window manager: composite → DisplayController → driver
 *
 * It is a normal WM client: the window surface *is* the render target, so no
 * extra copy and no scanout ownership conflict with the compositor.
 */

#include "bundle_runner.hpp"
#include <user/sdk/sw/raster.hpp>

#include <kernel/string.h>
#include <kernel/syscall.h>
#include <user/sdk/reed.hpp>
#include <user/sdk/syscall.hpp>
#include <user/sdk/wm.hpp>

namespace {

constexpr int kWidth = 640;
constexpr int kHeight = 400;

reed::Device g_dev;
sw::Rasterizer g_rast;
sw::BundleRunner g_runner;
sw::Surface g_surface;
reed::RenderTarget g_rt;
wm::Window g_win;

/* Latest bundle stats, drawn as an HUD strip so the flow is visible. */
uint32_t g_bundles;
uint32_t g_last_tris;
uint32_t g_last_cmds;
int      g_last_index = -1;

/* Freestanding trig: no libm in userspace, small Taylor with range reduction. */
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

void fill_rect(int x, int y, int w, int h, uint32_t argb)
{
    g_rast.fill_rect(x, y, w, h, argb);
}

/* Vertical gradient backdrop: proves per-pixel CPU work is really happening. */
void draw_backdrop(uint32_t t)
{
    for (int y = 0; y < kHeight; y++) {
        uint32_t v = (uint32_t)((y * 255) / kHeight);
        uint32_t r = 18u + ((v * 24u) / 255u);
        uint32_t g = 22u + ((v * 30u) / 255u);
        uint32_t b = 34u + ((v * 46u) / 255u);
        fill_rect(0, y, kWidth, 1, 0xFF000000u | (r << 16) | (g << 8) | b);
    }
    (void)t;
}

void draw_spinner(uint32_t t)
{
    float cx = (float)kWidth * 0.5f;
    float cy = (float)kHeight * 0.55f;
    float r = 90.0f;
    float a0 = (float)(t % 360) * 0.0174533f;

    for (int i = 0; i < 24; i++) {
        float a = a0 + (float)i * 0.2618f;
        float x = cx + r * fcos(a);
        float y = cy + r * fsin(a);
        sw::Vertex v[3];
        v[0] = {x, y - 14.0f, 0.1f + (float)i * 0.001f, 0, 0,
                0xFF000000u | (uint32_t)(40 + i * 8) << 16 |
                    (uint32_t)(180 - i * 4) << 8 | 0x40u};
        v[1] = {x - 12.0f, y + 10.0f, v[0].z, 0, 0, 0xFF2A6BD8u};
        v[2] = {x + 12.0f, y + 10.0f, v[0].z, 0, 0, 0xFF8A3BD8u};
        g_rast.draw_tri(v[0], v[1], v[2], nullptr, true);
    }
}

void draw_hud()
{
    fill_rect(0, 0, kWidth, 26, 0xFF0E1218u);

    /* Small bar meter: bundles consumed. */
    uint32_t wpx = g_bundles > 40u ? 40u : g_bundles;
    fill_rect(12, 8, 10 + wpx * 3, 10, 0xFF2F6FD0u);
    /* Triangles of the last bundle, logarithmic-ish. */
    uint32_t tpx = g_last_tris > 64u ? 64u : g_last_tris;
    fill_rect(200, 8, 6 + tpx * 2, 10,
              g_last_tris ? 0xFF39C46Bu : 0xFF3A4048u);
    /* Bundle slot indicator: one dot per name, lit when used. */
    for (int i = 0; i < 4; i++) {
        uint32_t on = (g_last_index == i);
        fill_rect(kWidth - 20 - i * 12, 9, 8, 8,
                  on ? 0xFFE0B020u : 0xFF2A2F38u);
    }
}

} /* namespace */

extern "C" void exec_main(void)
{
    while (g_dev.init() < 0)
        hsrc::sdk::sleep(100);

    wm::WindowOptions opts;
    opts.x = 120;
    opts.y = 110;
    opts.w = kWidth;
    opts.h = kHeight;
    opts.resizable = false;
    opts.set_title("Rasterizer (CPU)");
    opts.set_class_name("rasterizer");

    /* The compositor may not be listening yet: retry, never give up. */
    while (!g_win.create(opts))
        hsrc::sdk::sleep(100);

    while (!g_rt.valid()) {
        g_rt = g_dev.create_render_target(kWidth, kHeight, true);
        if (!g_rt.valid())
            hsrc::sdk::sleep(100);
    }

    void *mem = nullptr;
    while (!(mem = g_rt.color().map()))
        hsrc::sdk::sleep(100);

    g_surface.px = (uint32_t *)mem;
    g_surface.width = kWidth;
    g_surface.height = kHeight;
    g_surface.stride_px = (int)(g_rt.color().stride() / 4u);

    /* The window shows this texture: WM composites it, we own the pixels. */
    while (!g_win.map_surface(g_dev, g_rt))
        hsrc::sdk::sleep(100);

    g_rast.bind(g_surface);
    g_rast.set_clip(0, 0, kWidth, kHeight);
    g_runner.init(&g_dev, &g_rast);

    uint32_t t = 0;
    for (;;) {
        sw::BundleResult r = g_runner.poll(g_surface);

        g_rast.bind(g_surface);
        g_rast.set_clip(0, 0, kWidth, kHeight);
        g_rast.reset_stats();

        if (r.ran) {
            /* Bundle already rendered into the surface by the runner; only the
             * HUD is ours. Do not clear the frame. */
            g_bundles++;
            g_last_tris = r.tris;
            g_last_cmds = r.cmds;
            g_last_index = r.index;
        } else {
            g_rast.clear(0xFF14181Fu);
            draw_backdrop(t);
            draw_spinner(t);
            g_last_index = -1;
        }
        draw_hud();

        (void)g_win.damage();
        t += 4;
        hsrc::sdk::sleep(16);
    }
}

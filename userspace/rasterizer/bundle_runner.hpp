#pragma once

/*
 * CPU backend for render bundles (the other half of the single command IR).
 *
 *   producer app ──bundle (resource tokens + slot-based disp_cmd_*)──┐
 *                                                                   ▼
 *   rasterizer (this)  DISP_OP_BUNDLE_BIND per slot → sw::exec → surface
 *
 * The GPU backend runs the same bundle through DISP_OP_BUNDLE inside the
 * DisplayController. Neither side knows about the other.
 */

#include <user/disp.h>
#include <user/sdk/reed.hpp>
#include <user/sdk/sw/exec.hpp>
#include <user/sdk/sw/raster.hpp>

namespace sw {

static constexpr uint32_t kMaxBundleSlots = 8;
static constexpr uint32_t kMaxBundleNames = 4;

struct BundleResult {
    int      ran;    /* 1 when a fresh generation was executed */
    int      index;  /* bundle.<index> that ran, -1 when nothing ran */
    uint32_t cmds;
    uint32_t tris;
    uint32_t pixels;
};

class BundleRunner {
public:
    /* Shares the app's single rasterizer: one depth buffer, not two. */
    void init(reed::Device *dev, Rasterizer *rast)
    {
        dev_ = dev;
        rast_ = rast;
    }

    /*
     * Pull the next fresh bundle off the surface bus and run it on the CPU.
     * When the bundle brings no render target of its own, output lands in
     * `fallback` (the rasterizer's window surface).
     */
    BundleResult poll(Surface &fallback);

    /* Execute a bundle image already in memory (used by poll and by tests). */
    BundleResult run(const void *blob, uint32_t size, Surface &fallback);

private:
    struct SlotRes {
        uint32_t      kind;  /* DISP_RES_* */
        int           ok;
        const void   *data;  /* buffer bytes */
        uint32_t      bytes;
        Surface       view;  /* texture / render-target pixels */
    };

    static int resolve_slot(void *ctx, uint32_t slot, uint32_t kind, ResView *out);

    reed::Device      *dev_ = nullptr;
    Rasterizer        *rast_ = nullptr;
    SlotRes            slots_[kMaxBundleSlots];
    reed::Texture2D    held_tex_[kMaxBundleSlots];
    reed::RenderTarget held_rt_[kMaxBundleSlots];
    reed::Buffer       held_buf_[kMaxBundleSlots];
    uint32_t           last_token_[kMaxBundleNames];
    uint32_t           last_gen_[kMaxBundleNames];
};

} /* namespace sw */

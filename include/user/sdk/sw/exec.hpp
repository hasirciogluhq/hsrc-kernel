#pragma once

/*
 * Shared command-stream executor (CPU backend of the graphics stack).
 *
 * The DisplayController translates the same disp_cmd_* stream for the GPU; this
 * walks it on the CPU. Two callers use it:
 *
 *   userspace/rasterizer   bundle slots  → pixels   (DISP_OP_BUNDLE_BIND)
 *   Reed CommandList       local handles → pixels   (submit fallback, 2D-only hw)
 *
 * Resources are opaque to the executor: whoever calls it supplies a resolver
 * that turns a command's handle/slot into a pixel view.
 */

#include <user/sdk/sw/raster.hpp>

#include <kernel/types.h>

namespace sw {

/* Resource kinds, same numbering as DISP_RES_* / export kinds. */
enum ResKind {
    kResBuffer = 1,
    kResTexture = 2,
    kResRt = 3,
};

struct ResView {
    int          ok;
    const void  *data;  /* buffer bytes (vertex / index data) */
    uint32_t     bytes;
    Surface      view;  /* texture or render-target pixels */
};

/* ctx is the caller's; handle is the slot or handle written in the command. */
typedef int (*ResolveFn)(void *ctx, uint32_t handle, uint32_t kind,
                         ResView *out);

struct ExecStats {
    uint32_t cmds;
    uint32_t tris;
    uint32_t pixels;
    int      rejected; /* 1 when the stream was malformed */
};

/*
 * Run `cmds` into `fallback`. A DISP_CMD_BIND_RT in the stream redirects output
 * to that resource when it resolves. Returns the command/triangle counters.
 */
ExecStats exec(const uint8_t *cmds, uint32_t len, const Surface &fallback,
               ResolveFn resolve, void *ctx, Rasterizer &rast);

} /* namespace sw */

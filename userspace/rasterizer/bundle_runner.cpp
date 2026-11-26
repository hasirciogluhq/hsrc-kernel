#include "bundle_runner.hpp"

#include <kernel/string.h>

namespace sw {

/*
 * Resource resolution: every slot is a token exported by the producer. The
 * kernel turns it into a handle of *our* process (DISP_OP_BUNDLE_BIND) and we
 * adopt it into a plain CPU pixel view. That is the whole trick that makes one
 * command stream runnable by two different backends.
 */
int BundleRunner::resolve_slot(void *ctx, uint32_t slot, uint32_t kind,
                               ResView *out)
{
    BundleRunner *self = (BundleRunner *)ctx;
    SlotRes *s;

    memset(out, 0, sizeof(*out));
    if (!self || !self->dev_ || slot >= kMaxBundleSlots)
        return -1;
    s = &self->slots_[slot];
    if (!s->ok)
        return -1;

    if (kind == kResBuffer) {
        out->data = s->data;
        out->bytes = s->bytes;
        out->ok = 1;
        return 0;
    }
    if (kind == kResRt || kind == kResTexture) {
        out->view = s->view;
        out->ok = s->view.px ? 1 : 0;
        return out->ok ? 0 : -1;
    }
    return -1;
}

BundleResult BundleRunner::run(const void *blob, uint32_t size, Surface &fallback)
{
    BundleResult r;
    const disp_bundle_header *hdr = (const disp_bundle_header *)blob;
    const disp_bundle_res *res;
    uint32_t cmd_off;

    memset(&r, 0, sizeof(r));
    r.index = -1;
    if (!blob || !rast_ || size < sizeof(*hdr) ||
        hdr->magic != DISP_BUNDLE_MAGIC || hdr->version != DISP_BUNDLE_VERSION ||
        hdr->res_count > kMaxBundleSlots || hdr->cmd_len == 0)
        return r;

    cmd_off = (uint32_t)sizeof(*hdr) +
              hdr->res_count * (uint32_t)sizeof(disp_bundle_res);
    if (cmd_off + hdr->cmd_len > size)
        return r;

    /* Fresh slot table for this bundle. */
    for (uint32_t i = 0; i < kMaxBundleSlots; i++) {
        if (held_rt_[i].valid())
            held_rt_[i].destroy();
        if (held_tex_[i].valid())
            held_tex_[i].destroy();
        if (held_buf_[i].valid())
            held_buf_[i].destroy();
        memset(&slots_[i], 0, sizeof(slots_[i]));
    }

    res = (const disp_bundle_res *)((const uint8_t *)blob + sizeof(*hdr));
    for (uint32_t i = 0; i < hdr->res_count; i++) {
        uint32_t slot = res[i].slot;
        uint32_t handle = 0;
        SlotRes *s;

        if (slot >= kMaxBundleSlots)
            continue;
        if (dev_->bind_bundle_resource(res[i].token, &handle) < 0 || !handle)
            continue;
        s = &slots_[slot];
        s->kind = res[i].kind;

        if (res[i].kind == DISP_RES_BUFFER) {
            reed::Buffer b = dev_->adopt_buffer(handle, reed::BufferKind::Vertex);
            void *px = b.valid() ? b.map() : nullptr;
            if (!px)
                continue;
            held_buf_[slot] = b;
            s->data = px;
            s->bytes = b.size();
            s->ok = 1;
        } else if (res[i].kind == DISP_RES_RT) {
            reed::RenderTarget rt = dev_->adopt_render_target(handle);
            void *px;
            if (!rt.valid())
                continue;
            px = rt.color().map();
            if (!px)
                continue;
            held_rt_[slot] = rt;
            s->view.px = (uint32_t *)px;
            s->view.width = (int)rt.color().width();
            s->view.height = (int)rt.color().height();
            s->view.stride_px = (int)(rt.color().stride() / 4u);
            s->ok = s->view.px ? 1 : 0;
        } else if (res[i].kind == DISP_RES_TEXTURE) {
            reed::Texture2D t = dev_->adopt_texture(handle);
            void *px;
            if (!t.valid())
                continue;
            px = t.map();
            if (!px || !t.width() || !t.height())
                continue;
            held_tex_[slot] = t;
            s->view.px = (uint32_t *)px;
            s->view.width = (int)t.width();
            s->view.height = (int)t.height();
            s->view.stride_px = (int)(t.stride() / 4u);
            s->ok = 1;
        }
    }

    {
        ExecStats st = exec((const uint8_t *)blob + cmd_off, hdr->cmd_len,
                            fallback, resolve_slot, this, *rast_);
        r.cmds = st.cmds;
        r.tris = st.tris;
        r.pixels = st.pixels;
        r.ran = st.cmds ? 1 : 0;
    }
    return r;
}

BundleResult BundleRunner::poll(Surface &fallback)
{
    BundleResult none;

    memset(&none, 0, sizeof(none));
    none.index = -1;
    if (!dev_)
        return none;

    for (uint32_t i = 0; i < kMaxBundleNames; i++) {
        char name[24];
        uint32_t token = 0;
        uint32_t handle = 0;
        reed::Buffer b;
        const disp_bundle_header *hdr;

        strcpy(name, "bundle.");
        name[7] = (char)('0' + (int)i);
        name[8] = 0;

        if (dev_->lookup(name, &token) < 0 || !token)
            continue;
        if (dev_->bind_bundle_resource(token, &handle) < 0 || !handle)
            continue;
        b = dev_->adopt_buffer(handle, reed::BufferKind::Vertex);
        if (!b.valid())
            continue;

        const uint8_t *px = (const uint8_t *)b.map();
        if (!px || b.size() < sizeof(disp_bundle_header)) {
            b.destroy();
            continue;
        }
        hdr = (const disp_bundle_header *)px;
        if (hdr->magic == DISP_BUNDLE_MAGIC && hdr->version == DISP_BUNDLE_VERSION &&
            last_token_[i] == token && last_gen_[i] == hdr->generation) {
            b.destroy(); /* same generation as last time */
            continue;
        }

        {
            BundleResult r = run(px, b.size(), fallback);
            if (r.ran) {
                last_token_[i] = token;
                last_gen_[i] = hdr->generation;
                r.index = (int)i;
                b.destroy();
                return r;
            }
        }
        b.destroy();
    }

    return none;
}

} /* namespace sw */

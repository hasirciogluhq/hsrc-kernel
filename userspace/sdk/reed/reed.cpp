#include <user/sdk/reed.hpp>
#include <user/sdk/sw/exec.hpp>
#include <user/sdk/syscall.hpp>
#include <kernel/syscall.h>
#include <kernel/string.h>
#include <stdint.h>

/*
 * Reed — OpenGL-style userspace client.
 * Records DISP_CMD_* into a command buffer; submit → DisplayController (REED) → gpu_cmd_*
 * → GpuProvider (virtio ring). NEVER writes pixels.
 */

namespace reed {

namespace {

static uint32_t align4(uint32_t n)
{
    return (n + 3u) & ~3u;
}

} /* namespace */

long Device::call(uint32_t op, void *arg)
{
    return hsrc::sdk::syscall2(SYS_DISP_CALL, (long)op, (long)(uintptr_t)arg);
}

Device::Device() : alive_(false)
{
    memset(&caps_, 0, sizeof(caps_));
}

Device::~Device()
{
    destroy();
}

int Device::init()
{
    disp_info info;
    memset(&info, 0, sizeof(info));
    if (call(DISP_OP_INFO, &info) < 0)
        return -1;
    caps_.width = info.width;
    caps_.height = info.height;
    caps_.bpp = info.bpp;
    caps_.caps = info.caps;
    caps_.max_texture_size = info.max_texture_size;
    caps_.max_draw_calls_per_frame = info.max_draw_calls_per_frame;
    caps_.hw_accel_available = info.hw_accel_available;
    alive_ = true;
    return 0;
}

void Device::destroy()
{
    alive_ = false;
}

Stats Device::stats() const
{
    Stats s;
    disp_stats st;
    memset(&s, 0, sizeof(s));
    memset(&st, 0, sizeof(st));
    if (call(DISP_OP_STATS, &st) < 0)
        return s;
    s.buffers = st.buffers;
    s.textures = st.textures;
    s.render_targets = st.render_targets;
    s.fences = st.fences;
    s.bytes_live = st.bytes_live;
    return s;
}

Buffer Device::create_buffer(BufferKind kind, uint32_t size, const void *data)
{
    Buffer b;
    disp_buffer_create a;
    memset(&a, 0, sizeof(a));
    a.kind = (uint32_t)kind;
    a.size = size;
    if (call(DISP_OP_BUFFER_CREATE, &a) < 0)
        return b;
    b.handle_ = a.handle;
    b.kind_ = kind;
    b.size_ = size;
    if (data && size) {
        if (b.update(0, data, size) < 0) {
            b.destroy();
            return Buffer();
        }
    }
    return b;
}

Texture2D Device::create_texture(TexFormat fmt, uint32_t w, uint32_t h, uint32_t levels)
{
    Texture2D t;
    disp_texture_create a;
    memset(&a, 0, sizeof(a));
    a.format = (uint32_t)fmt;
    a.width = w;
    a.height = h;
    a.levels = levels ? levels : 1;
    if (call(DISP_OP_TEXTURE_CREATE, &a) < 0)
        return t;
    t.handle_ = a.handle;
    t.format_ = fmt;
    t.width_ = w;
    t.height_ = h;
    uint32_t bpp = 4;
    if (fmt == TexFormat::R8 || fmt == TexFormat::A8)
        bpp = 1;
    else if (fmt == TexFormat::RG8)
        bpp = 2;
    t.stride_ = w * bpp;
    return t;
}

RenderTarget Device::create_render_target(uint32_t w, uint32_t h, bool depth)
{
    RenderTarget rt;
    Texture2D color = create_texture(TexFormat::RGBA8, w, h, 1);
    if (!color.valid())
        return rt;
    Texture2D depth_tex;
    if (depth) {
        depth_tex = create_texture(TexFormat::R8, w, h, 1);
        if (!depth_tex.valid()) {
            color.destroy();
            return rt;
        }
    }
    disp_rt_create a;
    memset(&a, 0, sizeof(a));
    a.color_tex = color.handle();
    a.depth_tex = depth_tex.valid() ? depth_tex.handle() : 0;
    if (call(DISP_OP_RT_CREATE, &a) < 0) {
        color.destroy();
        depth_tex.destroy();
        return rt;
    }
    rt.handle_ = a.handle;
    rt.color_ = color;
    rt.depth_ = depth_tex;
    return rt;
}

RenderTarget Device::create_swapchain_target()
{
    if (!alive_ || caps_.width == 0 || caps_.height == 0)
        return RenderTarget();
    return create_render_target(caps_.width, caps_.height, false);
}

Pipeline Device::create_pipeline(const PipelineDesc &desc)
{
    Pipeline p;
    p.desc_ = desc;
    p.alive_ = true;
    return p;
}

Fence Device::create_fence()
{
    Fence f;
    disp_fence_create a;
    memset(&a, 0, sizeof(a));
    if (call(DISP_OP_FENCE_CREATE, &a) < 0)
        return f;
    f.handle_ = a.handle;
    return f;
}

CommandList Device::create_command_list()
{
    CommandList cl;
    cl.set_device(this);
    return cl;
}

int Device::export_handle(uint32_t handle, uint32_t *token_out)
{
    disp_export a;
    memset(&a, 0, sizeof(a));
    a.handle = handle;
    if (call(DISP_OP_EXPORT, &a) < 0)
        return -1;
    if (token_out)
        *token_out = a.token;
    return 0;
}

int Device::import_handle(uint32_t token, uint32_t *handle_out)
{
    disp_import a;
    memset(&a, 0, sizeof(a));
    a.token = token;
    if (call(DISP_OP_IMPORT, &a) < 0)
        return -1;
    if (handle_out)
        *handle_out = a.handle;
    return 0;
}

int Device::query_connector(uint32_t index, ConnectorInfo *out)
{
    disp_connector_query q;

    if (!out)
        return -1;
    memset(&q, 0, sizeof(q));
    q.index = index;
    if (call(DISP_OP_CONNECTOR, &q) < 0)
        return -1;
    memset(out, 0, sizeof(*out));
    out->connector_id = q.out.connector_id;
    out->connected = q.out.connected;
    out->type = q.out.type;
    out->mode_count = q.out.mode_count;
    out->crtc_id = q.out.crtc_id;
    out->fb_id = q.out.fb_id;
    out->mm_width = q.out.mm_width;
    out->mm_height = q.out.mm_height;
    memcpy(out->name, q.out.name, sizeof(out->name));
    return q.out.connector_id ? 0 : -1;
}

int Device::connector_count()
{
    ConnectorInfo info;
    int n = 0;

    while (n < 32 && query_connector((uint32_t)n, &info) == 0)
        n++;
    return n;
}

int Device::query_mode(uint32_t connector_id, uint32_t index, ModeInfo *out)
{
    disp_mode_query q;

    if (!out)
        return -1;
    memset(&q, 0, sizeof(q));
    q.connector_id = connector_id;
    q.index = index;
    if (call(DISP_OP_MODES, &q) < 0)
        return -1;
    memset(out, 0, sizeof(*out));
    out->width = q.out.width;
    out->height = q.out.height;
    out->refresh_mhz = q.out.refresh_mhz;
    out->flags = q.out.flags;
    return q.out.width ? 0 : -1;
}

int Device::commit(uint32_t connector_id, uint32_t fb_handle,
                   uint32_t mode_index, uint32_t flags, CommitResult *out)
{
    disp_commit c;

    memset(&c, 0, sizeof(c));
    c.connector_id = connector_id;
    c.fb_id = fb_handle;
    c.mode_index = mode_index;
    c.flags = flags;
    if (call(DISP_OP_COMMIT, &c) < 0) {
        if (out) {
            out->status = c.status;
            out->fence_id = 0;
        }
        return -1;
    }
    if (out) {
        out->status = c.status;
        out->fence_id = c.fence_id;
    }
    return c.status == DISP_COMMIT_OK ? 0 : -1;
}

Device::Context Device::create_context(uint32_t engine, uint32_t priority)
{
    disp_context c;
    Context out;

    memset(&c, 0, sizeof(c));
    c.op = DISP_CONTEXT_CREATE;
    c.engine = engine;
    c.priority = priority;
    if (call(DISP_OP_CONTEXT, &c) < 0)
        return out;
    out.id = c.id;
    return out;
}

void Device::destroy_context(Context &ctx)
{
    disp_context c;

    if (!ctx.id)
        return;
    memset(&c, 0, sizeof(c));
    c.op = DISP_CONTEXT_DESTROY;
    c.id = ctx.id;
    (void)call(DISP_OP_CONTEXT, &c);
    ctx.id = 0;
}

int Device::submit_queue(const QueueSubmit &s)
{
    disp_queue_submit q;

    if (!s.ctx || !s.cmds || !s.size)
        return -1;
    memset(&q, 0, sizeof(q));
    q.ctx_id = s.ctx;
    q.cmds = s.cmds;
    q.size = s.size;
    q.wait_fence = s.wait_fence;
    q.signal_fence = s.signal_fence;
    return (int)call(DISP_OP_QUEUE, &q);
}

int Device::build_bundle(void *dst, uint32_t cap, const BundleResource *res,
                         uint32_t res_count, const void *cmds,
                         uint32_t cmd_len)
{
    disp_bundle_header *hdr;
    disp_bundle_res *table;
    uint32_t need;

    if (!dst || !cmds || !cmd_len || res_count > DISP_MAX_BUNDLE_SLOTS)
        return -1;
    need = (uint32_t)sizeof(disp_bundle_header) +
           res_count * (uint32_t)sizeof(disp_bundle_res) + cmd_len;
    if (need > cap)
        return -1;

    hdr = (disp_bundle_header *)dst;
    hdr->magic = DISP_BUNDLE_MAGIC;
    hdr->version = DISP_BUNDLE_VERSION;
    hdr->generation = 1;
    hdr->res_count = res_count;
    hdr->cmd_len = cmd_len;

    table = (disp_bundle_res *)((uint8_t *)dst + sizeof(*hdr));
    for (uint32_t i = 0; i < res_count; i++) {
        table[i].slot = res[i].slot;
        table[i].kind = res[i].kind;
        table[i].token = res[i].token;
    }
    memcpy((uint8_t *)dst + sizeof(*hdr) +
               res_count * (uint32_t)sizeof(disp_bundle_res),
           cmds, cmd_len);
    return (int)need;
}

int Device::submit_bundle(const void *bundle, uint32_t size, uint32_t ctx_id,
                          uint32_t wait_fence, uint32_t signal_fence)
{
    disp_bundle_submit q;

    if (!bundle || !size)
        return -1;
    memset(&q, 0, sizeof(q));
    q.bundle = bundle;
    q.size = size;
    q.ctx_id = ctx_id;
    q.wait_fence = wait_fence;
    q.signal_fence = signal_fence;
    return (int)call(DISP_OP_BUNDLE, &q);
}

int Device::bind_bundle_resource(uint32_t token, uint32_t *handle)
{
    disp_bundle_bind b;

    if (!token || !handle)
        return -1;
    memset(&b, 0, sizeof(b));
    b.token = token;
    if (call(DISP_OP_BUNDLE_BIND, &b) < 0 || !b.handle)
        return -1;
    *handle = b.handle;
    return 0;
}

Buffer Device::adopt_buffer(uint32_t handle, BufferKind kind)
{
    Buffer b;
    disp_buffer_map a;

    if (!handle)
        return b;
    memset(&a, 0, sizeof(a));
    a.handle = handle;
    if (Device::call(DISP_OP_BUFFER_MAP, &a) < 0)
        return b;
    b.handle_ = handle;
    b.kind_ = kind;
    b.size_ = a.size;
    b.mapped_ = a.ptr;
    return b;
}

RenderTarget Device::adopt_render_target(uint32_t handle)
{
    RenderTarget rt;
    disp_rt_info info;

    if (!handle)
        return rt;
    memset(&info, 0, sizeof(info));
    info.handle = handle;
    if (Device::call(DISP_OP_RT_INFO, &info) < 0 || !info.color_tex)
        return rt;
    rt.handle_ = handle;
    rt.color_ = adopt_texture(info.color_tex);
    if (info.depth_tex)
        rt.depth_ = adopt_texture(info.depth_tex);
    if (!rt.color_.valid()) {
        rt.handle_ = 0;
        return rt;
    }
    return rt;
}

int Device::publish(const char *name, uint32_t handle, uint32_t *token)
{
    disp_publish p;

    if (!name || !handle)
        return -1;
    memset(&p, 0, sizeof(p));
    p.handle = handle;
    strncpy(p.name, name, sizeof(p.name) - 1);
    if (call(DISP_OP_PUBLISH, &p) < 0)
        return -1;
    if (token)
        *token = p.token;
    return 0;
}

int Device::lookup(const char *name, uint32_t *token)
{
    disp_lookup l;

    if (!name || !token)
        return -1;
    memset(&l, 0, sizeof(l));
    strncpy(l.name, name, sizeof(l.name) - 1);
    if (call(DISP_OP_LOOKUP, &l) < 0)
        return -1;
    *token = l.token;
    return l.token ? 0 : -1;
}

Texture2D Device::open_framebuffer(uint32_t fb_id)
{
    disp_fb_open a;
    Texture2D t;

    if (!fb_id)
        return t;
    memset(&a, 0, sizeof(a));
    a.fb_id = fb_id;
    if (call(DISP_OP_FB_OPEN, &a) < 0 || !a.handle)
        return t;
    return adopt_texture(a.handle);
}

Texture2D Device::adopt_texture(uint32_t handle)
{
    Texture2D t;
    if (!handle)
        return t;
    t.handle_ = handle;
    disp_texture_map a;
    memset(&a, 0, sizeof(a));
    a.handle = handle;
    if (call(DISP_OP_TEXTURE_MAP, &a) < 0 || !a.ptr) {
        t.handle_ = 0;
        return Texture2D();
    }
    t.width_ = a.width;
    t.height_ = a.height;
    t.stride_ = a.stride;
    t.mapped_ = nullptr;
    switch (a.format) {
    case DISP_FMT_R8:
        t.format_ = TexFormat::R8;
        break;
    case DISP_FMT_RG8:
        t.format_ = TexFormat::RG8;
        break;
    case DISP_FMT_A8:
        t.format_ = TexFormat::A8;
        break;
    default:
        t.format_ = TexFormat::RGBA8;
        break;
    }
    /* Probe only — unmap semantics: clear mapped so callers re-map if needed. */
    return t;
}

Texture2D Device::import_texture(uint32_t token)
{
    uint32_t handle = 0;
    if (import_handle(token, &handle) < 0 || handle == 0)
        return Texture2D();
    return adopt_texture(handle);
}

int Buffer::update(uint32_t offset, const void *data, uint32_t len)
{
    disp_buffer_update a;
    if (!handle_ || !data)
        return -1;
    memset(&a, 0, sizeof(a));
    a.handle = handle_;
    a.offset = offset;
    a.len = len;
    a.data = data;
    return (int)Device::call(DISP_OP_BUFFER_UPDATE, &a);
}

void *Buffer::map()
{
    disp_buffer_map a;
    if (!handle_)
        return nullptr;
    memset(&a, 0, sizeof(a));
    a.handle = handle_;
    if (Device::call(DISP_OP_BUFFER_MAP, &a) < 0)
        return nullptr;
    mapped_ = a.ptr;
    return mapped_;
}

void Buffer::unmap()
{
    disp_handle_arg a;
    if (!handle_)
        return;
    memset(&a, 0, sizeof(a));
    a.handle = handle_;
    (void)Device::call(DISP_OP_BUFFER_UNMAP, &a);
    mapped_ = nullptr;
}

void Buffer::destroy()
{
    disp_handle_arg a;
    if (!handle_)
        return;
    memset(&a, 0, sizeof(a));
    a.handle = handle_;
    (void)Device::call(DISP_OP_BUFFER_DESTROY, &a);
    handle_ = 0;
    mapped_ = nullptr;
    size_ = 0;
}

int Texture2D::upload(uint32_t level, const void *data, uint32_t len)
{
    disp_texture_upload a;
    if (!handle_ || !data)
        return -1;
    memset(&a, 0, sizeof(a));
    a.handle = handle_;
    a.level = level;
    a.len = len;
    a.data = data;
    return (int)Device::call(DISP_OP_TEXTURE_UPLOAD, &a);
}

void *Texture2D::map()
{
    disp_texture_map a;
    if (!handle_)
        return nullptr;
    if (mapped_)
        return mapped_;
    memset(&a, 0, sizeof(a));
    a.handle = handle_;
    if (Device::call(DISP_OP_TEXTURE_MAP, &a) < 0)
        return nullptr;
    mapped_ = a.ptr;
    width_ = a.width;
    height_ = a.height;
    stride_ = a.stride;
    return mapped_;
}

const void *Texture2D::map() const
{
    return mapped_;
}

void Texture2D::unmap()
{
    mapped_ = nullptr;
}

void Texture2D::destroy()
{
    disp_handle_arg a;
    if (!handle_)
        return;
    memset(&a, 0, sizeof(a));
    a.handle = handle_;
    (void)Device::call(DISP_OP_TEXTURE_DESTROY, &a);
    handle_ = 0;
    mapped_ = nullptr;
}

void RenderTarget::destroy()
{
    disp_handle_arg a;
    if (handle_) {
        memset(&a, 0, sizeof(a));
        a.handle = handle_;
        (void)Device::call(DISP_OP_RT_DESTROY, &a);
        handle_ = 0;
    }
    color_.destroy();
    depth_.destroy();
}

int Fence::signal()
{
    disp_handle_arg a;
    if (!handle_)
        return -1;
    memset(&a, 0, sizeof(a));
    a.handle = handle_;
    return (int)Device::call(DISP_OP_FENCE_SIGNAL, &a);
}

int Fence::wait(int32_t timeout_ticks)
{
    disp_fence_wait a;
    if (!handle_)
        return -1;
    memset(&a, 0, sizeof(a));
    a.handle = handle_;
    a.timeout_ticks = timeout_ticks;
    return (int)Device::call(DISP_OP_FENCE_WAIT, &a);
}

void Fence::destroy()
{
    disp_handle_arg a;
    if (!handle_)
        return;
    memset(&a, 0, sizeof(a));
    a.handle = handle_;
    (void)Device::call(DISP_OP_FENCE_DESTROY, &a);
    handle_ = 0;
}

CommandList::CommandList()
    : dev_(nullptr), recording_(false), ended_(false), draw_calls_(0), cmd_len_(0)
{
}

void CommandList::begin()
{
    recording_ = true;
    ended_ = false;
    draw_calls_ = 0;
    target_handle_ = 0;
    cmd_len_ = 0;
}

void CommandList::end()
{
    recording_ = false;
    ended_ = true;
}

int CommandList::emit(const void *pkt, uint32_t size)
{
    uint32_t aligned = align4(size);
    if (!recording_ || !pkt || size < sizeof(disp_cmd_hdr))
        return -1;
    if (cmd_len_ + aligned > kCmdCap)
        return -1;
    memcpy(cmd_ + cmd_len_, pkt, size);
    if (aligned > size)
        memset(cmd_ + cmd_len_ + size, 0, aligned - size);
    /* Fix hdr.size to aligned packet length. */
    {
        disp_cmd_hdr *h = (disp_cmd_hdr *)(cmd_ + cmd_len_);
        h->size = (uint16_t)aligned;
    }
    cmd_len_ += aligned;
    return 0;
}

void CommandList::bind_pipeline(const Pipeline &p)
{
    disp_cmd_bind_pipeline c;
    if (!p.valid())
        return;
    memset(&c, 0, sizeof(c));
    c.hdr.op = DISP_CMD_BIND_PIPELINE;
    c.hdr.size = (uint16_t)sizeof(c);
    c.topology = (uint32_t)p.desc().topology;
    c.cull = (uint32_t)p.desc().cull;
    c.blend = (uint32_t)p.desc().blend;
    c.shade = (uint32_t)p.desc().shade;
    c.depth_test = p.desc().depth_test;
    c.depth_write = p.desc().depth_write;
    (void)emit(&c, sizeof(c));
}

void CommandList::bind_vertex_buffer(const Buffer &b)
{
    disp_cmd_bind_handle c;
    if (!b.valid())
        return;
    memset(&c, 0, sizeof(c));
    c.hdr.op = DISP_CMD_BIND_VB;
    c.hdr.size = (uint16_t)sizeof(c);
    c.handle = b.handle();
    (void)emit(&c, sizeof(c));
}

void CommandList::bind_index_buffer(const Buffer &b)
{
    disp_cmd_bind_handle c;
    if (!b.valid())
        return;
    memset(&c, 0, sizeof(c));
    c.hdr.op = DISP_CMD_BIND_IB;
    c.hdr.size = (uint16_t)sizeof(c);
    c.handle = b.handle();
    (void)emit(&c, sizeof(c));
}

void CommandList::bind_texture(uint32_t slot, const Texture2D &t, const Sampler &s)
{
    disp_cmd_bind_tex c;
    if (!t.valid())
        return;
    memset(&c, 0, sizeof(c));
    c.hdr.op = DISP_CMD_BIND_TEX;
    c.hdr.size = (uint16_t)sizeof(c);
    c.slot = slot;
    c.handle = t.handle();
    c.wrap = (uint32_t)s.wrap();
    c.filter = (uint32_t)s.filter();
    (void)emit(&c, sizeof(c));
}

void CommandList::bind_render_target(RenderTarget &rt)
{
    disp_cmd_bind_handle c;
    if (!rt.valid())
        return;
    memset(&c, 0, sizeof(c));
    c.hdr.op = DISP_CMD_BIND_RT;
    c.hdr.size = (uint16_t)sizeof(c);
    c.handle = rt.handle();
    target_handle_ = rt.handle();
    (void)emit(&c, sizeof(c));
}

void CommandList::set_uniform(const Uniforms &u)
{
    disp_cmd_set_uniform c;
    memset(&c, 0, sizeof(c));
    c.hdr.op = DISP_CMD_SET_UNIFORM;
    c.hdr.size = (uint16_t)sizeof(c);
    /* Layout matches disp_uniforms / reed::Uniforms. */
    memcpy(&c.u, &u, sizeof(disp_uniforms) < sizeof(Uniforms) ? sizeof(disp_uniforms)
                                                              : sizeof(Uniforms));
    (void)emit(&c, sizeof(c));
}

void CommandList::set_viewport(const Viewport &vp)
{
    disp_cmd_set_viewport c;
    memset(&c, 0, sizeof(c));
    c.hdr.op = DISP_CMD_SET_VIEWPORT;
    c.hdr.size = (uint16_t)sizeof(c);
    c.x = vp.x;
    c.y = vp.y;
    c.w = vp.w;
    c.h = vp.h;
    c.min_depth = vp.min_depth;
    c.max_depth = vp.max_depth;
    (void)emit(&c, sizeof(c));
}

void CommandList::set_scissor(const Rect &r)
{
    disp_cmd_set_scissor c;
    memset(&c, 0, sizeof(c));
    c.hdr.op = DISP_CMD_SET_SCISSOR;
    c.hdr.size = (uint16_t)sizeof(c);
    c.x = r.x;
    c.y = r.y;
    c.w = r.w;
    c.h = r.h;
    (void)emit(&c, sizeof(c));
}

void CommandList::clear(uint32_t color_rgba, float depth)
{
    disp_cmd_clear c;
    memset(&c, 0, sizeof(c));
    c.hdr.op = DISP_CMD_CLEAR;
    c.hdr.size = (uint16_t)sizeof(c);
    c.color_rgba = color_rgba;
    c.depth = depth;
    (void)emit(&c, sizeof(c));
}

void CommandList::draw(uint32_t count, uint32_t first)
{
    disp_cmd_draw c;
    if (!recording_)
        return;
    if (draw_calls_ >= (dev_ ? dev_->caps().max_draw_calls_per_frame : 4096u))
        return;
    memset(&c, 0, sizeof(c));
    c.hdr.op = DISP_CMD_DRAW;
    c.hdr.size = (uint16_t)sizeof(c);
    c.count = count;
    c.first = first;
    if (emit(&c, sizeof(c)) == 0)
        draw_calls_++;
}

void CommandList::draw_indexed(uint32_t count, uint32_t first_index, int32_t base_vertex)
{
    disp_cmd_draw_indexed c;
    if (!recording_)
        return;
    if (draw_calls_ >= (dev_ ? dev_->caps().max_draw_calls_per_frame : 4096u))
        return;
    memset(&c, 0, sizeof(c));
    c.hdr.op = DISP_CMD_DRAW_INDEXED;
    c.hdr.size = (uint16_t)sizeof(c);
    c.count = count;
    c.first_index = first_index;
    c.base_vertex = base_vertex;
    if (emit(&c, sizeof(c)) == 0)
        draw_calls_++;
}

void CommandList::blit(const RenderTarget &src, RenderTarget &dst, const Rect &region)
{
    blit(src.color(), dst, region.x, region.y, &region, BlendMode::Opaque);
}

void CommandList::blit(const Texture2D &src, RenderTarget &dst, int32_t dst_x, int32_t dst_y,
                       const Rect *src_rect, BlendMode blend)
{
    disp_cmd_blit c;
    if (!src.valid() || !dst.valid())
        return;
    memset(&c, 0, sizeof(c));
    c.hdr.op = DISP_CMD_BLIT;
    c.hdr.size = (uint16_t)sizeof(c);
    c.src_tex = src.handle();
    c.dst_rt = dst.handle();
    c.dst_x = dst_x;
    c.dst_y = dst_y;
    if (src_rect) {
        c.src_x = src_rect->x;
        c.src_y = src_rect->y;
        c.src_w = src_rect->w;
        c.src_h = src_rect->h;
    }
    c.blend = (uint32_t)blend;
    (void)emit(&c, sizeof(c));
}

/*
 * CPU fallback resources: a submit the driver rejects (2D scanout-only GPU, no
 * 2D/3D engine) is executed here instead, on the same command stream. That is
 * what keeps the compositor alive on hardware with no drawing engine — the
 * pixels are made in userspace, never in the kernel.
 */
namespace {

struct CpuCtx {
    reed::Device      *dev;
    reed::Texture2D    tex[8];
    reed::RenderTarget rt[4];
    reed::Buffer       buf[4];
    uint32_t           ntex, nrt, nbuf;
    sw::Rasterizer     rast;
};

int cpu_resolve(void *cookie, uint32_t handle, uint32_t kind, sw::ResView *out)
{
    CpuCtx *c = (CpuCtx *)cookie;

    memset(out, 0, sizeof(*out));
    if (!c || !c->dev || !handle)
        return -1;

    if (kind == sw::kResBuffer) {
        reed::Buffer b = c->dev->adopt_buffer(handle);
        void *px;
        if (!b.valid() || c->nbuf >= 4)
            return -1;
        px = b.map();
        if (!px)
            return -1;
        c->buf[c->nbuf++] = b;
        out->data = px;
        out->bytes = b.size();
        out->ok = 1;
        return 0;
    }

    if (kind == sw::kResRt) {
        reed::RenderTarget rt;
        void *px;
        if (c->nrt >= 4)
            return -1;
        rt = c->dev->adopt_render_target(handle);
        if (!rt.valid())
            return -1;
        px = rt.color().map();
        if (!px)
            return -1;
        c->rt[c->nrt++] = rt;
        out->view.px = (uint32_t *)px;
        out->view.width = (int)rt.color().width();
        out->view.height = (int)rt.color().height();
        out->view.stride_px = (int)(rt.color().stride() / 4u);
        out->ok = 1;
        return 0;
    }

    {
        reed::Texture2D t = c->dev->adopt_texture(handle);
        void *px;
        if (!t.valid() || c->ntex >= 8)
            return -1;
        px = t.map();
        if (!px || !t.width() || !t.height())
            return -1;
        c->tex[c->ntex++] = t;
        out->view.px = (uint32_t *)px;
        out->view.width = (int)t.width();
        out->view.height = (int)t.height();
        out->view.stride_px = (int)(t.stride() / 4u);
        out->ok = 1;
        return 0;
    }
}

} /* namespace */

int CommandList::submit(Fence *fence)
{
    disp_submit a;
    int rc;

    recording_ = false;
    ended_ = true;
    if (cmd_len_ == 0) {
        if (fence)
            return fence->signal();
        return 0;
    }
    memset(&a, 0, sizeof(a));
    a.cmds = cmd_;
    a.size = cmd_len_;
    a.fence = fence ? fence->handle() : 0;
    rc = (int)Device::call(DISP_OP_SUBMIT, &a);
    if (rc >= 0)
        return rc;

    /* Driver refused the stream: run it here, into the bound target's pixels. */
    if (dev_ && target_handle_) {
        static CpuCtx ctx;
        sw::ExecStats st;
        reed::RenderTarget rt = dev_->adopt_render_target(target_handle_);
        void *px;
        sw::Surface s;

        if (!rt.valid())
            return rc;
        px = rt.color().map();
        if (!px)
            return rc;
        s.px = (uint32_t *)px;
        s.width = (int)rt.color().width();
        s.height = (int)rt.color().height();
        s.stride_px = (int)(rt.color().stride() / 4u);

        memset(&ctx, 0, sizeof(ctx));
        ctx.dev = dev_;
        st = sw::exec((const uint8_t *)cmd_, cmd_len_, s, cpu_resolve, &ctx,
                      ctx.rast);
        for (uint32_t i = 0; i < ctx.nrt; i++)
            ctx.rt[i].destroy();
        for (uint32_t i = 0; i < ctx.ntex; i++)
            ctx.tex[i].destroy();
        for (uint32_t i = 0; i < ctx.nbuf; i++)
            ctx.buf[i].destroy();
        rt.destroy();
        if (st.cmds == 0)
            return rc;
        if (fence)
            (void)fence->signal();
        return 0;
    }
    return rc;
}

int CommandList::present(const RenderTarget &rt, const Rect *damage)
{
    disp_scanout a;
    memset(&a, 0, sizeof(a));
    a.handle = rt.handle() ? rt.handle() : rt.color().handle();
    if (damage && damage->w > 0 && damage->h > 0) {
        a.x = (uint32_t)damage->x;
        a.y = (uint32_t)damage->y;
        a.w = (uint32_t)damage->w;
        a.h = (uint32_t)damage->h;
    }
    return (int)Device::call(DISP_OP_SCANOUT, &a);
}

int create_device(void)
{
    Device d;
    return d.init();
}

} /* namespace reed */

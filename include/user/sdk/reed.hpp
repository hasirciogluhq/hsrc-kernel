#pragma once

#include <stdint.h>
#include <user/disp.h>

/*
 * Reed — low-level graphics client (Vulkan-portable surface).
 * Pipeline: Reed → SYS_DISP_CALL → DisplayController (REED) → GpuProvider.
 * Reed NEVER rasterizes; it only records commands and submits.
 */

namespace reed {

enum class BufferKind : uint32_t {
    Vertex  = DISP_BUF_VERTEX,
    Index   = DISP_BUF_INDEX,
    Uniform = DISP_BUF_UNIFORM,
    Staging = DISP_BUF_STAGING,
    Color   = DISP_BUF_COLOR,
};

enum class TexFormat : uint32_t {
    R8    = DISP_FMT_R8,
    RG8   = DISP_FMT_RG8,
    RGBA8 = DISP_FMT_RGBA8,
    A8    = DISP_FMT_A8,
};

enum class ShadeMode : uint32_t {
    UnlitColor    = 0,
    UnlitTextured = 1,
    VertexLit     = 2,
    BlurH         = 3,
    BlurV         = 4,
    AcrylicTint   = 5,
};

enum class Topology : uint32_t {
    Triangles = 0,
    Lines     = 1,
    Points    = 2,
};

enum class CullMode : uint32_t {
    None  = 0,
    Back  = 1,
    Front = 2,
};

enum class BlendMode : uint32_t {
    Opaque      = 0,
    Alpha       = 1,
    Premultiplied = 2,
};

enum class WrapMode : uint32_t {
    Clamp  = 0,
    Repeat = 1,
};

enum class FilterMode : uint32_t {
    Nearest  = 0,
    Bilinear = 1,
};

struct Caps {
    uint32_t width;
    uint32_t height;
    uint32_t bpp;
    uint32_t caps;
    uint32_t max_texture_size;
    uint32_t max_draw_calls_per_frame;
    uint32_t hw_accel_available;
};

struct Stats {
    uint32_t buffers;
    uint32_t textures;
    uint32_t render_targets;
    uint32_t fences;
    uint32_t bytes_live;
};

struct Rect {
    int32_t x, y, w, h;
};

struct Viewport {
    float x, y, w, h;
    float min_depth;
    float max_depth;
};

struct Vertex {
    float x, y, z;
    float nx, ny, nz;
    float u, v;
    uint32_t color; /* RGBA packed */
};

struct Light {
    float x, y, z;     /* position or direction */
    float intensity;
    uint32_t color;
    uint32_t directional; /* 0=point 1=dir */
};

struct Uniforms {
    float model[16];
    float view[16];
    float proj[16];
    Light lights[4];
    uint32_t light_count;
    uint32_t color;
    float tint[4];
    float blur_radius;
};

struct PipelineDesc {
    Topology  topology;
    CullMode  cull;
    BlendMode blend;
    ShadeMode shade;
    uint8_t   depth_test;
    uint8_t   depth_write;
};

class Device;
class Buffer;
class Texture2D;
class Sampler;
class RenderTarget;
class Pipeline;
class Fence;
class CommandList;

class Buffer {
public:
    Buffer() : handle_(0), kind_(BufferKind::Vertex), size_(0), mapped_(nullptr) {}
    bool valid() const { return handle_ != 0; }
    uint32_t handle() const { return handle_; }
    BufferKind kind() const { return kind_; }
    uint32_t size() const { return size_; }

    int update(uint32_t offset, const void *data, uint32_t len);
    void *map();
    void unmap();
    void destroy();

private:
    friend class Device;
    uint32_t handle_;
    BufferKind kind_;
    uint32_t size_;
    void *mapped_;
};

class Texture2D {
public:
    Texture2D()
        : handle_(0), format_(TexFormat::RGBA8), width_(0), height_(0),
          stride_(0), mapped_(nullptr) {}
    bool valid() const { return handle_ != 0; }
    uint32_t handle() const { return handle_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    uint32_t stride() const { return stride_; }
    TexFormat format() const { return format_; }

    int upload(uint32_t level, const void *data, uint32_t len);
    void *map();
    const void *map() const;
    void unmap();
    void destroy();

private:
    friend class Device;
    friend class CommandList;
    uint32_t handle_;
    TexFormat format_;
    uint32_t width_, height_, stride_;
    void *mapped_;
};

class Sampler {
public:
    Sampler() : wrap_(WrapMode::Clamp), filter_(FilterMode::Nearest) {}
    WrapMode wrap() const { return wrap_; }
    FilterMode filter() const { return filter_; }
    void set(WrapMode w, FilterMode f) { wrap_ = w; filter_ = f; }

private:
    WrapMode wrap_;
    FilterMode filter_;
};

class RenderTarget {
public:
    RenderTarget() : handle_(0), color_(), depth_() {}
    bool valid() const { return handle_ != 0; }
    uint32_t handle() const { return handle_; }
    Texture2D &color() { return color_; }
    const Texture2D &color() const { return color_; }

    void destroy();

private:
    friend class Device;
    friend class CommandList;
    uint32_t handle_;
    Texture2D color_;
    Texture2D depth_;
};

class Pipeline {
public:
    Pipeline() : desc_(), alive_(false) {}
    bool valid() const { return alive_; }
    const PipelineDesc &desc() const { return desc_; }

private:
    friend class Device;
    PipelineDesc desc_;
    bool alive_;
};

class Fence {
public:
    Fence() : handle_(0) {}
    bool valid() const { return handle_ != 0; }
    uint32_t handle() const { return handle_; }

    int signal();
    int wait(int32_t timeout_ticks = -1);
    void destroy();

private:
    friend class Device;
    friend class CommandList;
    uint32_t handle_;
};

class CommandList {
public:
    CommandList();

    void begin();
    void end();

    void bind_pipeline(const Pipeline &p);
    void bind_vertex_buffer(const Buffer &b);
    void bind_index_buffer(const Buffer &b);
    void bind_texture(uint32_t slot, const Texture2D &t, const Sampler &s);
    void bind_render_target(RenderTarget &rt);
    void set_uniform(const Uniforms &u);
    void set_viewport(const Viewport &vp);
    void set_scissor(const Rect &r);
    void clear(uint32_t color_rgba, float depth = 1.0f);
    void draw(uint32_t count, uint32_t first = 0);
    void draw_indexed(uint32_t count, uint32_t first_index = 0, int32_t base_vertex = 0);
    void blit(const RenderTarget &src, RenderTarget &dst, const Rect &region);
    /*
     * Record row-copy (or alpha blend) src → dst. Executed on submit.
     * Preferred path for compositor surfaces (P20).
     */
    void blit(const Texture2D &src, RenderTarget &dst, int32_t dst_x, int32_t dst_y,
              const Rect *src_rect = nullptr, BlendMode blend = BlendMode::Alpha);

    /* DISP_OP_SUBMIT → DisplayController → GPU driver (VirGL / HW). */
    int submit(Fence *fence = nullptr);

    /* Present RT to scanout through the GPU driver. */
    int present(const RenderTarget &rt, const Rect *damage = nullptr);

    void set_device(Device *d) { dev_ = d; }

private:
    friend class Device;
    static constexpr uint32_t kCmdCap = 256u * 1024u;

    Device *dev_;
    bool recording_;
    bool ended_;
    uint32_t draw_calls_;
    uint32_t target_handle_; /* bound render target (CPU fallback head) */
    uint32_t cmd_len_;
    uint8_t cmd_[kCmdCap];

    int emit(const void *pkt, uint32_t size);
};

class Device {
public:
    Device();
    ~Device();

    /* Initialize against DisplayController (REED). No heap. */
    int init();
    void destroy();

    bool valid() const { return alive_; }
    const Caps &caps() const { return caps_; }
    Stats stats() const;

    Buffer create_buffer(BufferKind kind, uint32_t size, const void *data = nullptr);
    Texture2D create_texture(TexFormat fmt, uint32_t w, uint32_t h, uint32_t levels = 1);
    RenderTarget create_render_target(uint32_t w, uint32_t h, bool depth = false);
    Pipeline create_pipeline(const PipelineDesc &desc);
    Fence create_fence();
    CommandList create_command_list();

    int export_handle(uint32_t handle, uint32_t *token_out);
    int import_handle(uint32_t token, uint32_t *handle_out);

    /*
     * Wrap an existing texture handle (e.g. from import_handle) into Texture2D.
     * Probes width/height/stride/format via TEXTURE_MAP. Does not create a new
     * resource — caller owns destroy().
     */
    Texture2D adopt_texture(uint32_t handle);

    /* Wrap an imported buffer handle (bundle payloads, cross-process data). */
    Buffer adopt_buffer(uint32_t handle, BufferKind kind = BufferKind::Vertex);

    /* Wrap an imported render-target handle (its colour texture is adopted). */
    RenderTarget adopt_render_target(uint32_t handle);

    /* Cross-process share: import token → local Texture2D (adopt). */
    Texture2D import_texture(uint32_t token);

    /* Screen-sized RGBA8 RT helper for fullscreen present. */
    RenderTarget create_swapchain_target();

    /*
     * Connectors, modes and atomic commit.
     * Userspace only sees ids: fb_id is the framebuffer token, never a
     * kernel address.
     */
    struct ConnectorInfo {
        uint32_t connector_id;
        uint32_t connected;
        uint32_t type;        /* disp_connector_type */
        uint32_t mode_count;
        uint32_t crtc_id;
        uint32_t fb_id;
        uint32_t mm_width;
        uint32_t mm_height;
        char     name[16];
    };

    struct ModeInfo {
        uint32_t width;
        uint32_t height;
        uint32_t refresh_mhz;
        uint32_t flags;       /* DISP_MODE_* */
    };

    struct CommitResult {
        int      status;      /* DISP_COMMIT_* */
        uint32_t fence_id;    /* flip fence, 0 = completed synchronously */
    };

    int connector_count();
    /* Slot `index`; returns -1 (out->connector_id == 0) past the last one. */
    int query_connector(uint32_t index, ConnectorInfo *out);
    /* Mode `index` of a connector; returns -1 when there is no such mode. */
    int query_mode(uint32_t connector_id, uint32_t index, ModeInfo *out);

    /*
     * Atomic commit: the single way to change what is on screen.
     *   fb == 0            → turn the connector off
     *   mode_index == kKeepMode → keep the current mode, just flip
     */
    static constexpr uint32_t kKeepMode = 0xffffffffu;
    int commit(uint32_t connector_id, uint32_t fb_handle, uint32_t mode_index,
               uint32_t flags, CommitResult *out);

    /*
     * ---- 3D path: contexts + queue submission ---------------------------
     *
     * This is the pair a Vulkan driver needs from the kernel: an isolated
     * context (device/queue family) and a submit that carries dependencies.
     */
    static constexpr uint32_t kEngine3D      = DISP_ENGINE_3D;
    static constexpr uint32_t kEngineCopy    = DISP_ENGINE_COPY;
    static constexpr uint32_t kEngineCompute = DISP_ENGINE_COMPUTE;

    struct Context {
        uint32_t id = 0;
        bool valid() const { return id != 0; }
    };

    struct QueueSubmit {
        uint32_t    ctx;
        const void *cmds;
        uint32_t    size;
        uint32_t    wait_fence;    /* 0 = none */
        uint32_t    signal_fence;  /* 0 = none */
    };

    Context create_context(uint32_t engine, uint32_t priority = 8);
    void    destroy_context(Context &ctx);
    /* Submit a raw command stream on a context; real blocking wait first. */
    int     submit_queue(const QueueSubmit &s);

    /*
     * ---- render bundles (portable command IR) ---------------------------
     *
     * A raw stream references process-local handles. A bundle carries a
     * resource table of export tokens + commands that reference slots, so it
     * can be submitted to the GPU (this process) or read by another process
     * (the CPU rasterizer) with DISP_OP_BUNDLE_BIND.
     */
    struct BundleResource {
        uint32_t slot;   /* referenced by the commands */
        uint32_t kind;   /* DISP_RES_BUFFER / TEXTURE / RT */
        uint32_t token;  /* export token of the handle */
    };

    /* Build a bundle into `dst`: returns total bytes or -1. */
    int build_bundle(void *dst, uint32_t cap, const BundleResource *res,
                     uint32_t res_count, const void *cmds, uint32_t cmd_len);

    /* GPU path: resolve tokens, translate slots, submit. */
    int submit_bundle(const void *bundle, uint32_t size, uint32_t ctx_id,
                      uint32_t wait_fence, uint32_t signal_fence);

    /* CPU path: resolve a bundle token into a handle of this process. */
    int bind_bundle_resource(uint32_t token, uint32_t *handle);

    /*
     * Surface bus: named cross-process handle rendezvous
     * (app scene → rasterizer → WM surface).
     */
    int publish(const char *name, uint32_t handle, uint32_t *token);
    int lookup(const char *name, uint32_t *token);

    /*
     * Open a registered framebuffer by id. Returns an RGBA8 texture that
     * aliases the scanout buffer (compositor read path). The address is
     * mapped only because you asked for it here.
     */
    Texture2D open_framebuffer(uint32_t fb_id);

private:
    friend class CommandList;
    friend class Buffer;
    friend class Texture2D;
    friend class RenderTarget;
    friend class Fence;

    bool alive_;
    Caps caps_;

    static long call(uint32_t op, void *arg);
};

/* Backward-compat stub name used by early Kilim. */
int create_device(void);

} /* namespace reed */

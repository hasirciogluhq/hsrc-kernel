# 3D graphics — how REED, the DisplayController and Vulkan/OpenGL fit together

Status: design + first code slice (contexts, queue submit with fences).

## 1. Where REED is

REED was never the display driver. It is the **user-mode side** (UMD) and it
still exists, unchanged in role:

```
app / Kilim drawlist
        │  records DISP_CMD_*  (clear, bind, draw, blit…)
        ▼
REED userspace (userspace/sdk/reed)      ← our "GL/Vulkan-like" client library
        │  SYS_DISP_CALL / DISP_OP_SUBMIT | DISP_OP_QUEUE
        ▼
DisplayController (kernel builtin)       ← resource broker + command translator
        │  handles → resolved gpu_cmd_* packets
        ▼
GPU kernel driver (KMD) — virtio_gpu / bga
        │  hardware queue / VirGL SUBMIT_3D / scanout
        ▼
GPU → (render target) → atomic commit → scanout
```

So the split is:

| Layer | Who | Responsibility |
|---|---|---|
| UMD | `userspace/sdk/reed` + (future) Vulkan ICD | API translation, command buffer building, shaders |
| KMD contract | `include/kernel/contracts/display_kmd.h` | memory, contexts, submission, interrupts, scanout |
| Subsystem | `src/subsystems/graphics/*` | policy: objects, handles, fences, commit, hotplug |

The DisplayController **is not "framebuffer → scanout" only**. It also owns:
handles (buffers/textures/RTs), fences (real blocking waits), cross-process
tokens, the surface bus, GPU contexts, and the `disp_cmd_* → gpu_cmd_*`
translation the drivers consume. Scanout is just one of its outputs.

## 2. Why this shape is API-compatible (Vulkan, OpenGL, later D3D)

The kernel contract is deliberately the same *stable core* that DRM and WDDM
use, because every graphics API needs exactly these primitives:

| API concept | Our kernel primitive |
|---|---|
| `VkInstance` / `VkDevice` | `Device::create_context(engine, priority)` (`DISP_OP_CONTEXT`) |
| `VkQueue` / queue family | context + `DISP_OP_QUEUE` (engine: 3D / copy / compute) |
| `VkCommandBuffer` | REED command stream, packaged as a **render bundle** (`DISP_OP_BUNDLE`) |
| `VkBuffer` / `VkImage` | buffer / texture handles (`DISP_OP_BUFFER/TEXTURE_*`) |
| `VkFence` / `VkSemaphore` | `DISP_OP_FENCE_*`, wait-before-submit + signal-on-complete |
| `VkSwapchainKHR` + present | render target + `DISP_OP_COMMIT` (atomic commit) |
| `VkPipeline` / render pass | driver-owned blobs referenced by handle |
| SPIR-V / GLSL shaders | compiled **in userspace**, uploaded as blobs |

Nothing in the kernel knows what a shader, a descriptor set or a render pass
is. That is why the API can evolve (GL → Vulkan → whatever) without touching
the DisplayController: the kernel ABI is engine-agnostic.

## 3. What is implemented today

* contexts: `DISP_OP_CONTEXT` (create/destroy, engine + priority, per-pid owner)
* queue submit: `DISP_OP_QUEUE` with `wait_fence` (real blocking wait) and
  `signal_fence` (signalled on completion)
* command translation: `disp_cmd_*` (handles) → `gpu_cmd_*` (resolved views)
* **render bundles**: `DISP_OP_BUNDLE` (submit with slot→handle resolution) and
  `DISP_OP_BUNDLE_BIND` (cross-process resource bind for the CPU backend)
* fences: kevent-backed, so a waiting client really sleeps
* memory: buffer/texture/RT handles with pid ownership + mapping on request
* presentation: `DISP_OP_COMMIT` (validate → set_mode → flip) or
  `DISP_OP_SCANOUT` for a one-shot transient flip
* surface bus: `publish`/`lookup` name → token (app → rasterizer → WM)

### The portable unit is a *bundle*, not a raw stream

A raw `disp_cmd_*` stream references **process-local handles**, so it cannot
cross a process boundary — claiming otherwise was wrong. The transportable
form is a **render bundle**:

```
bundle = disp_bundle_header | disp_bundle_res[res_count] | disp_cmd_*[cmd_len]
         { magic, version,   { slot, kind, export token }     handles replaced
           res_count,          …                              by resource slots
           cmd_len }
```

* `DISP_OP_BUNDLE` (GPU path): the kernel resolves each token into a
  caller-owned alias, rewrites the slot references to handles, translates to
  `gpu_cmd_*` and submits to the GPU driver. Aliases are released after
  submission; shared memory is refcounted so nothing is freed early.
* `DISP_OP_BUNDLE_BIND` (CPU path): any process — the rasterizer — resolves a
  bundle token into its own handle, maps it and rasters into its surface.

So: **one bundle format, two backends.** The compositor never sees a command
stream at all — only the finished surface (texture handle via the surface bus),
which is what keeps it renderer-agnostic.

## 4. What is still missing (ordered phases)

**P1 — GPU memory model (foundation for real 3D)**
GPU virtual addresses (`GPUVM`-style), VRAM vs system memory classes,
residency list per submit, eviction. Today buffers are CPU pointers;
hardware needs handles → device addresses.

**P2 — Queues and synchronisation**
Per-engine rings (3D/copy/compute), timeline semaphores (monotonic counters),
multiple frames in flight, submit batching. `wait_fence`/`signal_fence`
already have the right shape.

**P3 — Shaders and pipelines**
A pipeline create op that takes SPIR-V / ISA blobs from userspace
(kernel validates size + address only), plus a small pipeline cache.
Shader compilation is a UMD job — never the kernel's.

**P4 — Command IR v2**
Versioned TLV chunks (like `drm_amdgpu_cs_in`): descriptor sets, dynamic
state, indirect draws, timestamp queries. Keep v1 decoding for compatibility.

**P5 — Swapchain semantics**
Queue of presentable images, present fences, damage rectangles, vblank
timestamps, page-flip events to userspace.

**P6 — Vulkan ICD**
A userspace library exporting `vk_icdGetInstanceProcAddr` + a JSON manifest,
implemented on top of REED. OpenGL then comes almost free via **Zink**
(GL → Vulkan → our ICD). A native Mesa gallium driver can come later with the
same kernel ABI.

## 5. What each renderer path looks like

```
GPU path:  app → REED (UMD) → bundle → DISP_OP_BUNDLE(ctx) → KMD submit → GPU
                                                                         │ RT
CPU path:  app → REED (UMD) → bundle → userspace/rasterizer (BUNDLE_BIND,
                                        clip, raster, depth) → surface     │
                                                                         ▼
                                                 window-manager composite
                                                                         ▼
                        DISP_OP_COMMIT → DisplayController → KMD flip → screen
```

The compositor does not care which path produced a surface: both arrive as
texture handles (surface bus), both are committed the same way.

## 6. Non-goals (explicit)

* no in-kernel rasterization, no in-kernel compositing
* no in-kernel shader compilation or pipeline validation beyond size/address
* no API-specific types in the kernel ABI

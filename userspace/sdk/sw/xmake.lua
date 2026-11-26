local ROOT = os.projectdir()

-- Shared userspace software raster core: clip / barycentric / depth / blend.
-- Used by the CPU rasterizer *and* by Reed's submit fallback, so a machine
-- without a 2D/3D engine still gets a composited desktop.
target("sdk-sw")
    set_kind("static")
    set_default(false)
    kernel_cross_target()
    add_files(path.join(ROOT, "userspace/sdk/sw/raster.cpp"),
              path.join(ROOT, "userspace/sdk/sw/exec.cpp"))
    add_includedirs(path.join(ROOT, "include"), {public = true})
    add_defines("USERMODE")
    add_cxxflags(kernel_cxxflags(), {force = true})
    set_targetdir(path.join(ROOT, "build/userspace/lib"))

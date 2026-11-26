-- CPU rasterizer: userspace program (bundle in → clipped/depth raster → WM).
define_app("rasterizer",
    {"userspace/rasterizer/main.cpp",
     "userspace/rasterizer/bundle_runner.cpp"},
    nil, nil, nil, kGuiLibs)

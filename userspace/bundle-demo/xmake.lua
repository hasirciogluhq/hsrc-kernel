-- CPU 3D demo: publishes a render bundle, never draws a pixel itself.
define_app("bundle-demo",
    {"userspace/bundle-demo/main.cpp"},
    nil, nil, nil, kGuiLibs)

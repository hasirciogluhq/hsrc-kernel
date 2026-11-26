-- Layer 1 tests: pure logic compiled for the HOST.
--
--   xmake build test-host      -> build + run, non-zero exit on failure
--
-- tests/host/shim is added BEFORE include/ so kernel/klock.h (CPU assembly)
-- resolves to the single-threaded host shim. Every other header still comes
-- from include/.
local ROOT = os.projectdir()

target("test-host")
    set_kind("binary")
    set_default(false)
    kernel_host_target()
    add_includedirs(path.join(ROOT, "tests/host/shim"))
    add_includedirs(path.join(ROOT, "include"))
    add_includedirs(path.join(ROOT, "tests/host"))
    add_files(path.join(ROOT, "tests/host/*.c"))
    add_files(path.join(ROOT, "src/kernel/heap.c"))
    add_files(path.join(ROOT, "src/lib/string.c"))
    add_cflags("-O1", "-g", "-Wall")
    set_targetdir(path.join(ROOT, "build/tests"))
    set_filename("host-tests")
    after_build(function (target)
        local exe = path.join(ROOT, "build/tests/host-tests")
        os.execv(exe, {})
    end)

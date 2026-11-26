kernel-project-root-directory/
├── boot/
│   ├── bootloader/
│   ├── entry/
│   └── startup/
│
├── arch/
│   ├── x86_64/
│   │   ├── cpu/
│   │   ├── interrupts/
│   │   ├── paging/
│   │   ├── context/
│   │   └── syscall/
│   └── aarch64/
│
├── hal/
│   ├── cpu/
│   ├── memory/
│   ├── interrupt/
│   ├── timer/
│   ├── dma/
│   └── pci/
│
├── kernel/
│   ├── core/
│   ├── process/
│   ├── thread/
│   ├── scheduler/
│   ├── synchronization/
│   ├── ipc/
│   ├── syscall/
│   └── panic/
│
├── mm/
│   ├── physical/
│   ├── virtual/
│   ├── heap/
│   ├── slab/
│   └── address_space/
│
├── drivers/
│   ├── bus/
│   ├── storage/
│   ├── network/
│   ├── input/
│   ├── display/
│   ├── gpu/
│   └── audio/
│
├── subsystems/
│   ├── graphics/
│   ├── networking/
│   ├── filesystem/
│   ├── security/
│   └── power/
│
├── runtime/
│   ├── memory/
│   ├── constructors/
│   ├── strings/
│   ├── containers/
│   └── synchronization/
│
├── include/
│   └── kernel/
│       ├── interfaces/
│       ├── types/
│       └── contracts/
│
├── tests/
│   ├── unit/
│   ├── integration/
│   └── hardware/
│
├── tools/
├── linker/
├── scripts/
├── docs/
└── build/
---

## Graphics subsystem — current mapping

| Target topology | This tree (now) |
|---|---|
| `subsystems/graphics/` | `src/subsystems/graphics/` (DisplayController: core, KMS, resources, EDID) |
| `drivers/display/` | `src/drivers/display/{virtio,bga}/` (display engine KMDs) |
| `include/kernel/contracts/` | `include/kernel/contracts/display*.h` |
| `include/kernel/types/` | `include/kernel/types/display.h` |
| `tests/` | *pending* — no graphics tests yet |

Still to migrate later: `boot/`, `hal/`, `mm/`, `kernel/{core,process,…}`,
`drivers/{bus,storage,network,input}` (today under `src/{arch,drivers,kernel,lib}`).

# hsrc-kernel — Task Listesi

> Plan: `plan.md`. Sıralama = bağımlılık sırası. Bir task ancak **kabul kriteri** karşılanınca ✅.
> Kural: her kod task'ı en az bir test case ile birlikte kapanır.
>
> **Durum (FAZ 0+1+2 turu):** FAZ 0 ✅, FAZ 1 ✅, FAZ 2 ✅ — build yeşil,
> `scripts/test.sh` → layer 1 (host) PASS + layer 2 (kernel) **22/22 PASS**,
> varsayılan boot sağlıklı (GUI stack ready, 5 app ring-3, PANIC/#PF yok).
> Açık P0: **B2** (kstack canary ilk `write` syscall'ında bozuluyor) — daraltıldı, kök neden aranıyor.

---

## FAZ 0 — Test & gözlemlenebilirlik iskeleti — ✅ TAMAM

- [x] **T0.1** `tests/host/` katmanı + `xmake build test-host`
  Dosya: `tests/host/{main.c,host_test.h,heap_test.c,string_test.c}`, `tests/host/shim/kernel/klock.h`, `xmake/hosttests.lua`
  Kapsam (gerçekleşen): heap alloc/free/realloc/aligned-overlap/coalesce/poison/redzone/double-free/exhaustion + kernel `string.c`
  (memcpy/memmove overlap, str*, strstr/strchr). `sw_raster`/`edid`/`bundle` host'ta derlenemediği için kernel kunit'e bırakıldı.
  Kabul: ✅ `xmake build test-host` → **10 case / 199 check / 0 failure**, hata varsa exit≠0.
  Not: kernel `klock.h` CPU asm'ı host'ta derlenmez → `tests/host/shim` ile no-op spinlock (tek iş parçacıklı).

- [x] **T0.2** `scripts/test.sh` — tek komut, iki katman
  Katman 1: host testleri. Katman 2: QEMU `-append "kunit=1"` → serial TAP parse → `[kunit] DONE` bekler.
  Yeni: kernel **multiboot cmdline** desteği (`kunit=1`, `kstackpanic=1`, `loglevel=N`) — CI imajı değiştirmeden test açar.
  Kabul: ✅ `scripts/test.sh` → `== RESULT: PASS ==`, `not ok` varsa exit≠0. `SKIP_HOST=1` / `SKIP_KERNEL=1` / `TEST_TIMEOUT=N` destekli.

- [x] **T0.3** kunit TAP çıktısı makine-okur
  Biçim: `[kunit] 1..N`, `[kunit] ok N - suite.case`, `[kunit] not ok N - ...`,
  `[kunit] # file:line iddia`, `[kunit] PASS n/n | FAIL f/n`, `[kunit] DONE`.
  Kabul: ✅ `scripts/test.sh` bu satırları parse ediyor.

- [x] **T0.4** Kernel case seti 13 → **22**
  Eklenenler: `vmm.vmm_protect_revokes_write`, `vmm.vmm_unmap_bumps_tlb_gen`, `vmm.vmm_identity_map_mmio`,
  `mm.mm_readonly_fault_not_writable`, `mm.mm_protect_demotes_mapping`, `mm.mm_stack_overflow_reports`,
  `kstack.kstack_canary_detects_overflow`, `heap.heap_poison_and_redzone`, `sched.sched_stats_consistency`.
  Kabul: ✅ 22 case, `scripts/test.sh` yeşil.
  Açık: `tmpfs.mkdir` (B1) ve `addrspace.isolation` case'leri hâlâ yok.

- [x] **T0.5** Heap poison + redzone + double-free dedektörü
  Dosya: `src/kernel/heap.c`, `include/kernel/heap.h`
  API: `heap_set_poison()` (runtime anahtar; `HEAP_POISON_ALLOC 0xAA` / `HEAP_POISON_FREE 0xDD`),
  blok sonunda `HEAP_REDZONE`, 16 girişli freed-pointer quarantine → `heap_overruns()` / `heap_double_frees()`,
  `heap_block_capacity()` (test için).
  Kabul: ✅ `heap.heap_poison_and_redzone` (kernel) + `heap.poison_redzone_double_free` (host).
  Not: kstack için donanım guard page yerine canary+ESP (FAZ 1 / T1.4) geçerli.

---

## FAZ 1 — Bellek doğruluğu  (P0, delik kapatma) — ✅ TAMAM

- [x] **T1.1** `mm_protect(p, addr, len, prot)` + `SYS_MPROTECT`(**310**)
  Dosya: `src/kernel/mm.c`, `include/kernel/mm.h`, `include/kernel/syscall.h`, `src/kernel/syscall.c`, `include/user/sdk/mmap.hpp`
  Not: bugün VMA split yok → aralık **tek VMA** içinde olmalı, aksi halde `-EINVAL` (yarım iş yapmak yerine reddeder).
  PROT_EXEC kabul edilir ama NX olmadığı için etkisiz (plan non-goals).
  Kabul: ✅ `mm_protect` VMA prot'unu günceller + PTE'yi yeniden yazar; `vmm.vmm_protect_revokes_write` geçiyor.

- [x] **T1.2** `fault_map_vma_page()` PROT zorlaması
  Bugün: her fault sayfası `VMM_USER|VMM_WRITE`. Düzeltildi: `VMM_WRITE` yalnız `v->prot & PROT_WRITE` ise.
  Ayrıca `mm_fault` `-2` (`MM_FAULT_STACK_OVERFLOW`) döndürebiliyor; exception.c bunu ayrı raporluyor.
  Kabul: ✅ `vmm_map_translate_unmap` + PROT testleri yeşil; boot'ta regresyon yok.

- [x] **T1.3** TLB shootdown: `as->tlb_gen` + `as->active_mask` + IPI (mevcut `LAPIC_IPI_VECTOR`)
  Dosya: `src/kernel/vmm.c` (`vmm_protect_pages`, `vmm_bind_cpu/unbind_cpu`, `vmm_tlb_flush_local*`), `src/kernel/smp.c` (`ipi_dispatch` → flush), `src/kernel/scheduler.c` (`sched_bind_as`)
  Tasarım: her PTE mutasyonu `tlb_gen++`; scheduler CR3 değişiminde CPU'yu AS'e bind/unbind eder; sadece bağlı CPU'lara IPI gider (fırtına yok).
  Kabul: ✅ `vmm.vmm_unmap_bumps_tlb_gen`, `vmm.vmm_protect_revokes_write`; 4 vCPU boot stabil.

- [x] **T1.4** kstack taşma koruması (canary + ESP bounds)
  Dosya: `include/kernel/process.h` (`PROC_KSTACK_CANARY`), `src/kernel/process.c` (`process_kstack_ok/report`), `src/kernel/scheduler.c` (her tick), `src/kernel/syscall.c` (syscall giriş/çıkış)
  Karar: donanım guard page **yok** — kernel heap identity-mapped, delik açmak her AS'i bozmak demek. Yerine canary + ESP bounds.
  Davranış: ilk tespitte thread başına **bir kez** `[kstack] CORRUPT ...` logu; `kstackpanic=1` (env) ile ölümcül.
  Kabul: ✅ `kstack.kstack_canary_detects_overflow`.

- [x] **T1.5** user stack taşma raporu
  `fault_grow_stack` reserve dışına çıkan erişimde `MM_FAULT_STACK_OVERFLOW` döner; exception.c
  `[exc] stack overflow tid=... va=... esp=... eip=...` basar (eskiden sadece "killing user process" vardı).
  Kabul: ✅ kod yolu + log mevcut; kasıtlı özyineleme testi manuel doğrulanmadı (aşağıya not).

- [x] **T1.6 (ek)** `process_kstack_overlaps(addr,len)` guard'ı + `/dev/disp` buffer map yolunda kullanımı
  Dosya: `src/kernel/process.c`, `src/kernel/ksym.c`, `src/subsystems/graphics/resource.c`
  Amaç: `vmm_map_buf_user` sayfa yuvarladığı için yanlış uzunluk, komşu kernel heap'ini (kstack dahil) ring-3'e açabilir. Artık overlap reddediliyor + `KLOG_ERR`.
  Kabul: ✅ derleniyor, boot'ta guard tetiklenmedi (mevcut bozulma bu yoldan gelmiyor).

---

## FAZ 2 — Scheduler ölçeklenebilirliği — ✅ TAMAM (runqueue listesi yerine türetilmiş index)

- [x] **T2.1** `pick_next` O(runnable): türetilmiş **ready index**
  Dosya: `src/kernel/scheduler.c` (`g_ready[]`, `g_ready_n`, `index_rebuild_locked`, `index_sync_locked`)
  Tasarım kararı: per-CPU/priority runqueue yerine **tek türetilmiş index** — dizi, tablonun *cache*'i;
  her state değişimi `scheduler_ready_dirty()` çağırır, bir sonraki scheduler girişi tek geçişte kurar.
  Yetkili kaynak hep `g_procs[]` olduğu için kayıp bir invalidation yalnızca bir tur gecikme yaratır, yanlış seçim yaratmaz;
  ayrıca 64 tick'te bir zorunlu yenileme (güvenlik ağı) var.
  Kabul: ✅ ölçüldü — 12288 tick'te **1564 rebuild × 8192 = 12.8M slot kontrolü**
  (eski kod: tick başına ≥8192 → 100M+; ≈**%87 düşüş**, hedef ≥%80).
  Ölçüm: `loglevel=3` + `[sched] ticks=... rebuilds=... scans=...` satırı.

- [x] **T2.2** Uyku listesi: `wake_tick` sıralı `g_sleep[]`, lineer tarama kaldırıldı
  `scheduler_wake_sleepers()` artık sadece sıradaki deadline'a bakıyor (sorted, `break`), event-only bekleyenler listede değil.
  Kabul: ✅ `sched.sched_stats_consistency` + boot'ta 4 CPU stabil, `sleeping=1` ölçümü doğru.

- [x] **T2.3** wake→hedef CPU ipucu
  `process_wake()` → `scheduler_idle_cpu_hint()` (home core önce) → `p->wake_cpu`; `pick_score()` +200 bonus;
  `scheduler_kick_cpu()` ile tek CPU'ya IPI (broadcast yerine).
  Kabul: ✅ derleniyor/ölçülüyor; 4 CPU'da runnable dağılıyor (`runnable=4` gözlemlendi).
  Not: dağılımın adil olduğu *nicel* test henüz yok (bkz. doğrulanmayanlar).

- [x] **T2.4** Sayaçlar görünür
  `sched_stats_t {ctx_switches, ticks, runnable, ready_peak, sleeping, tick_us, ready_rebuilds, slot_scans}` +
  `scheduler_stats()`; `sys_info_t` sonuna `ctx_switches/runnable/tick_us` eklendi (SYS_SYSINFO ile kullanıcıya açık).
  Kabul: ✅ `sched.sched_stats_consistency` (index ↔ tablo tutarlılığı); UI tarafında Activity Monitor'e bağlanması **kaldı**.

- [x] **T2.5 (bonus)** Kernel **multiboot cmdline**: `kunit=1`, `kstackpanic=1`, `loglevel=N`
  Dosya: `src/kernel/main.c`. CI/ölçüm için imajı değiştirmeden davranış değiştirme.

---

## FAZ 3 — Ertelemeli iş (kthread + ktimer + workqueue)

- [ ] **T3.1** `kthread_create/join/exit` (kstack + isim + `process_t` slotu)
  Kabul: kunit `kthread.create_join`; boot'ta 1 örnek kernel thread çalışır.

- [ ] **T3.2** `ktimer` (oneshot + periodic + cancel), timer IRQ'dan sadece kuyruğa atar
  Kabul: `ktimer.oneshot`, `ktimer.periodic_cancel`; sapma ≤1 tick.

- [ ] **T3.3** `workqueue_submit/flush` (kthread bağlamında çalışır)
  Kabul: `wq.order_and_flush`.

- [ ] **T3.4** `DisplayController` tick'ini timer-IRQ'dan workqueue'ya taşı (kanıt niteliğinde ilk kullanıcı)
  Kabul: ekran akıcı; `drivers_poll` çağrı sayısı düşer.

- [ ] **T3.5** `kevent`/`SYS_SLEEP` üzerine ktimer tabanlı timeout birleşimi (çift yol kalmasın)
  Kabul: `sync.timeout_via_ktimer`, mevcut davranış gerilemiyor.

---

## FAZ 4 — Syscall yüzeyi + ABI manifesti

- [ ] **T4.1** `include/kernel/manifests/syscall.def` ve `export.def`; `syscall.c` switch + `ksym.c` tablosu **üretilir**
  Kabul: host test `syscall.def_matches_handlers` (0 fark), `export.def_matches_ksyms`.

- [ ] **T4.2** `stat` / `fstat` (boyut, izin, tür) — `lseek(SEEK_END)` hilesi biter
- [ ] **T4.3** `pipe` + `dup` / `dup2`
- [ ] **T4.4** `poll` (POSIX yüzeyi; epoll iç motoru yeniden kullanılır)
- [ ] **T4.5** `ioctl` syscall'ı (VFS `f_op->ioctl` yolu zaten var) — TTY modu için ilk müşteri
- [ ] **T4.6** `brk`/`sbrk`, `fsync`, `truncate`/`ftruncate`
- [ ] **T4.7** `chmod` / `chown`, `symlink` / `readlink` / `link`
- [ ] **T4.8** `setrlimit`, `setsid`, `setuid`/`setgid` (en az gerçek uid/euid yolu)
- [ ] **T4.9** `SYS_EXECVE` (veya `SYS_SPAWN` genişletmesi) + `SYS_FORK` stub'ının kaldırılması
- [ ] **T4.10** Numaralandırma hijyeni: 1–99 POSIX, 200–249 kernel-yerel, 250–299 süreç/IPC, 300+ handle/VM, 400+ grafik; eski numaralar alias
  Kabul: 0 duplicate; mevcut `.hxe` binary'leri çalışmaya devam eder.
- [ ] **T4.11** uçtan uca `tests/user/` : shell pipeline (`cmd | cmd`) exit=0

---

## FAZ 5 — Runtime (CRT0/TLS) + dizin/manifest düzeni

- [ ] **T5.1** `ld/crt0.S` + `userspace/sdk/core/crt.cpp`; `ld/user.ld` → `ENTRY(_start)`
- [ ] **T5.2** `.init_array` / `.fini_array` toplama + `pack_exec` kopyalama
- [ ] **T5.3** TLS kurulumu (`SYS_SET_TLS`) + thread-local `errno`
- [ ] **T5.4** `argc/argv` stack üzerinden (SYS_GETARGV yolu korunur, geri uyumlu)
- [ ] **T5.5** `include/kernel/api/` katmanı (kmod'a açık, kararlı yüzey) — `mem.h sync.h irq.h time.h log.h thread.h driver.h`
- [ ] **T5.6** Dizin taşıma: `mm/`, `hal/`, `boot/`, `tests/{host,kernel,user}` (hedef: `docs/the folder structure tapology.md`)
- [ ] **T5.7** Doc seti: `docs/networking-architecture.md` (yeni istek), `docs/syscall-abi.md`, `docs/testing.md`
  Kabul: doc'ta her bölüm kod yolu referansı veriyor; `new-features.md` tasarım doc'una dönüşür.

---

## Bilinen açık bug'lar (kaybolmasın)

- [ ] **B1** tmpfs mount'unda kök inode `i_private == NULL` → `mkdir` **ENOTDIR**.
  Şimdiki geçici durum: `/tmp` FAT kökünde. Doğru çözüm: VFS inode refcount.
  Kabul: `tmpfs.mkdir` kunit case yeşil (T0.4'ün ilk case'i).

- [ ] **B2 (P0, bu turda bulundu)** Kernel stack canary ilk `write` (SYS_WRITE=4) sırasında bozuluyor —
  **her user process'te**, hatta hiç mmap/DISP çağrısı yapmadan. Donanım/QA değil, gerçek bellek bozulması.

  Kanıt (serial, tekrarlanabilir):
  ```
  [E] [kstack] CORRUPT tid=6 name=window-manager.exec where=syscall-exit base=0x1552c60
      top=0x1554c60 esp=0x1554b80 canary=0x0 w1=0x0 below=0x0,0x0
      ustack=0x1555000+1048576 image=0x1766000+8503296
  [E] [syscall] first hit while inside n=4
  ```
  Aynı imza tid=7 os-shell, tid=8 rasterizer, tid=9 bundle-demo için de var (idle thread'lerde yok).

  Daraltılmış bilgiler:
  - Bozulan: `kstack_base[0..1]` ve `kstack_base[-1..-2]` → **16 bayt sıfır**, kstack'in kendi heap
    header'ı da (size/magic) sıfırlanıyor. Önceki koşuda aynı yerler `0xffffffff/0xfff8fff8` (piksel deseni) idi.
  - Zamanlama: `copy_from_user` sonrası audit **temiz**, `vfs_write` sonrası audit **bozuk** → ilk `write`
    syscall'ının içinde (chunk=2 bayt, enc=5) oluyor.
  - `mm_mmap` ve `process_ensure_ustack` memset'leri audit'lendi: **tetiklemiyor**.
  - `process_kstack_overlaps` guard'ı (display buffer map yolu) **tetiklenmiyor**.
  - HIPOTEZ: `vfs_write` zinciri (devtmpfs `cons_write` → `console_write` → `vga_putc`/`serial_putc`)
    ya da bu syscall sırasında çalışan preempt/timer yolu, başka bir heap bloğuna 16 bayt sıfır yazıyor.

  Sıradaki adım: ① `vfs_write` içine nokta-nokta audit (vfs_core → f_op->write → devtmpfs → console)
  ② vga/serial write'ı geçici kapatıp A/B testi ③ `-s -S` + lldb watchpoint (`gdb-remote`) ile yazanı yakala.
  Kabul: 4 app'in hiçbirinde `[kstack] CORRUPT` yok.

## Bu turda doğrulanmayanlar

- Kasıtlı user-stack özyineleme testi manuel koşulmadı; dönüş kodu `mm.mm_stack_overflow_reports` ile test ediliyor.
- `mm_protect` için *ring-3* uçtan uca testi yok; syscall'ın çağırdığı `mm_protect`/`mm_fault` yolları kunit'te
  (sentetik process) doğrulanıyor — syscall 1 satır passthrough.
- TLB shootdown'ın ikinci CPU'da stale mapping'i gerçekten sildiği stres testi yapılmadı;
  kunit `tlb_gen` artışını ve bind/unbind maskesini doğruluyor.
- FAZ 2 / T2.3: wake→CPU ipucunun adil dağılım sağladığı nicel olarak ölçülmedi (tasarım + boot sağlığı).
- FAZ 2 / T2.4: sayaçlar kernel tarafında hazır; **Activity Monitor UI'de henüz gösterilmiyor**.
- `tmpfs.mkdir` (B1) ve `addrspace.isolation` kunit case'leri henüz yazılmadı.
- Host katmanında `sw_raster` / `edid-dmt` / `bundle` testleri yok (host'ta derlenemiyorlar; kernel kunit'e ait).

---

## Sıradaki adım

**B2** avı (kstack bozulması) → sonra **FAZ 3** (kthread/ktimer/workqueue; networking'in ön koşulu).
B2 için altyapı hazır: `scripts/test.sh` + `kstackpanic=1` ile deterministik boot.

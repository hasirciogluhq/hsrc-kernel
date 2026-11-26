# hsrc-kernel — Task Listesi

> Plan: `plan.md`. Sıralama = bağımlılık sırası. Bir task ancak **kabul kriteri** karşılanınca ✅.
> Kural: her kod task'ı en az bir test case ile birlikte kapanır.

---

## FAZ 0 — Test & gözlemlenebilirlik iskeleti  (önce bu)

- [ ] **T0.1** `tests/host/` katmanı + `xmake test-host` hedefi
  Dosya: `tests/host/*.cpp`, `xmake/test.lua`
  Kapsam: `sw_raster`, `sw_exec`, `dmt/edid parse`, `bundle patch`, `vfs_path_normalize`
  Kabul: `xmake test-host` → `ok/FAIL` + çıkış kodu; ≥5 case.

- [ ] **T0.2** `scripts/test.sh` — host + kernel katmanını tek komutta koştur
  Kabul: host biter → QEMU `kunit=1` boot → serial TAP parse → `not ok` varsa exit≠0.

- [ ] **T0.3** `src/kernel/kunit.c` TAP çıktısını makine-okur hale getir
  Kabul: `ok N - suite.case` / `not ok N - suite.case`, sonda `# FAIL n/m` özeti.

- [ ] **T0.4** Kernel case setini 13 → ≥20'ye çıkar
  Öncelikli case'ler: `tmpfs.mkdir` (bilinen ENOTDIR bug'ı), `vfs.path_normalize`,
  `addrspace.isolation` (user kernel VA okuyamaz), `vma.overlap`, `mmap.alloc_free`.
  Kabul: ≥20 case, `scripts/test.sh` yeşil.

- [ ] **T0.5** Heap poison/redzone + guard'lı kstack (debug build)
  Dosya: `src/kernel/heap.c`, `include/kernel/heap.h`
  Kabul: `heap.double_free_detected`, `heap.poison_pattern` case'leri; release'te kapalı (`CONFIG_HEAP_POISON`).

---

## FAZ 1 — Bellek doğruluğu  (P0, delik kapatma)

- [ ] **T1.1** `mm_protect(p, addr, len, prot)` + `SYS_MPROTECT`(400+)
  Dosya: `src/kernel/mm.c`, `include/kernel/mm.h`, `include/kernel/syscall.h`, `src/kernel/syscall.c`
  Kabul: `mm.protect_write_denied` — PROT_READ map edilen sayfaya yazma #PF err=0x3 ile reddedilir.

- [ ] **T1.2** `fault_map_vma_page()` PROT zorlaması
  Bugün: her fault sayfası `VMM_USER|VMM_WRITE`. Düzelt: `v->prot` → `VMM_WRITE` yalnız `PROT_WRITE` ise.
  Kabul: `mm.readonly_fault_not_writable`; mevcut uygulamalar bozulmuyor (smoke boot + 3 app).

- [ ] **T1.3** TLB shootdown: per-AS generation + IPI (`as->active_cpus` maskesi)
  Dosya: `src/kernel/vmm.c`, `src/kernel/smp.c`, `include/kernel/vmm.h`
  Kabul: `mm.tlb_generation_bump` unit + 2 CPU'da munmap yarışı 10 dk stress'te bozulma yok.

- [ ] **T1.4** kstack guard page (kstack altına dokunulmaz sayfa + #PF raporu "stack overflow tid=N")
  Kabul: kunit `kstack.guard_present`; kasıtlı özyineleme → anlamlı log, sessiz bozulma yok.

- [ ] **T1.5** user stack guard + reserve dışı büyüme reddi raporu (va + tid loglanır)
  Kabul: `mm.stack_overflow_reports_va`.

---

## FAZ 2 — Scheduler ölçeklenebilirliği

- [ ] **T2.1** Ready runqueue'ları (per-CPU + priority bucket), `pick_next` O(runnable)
  Dosya: `src/kernel/scheduler.c`
  Kabul: tick başına slot kontrolü ölçümü ≥%80 düşer; `sched.priority_preempt` korunur.

- [ ] **T2.2** `has_waiting_ready()` / `scheduler_wake_sleepers()` lineer taramayı kaldır (uyku listesi / timer wheel)
  Kabul: timer IRQ içindeki tarama O(1)/O(log n); preempt sapması artmıyor.

- [ ] **T2.3** wake→hedef CPU seçimi (mevcut `home_cpu`/SMT paketleme sezgiseli ile uyumlu)
  Kabul: 4 thread 4 CPU'ya dağılır, tek CPU'ya yığılmaz (serial ölçüm).

- [ ] **T2.4** Sayaçlar: `sched_switch/sec`, tick süresi, runqueue uzunluğu → Activity Monitor'de görünür
  Kabul: `proc_page_t`/`sys_info_t` alanı + UI'de okunuyor.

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

## Bilinen açık bug (kaybolmasın)

- [ ] **B1** tmpfs mount'unda kök inode `i_private == NULL` → `mkdir` **ENOTDIR**.
  Şimdiki geçici durum: `/tmp` FAT kökünde. Doğru çözüm: VFS inode refcount.
  Kabul: `tmpfs.mkdir` kunit case yeşil (T0.4'ün ilk case'i).

---

## Sıradaki adım (onay bekliyor)

Başlangıç önerisi: **FAZ 0 / T0.1–T0.4** → ardından **FAZ 1 / T1.1–T1.3**.

# hsrc-kernel — Task Listesi

> Plan: `plan.md`. Sıralama = bağımlılık sırası. Bir task ancak **kabul kriteri** karşılanınca ✅.
> Kural: her kod task'ı en az bir test case ile birlikte kapanır.
>
> **Durum (FAZ 3 + CLI-first turu):** FAZ 0 ✅, FAZ 1 ✅, FAZ 2 ✅, FAZ 3 çekirdek ✅
> (`kthread`+`ktimer`+`workqueue`), CLI-first boot ✅, process callbacks (T3.6) ✅.
> Build yeşil; `scripts/test.sh` → layer 1 (host) PASS + layer 2 (kernel) **35/35 PASS**.
> Varsayılan boot **konsol** (`-display none` + `hsrc>` istemi, 5 proc, PANIC/`[exc]` yok);
> `gui=1` ile eski GUI yolu çalışıyor.
> Açık P0: **B2** (user process varken kstack bozulması) ve **B3** (SMP'de kernel thread
> blokajdan uyanınca ölüyor). Detay + elenen hipotezler aşağıda.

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

## FAZ 3 — Ertelemeli iş (kthread + ktimer + workqueue) — ✅ ÇEKİRDEK TAMAM

- [x] **T3.1** `kthread_create/join/exit` (kstack + isim + `process_t` slotu)
  Kabul: kunit `ktimer.kthread_create_join` ✅; boot'ta `kworker` kernel thread'i çalışıyor.
  Not: `kthread_create` sadece `process_create` + trampoline sarmalayıcı; ayrı bir thread modeli yok.

- [x] **T3.2** `ktimer` (oneshot + periodic + cancel), timer IRQ'dan sadece kuyruğa atar
  Kabul: `ktimer.ktimer_oneshot`, `ktimer.ktimer_periodic_cancel`, `ktimer.ktimer_params_rejected` ✅
  Uygulama: `src/kernel/ktimer.c`, `KTIMER_MAX=32`, tick tabanlı deadline (`scheduler_tick_us`),
  callback'ler IRQ bağlamında (kısa iş kuralı) → ağır iş `workqueue_submit`.

- [x] **T3.3** `workqueue_submit/flush` (kthread bağlamında çalışır)
  Kabul: `wq.wq_order_and_flush` ✅ (FIFO sıra korunuyor, `flush` kuyruk boşalınca dönüyor).

- [ ] **T3.4** `DisplayController` tick'ini timer-IRQ'dan workqueue'ya taşı
  Kabul: ekran akıcı; `drivers_poll` çağrı sayısı düşer.
  Neden beklemede: SMP'de kernel thread uyanma yolu B3'ten etkileniyor; önce B3.

- [ ] **T3.5** `kevent`/`SYS_SLEEP` üzerine ktimer tabanlı timeout birleşimi (çift yol kalmasın)
  Kabul: `sync.timeout_via_ktimer`, mevcut davranış gerilemiyor.

- [x] **T3.6** Process callbacks (ObRegisterCallbacks benzeri, sürücüler için)
  Ne: `include/kernel/process_callbacks.h` + `src/kernel/process_callbacks.c`; doküman
  `docs/process-callbacks.md`. PRE/POST, 3 tip (`OPEN`/`CREATE`/`EXIT`), access bitleri
  (`QUERY`, `TERMINATE`, `SIGNAL`, `SET_INFO`), 16 slot, handle ile register/unregister.
  Gerçek kancalar: `process_stat` → QUERY open (veto → `-EACCES`), `process_kill` → TERMINATE
  open, `process_create*` → CREATE, `process_exit`/`process_kill` → EXIT.
  Kurallar kodla uygulanı: kilit bırakılarak çağrı (deadlock yok), callback içinden
  register/unregister → `-EBUSY`, ABI kontrolü (`magic`/`version`/`size`), fail-closed,
  self-query muafı. Kmod'lar için `ksym` ihracı + kernel shell'de `proccb` komutu.
  Kabul: kunit **7 case** (`proccb.register_unregister`, `.table_full`, `.open_veto`,
  `.open_narrow`, `.create_exit_notified`, `.reentrancy_refused`, `.stats_consistent`) ✅
  → kernel kunit toplam **28 → 35**.

### CLI-first boot (GUI opt-in) — ✅ TAMAM

Neden: GUI yığını (display + WM + compositor) kernel'in *çekirdek* işi değil; konsol modu hem
QEMU'yu penceresiz (`-display none`) çalıştırıyor hem de GUI bozukken makineye giriş kapısı bırakıyor.
Etki: boot varsayılanı **konsol**; GUI `gui=1` ile açılır. Senaryo: CI/headless geliştirme, uzaktan debug.

- [x] Boot modu: cmdline `gui=1` / `gui=0`, varsayılan konsol (`main.c: g_boot_gui/g_boot_shell`)
- [x] Konsol modunda `boot_splash_show()` ve GUI yığını hiç çağrılmıyor; `/init` kendiliğinden
      başlatılmıyor (gerekirse `gui` komutu / `gui=1`).
- [x] Kernel text shell: `include/kernel/kshell.h`, `src/kernel/kshell.c` — `help mem ps sched
      timers ls cat uptime kunit init gui halt`. **Thread değil**: idle yolundan `kshell_poll()`
      ile çağrılıyor (kernel thread'ler bozukken de çalışsın diye).
  Kabul: `ktimer.kshell_exec_basics` ✅ + seri porttan `hsrc>` istemi, `-display none` ile.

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

- [ ] **B2 (P0, hâlâ açık)** Kernel stack canary ilk `write` (SYS_WRITE=4) sırasında bozuluyor —
  **sadece user process varken** (konsol modunda hiç user proc yok → temiz).

  Son durum (bu tur):
  - Konsol (GUI'siz) boot: `[kstack] CORRUPT` **0**. `gui=1` boot: 4 app'te aynı imza devam ediyor.
  - İmza: `where=syscall-exit`, `canary=0x0`, heap header `size=0xffffffff magic=0xffffffff`,
    `below=0x0,0x0` → kstack'in *kendi* 16 baytlık başlığı ve canary sıfırlanmış.
  - Elenenler: (a) `vmm_map_buf_user` sayfa hizası (artık sayfa yuvarlanıyor + sahip olunan
    eşleme `buf_unmap_owner` ile kaldırılıyor), (b) `mm_mmap`/`ustack` memset'leri (`[mm] OVERLAP:`
    guard'ı hiç tetiklenmiyor), (c) alias taraması (`vmm_find_phys_mappings`) yalnız identity
    eşlemeyi buluyor, user VA yok, (d) DR0 write watchpoint (#DB çalışıyor, self-test yakalıyor)
    canary'ye yapılan *lineer* yazıyı hiç görmedi.
  - Bu tur eklenen av araçları (kaldı): `heap_audit()`, `heap_report_neighbours()`, `[heap] overrun`
    logu, `vmm_find_phys_mappings()` alias taraması, `process_kstack_set_watch(kstackwatch=1)`,
    `#DB` yakalama, host test `heap.churn_invariant`, `[sched] BAD CTX esp=...` sanity logu.
  - Yeni bulgu (B2 ile aynı aileden olabilir): zombi bir kernel thread'in kstack'i, o thread hâlâ
    `context_switch` içindeyken başka CPU tarafından serbest bırakılabiliyordu. `process_reap_graveyard()`
    artık üç kapı kullanıyor: `p == cur`, `proc_still_on_cpu(p)` (tüm CPU'ların `current`'ı),
    ve `irq_timer_ticks() <= p->last_run_tick` (aynı tick'te dokunma).

  Sıradaki adım: ① `gui=1` boot'ta `vfs_write` zincirini adım adım audit ② kstack'i heap'ten ayır
  (kernel stack'ler için ayrı arena) — semptomu kökten keser, kök nedeni gizler ama B2'yi üretimde
  etkisiz kılar ③ `-s -S` + lldb `watchpoint set expression` ile yazan EIP'i yakala.
  Kabul: 4 app'in hiçbirinde `[kstack] CORRUPT` yok.

- [ ] **B3 (P0, bu turda bulundu, SMP'ye özgü)** Kernel thread blokajdan uyanınca ölüyor.
  İmza (`-smp 4`): `[exc] FATAL vector=6 err=0x0 eip=0x263 cs=0x8 ... proc=kworker` — her koşuda aynı
  EIP ve aynı register'lar (eax=0x1abe6e ecx=0x11022b1 edx=0x110918c). `-smp 1`'de aynı test
  **PASS 28/28**. Yani: `kevent_wait`/`schedule()` sonrası resume yolu SMP'de bozuk (stack frame'i
  başka bir CPU/thread tarafından eziliyor ya da resume edilen bağlam yanlış).
  Etki: `scripts/test.sh` kernel katmanı geçici olarak `-smp 1` çalışıyor (gerekçesi script içinde yazılı);
  varsayılan boot ve smoke test hâlâ çok CPU'lu.
  Kabul: `-smp 4` + `kunit=1` → PASS 28/28, `eip=0x263` yok.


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
- **B3 nedeniyle kernel kunit katmanı `-smp 1` koşuyor**; SMP'de kthread uyanma yolu doğrulanmadı.
- Kernel shell'in PS/2 klavye yolu `-display none` altında denenmedi (seri girişi de aynı kodu kullanıyor,
  otomatik test `kshell_exec()` üzerinden yapılıyor).
- `gui=1` boot görsel olarak (framebuffer ekran görüntüsü) doğrulanmadı; sadece log/`proc` çıktısı.

---

## Sıradaki adım

1. **B3**: SMP'de kernel thread resume yolunu düzelt (`-smp 4` + `kunit=1` → 28/28 hedefi).
2. **B2**: `gui=1` boot'ta `vfs_write` zincirini adım adım audit et; kalıcı çare olarak kernel
   stack'leri ayrı arena'ya taşı (heap dışı) — semptomu kökten keser.
3. **T3.4/T3.5**: DisplayController tick'ini workqueue'ya al, `kevent` timeout'unu ktimer'a bağla
   (`sync.timeout_via_ktimer`).
4. Sonra **FAZ 4** (syscall manifesti) → **FAZ 5** (runtime/dizin düzeni).


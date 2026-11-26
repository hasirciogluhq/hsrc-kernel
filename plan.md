# hsrc-kernel — Çekirdek Olgunlaşma Planı

> Durum: **FAZ 1 uygulandı ve doğrulandı** (build yeşil, kunit 16/16, default boot sağlıklı).
> Uygulama listesi: `task.md`. Bu tur sırasında P0 bir bellek bozulması (**B2**) bulundu — detay `task.md`.
> Kapsam: kernel çekirdeği (scheduler/thread, mm/paging, heap/stack, kernel API, syscall yüzeyi, dizin yapısı, test).
> Kapsam dışı: graphics/reed/kilim hattı (kendi doc'ları var), networking derinliği (yalnızca timer/ktimer bağımlılığı kadar).

---

## 1. Bugünkü durum — tek bakışta

| Alan | Durum | Skor | Kanıt (dosya) |
|---|---|---|---|
| Context switch (asm) | ✅ sağlam | 9/10 | `src/arch/x86/switch.asm`, `include/arch/x86/cpu_context.h` |
| Thread orchestration | ⚠ dar | 7/10 | `src/kernel/scheduler.c`, `src/kernel/process.c` |
| Userspace adres çevirisi | ⚠ iyileşti (PROT+TLB geldi) | 8/10 | `src/kernel/vmm.c`, `src/kernel/mm.c`, `src/arch/x86/exception.c` |
| Heap | ⚠ yeterli | 7/10 | `src/kernel/heap.c` (first-fit + coalesce + magic) |
| Kernel stack | ⚠ tespit var, guard yok | 6/10 | canary+ESP check (`process.c`); donanım guard yok |
| Kernel API (kmod) | ✅ iyileşmiş | 8/10 | `src/kernel/ksym.c` — 164+ export |
| Syscall yüzeyi | ⚠ | 6/10 | `include/kernel/syscall.h` — ~103 handler (+ `SYS_MPROTECT`) |
| Dizin yapısı (hedef doc'a göre) | ⚠ %45 | — | `docs/the folder structure tapology.md` |
| Docs (networking vb.) | ❌ | 0 | `new-features.md` = dilek listesi, tasarım doc'u değil |

**FAZ 1 sonrası kapanan delikler:** read-only VMA'yı fault ile yazılabilir map'leme (PROT yalanı),
`mprotect` yokluğu, SMP'de TLB shootdown yokluğu, kstack taşmasında sessiz bozulma,
"killing user process" logunda adres olmaması.

```
   app (.hxe)  →  int 0x80  →  syscall.c (102 case)      ❌stat ❌pipe ❌dup2 ❌poll ❌ioctl ❌mprotect ❌brk ❌sig
                                   │
                             process.c  (process_t = OS thread, 8192 slot, 8 KiB kstack)
                                   │        ❌kthread ❌workqueue ❌ktimer ❌guard ❌signal
                             scheduler.c (per-CPU RR + prio + soft home + SMT pack)
                                   │        ❌runqueue listesi (her tick 8192 lineer tarama)
                             switch.asm  (GP + FXSAVE + CR3-if-changed)  ✅
                                   │
                             mm.c/vmm.c  (#PF→mm_fault ✅, stack grow ✅, VMA demand ✅)
                                   │        ❌COW ❌mprotect ❌MAP_SHARED ❌VMA split ❌TLB shootdown
                             heap.c      (first-fit + wilderness + coalesce + magic)
                                          ❌poison/redzone ❌slab ❌vmalloc ❌2. bölge
```

---

## 2. Tasarım ilkeleri (bu planın kuralları)

1. **Ölçülebilir olmayan iş yapılmaz.** Her fazın bir sayısal kabul metriği var (§4).
2. **Doğruluk > hız.** Önce yanlış sonuç üreten delik (PROT, TLB), sonra yavaşlık (O(N) tarama).
3. **Repo law'a uy:** `docs/playbook-cpu-locking.md`, `docs/playbook-smp-state.md`.
   Lock sırası: `g_sched_lock → g_proc_lock → g_heap_lock`; `g_sync_lock → g_proc_lock`. Ters sıra yasak.
4. **Kernel API `k`-prefix, sözleşme `X_ops_t + X_register`.** `api/` içinde politika yok, sadece mekanizma.
5. **Her yeni mekanizma bir kunit case ile doğar** (kabul kriterinin parçası).
6. **Mevcut syscall numaraları bozulmaz.** Yeniden numaralandırma alias ile yapılır.

---

## 3. Faz planı — neden / etki / senaryo

### FAZ 0 — Test ve gözlemlenebilirlik iskeleti
**Ne:** (a) `tests/host/` PC'de koşan saf mantık testleri + `scripts/test.sh`, (b) kunit'in QEMU'da TAP parse ile koşması, (c) heap'e poison/redzone ve guard'lı kstack.

**Neden (reason):** Bugün tek test dosyası var (`src/tests/kunit_suites.c`, 13 case) ve sonucu kimse otomatik okumuyor. Kernel'de bir gerileme ancak "boot et, ekran görüntüsü al" turuyla bulunuyor. Ölçüm yoksa FAZ 1–3'ün regresyonu görülemez.

**Etki (effect):** Regresyon tespit süresi dakikalardan saniyelere iner; heap bozulmaları (double-free, taşma) sessiz veri bozulması yerine anında rapor olur. Sonraki tüm fazların hızı artar — bu yüzden ilk sırada.

**Senaryo:** Geliştirici `scripts/test.sh` çalıştırır → host testleri 2 s'de biter, QEMU `kunit=1` ile boot eder, serial'de `ok 1 - heap.basic` / `not ok 7 - tmpfs.mkdir` satırları çıkar, script `not ok` görürse exit≠0. Bir sonraki commit'te aynı hata tekrar üretilemez.

**Risk:** QEMU boot süresi CI'da yavaş; çözüm — host katmanını ayrı ve zorunlu, kernel katmanını `MYKERNEL_TEST=1` ile opsiyonel tut.

**Kabul:** `scripts/test.sh` hatasız geçer; en az 20 kernel case + 5 host case; `not ok` → exit≠0.

---

### FAZ 0 — Test ve gözlemlenebilirlik iskeleti — ✅ **UYGULANDI**
**Ne:** `tests/host/` (PC'de hızlı mantık testleri; heap + string), `xmake build test-host`, `scripts/test.sh` (host + QEMU kunit TAP parse), TAP biçimli kunit çıktısı + `DONE` terminatörü, heap poison/redzone/double-free dedektörü, kernel multiboot cmdline (`kunit=1`, `kstackpanic=1`, `loglevel=N`).

**Neden:** Tek test dosyası + elle boot vardı; bir gerileme ancak "boot et, bak" turuyla bulunuyordu. Ölçüm yoksa sonraki fazların regresyonu görülemez — ve gerçekten de canary ilk gün B2'yi yakaladı.

**Etki:** Regresyon tespiti ~90 s (host 2 s + kernel boot) ve tek komut; heap bozulmaları (overrun/double-free) artık isimli sayaçlarla raporlanıyor; CI imajı değiştirmeden test açabiliyor.

**Senaryo:** `scripts/test.sh` → host 10 case (199 check) → QEMU `kunit=1` → `[kunit] ok/not ok ...` → `[kunit] DONE` → exit 0/1.

**Kabul (karşılandı):** host **10/10**, kernel **22/22**, `RESULT: PASS`.

---

### FAZ 1 — Bellek doğruluğu (PROT + TLB + stack guard) — ✅ **UYGULANDI**
**Ne:** `mm_protect()` + `SYS_MPROTECT(310)`, fault yolunda PROT zorlaması, TLB shootdown (per-AS `tlb_gen` + `active_mask` + IPI), kstack canary/ESP kontrolü, user stack taşma raporu, display buffer map guard'ı.

**Neden:** Üç somut delik vardı: (1) `fault_map_vma_page()` her sayfayı `VMM_USER|VMM_WRITE` ile bağlıyordu → `PROT_READ` bir VMA'nın fault ile gelen sayfaları **yazılabilir** oluyordu ve `mprotect` hiç yoktu (W^X/JIT/sandbox imkânsız); (2) `vmm_unmap_pages()` yalnız yerel `invlpg` yapıyordu → SMP'de stale PTE + serbest kalan sayfanın yeniden kullanımı = sessiz bellek bozulması; (3) kstack taşması sessizce heap'i bozuyordu.

**Etki:** read-only sözü artık gerçek; `mprotect` ile JIT/veri koruma mümkün; cross-CPU stale mapping riski kapandı (IPI yalnız AS'i tutan CPU'lara gider); kstack bozulması sessiz değil, thread başına bir kez raporlanır.

**Senaryo:** (a) `PROT_READ` map edilmiş sayfaya yazma → #PF err=0x3 → `mm_fault` reddeder → process ölür. (b) CPU-0 `munmap`, CPU-1 aynı AS'te → `tlb_gen++` + IPI → CPU-1 CR3 reload → stale translation yok. (c) Derin özyineleme → `[exc] stack overflow tid=N va=0x...` (eskiden sadece "killing user process").

**Uygulama notları / sınırlar:** VMA split olmadığı için `mm_protect` aralığı tek VMA içinde olmalı; NX olmadığı için `PROT_EXEC` etkisiz; donanım guard page yerine canary+ESP (kernel heap identity-mapped). Varsayılan davranış **raporla-devam**, `kstackpanic=1` ile ölümcül.

**Yan bulgu (B2):** canary, her user process'in **ilk `write` syscall'ı sırasında** 16 bayt sıfırlanıyor. Bu bir tespit değil, gerçek bir bellek bozulması; ayrıntı ve daraltma `task.md → B2`. FAZ 1'in kalanı bu bug'dan bağımsız doğrulandı.

**Kabul (karşılandı):** `vmm.vmm_protect_revokes_write`, `vmm.vmm_unmap_bumps_tlb_gen`, `kstack.kstack_canary_detects_overflow` yeşil; `kunit 16/16 PASS`; default boot'ta 5 app ring-3, PANIC/#PF yok.

---

### FAZ 2 — Scheduler ölçeklenebilirliği (runqueue + wake→CPU) — ✅ **UYGULANDI**
**Ne:** Türetilmiş **ready index** (`g_ready[]`) + `wake_tick` sıralı **uyku listesi** (`g_sleep[]`), `scheduler_ready_dirty()` invalidation, 64-tick güvenlik ağı, wake→CPU ipucu (`scheduler_idle_cpu_hint` + `scheduler_kick_cpu`), `sched_stats_t` sayaçları ve `sys_info_t`'ye `ctx_switches/runnable/tick_us`.

**Neden:** `pick_next`, `has_waiting_ready` ve `scheduler_wake_sleepers` her tick'te 8192 slotu tarıyordu; `has_waiting_ready` timer IRQ içinde çağrıldığı için IRQ gecikmesini de büyütüyordu.

**Etki (ölçüldü):** 12288 tick'te 12.8M slot kontrolü (1564 rebuild × 8192) — eski kod tick başına ≥8192 ile 100M+; **≈%87 düşüş**. `scheduler_has_runnable_apps()` artık O(runnable) ve idle döngüleri onu sürekli çağırıyor.

**Senaryo:** Boş makinede 4 idle CPU dönerken tick maliyeti neredeyse sıfır; bir thread uyanınca wake→home core IPI'si ile doğru CPU'ya gider.

**Risk/karar:** Per-CPU runqueue listesi yerine *cache* index seçildi: yetkili kaynak hep `g_procs[]`; invalidation kaçarsa en fazla 64 tick gecikme olur, yanlış seçim olmaz. `scheduler_has_runnable_apps()` içten çağrıldığında kilit self-deadlock yapıyordu → `has_runnable_apps_locked()` ayrıldı (bu turda bulunup düzeltildi).

**Kabul (karşılandı):** `sched.sched_stats_consistency` yeşil; boot'ta 5 app ring-3, PANIC yok; `runnable/sleeping/ticks_us` ölçümleri log'da.

**Kalan:** Activity Monitor UI'de sayaç gösterimi; adil dağılımın nicel testi.

---

### FAZ 3 — Ertelemeli iş altyapısı (kthread + ktimer + workqueue) — ✅ ÇEKİRDEK (T3.1–T3.3)
**Ne:** `kthread_create/join`, tek-shot ve periyodik `ktimer`, `workqueue_submit/flush`.

**Neden:** Bugün kernel'de ertelemeli iş yok: sürücüler `drivers_poll()` ile, `DisplayController` tick'i timer IRQ'ya bağlı. Networking'de TCP RTO/retransmit **tamamen** buna bağlı (kodda `rto|retransmit` grep = 0 sonuç) — yani yeni istek (TCP/DNS/TLS) bu faz olmadan yapılamaz.

**Etki:** Sürücüler polling'den çıkar; TCP zamanlayıcıları, debounce, gecikmeli free (RCU-lite), animasyon timeout'ları mümkün olur. Bu faz aynı zamanda networking doc'unun ön koşulu.

**Senaryo:** `virtio_net` RX boş → workqueue; TCP segmenti gönderilir → ktimer 200 ms → ACK gelmedi → retransmit. UI tarafı: `SYS_SLEEP` yerine ktimer tabanlı timeout.

**Risk:** Timer IRQ içinde workqueue çalıştırmak yasak — sadece "kaldır" işareti; gerçek iş `kthread` bağlamında.

**Kabul:** kunit: `ktimer.oneshot`, `ktimer.periodic_cancel`, `wq.order_and_flush`; ölçüm: bir ktimer 10 ms'de ±1 tick içinde tetiklenir.

**Durum:** T3.1–T3.3 ✅ (`ktimer.ktimer_oneshot`, `ktimer.ktimer_periodic_cancel`,
`ktimer.ktimer_params_rejected`, `ktimer.kthread_create_join`, `wq.wq_order_and_flush` yeşil).
T3.4/T3.5 açık: `DisplayController` tick'i hâlâ timer IRQ'da (SMP uyanma bug'ı B3 yüzünden),
`kevent` timeout'u ktimer'a bağlanmadı.

**Ek (bu turda kapsam):** *CLI-first boot* — varsayılan boot konsol (GUI `gui=1` ile opt-in),
kernel text shell idle yolundan poll ediliyor (`include/kernel/kshell.h`).

---

### FAZ 4 — Syscall yüzeyi ve ABI hijyeni
**Ne:** `stat/fstat`, `pipe`, `dup/dup2`, `poll`, `ioctl`, `mprotect`, `brk`, `fsync`, `truncate`, `SYS_EXECVE`(veya `spawn` genişletmesi), `setrlimit`, `chmod/chown`, `symlink/readlink`; numaralandırma manifesti (`syscall.def`) + `export.def`.

**Neden:** Bugün `syscall.h`'de bunların hiçbiri yok; `SYS_FORK` stub (`return -1`). `ioctl` VFS'te (`f_op->ioctl`) var ama syscall yok → terminal modu yok. `dup2` yok → shell pipeline imkânsız. `poll` yok → epoll var ama POSIX yüzeyi yok. Ayrıca 164 ksym ve 102 case **elle** yazılı; numaralar dağınık (`MKDIR=39`, `YIELD=158`, `MMAP=222`, `THREAD=285`, `VM=301`).

**Etki:** Terminal/pipe, editor, files app, timeout'lu UI döngüsü mümkün olur; ABI kayması (header'da var, handler'da yok) biter.

**Senaryo:** `os-shell` → `cmd | cmd` çalışır (`pipe`+`dup2`+`poll`). Kullanıcı `Poll` ile 16 ms bekler, animasyon düzgün. `mprotect` gelince reed/kilim JIT denemeleri mümkün.

**Risk:** Numaralandırma değişikliği mevcut binary'leri kırar → yeni numaralar eklenir, eski değerler `#define ... /* legacy */` alias olarak kalır.

**Kabul:** kunit/host: `syscall.table_no_duplicates`, `syscall.def_matches_handlers`; uçtan uca: shell pipeline testi `tests/user/` içinde exit=0.

---

### FAZ 5 — Runtime (CRT0 + TLS) ve dizin/manifest düzenlemesi
**Ne:** `_start` + `.init_array/.fini_array` + TLS kurulumu; `include/kernel/api/` katmanı; `mm/`, `hal/`, `tests/` dizinlerinin hedef topolojiye taşınması.

**Neden:** `ld/user.ld` hâlâ `ENTRY(exec_main)`; global C++ nesnelerinin kurucusu çalışmıyor (`.init_array` yok), TLS yok (`thread_local` derlenir ama çalışmaz), `atexit` stub. Dizin tarafı: `docs/the folder structure tapology.md` hedefi ile bugünkü ağaç arasında fark var — yeni networking alt sistemini nereye koyacağımız belirsiz.

**Etki:** Userspace tuhaflıklarının bir kaynağı kökten biter (statik `reed::Device g_dev;` benzeri nesneler doğru kurulur); yeni alt sistemler için yer tanımlı olur.

**Senaryo:** `_start` → stack hizala → `__libc_init()` → `.init_array` çağır → TLS kur → `exec_main(argc,argv)` → `exit(retval)`.

**Risk:** Tüm `.hxe` binary'leri yeniden paketlenmeli (`pack_exec`); geri uyumluluk için loader `e_entry`'yi kullanmaya devam eder.

**Kabul:** host test: `crt.init_array_order`; uygulama: statik kuruculu demo app doğru çalışır.

---

## 4. Faz → metrik eşlemesi

| Faz | Ölçülen | Başarı eşiği | Durum |
|---|---|---|---|
| 0 | `scripts/test.sh` sonucu | 0 `not ok`, exit 0 | ✅ host 10/10 + kernel 22/22 |
| 1 | PROT/TLB/kstack | testler yeşil, boot temiz | ✅ (22/22, PANIC/#PF yok) |
| 2 | tick başına slot kontrolü | ≥ %80 düşüş | ✅ ≈%87 (12288 tick → 12.8M vs 100M+) |
| 3 | ktimer sapması | ≤ 1 tick | ⬜ |
| 4 | header↔handler farkı | 0 (manifest'ten üretim) | ⬜ |
| 5 | `thread_local` / statik kurucu | çalışıyor, host test yeşil | ⬜ |

---

## 5. Non-goals (bu planda yok)

- PAE / NX / ASLR / SMP ötesi mimari değişikliği.
- Swap, demand-paging için disk backing store.
- Full POSIX (fork ailesi, signal semantiği tamamı) — sadece `execve/spawn` ve `pipe` hattı.
- Networking protokol derinliği (DNS/TLS/bridge/VXLAN) — sadece FAZ 3'ün sağladığı timer/workqueue altyapısı hazırlanır.
- Graphics/reed/kilim hattı değişikliği.

---

## 6. Açık sorular (uygulama öncesi netleşmeli)

1. FAZ 4'te `SYS_EXECVE` mı, yoksa `SYS_SPAWN` genişletmesi mi? (`fork` stub'ı kaldırılsın mı?)
2. Userspace'i kıran refactor (FAZ 5 dizin taşıma) tek commit'te mi, faz faz mı?
3. FAZ 2 öncesi mevcut `pick_score` sezgisel puanlaması korunacak mı, yoksa runqueue + basit RR mı?
4. **Yeni:** B2 (kstack bozulması) FAZ 0'dan önce mi avlanacak? Öneri: FAZ 0'ın TAP altyapısı + B2
   avı birlikte, çünkü B2'yi yakalamak için otomatik boot+parse zaten gerekiyor.

---

## 7. Değişiklik günlüğü

### Tur 1 — FAZ 1 (bellek doğruluğu)

16 dosya, +624/−18 satır. Özet:

| Dosya | Ne |
|---|---|
| `include/kernel/vmm.h` | `addrspace_t.active_mask/tlb_gen`, `vmm_protect_pages`, `vmm_page_flags`, `vmm_bind_cpu/unbind_cpu`, `vmm_tlb_flush_local*` |
| `src/kernel/vmm.c` | PTE mutasyonlarında `tlb_gen++` + yerel `invlpg` + bağlı CPU'lara IPI; `vmm_protect_pages` |
| `src/kernel/smp.c` | `ipi_dispatch` → TLB flush (pending) + schedule |
| `src/kernel/scheduler.c` | `sched_bind_as` (CR3 değişiminde bind/unbind), tick'te kstack kontrolü |
| `src/kernel/mm.c` | `mm_protect`, fault'ta PROT zorlaması, `MM_FAULT_STACK_OVERFLOW` |
| `include/kernel/mm.h` | `mm_protect`, `MM_FAULT_STACK_OVERFLOW` |
| `src/arch/x86/exception.c` | stack overflow ayrı rapor (tid/va/esp/eip) |
| `include/kernel/process.h`, `src/kernel/process.c` | `PROC_KSTACK_CANARY`, `process_kstack_ok/report/set_fatal`, `process_kstack_overlaps` |
| `include/kernel/syscall.h`, `src/kernel/syscall.c` | `SYS_MPROTECT=310`, syscall sınırında kstack kontrolü |
| `src/kernel/main.c` | `kstackpanic=1` env anahtarı |
| `src/kernel/ksym.c` | `process_kstack_overlaps` export'u |
| `src/subsystems/graphics/resource.c` | display buffer map'te kstack overlap guard'ı |
| `include/user/sdk/mmap.hpp` | `sdk::mprotect()` |
| `src/tests/kunit_suites.c` | +3 case (vmm.protect, vmm.tlb_gen, kstack.canary) → 13 → 16 |

### Tur 2 — FAZ 0 (test iskeleti) + FAZ 2 (scheduler)

| Dosya | Ne |
|---|---|
| `tests/host/{main.c,host_test.h,heap_test.c,string_test.c}` | yeni: host katmanı, 10 case / 199 check |
| `tests/host/shim/kernel/klock.h` | yeni: host için no-op spinlock shim |
| `xmake/hosttests.lua`, `xmake.lua` | `xmake build test-host` hedefi (build + koş + exit kodu) |
| `scripts/test.sh` | yeni: tek komut, iki katman, TAP parse, `SKIP_*`/`TEST_TIMEOUT` |
| `src/kernel/kunit.c` | TAP biçimi (`# file:line`) + `[kunit] DONE` terminatörü |
| `src/kernel/heap.c`, `include/kernel/heap.h` | poison 0xAA/0xDD, redzone, 16-girişli double-free quarantine, `heap_overruns/heap_double_frees/heap_block_capacity` |
| `src/kernel/main.c` | multiboot cmdline: `kunit=1`, `kstackpanic=1`, `loglevel=N` |
| `include/kernel/string.h`, `src/lib/string.c` | `strstr`, `strchr` |
| `src/kernel/scheduler.c` | ready index + sleep list + `scheduler_ready_dirty()` + 64-tick safety net + wake→CPU + `sched_stats` + `[sched]` ölçüm satırı |
| `include/kernel/scheduler.h` | `sched_stats_t`, `scheduler_stats`, `scheduler_idle_cpu_hint`, `scheduler_kick_cpu` |
| `include/kernel/process.h`, `src/kernel/process.c` | `process_t.wake_cpu`, `sys_info_t{ctx_switches,runnable,tick_us}`, state değişimlerinde dirty |
| `src/kernel/sync.c` | `process_suspend/wake` → dirty + wake→CPU ipucu & IPI |
| `src/tests/kunit_suites.c` | +3 case (heap.poison, vmm.identity_map, sched.stats) → 19 → 22 |

**Düzeltilen kendi hatam:** `scheduler_has_runnable_apps()` kilit alırken `schedule()` içinden (kilit tutulurken) çağrılıyordu → self-deadlock, 5 app yerine 1 app başlıyordu. `has_runnable_apps_locked()` ayrıldı.

### Tur 3 — FAZ 3 çekirdeği (kthread/ktimer/workqueue) + CLI-first boot

| Dosya | Ne |
|---|---|
| `include/kernel/ktimer.h`, `src/kernel/ktimer.c` | yeni: `ktimer_start/_periodic/_cancel` (32 slot, tick tabanlı deadline), `workqueue_submit/flush` (64 giriş, FIFO, `kworker` thread'i), `kthread_create/join` (16 slot, `process_create` + trampoline) |
| `src/arch/x86/irq_impl.c` | timer IRQ → `ktimer_on_tick()` (deadline'ı geçenleri topla, kilidi bırak, çağır) |
| `include/kernel/kshell.h`, `src/kernel/kshell.c` | yeni: kernel text shell — `help mem ps sched timers ls cat uptime kunit init gui halt`; **thread değil**, `kshell_poll()` idle yolundan |
| `src/kernel/main.c` | boot modu: varsayılan **konsol**, `gui=1` ile GUI yolu; `ktimer_init()/workqueue_init()` scheduler_init sonrası; kunit artık **kernel thread**'te (scheduler canlıyken) koşuyor |
| `src/kernel/scheduler.c` | `idle_halt()` → `kshell_poll()`; `schedule()` öncesi `ctx.esp` kstack sınır sanity logu (`[sched] BAD CTX`) |
| `src/kernel/process.c` | `process_reap_graveyard()` üç kapı: `p == cur`, `proc_still_on_cpu(p)`, `ticks <= p->last_run_tick` — zombi kstack'i hâlâ `context_switch` içindeki thread'den alınmasın |
| `src/tests/kunit_suites.c` | +6 case: `ktimer.oneshot`, `ktimer.periodic_cancel`, `ktimer.params_rejected`, `kthread.create_join`, `kshell.exec_basics`, `wq.order_and_flush` → 22 → 28 |
| `scripts/test.sh` | kernel katmanı `-smp 1` (B3 gerekçesi script içinde); host katmanı değişmedi |

**Öğrenilen iki tuzak:** ① `process_suspend()` sadece state yazar, **uyutmaz** — bloklamak için
`process_block(); schedule();` çifti şart (kevent_wait da böyle yapıyor). ② `sti; hlt` bir *thread*
içinde kullanılamaz: timer IRQ yalnız CPU0'a düşüyorsa başka CPU'ya göçen thread sonsuza kadar halt'ta kalır.

**Açık kalan:** B2 (kstack bozulması, user process varken), B3 (SMP'de kthread uyanma yolu).
`DisplayController` tick'i (T3.4) B3 çözülene kadar timer IRQ'da kalıyor.

### Tur 4 — Process callbacks (sürücü API'si, ObRegisterCallbacks benzeri)

**Neden:** sürücülerin process üzerindeki işlemleri (açma/sonlandırma/oluşum/ölüm)
gözetlemesi ve gerektiğinde **reddetmesi** için resmî bir kanca yoktu; her sürücü syscall
tablosunu ya da `process.c`'yi yamalardı. Bu tur o boşluğu kapatıyor.

| Dosya | Ne |
|---|---|
| `include/kernel/process_callbacks.h` | yeni/profesyonel: `EProcessCallbackTypes{OPEN,CREATE,EXIT}`, PRE/POST, `process_callback_info_t` (`magic`/`version`/`size`, `access_requested/granted`, `denied`, `seq`), access bitleri, register/unregister/stats/report, legacy `CallBackList_t`/`CallbackItem_t`/`kProcessRegisterCallback*` korundu |
| `src/kernel/process_callbacks.c` | registry (16 slot, handle'lı), snapshot + kilitsiz çağrı, CPU-başına reentrancy derinliği (`-EBUSY`), fail-closed verdict, `[proccb] DENY ...` logu, legacy sarmalayıcılar |
| `src/kernel/process.c` | gerçek kancalar: `process_stat` → QUERY open, `process_kill` → TERMINATE open, `process_create`/`process_create_user_stack` → CREATE, `process_exit`/kill teardown → EXIT; self-erişim muafı |
| `src/kernel/ksym.c` | kmod'lar için `process_callbacks_register/unregister/stats` ihracı |
| `src/kernel/kshell.c` | `proccb` komutu (aktif kayıtlar + sayaçlar) |
| `docs/process-callbacks.md` | yeni: model, kurallar, ABI notları, test tablosu, sınırlar |
| `src/tests/kunit_suites.c` | +7 case → **28 → 35**: register/unregister, table_full, open_veto, open_narrow, create+exit notify, reentrancy, stats |

**Tasarım kararı:** callback'ler registry kilidi **bırakılarak** çağrılıyor (sürücü içeride
`process_stat`/`kmalloc` çağırabilsin, deadlock olmasın) ve veto **fail-closed**
(0 dışı dönüş ya da bozuk `magic` → `-EACCES`). `HANDLE_OPEN` legacy enum'ı
`PROCESS_CALLBACK_OPEN`'a eşlendi, eski tipler silinmedi.

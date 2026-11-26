# hsrc-kernel — Çekirdek Olgunlaşma Planı

> Durum: **analiz tamam, kod değişikliği yok**. Bu doküman plan; uygulama `task.md`'de.
> Kapsam: kernel çekirdeği (scheduler/thread, mm/paging, heap/stack, kernel API, syscall yüzeyi, dizin yapısı, test).
> Kapsam dışı: graphics/reed/kilim hattı (kendi doc'ları var), networking derinliği (yalnızca timer/ktimer bağımlılığı kadar).

---

## 1. Bugünkü durum — tek bakışta

| Alan | Durum | Skor | Kanıt (dosya) |
|---|---|---|---|
| Context switch (asm) | ✅ sağlam | 9/10 | `src/arch/x86/switch.asm`, `include/arch/x86/cpu_context.h` |
| Thread orchestration | ⚠ dar | 7/10 | `src/kernel/scheduler.c`, `src/kernel/process.c` |
| Userspace adres çevirisi | ⚠ eksik | 7/10 | `src/kernel/vmm.c`, `src/kernel/mm.c`, `src/arch/x86/exception.c` |
| Heap | ⚠ yeterli | 7/10 | `src/kernel/heap.c` (first-fit + coalesce + magic) |
| Kernel stack | ❌ zayıf | 4/10 | 8 KiB sabit, guard yok (`include/kernel/process.h`) |
| Kernel API (kmod) | ✅ iyileşmiş | 8/10 | `src/kernel/ksym.c` — 164 export (kzalloc/kstrdup/klogf/irq_request/klock/kevent/time) |
| Syscall yüzeyi | ⚠ | 6/10 | `include/kernel/syscall.h` — ~102 handler |
| Dizin yapısı (hedef doc'a göre) | ⚠ %45 | — | `docs/the folder structure tapology.md` |
| Docs (networking vb.) | ❌ | 0 | `new-features.md` = dilek listesi, tasarım doc'u değil |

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

### FAZ 1 — Bellek doğruluğu (PROT + TLB + stack guard)
**Ne:** `mm_protect()`, fault yolunda PROT zorlaması, TLB shootdown (IPI + per-AS generation), kstack guard page, user stack guard.

**Neden:** İki somut delik var:
1. `mm_fault` → `fault_map_vma_page()` her sayfayı `VMM_USER | VMM_WRITE` ile bağlıyor. Yani `PROT_READ` bir VMA'nın fault ile gelen sayfaları **yazılabilir** oluyor. Aynı şekilde `mprotect` syscall'ı hiç yok → W^X, JIT, sandbox imkânsız.
2. `vmm_unmap_pages()` yalnızca yerel `invlpg` yapıyor. SMP'de başka bir CPU aynı address space'te çalışırken unmap olursa **stale PTE** ile fiziksel sayfa yeniden kullanılır → sessiz bellek bozulması (en pahalı hata sınıfı).

**Etki:** Bellek güvenliği deliği kapanır; SMP'de nadir/tekrarlanamayan bozulmalar biter; `mprotect` ile JIT/sandbox/read-only veri mümkün olur.

**Senaryo:** (a) Uygulama `PROT_READ` map eder, yazmaya çalışır → #PF err=0x3 → `mm_fault` reddeder → process ölür (bugün başarılı yazar). (b) CPU-0 `munmap` yapar, CPU-1 hâlâ o sayfada → IPI ile CPU-1 `invlpg` → serbest kalan sayfa başka process'e verilse bile CPU-1 onu görmez. (c) Sonsuz özyineleme → guard page → "stack overflow tid=N" raporu, sessiz kstack taşması yok.

**Risk:** IPI maliyeti; sadece `as->active_cpus` maskesi doluysa gönder, boşsa sadece generation bump.

**Kabul:** kunit: `mm.prot_read_fault_denied`, `mm.protect_then_write_denied`, `mm.tlb_generation_bump`; manuel: 2 CPU'da munmap yarışı 10 dakika stress'te bozulma yok.

---

### FAZ 2 — Scheduler ölçeklenebilirliği (runqueue + wake→CPU)
**Ne:** Ready listeleri (per-priority runqueue), `PROC_MAX` lineer taramasının hot path'ten çıkarılması, wake-up'ta hedef CPU seçimi, switch/tick sayaçları.

**Neden:** `pick_next()`, `has_waiting_ready()`, `scheduler_wake_sleepers()` her tick'te 8192 slotu tarıyor (`PROC_MAX 8192`, `CPU_MAX 16`, tick 500 µs–100 ms). Boş slotların çoğunlukta olduğu normal durumda bile maliyet sabit ve yüksek. `has_waiting_ready()` timer IRQ içinde çağrılıyor → IRQ latency büyür.

**Etki:** Tick maliyeti O(PROC_MAX) → O(runnable). UI'de kare jitter'ı düşer, "neden 60 fps tutmuyor" sorusunun bir kaynağı kapanır. Ölçüm: `sched_switch/sec` ve tick başına ortalama süre görünür olur.

**Senaryo:** 3 app + 40 thread senaryosunda tick başına tarama 8192 → ~45; 4 vCPU × 1 kHz'de saniyede ~32 M slot kontrolünden ~180 K'ya düşer. Sonuç: input-wait gecikmesi ve timer preempt sapması azalır.

**Risk:** Kilit sırası bozulması; runqueue mutasyonları yalnızca `g_sched_lock` altında, `g_proc_lock` iç içe alınmaz.

**Kabul:** kunit: `sched.runqueue_order`, `sched.priority_preempt`; ölçüm: 40 thread'de tick maliyeti ≤ %20 düşer (önce/sonra serial log'u).

---

### FAZ 3 — Ertelemeli iş altyapısı (kthread + ktimer + workqueue)
**Ne:** `kthread_create/join`, tek-shot ve periyodik `ktimer`, `workqueue_submit/flush`.

**Neden:** Bugün kernel'de ertelemeli iş yok: sürücüler `drivers_poll()` ile, `DisplayController` tick'i timer IRQ'ya bağlı. Networking'de TCP RTO/retransmit **tamamen** buna bağlı (kodda `rto|retransmit` grep = 0 sonuç) — yani yeni istek (TCP/DNS/TLS) bu faz olmadan yapılamaz.

**Etki:** Sürücüler polling'den çıkar; TCP zamanlayıcıları, debounce, gecikmeli free (RCU-lite), animasyon timeout'ları mümkün olur. Bu faz aynı zamanda networking doc'unun ön koşulu.

**Senaryo:** `virtio_net` RX boş → workqueue; TCP segmenti gönderilir → ktimer 200 ms → ACK gelmedi → retransmit. UI tarafı: `SYS_SLEEP` yerine ktimer tabanlı timeout.

**Risk:** Timer IRQ içinde workqueue çalıştırmak yasak — sadece "kaldır" işareti; gerçek iş `kthread` bağlamında.

**Kabul:** kunit: `ktimer.oneshot`, `ktimer.periodic_cancel`, `wq.order_and_flush`; ölçüm: bir ktimer 10 ms'de ±1 tick içinde tetiklenir.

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

| Faz | Ölçülen | Başarı eşiği |
|---|---|---|
| 0 | `scripts/test.sh` sonucu | 0 `not ok`, exit 0 |
| 1 | PROT ihlali / TLB stress | 10 dk 2-CPU stress'te bozulma yok |
| 2 | tick başına slot kontrolü | ≥ %80 düşüş (8192 → ~runnable) |
| 3 | ktimer sapması | ≤ 1 tick |
| 4 | header↔handler farkı | 0 (manifest'ten üretim) |
| 5 | `thread_local` / statik kurucu | çalışıyor, host test yeşil |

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

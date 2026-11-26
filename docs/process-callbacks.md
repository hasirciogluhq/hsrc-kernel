# Process callbacks (ObRegisterCallbacks benzeri)

Kernel sürücülerinin **process** üzerindeki işlemleri gözetlemesi/engellemesi için
tek kayıt noktası. Windows'taki `ObRegisterCallbacks` + `OB_PREOP_CALLBACK` /
`OB_POSTOP_CALLBACK` modelinin process'e indirgenmiş hâli.

- Başlık: `include/kernel/process_callbacks.h`
- Uygulama: `src/kernel/process_callbacks.c`
- Kunit: `proccb.*` (7 case)

## Model

```
çağıran (ring 3 / kernel)                 registry                driver
   process_stat(pid)  ──┐
   process_kill(pid)  ──┤
                        ▼
             process_callbacks_open(access, target)
                        │
              ┌─────────┴──────────┐
              ▼                    ▼
        PRE  callbacks        POST callbacks
   (veto / access daralt)     (sadece gözlem)
              │
       denied → -EACCES
       mask   → access &= ~bit
```

| Operasyon | Ne zaman | PRE yetkisi |
|---|---|---|
| `PROCESS_CALLBACK_OPEN` | `process_stat` (QUERY), `process_kill` (TERMINATE) | veto + access daraltma |
| `PROCESS_CALLBACK_CREATE` | process/thread oluşturulduktan sonra | — (POST) |
| `PROCESS_CALLBACK_EXIT` | process ölürken | — (POST) |

Access bitleri: `PROCESS_ACCESS_QUERY`, `PROCESS_ACCESS_TERMINATE`,
`PROCESS_ACCESS_SIGNAL`, `PROCESS_ACCESS_SET_INFO` (son ikisi ayrılmış).

## Kullanım

```c
static int my_pre(process_callback_info_t *info)
{
    if (info->magic != PROCESS_CALLBACK_MAGIC)   /* ABI drift */
        return -EINVAL;
    if (info->target_pid == protected_pid &&
        (info->access_requested & PROCESS_ACCESS_TERMINATE))
        info->denied = 1;                        /* fail closed */
    return 0;
}

static process_callback_registration_t reg = {
    .type  = PROCESS_CALLBACK_OPEN,
    .pre   = my_pre,
    .post  = NULL,
    .ctx   = &my_state,
    .owner = "acme-protect",
};

uint32_t handle;
if (process_callbacks_register(&reg, &handle) == 0) { ... }
```

Kayıt silme: `process_callbacks_unregister(handle)`.
Durum: `process_callbacks_stats()`, kernel shell'de `proccb` komutu.

## Kurallar (kod tarafından uygulanır)

1. **Sadece kernel.** Callback pointer'ları kernel fonksiyonu; ring-3'ten kayıt yolu yok.
   Kmod'lar `process_callbacks_register` sembolü ile `ksym` üzerinden erişir.
2. **Kilit yok.** Callback'ler registry kilidi bırakılarak çağrılır; içeride
   `process_stat`, `kmalloc`, kendi kilitlerinizi kullanabilirsiniz.
3. **Reentrancy yasak.** Callback içinden `register/unregister` → `-EBUSY`
   (derinlik sayacı CPU başına; SMP'de başka CPU'ları kilitlemez).
4. **Fail closed.** Callback 0 dışında bir değer dönerse ya da `info->magic`
   bozulursa işlem reddedilir (`-EACCES`) ve `stats.faults` artar.
5. **PRE kısa olmalı.** PRE sürerken hedef işlem bloklanır.
6. **Kendine erişim muaf.** Bir process kendini `process_stat` ile her zaman
   okuyabilir; aksi hâlde bir sürücü kabuğun `ps`'ini kilitleyebilirdi.
7. **Tablo sabit.** `PROCESS_CALLBACK_MAX = 16`; bildirim yolunda allocation yok,
   bu yüzden IRQ/erken boot bağlamında da güvenli.

## ABI notları

- `process_callback_info_t` alanları: `magic`, `version`, `size` ile sürüm kontrolü.
  Alan eklemek `version`'ı artırır; mevcut alanların sırası bozulmaz.
- Legacy isimler (`HANDLE_OPEN`, `kProcessRegisterCallback`,
  `kProcessUnRegisterCallback`) korunur; `CallBackList_t` / `CallbackItem_t`
  tipleri aynen durur, `HANDLE_OPEN == PROCESS_CALLBACK_OPEN` eşlenir.

## Testler

| Case | Neyi doğrular |
|---|---|
| `proccb_register_unregister` | handle yaşam döngüsü, `-EINVAL` girdiler, `-ENOENT` |
| `proccb_table_full` | 16 kayıt sonrası `-ENOSPC`, hepsi sorunsuz silinir |
| `proccb_open_veto` | PRE veto → `process_stat` **-EACCES**, self-query serbest |
| `proccb_open_narrow` | access maskesi daraltma, tamamen maskelenince `-EACCES` |
| `proccb_create_exit_notified` | CREATE/EXIT POST bildirimi, doğru pid |
| `proccb_reentrancy_refused` | callback içinden kayıt → `-EBUSY` |
| `proccb_stats_consistent` | `registered/notifications/denials` artıyor |

## Bilinen sınırlar

- `PROCESS_ACCESS_SIGNAL` / `SET_INFO` tanımlı ama henüz bir yol tarafından
  istenmiyor (rezerve).
- Handle tablosu (gerçek `HANDLE` nesneleri) yok; "open" şu an
  `process_stat`/`process_kill` yollarındaki yetki kontrolü demek.
- EXIT veto edilemez (process zaten ölmüş); sadece gözlem.

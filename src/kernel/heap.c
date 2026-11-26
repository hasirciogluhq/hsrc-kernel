#include <kernel/heap.h>
#include <kernel/log.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>

/*
 * First-fit freelist + wilderness (bump) heap.
 *
 * Fresh memory comes from the wilderness bump pointer so a single freelist
 * metadata smash cannot orphan the entire arena. Freed blocks go on an
 * address-ordered freelist and are coalesced; a block that abuts the bump
 * pointer is returned to the wilderness instead.
 *
 * Every returned pointer has a real heap_block_t header immediately before
 * it (including high-alignment allocs). High alignment is done by carving
 * lead/tail scraps out of an oversized region - never by writing a fake
 * ALIGN tag into another block's payload/metadata.
 */

typedef struct heap_block {
    size_t size; /* total bytes including this header */
    uint32_t magic;
    struct heap_block *next; /* freelist link when FREE */
} heap_block_t;

#define HEAP_MAGIC_USED 0xA110C001u
#define HEAP_MAGIC_FREE 0xF4EEB10Cu
#define HEAP_HDR_SIZE   ((sizeof(heap_block_t) + 15u) & ~15u)
#define HEAP_MIN_BLOCK  (HEAP_HDR_SIZE + 16u)

static uint8_t *heap_base;
static uint8_t *heap_end;
static uint8_t *wilderness;
static heap_block_t *free_list;
static size_t g_used;
static spinlock_t g_heap_lock;

/* Debug instrumentation, see heap.h. Off unless explicitly enabled. */
static int g_poison;
static uint32_t g_overruns;
static uint32_t g_double_frees;

/*
 * Freed-pointer quarantine: a block that goes back to the wilderness loses its
 * header, so a second kfree() cannot be recognised from the block itself. The
 * last few freed pointers are remembered so the common double free is caught
 * deterministically (works with poison on or off).
 */
#define HEAP_QUARANTINE 16u
static void *g_quarantine[HEAP_QUARANTINE];
static uint32_t g_quarantine_next;

static int quarantine_hit(void *ptr)
{
    for (uint32_t i = 0; i < HEAP_QUARANTINE; i++) {
        if (g_quarantine[i] == ptr)
            return 1;
    }
    return 0;
}

static void quarantine_put(void *ptr)
{
    g_quarantine[g_quarantine_next] = ptr;
    g_quarantine_next = (g_quarantine_next + 1u) % HEAP_QUARANTINE;
}

/* A pointer that came back from the allocator is no longer "already freed". */
static void quarantine_drop(void *ptr)
{
    for (uint32_t i = 0; i < HEAP_QUARANTINE; i++) {
        if (g_quarantine[i] == ptr)
            g_quarantine[i] = NULL;
    }
}

void heap_set_poison(int on)
{
    uint32_t flags = spin_lock_irqsave(&g_heap_lock);
    g_poison = on ? 1 : 0;
    spin_unlock_irqrestore(&g_heap_lock, flags);
}

int heap_poison_enabled(void)
{
    return g_poison;
}

uint32_t heap_overruns(void)
{
    return g_overruns;
}

uint32_t heap_double_frees(void)
{
    return g_double_frees;
}

static size_t align_up_sz(size_t n, size_t align)
{
    return (n + (align - 1u)) & ~(align - 1u);
}

static uintptr_t align_up_ptr(uintptr_t p, size_t align)
{
    return (p + (align - 1u)) & ~(uintptr_t)(align - 1u);
}

static int block_in_heap(const heap_block_t *b)
{
    const uint8_t *p = (const uint8_t *)b;
    return p >= heap_base && (uint8_t *)b + HEAP_HDR_SIZE <= heap_end;
}

static int block_span_ok(const heap_block_t *b)
{
    uint8_t *end;

    if (!block_in_heap(b) || b->size < HEAP_HDR_SIZE)
        return 0;
    end = (uint8_t *)b + b->size;
    if (end < (uint8_t *)b || end > heap_end)
        return 0;
    return 1;
}

static int size_add_ok(size_t a, size_t b, size_t *out)
{
    if (a > (size_t)-1 - b)
        return 0;
    *out = a + b;
    return 1;
}

static int try_return_wilderness(heap_block_t *b)
{
    uint8_t *end;

    if (!b || !block_span_ok(b))
        return 0;
    end = (uint8_t *)b + b->size;
    if (end != wilderness)
        return 0;
    wilderness = (uint8_t *)b;
    return 1;
}

static void freelist_detach(heap_block_t *b)
{
    heap_block_t **pp = &free_list;

    while (*pp) {
        if (*pp == b) {
            *pp = b->next;
            b->next = NULL;
            return;
        }
        pp = &(*pp)->next;
    }
}

static void freelist_insert(heap_block_t *b)
{
    heap_block_t **pp;
    heap_block_t *prev;
    heap_block_t *n;
    size_t sum;

    if (!b || !block_span_ok(b))
        return;

    if (try_return_wilderness(b))
        return;

    b->magic = HEAP_MAGIC_FREE;
    b->next = NULL;

    pp = &free_list;
    while (*pp && (uintptr_t)*pp < (uintptr_t)b)
        pp = &(*pp)->next;

    b->next = *pp;
    *pp = b;

    /* Coalesce forward (only with a verified FREE neighbor). */
    if (b->next && b->next->magic == HEAP_MAGIC_FREE &&
        (uint8_t *)b + b->size == (uint8_t *)b->next &&
        block_span_ok(b->next) &&
        size_add_ok(b->size, b->next->size, &sum)) {
        n = b->next;
        b->size = sum;
        b->next = n->next;
    }

    if (try_return_wilderness(b)) {
        freelist_detach(b);
        return;
    }

    /* Coalesce backward. */
    prev = NULL;
    for (n = free_list; n && n != b; n = n->next)
        prev = n;
    if (prev && prev->magic == HEAP_MAGIC_FREE &&
        (uint8_t *)prev + prev->size == (uint8_t *)b &&
        block_span_ok(prev) &&
        size_add_ok(prev->size, b->size, &sum)) {
        prev->size = sum;
        prev->next = b->next;
        if (try_return_wilderness(prev))
            freelist_detach(prev);
    }
}

static void freelist_remove(heap_block_t *b)
{
    freelist_detach(b);
}

static void split_tail(heap_block_t *b, size_t keep)
{
    heap_block_t *tail;
    size_t left;

    keep = align_up_sz(keep, 16u);
    if (keep < HEAP_HDR_SIZE)
        keep = HEAP_HDR_SIZE;
    if (b->size < keep + HEAP_MIN_BLOCK)
        return;

    left = b->size - keep;
    tail = (heap_block_t *)((uint8_t *)b + keep);
    tail->size = left;
    tail->magic = HEAP_MAGIC_FREE;
    tail->next = NULL;
    b->size = keep;
    freelist_insert(tail);
}

/* Release [start, end) as a free scrap (wilderness or freelist). */
static void release_span(uint8_t *start, uint8_t *end)
{
    heap_block_t *b;
    size_t sz;

    if (!start || !end || end <= start)
        return;
    sz = (size_t)(end - start);
    if (sz < HEAP_MIN_BLOCK)
        return; /* too small - absorbed by neighbor used block instead */
    if (((uintptr_t)start) & 15u)
        return;

    b = (heap_block_t *)start;
    b->size = sz;
    b->magic = HEAP_MAGIC_FREE;
    b->next = NULL;
    freelist_insert(b);
}

static void *bump_region(size_t need)
{
    uint8_t *next;
    uintptr_t base;
    uintptr_t end;
    size_t room;

    need = align_up_sz(need, 16u);
    if (need < HEAP_MIN_BLOCK)
        need = HEAP_MIN_BLOCK;

    /* Overflow-safe remaining-space check (pointer+size_t wrap is UB). */
    base = (uintptr_t)wilderness;
    end = (uintptr_t)heap_end;
    if (!wilderness || base > end)
        return NULL;
    room = (size_t)(end - base);
    if (need > room)
        return NULL;

    next = wilderness + need;
    wilderness = next;
    return next - need;
}

/*
 * Take an owned contiguous region of exactly `need` bytes (16-aligned),
 * either by splitting a free block or bumping wilderness.
 */
static heap_block_t *take_region(size_t need)
{
    heap_block_t *b;
    uint8_t *region;

    need = align_up_sz(need, 16u);

    for (b = free_list; b; b = b->next) {
        if (b->magic != HEAP_MAGIC_FREE || !block_span_ok(b))
            continue;
        if (b->size < need || (((uintptr_t)b) & 15u))
            continue;

        freelist_remove(b);
        split_tail(b, need);
        b->magic = HEAP_MAGIC_USED;
        b->next = NULL;
        return b;
    }

    region = (uint8_t *)bump_region(need);
    if (!region)
        return NULL;

    b = (heap_block_t *)region;
    b->size = need;
    b->magic = HEAP_MAGIC_USED;
    b->next = NULL;
    return b;
}

static void *finish_used(heap_block_t *b)
{
    b->magic = HEAP_MAGIC_USED;
    b->next = NULL;
    g_used += b->size;
    return (uint8_t *)b + HEAP_HDR_SIZE;
}

/* Payload size actually requested from the allocator (poison adds redzone). */
static size_t alloc_need(size_t size)
{
    return g_poison ? size + HEAP_REDZONE_SIZE : size;
}

/* Fresh payload: 0xAA fill + a redzone word in the last 4 bytes of the block. */
static void mark_alloc(heap_block_t *b, size_t payload_size)
{
    if (!g_poison || !b || b->size < HEAP_HDR_SIZE + HEAP_REDZONE_SIZE)
        return;
    memset((uint8_t *)b + HEAP_HDR_SIZE, HEAP_POISON_ALLOC, payload_size);
    *(uint32_t *)((uint8_t *)b + b->size - HEAP_REDZONE_SIZE) = HEAP_REDZONE;
}

/*
 * Verify the redzone at the end of the block, then fill with 0xDD. A missing
 * redzone means the caller wrote past its payload; count it and continue
 * (refusing to free would only leak - the damage is already done).
 */
static void check_and_poison_free(heap_block_t *b)
{
    size_t payload;

    if (!g_poison || !b || b->size < HEAP_HDR_SIZE + HEAP_REDZONE_SIZE)
        return;
    if (*(uint32_t *)((uint8_t *)b + b->size - HEAP_REDZONE_SIZE) != HEAP_REDZONE) {
        g_overruns++;
        if (g_overruns <= 8u) {
            /* Names the allocation that ran past its end (B2 hunting aid). */
            kerr("[heap] overrun block=0x%x size=0x%x magic=0x%x\\n",
                 (uint32_t)(uintptr_t)b, (uint32_t)b->size, b->magic);
        }
    }
    payload = b->size - HEAP_HDR_SIZE - HEAP_REDZONE_SIZE;
    memset((uint8_t *)b + HEAP_HDR_SIZE, HEAP_POISON_FREE, payload);
}

/* Allocate `size` payload bytes with natural 16-byte payload alignment. */
static void *alloc_raw_locked(size_t size)
{
    heap_block_t *b;
    size_t need;
    void *payload;

    size = align_up_sz(size, 16u);
    need = align_up_sz(HEAP_HDR_SIZE + alloc_need(size), 16u);
    b = take_region(need);
    if (!b)
        return NULL;
    payload = finish_used(b);
    mark_alloc(b, size);
    return payload;
}

/*
 * High alignment: obtain an oversized region, place the real header
 * immediately before an aligned user pointer, return lead/tail scraps.
 */
static void *alloc_aligned_locked(size_t size, size_t align)
{
    heap_block_t *region;
    heap_block_t *hdr;
    uint8_t *reg_start;
    uint8_t *reg_end;
    uintptr_t user;
    size_t need;
    size_t used_sz;
    size_t lead;
    size_t tail;

    size = align_up_sz(alloc_need(align_up_sz(size, 16u)), 16u);
    /*
     * Worst case: HDR before the aligned user pointer, up to (align-1) bytes of
     * lead padding, plus HEAP_MIN_BLOCK slack so we can skip a sub-minimum lead
     * and still fit the next alignment slot.
     */
    if (!size_add_ok(HEAP_HDR_SIZE + size, align, &need))
        return NULL;
    if (!size_add_ok(need, HEAP_MIN_BLOCK, &need))
        return NULL;
    need = align_up_sz(need, 16u);

    region = take_region(need);
    if (!region)
        return NULL;

    reg_start = (uint8_t *)region;
    reg_end = reg_start + region->size;

    /*
     * Find an aligned user pointer such that [user - HDR, user + size)
     * fits in the region. If the lead scrap would be a non-empty but
     * sub-MIN_BLOCK fragment, bump to the next alignment boundary.
     */
    user = align_up_ptr((uintptr_t)reg_start + HEAP_HDR_SIZE, align);
    for (;;) {
        if (user < (uintptr_t)reg_start + HEAP_HDR_SIZE)
            goto fail;
        if (user + size < user || user + size > (uintptr_t)reg_end)
            goto fail;

        hdr = (heap_block_t *)(user - HEAP_HDR_SIZE);
        lead = (size_t)((uint8_t *)hdr - reg_start);
        used_sz = align_up_sz((size_t)((user + size) - (uintptr_t)hdr), 16u);
        if ((uint8_t *)hdr + used_sz < (uint8_t *)hdr ||
            (uint8_t *)hdr + used_sz > reg_end)
            goto fail;

        if (lead == 0 || lead >= HEAP_MIN_BLOCK)
            break;

        /* Lead too small to free - try next aligned slot. */
        if (user + align < user)
            goto fail;
        user += align;
    }

    tail = (size_t)(reg_end - ((uint8_t *)hdr + used_sz));
    /* Absorb a sub-minimum tail into the used block so it is not lost. */
    if (tail > 0 && tail < HEAP_MIN_BLOCK) {
        used_sz += tail;
        tail = 0;
    }

    /* Region was taken as one USED block; carve scraps back out. */
    if (lead >= HEAP_MIN_BLOCK) {
        region->size = lead;
        region->magic = HEAP_MAGIC_FREE;
        region->next = NULL;
        freelist_insert(region);
    }

    hdr->size = used_sz;
    hdr->magic = HEAP_MAGIC_USED;
    hdr->next = NULL;
    mark_alloc(hdr, used_sz - HEAP_HDR_SIZE);

    if (tail >= HEAP_MIN_BLOCK)
        release_span((uint8_t *)hdr + used_sz, reg_end);

    g_used += hdr->size;
    return (void *)user;

fail:
    /* Give the whole region back so it is not lost. */
    freelist_insert(region);
    return NULL;
}

static void free_raw_locked_region(heap_block_t *blk)
{
    if (!blk)
        return;
    check_and_poison_free(blk);
    if (g_used >= blk->size)
        g_used -= blk->size;
    else
        g_used = 0;
    freelist_insert(blk);
}

static void free_raw_locked(void *ptr)
{
    heap_block_t *blk;

    if (!ptr)
        return;

    blk = (heap_block_t *)((uint8_t *)ptr - HEAP_HDR_SIZE);
    if (!block_span_ok(blk) || blk->magic != HEAP_MAGIC_USED) {
        /* Free of a pointer whose header is already FREE/garbage: double free
         * or an interior pointer. Count it; the block stays leaked on purpose. */
        g_double_frees++;
        return;
    }

    free_raw_locked_region(blk);
}

void heap_init(void *start, size_t size)
{
    uintptr_t s;
    uintptr_t e;

    spin_init(&g_heap_lock);
    free_list = NULL;
    g_used = 0;
    heap_base = NULL;
    heap_end = NULL;
    wilderness = NULL;
    for (uint32_t i = 0; i < HEAP_QUARANTINE; i++)
        g_quarantine[i] = NULL;

    if (!start || size < HEAP_MIN_BLOCK)
        return;

    /* Keep 16-byte geometry for headers and splits. */
    s = align_up_ptr((uintptr_t)start, 16u);
    e = ((uintptr_t)start + size) & ~(uintptr_t)15u;
    if (e < s + HEAP_MIN_BLOCK)
        return;

    heap_base = (uint8_t *)s;
    heap_end = (uint8_t *)e;
    wilderness = heap_base;
}

void *kmalloc(size_t size)
{
    return kmalloc_aligned(size, 8);
}

void *kmalloc_aligned(size_t size, size_t align)
{
    void *out;
    uint32_t flags;

    if (size == 0 || align == 0)
        return NULL;
    if (align < 4)
        align = 4;
    if (align & (align - 1u))
        return NULL;

    flags = spin_lock_irqsave(&g_heap_lock);

    if (align <= 16)
        out = alloc_raw_locked(size);
    else
        out = alloc_aligned_locked(size, align);

    if (out)
        quarantine_drop(out);
    spin_unlock_irqrestore(&g_heap_lock, flags);
    return out;
}

void kfree(void *ptr)
{
    uint32_t flags;

    if (!ptr)
        return;

    flags = spin_lock_irqsave(&g_heap_lock);
    if (quarantine_hit(ptr)) {
        g_double_frees++;
        spin_unlock_irqrestore(&g_heap_lock, flags);
        return;
    }
    quarantine_put(ptr);
    free_raw_locked(ptr);
    spin_unlock_irqrestore(&g_heap_lock, flags);
}

void *kzalloc(size_t size)
{
    void *p = kmalloc(size);
    if (p)
        memset(p, 0, size);
    return p;
}

void *kcalloc(size_t count, size_t size)
{
    size_t total;

    if (!count || !size)
        return NULL;
    if (count > (size_t)-1 / size)
        return NULL;
    total = count * size;
    return kzalloc(total);
}

void *krealloc(void *ptr, size_t size)
{
    heap_block_t *b;
    size_t old_payload;
    void *fresh;

    if (!ptr)
        return kmalloc(size);
    if (size == 0) {
        kfree(ptr);
        return NULL;
    }

    b = (heap_block_t *)((uint8_t *)ptr - HEAP_HDR_SIZE);
    if (b->magic != HEAP_MAGIC_USED || !block_span_ok(b))
        return NULL; /* not ours */
    old_payload = b->size > HEAP_HDR_SIZE ? b->size - HEAP_HDR_SIZE : 0;
    if (old_payload >= size)
        return ptr; /* shrink in place */

    fresh = kmalloc(size);
    if (!fresh)
        return NULL;
    memcpy(fresh, ptr, old_payload);
    kfree(ptr);
    return fresh;
}

char *kstrdup(const char *s)
{
    size_t n;
    char *out;

    if (!s)
        return NULL;
    n = strlen(s) + 1u;
    out = (char *)kmalloc(n);
    if (!out)
        return NULL;
    memcpy(out, s, n);
    return out;
}

size_t heap_used(void)
{
    size_t n;
    uint32_t flags = spin_lock_irqsave(&g_heap_lock);
    n = g_used;
    spin_unlock_irqrestore(&g_heap_lock, flags);
    return n;
}

size_t heap_free(void)
{
    size_t n;
    heap_block_t *b;
    uint32_t flags;

    flags = spin_lock_irqsave(&g_heap_lock);
    n = 0;
    if (heap_end > wilderness)
        n += (size_t)(heap_end - wilderness);
    for (b = free_list; b; b = b->next) {
        if (b->magic == HEAP_MAGIC_FREE && block_span_ok(b))
            n += b->size;
    }
    spin_unlock_irqrestore(&g_heap_lock, flags);
    return n;
}

size_t heap_block_capacity(void *ptr)
{
    heap_block_t *blk;

    if (!ptr || !g_poison)
        return 0;
    blk = (heap_block_t *)((uint8_t *)ptr - HEAP_HDR_SIZE);
    if (!block_span_ok(blk) || blk->magic != HEAP_MAGIC_USED)
        return 0;
    if (blk->size < HEAP_HDR_SIZE + HEAP_REDZONE_SIZE)
        return 0;
    return blk->size - HEAP_HDR_SIZE - HEAP_REDZONE_SIZE;
}

/*
 * Inspector for corruption reports: what does the heap think of this pointer?
 * Returns 1 when a plausible header exists at ptr-HDR, filling out_size and
 * out_magic.
 * magic == HEAP_MAGIC_FREE means the block was already freed (double free or a
 * stale pointer), HEAP_MAGIC_USED means it is live, anything else means the
 * header itself was overwritten.
 */
int heap_block_info(void *ptr, size_t *size, uint32_t *magic)
{
    heap_block_t *blk;

    if (!ptr)
        return 0;
    blk = (heap_block_t *)((uint8_t *)ptr - HEAP_HDR_SIZE);
    if (size)
        *size = blk->size;
    if (magic)
        *magic = blk->magic;
    return block_span_ok(blk) ? 1 : 0;
}

/*
 * Arena audit: walk the block chain from the arena start to the wilderness and
 * verify that the geometric invariant (every block's size is 16-aligned, at
 * least HEAP_MIN_BLOCK, and lands exactly on the next block's header) holds.
 *
 * Any overlap between two live allocations - the nastiest class of heap bug
 * because it silently hands one owner another owner's memory - shows up here as
 * a walk that jumps into the middle of a block, i.e. a bad magic or size.
 *
 * Returns the number of anomalies (0 = healthy). Fills counts when non-NULL.
 */
uint32_t heap_audit(uint32_t *blocks_out, uint32_t *used_out)
{
    uint8_t *p;
    uint32_t blocks = 0;
    uint32_t used = 0;
    uint32_t anomalies = 0;

    if (!heap_base || !wilderness || wilderness < heap_base)
        return 0;
    for (p = heap_base; p < wilderness;) {
        heap_block_t *b = (heap_block_t *)p;

        if (b->size < HEAP_MIN_BLOCK || (b->size & 15u) ||
            p + b->size > wilderness) {
            anomalies++;
            break;
        }
        if (b->magic == HEAP_MAGIC_USED)
            used++;
        else if (b->magic != HEAP_MAGIC_FREE)
            anomalies++;
        blocks++;
        p += b->size;
    }
    if (blocks_out)
        *blocks_out = blocks;
    if (used_out)
        *used_out = used;
    return anomalies;
}

/*
 * Neighbourhood report for a corrupted pointer: the block that physically ends
 * at/just before `ptr` is the most likely source of an overrun, and the block
 * at `ptr` should be the victim. Fills the first bad step of the chain walk.
 */
uint32_t heap_report_neighbours(void *ptr, uint32_t *prev_addr,
                                uint32_t *prev_size, uint32_t *prev_magic,
                                uint32_t *victim_addr, uint32_t *victim_size,
                                uint32_t *victim_magic)
{
    uint8_t *p;
    heap_block_t *prev = NULL;

    if (prev_addr) *prev_addr = 0;
    if (prev_size) *prev_size = 0;
    if (prev_magic) *prev_magic = 0;
    if (victim_addr) *victim_addr = 0;
    if (victim_size) *victim_size = 0;
    if (victim_magic) *victim_magic = 0;
    if (!heap_base || !ptr || !wilderness)
        return 0;

    for (p = heap_base; p < wilderness;) {
        heap_block_t *b = (heap_block_t *)p;

        if ((uint8_t *)b == (uint8_t *)ptr - HEAP_HDR_SIZE) {
            if (prev && prev_addr) *prev_addr = (uint32_t)(uintptr_t)prev;
            if (prev && prev_size) *prev_size = (uint32_t)prev->size;
            if (prev && prev_magic) *prev_magic = prev->magic;
            if (victim_addr) *victim_addr = (uint32_t)(uintptr_t)b;
            if (victim_size) *victim_size = (uint32_t)b->size;
            if (victim_magic) *victim_magic = b->magic;
            return 1;
        }
        if (b->size < HEAP_MIN_BLOCK || (b->size & 15u) || p + b->size > wilderness)
            return 0;
        prev = b;
        p += b->size;
    }
    return 0;
}

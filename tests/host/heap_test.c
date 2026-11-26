/*
 * Heap allocator, host-side. This is the layer that silently corrupts memory
 * when it is wrong (see task.md B2), so it is tested outside QEMU.
 */
#include <kernel/heap.h>
#include <kernel/string.h>

#include "host_test.h"

/* 1 MiB arena, 16-byte aligned like the kernel heap. */
static unsigned char g_arena[1024 * 1024] __attribute__((aligned(16)));

static void heap_setup(void)
{
    heap_set_poison(0);
    heap_init(g_arena, sizeof(g_arena));
}

static void test_heap_basic_alloc_free(void)
{
    unsigned char *a;
    unsigned char *b;
    size_t used0;

    heap_setup();
    used0 = heap_used();
    HT_EQ(used0, 0);

    a = (unsigned char *)kmalloc(64);
    HT_ASSERT_NOT_NULL(a);
    HT_ASSERT(heap_used() > used0);
    memset(a, 0x5A, 64);

    b = (unsigned char *)kmalloc(256);
    HT_ASSERT_NOT_NULL(b);
    HT_ASSERT(a != b);

    /* Blocks must not overlap. */
    HT_ASSERT((unsigned char *)a + 64 <= b || (unsigned char *)b + 256 <= a);
    HT_EQ(a[0], 0x5A);
    HT_EQ(a[63], 0x5A);

    kfree(a);
    kfree(b);
    HT_EQ(heap_used(), used0);
}

static void test_heap_zero_and_alloc_helpers(void)
{
    unsigned char *z;
    char *s;
    size_t i;

    heap_setup();

    z = (unsigned char *)kzalloc(128);
    HT_ASSERT_NOT_NULL(z);
    for (i = 0; i < 128; i++)
        HT_EQ(z[i], 0u);
    kfree(z);

    s = kstrdup("kernel");
    HT_ASSERT_NOT_NULL(s);
    HT_EQ(strlen(s), 6u);
    HT_EQ(strcmp(s, "kernel"), 0);
    kfree(s);
}

static void test_heap_realloc_preserves(void)
{
    unsigned char *p;
    unsigned char *q;

    heap_setup();
    p = (unsigned char *)kmalloc(16);
    HT_ASSERT_NOT_NULL(p);
    memset(p, 0xAB, 16);
    q = (unsigned char *)krealloc(p, 4096);
    HT_ASSERT_NOT_NULL(q);
    HT_EQ(q[0], 0xAB);
    HT_EQ(q[15], 0xAB);
    kfree(q);
}

static void test_heap_aligned_allocations(void)
{
    void *a;
    void *b;
    void *c;

    heap_setup();
    a = kmalloc_aligned(8192, 16);
    b = kmalloc_aligned(4096, 4096);
    c = kmalloc_aligned(65536, 4096);
    HT_ASSERT_NOT_NULL(a);
    HT_ASSERT_NOT_NULL(b);
    HT_ASSERT_NOT_NULL(c);

    HT_EQ(((unsigned long)b) & 4095u, 0u);
    HT_EQ(((unsigned long)c) & 4095u, 0u);

    /* The bug class we care about: aligned allocations must not overlap. */
    HT_ASSERT((unsigned char *)a + 8192 <= (unsigned char *)b ||
              (unsigned char *)b + 4096 <= (unsigned char *)a);
    HT_ASSERT((unsigned char *)b + 4096 <= (unsigned char *)c ||
              (unsigned char *)c + 65536 <= (unsigned char *)b);

    memset(b, 0x11, 4096);
    memset(c, 0x22, 65536);
    HT_EQ(((unsigned char *)b)[4095], 0x11);
    HT_EQ(((unsigned char *)c)[65535], 0x22);

    kfree(a);
    kfree(b);
    kfree(c);
}

static void test_heap_coalesces_and_reuses(void)
{
    void *a;
    void *big;
    size_t used;

    heap_setup();
    a = kmalloc(4096);
    HT_ASSERT_NOT_NULL(a);
    used = heap_used();
    kfree(a);
    HT_EQ(heap_used(), 0u);

    /* After the free, the same span must be available again. */
    big = kmalloc(4096);
    HT_ASSERT_NOT_NULL(big);
    HT_EQ(big, a);
    HT_EQ(heap_used(), used);
    kfree(big);
}

static void test_heap_poison_redzone_double_free(void)
{
    unsigned char *p;
    size_t cap;
    uint32_t over0;
    uint32_t dbl0;

    heap_setup();
    over0 = heap_overruns();
    dbl0 = heap_double_frees();

    heap_set_poison(1);
    p = (unsigned char *)kmalloc(64);
    HT_ASSERT_NOT_NULL(p);
    HT_EQ(p[0], HEAP_POISON_ALLOC); /* fresh memory is visibly uninitialised */
    HT_EQ(p[63], HEAP_POISON_ALLOC);

    cap = heap_block_capacity(p);
    HT_ASSERT(cap >= 64u);
    p[cap] = 0x5A; /* stomp the redzone */
    kfree(p);
    HT_EQ(heap_overruns(), over0 + 1u);

    p = (unsigned char *)kmalloc(32);
    HT_ASSERT_NOT_NULL(p);
    kfree(p);
    HT_EQ(p[0], HEAP_POISON_FREE);
    kfree(p); /* double free: counted, block stays leaked */
    HT_EQ(heap_double_frees(), dbl0 + 1u);

    heap_set_poison(0);
}

/*
 * Deterministic churn: mixed sizes, mixed alignment (page-aligned like kernel
 * stacks and display buffers), random frees. After every operation the block
 * chain must still be consistent and no two live blocks may overlap - that is
 * exactly the invariant B2 breaks inside the kernel.
 */
static void test_heap_churn_invariant(void)
{
    enum { SLOTS = 48, OPS = 3000 };
    static void *ptr[SLOTS];
    static size_t len[SLOTS];
    unsigned seed = 12345u;
    int i;

    heap_setup();
    for (i = 0; i < SLOTS; i++) {
        ptr[i] = 0;
        len[i] = 0;
    }

    for (int op = 0; op < OPS; op++) {
        int slot;

        seed = seed * 1103515245u + 12345u;
        slot = (int)((seed >> 16) % (unsigned)SLOTS);

        if (ptr[slot]) {
            kfree(ptr[slot]);
            ptr[slot] = 0;
            HT_EQ(heap_audit(0, 0), 0u);
        } else {
            size_t want;
            size_t al;

            seed = seed * 1103515245u + 12345u;
            switch ((seed >> 8) % 4u) {
            case 0:
                want = 8192;
                al = 4096;
                break;
            case 1:
                want = (size_t)4096 * (1 + ((seed >> 12) % 8u));
                al = 4096;
                break;
            case 2:
                want = 64 + ((seed >> 12) % 4096u);
                al = 16;
                break;
            default:
                want = 8 + ((seed >> 12) % 512u);
                al = 16;
                break;
            }
            ptr[slot] = al > 16 ? kmalloc_aligned(want, al) : kmalloc(want);
            len[slot] = want;
            if (!ptr[slot]) {
                len[slot] = 0;
                continue;
            }
            if (al > 16)
                HT_EQ(((unsigned long)ptr[slot]) & (al - 1u), 0u);

            /* No live block may overlap another. */
            for (int j = 0; j < SLOTS; j++) {
                unsigned long a0, a1, b0, b1;
                if (j == slot || !ptr[j])
                    continue;
                a0 = (unsigned long)ptr[slot];
                a1 = a0 + len[slot];
                b0 = (unsigned long)ptr[j];
                b1 = b0 + len[j];
                HT_ASSERT(a1 <= b0 || b1 <= a0);
            }
            HT_EQ(heap_audit(0, 0), 0u);
        }
    }

    for (i = 0; i < SLOTS; i++) {
        if (ptr[i])
            kfree(ptr[i]);
    }
    HT_EQ(heap_used(), 0u);
    HT_EQ(heap_audit(0, 0), 0u);
}

static void test_heap_exhaustion(void)
{
    void *blocks[128];
    int n = 0;

    heap_setup();
    /* Ask for more than the arena has: NULL, and the heap stays consistent. */
    HT_ASSERT_NULL(kmalloc(sizeof(g_arena)));
    HT_EQ(heap_used(), 0u);

    /* Drain the arena with small blocks, then give everything back. */
    while (n < (int)(sizeof(blocks) / sizeof(blocks[0]))) {
        blocks[n] = kmalloc(4096);
        if (!blocks[n])
            break;
        n++;
    }
    HT_ASSERT(n > 0);
    HT_ASSERT(heap_used() >= (size_t)n * 4096u);

    while (n-- > 0)
        kfree(blocks[n]);
    HT_EQ(heap_used(), 0u);
}

void run_heap_tests(void)
{
    ht_begin("heap.basic_alloc_free");
    test_heap_basic_alloc_free();
    ht_end();

    ht_begin("heap.zero_and_helpers");
    test_heap_zero_and_alloc_helpers();
    ht_end();

    ht_begin("heap.realloc_preserves");
    test_heap_realloc_preserves();
    ht_end();

    ht_begin("heap.aligned_no_overlap");
    test_heap_aligned_allocations();
    ht_end();

    ht_begin("heap.coalesce_reuse");
    test_heap_coalesces_and_reuses();
    ht_end();

    ht_begin("heap.poison_redzone_double_free");
    test_heap_poison_redzone_double_free();
    ht_end();

    ht_begin("heap.exhaustion");
    test_heap_exhaustion();
    ht_end();

    ht_begin("heap.churn_invariant");
    test_heap_churn_invariant();
    ht_end();
}

#ifndef KERNEL_HEAP_H
#define KERNEL_HEAP_H

#include <kernel/types.h>

void  heap_init(void *start, size_t size);
void *kmalloc(size_t size);
/* Zero-filled / array / grow / duplicate: the four every driver wants. */
void *kzalloc(size_t size);
void *kcalloc(size_t count, size_t size);
void *krealloc(void *ptr, size_t size);
char *kstrdup(const char *s);
void *kmalloc_aligned(size_t size, size_t align);
void  kfree(void *ptr);
size_t heap_used(void);
size_t heap_free(void);

/*
 * Debug instrumentation (CONFIG-less, runtime switch):
 *   - poison: fresh allocations are filled with HEAP_POISON_ALLOC (0xAA) and
 *     freed bytes with HEAP_POISON_FREE (0xDD), so use-after-free and
 *     uninitialised reads become visible instead of valid-looking zeros.
 *   - redzone: 4 bytes of HEAP_REDZONE follow every payload; a write past the
 *     end of a block is caught at kfree() time instead of corrupting the next
 *     block silently.
 * Costs a memset per allocation, so it is off unless enabled
 * (env heappoison=1 or a kunit case).
 */
#define HEAP_POISON_ALLOC 0xAAu
#define HEAP_POISON_FREE  0xDDu
#define HEAP_REDZONE      0xDEADBEEFu
#define HEAP_REDZONE_SIZE 4u

void     heap_set_poison(int on);
int      heap_poison_enabled(void);
/* Overruns caught by the redzone + double frees caught by the block magic. */
uint32_t heap_overruns(void);
uint32_t heap_double_frees(void);
/* Inspector for corruption reports (see heap.c): 1 = plausible header. */
int      heap_block_info(void *ptr, size_t *size, uint32_t *magic);
/* Usable payload bytes of an allocation (0 when poison is off or ptr is bad). */
size_t   heap_block_capacity(void *ptr);
/*
 * Walk the arena and check the block-chain invariant. Any number > 0 means the
 * heap is corrupt (overlapping or overwritten headers) - see B2.
 */
uint32_t heap_audit(uint32_t *blocks_out, uint32_t *used_out);
/* Locate the block physically before `ptr` (overrun suspect) and at `ptr`. */
uint32_t heap_report_neighbours(void *ptr, uint32_t *prev_addr,
                                uint32_t *prev_size, uint32_t *prev_magic,
                                uint32_t *victim_addr, uint32_t *victim_size,
                                uint32_t *victim_magic);

#endif

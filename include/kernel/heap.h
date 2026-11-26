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

#endif

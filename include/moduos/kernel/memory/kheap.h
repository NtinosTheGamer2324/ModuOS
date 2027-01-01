#ifndef MODUOS_KERNEL_MEMORY_KHEAP_H
#define MODUOS_KERNEL_MEMORY_KHEAP_H

#include <stddef.h>

/**
 * @brief Initialize kernel heap (MUST be called during boot)
 * 
 * This MUST be called early in boot, before any kmalloc() calls.
 * On-demand initialization has a race condition on SMP systems.
 */
void kheap_init(void);

/**
 * @brief Allocate memory from kernel heap
 */
void *kmalloc(size_t size);

/**
 * @brief Allocate aligned memory from kernel heap
 */
void *kmalloc_aligned(size_t size, size_t alignment);

/* Heap virtual address space WITHOUT physical backing.  For callers (dma.c)
 * that map their own frames: reserve VA, map frames, later unmap and release.
 * kheap_va_release() requires the range to be unmapped already. */
uint64_t kheap_va_reserve(uint64_t pages);
void     kheap_va_release(uint64_t virt, uint64_t pages);
int      kheap_va_map(uint64_t virt, uint64_t phys, uint64_t pages);
void     kheap_va_unmap(uint64_t virt, uint64_t pages);

/**
 * @brief Free memory allocated by kmalloc
 */
void kfree(void *ptr);

#endif /* MODUOS_KERNEL_MEMORY_KHEAP_H */

#ifndef _NUVIX_DMA_H
#define _NUVIX_DMA_H

#include <nuvix/cleanup.h>
#include <nuvix/ctypes.h>
#include <asm/barrier.h>
#include <asm/dma.h>

typedef uint64_t dma_t;

enum dma_direction {
    DMA_TO_DEVICE,
    DMA_FROM_DEVICE,
    DMA_BIDIRECTIONAL,
};

struct page;

/**
 * Allocate a zeroed, coherent, directly mapped DMA block of
 * (PAGE_SIZE << @p order) bytes and store its device address in @p dma_addr.
 * Current support is limited to coherent RAM on QEMU virt; allocation does not
 * sleep or reclaim.
 *
 * @return CPU virtual address of the allocated block, or NULL on failure
 *         without modifying *@p dma_addr.
 * @pre buddy_init() has completed; @p dma_addr is non-NULL.
 */
void *dma_alloc_coherent(unsigned int order, dma_t *dma_addr);

/**
 * Free a coherent DMA block previously returned by dma_alloc_coherent().
 * Passing NULL is a no-op. Does not stop the device or wait for completion.
 *
 * @pre All device access to @p cpu_addr has ended.
 */
void dma_free_coherent(void *cpu_addr);
DECLARE_FREE(dma_coherent, void *, if (_T) dma_free_coherent(_T));

/**
 * Map a region [@p offset, @p offset + @p length) within @p page for DMA and
 * store its device address in @p dma_addr. No page reference is acquired and no
 * barriers or device requests are issued.
 *
 * @return 0 on success.
 * @pre @p page belongs to a live page allocation that remains alive until
 *      device completion; [@p offset, @p offset + @p length) is a nonempty
 *      region within @p page; @p direction is a valid enum dma_direction value;
 *      @p dma_addr is non-NULL.
 */
int dma_map_page(const struct page *page, size_t offset, size_t length,
                 enum dma_direction direction, dma_t *dma_addr);

/**
 * Unmap a region previously mapped by dma_map_page().
 * No-op on the current coherent direct-DMA platform; does not free the page.
 *
 * @pre Device access has completed; @p dma_addr, @p length, and @p direction
 *      match the prior dma_map_page() call.
 */
void dma_unmap_page(dma_t dma_addr, size_t length,
                    enum dma_direction direction);

#define dma_wmb() arch_dma_wmb()
#define dma_rmb() arch_dma_rmb()

#endif /* _NUVIX_DMA_H */

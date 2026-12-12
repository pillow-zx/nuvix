#include <nuvix/alloc.h>
#include <nuvix/assert.h>
#include <nuvix/dma.h>
#include <nuvix/errno.h>
#include <nuvix/page.h>
#include <asm/dma.h>

void *dma_alloc_coherent(unsigned int order, dma_t *dma_addr)
{
    struct page *page;
    paddr_t paddr;

    page = alloc_pages(order, ALLOC_NOWAIT | ALLOC_ZERO);

    if (!page)
        return NULL;
    paddr = page_to_phys(page);
    *dma_addr = arch_phys_to_dma(paddr);
    return (void *)__va(paddr);
}

void dma_free_coherent(void *cpu_addr)
{
    if (!cpu_addr)
        return;
    free_pages(phys_to_page(__pa((uintptr_t)cpu_addr)));
}

int dma_map_page(const struct page *page, size_t offset, size_t length,
                 enum dma_direction direction, dma_t *dma_addr)
{
    if (WARN(direction != DMA_TO_DEVICE && direction != DMA_FROM_DEVICE &&
                 direction != DMA_BIDIRECTIONAL,
             "invalid dma direction\n"))
        return -EINVAL;
    (void)length;
    *dma_addr = arch_phys_to_dma(page_to_phys(page) + offset);
    return 0;
}

void dma_unmap_page(dma_t dma_addr, size_t length,
                    enum dma_direction direction)
{
    (void)dma_addr;
    (void)length;
    (void)direction;
}

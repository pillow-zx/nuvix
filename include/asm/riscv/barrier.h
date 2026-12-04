#ifndef _ASM_RISCV_BARRIER_H
#define _ASM_RISCV_BARRIER_H

#define smp_mb()                                                               \
    do {                                                                       \
        __asm__ volatile("fence rw, rw" ::: "memory");                         \
    } while (0)

#define smp_rmb()                                                              \
    do {                                                                       \
        __asm__ volatile("fence r, r" ::: "memory");                           \
    } while (0)

#define smp_wmb()                                                              \
    do {                                                                       \
        __asm__ volatile("fence w, w" ::: "memory");                           \
    } while (0)

#define io_mb()                                                                \
    do {                                                                       \
        __asm__ volatile("fence iorw, iorw" ::: "memory");                     \
    } while (0)

/* Conservative device-visible ordering for coherent DMA memory. */
#define arch_dma_wmb() io_mb()
#define arch_dma_rmb() io_mb()

#endif /* _ASM_RISCV_BARRIER_H */

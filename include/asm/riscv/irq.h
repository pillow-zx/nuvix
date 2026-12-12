#ifndef _ASM_RISCV_IRQ_H
#define _ASM_RISCV_IRQ_H

#include <asm/riscv/csr.h>

#ifndef __ASSEMBLER__

#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>

/**
 * Initialize the architecture interrupt controller and store the highest valid
 * IRQ ID in @p nr_irqs. Leaves all sources disabled.
 * @return 0 on success, or a negative errno on failure.
 * @pre Boot-only, called once during irq_init(); @p nr_irqs is non-NULL.
 */
int arch_irq_init(unsigned int *nr_irqs);

/**
 * Parse one device-tree node's interrupt source into @p irq.
 * @return 0 on success, or a negative errno on failure.
 * @pre Boot-only, called after arch_irq_init(); @p irq is non-NULL.
 */
int arch_irq_parse(int node, unsigned int *irq);

/**
 * Unmask interrupt source @p irq in the architecture interrupt controller.
 * @pre Called after arch_irq_init(); @p irq is within 1..plic_nr_irqs().
 */
void arch_irq_enable(unsigned int irq);

/**
 * Mask delivery of interrupt source @p irq in the architecture interrupt
 * controller. Does not drain handlers or stop device activity.
 * @pre Called after arch_irq_init(); @p irq is within 1..plic_nr_irqs().
 */
void arch_irq_disable(unsigned int irq);

/**
 * Claim, dispatch, and complete pending external interrupts from the PLIC.
 * @pre Runs on CPU0 in hard IRQ context with local IRQs disabled.
 */
void arch_handle_external_irq(void);

static __always_inline bool arch_local_irqs_disabled(void)
{
    return !(csr_read(sstatus) & SSTATUS_SIE);
}

static __always_inline void arch_local_irq_disable(void)
{
    csr_clear(sstatus, SSTATUS_SIE);
}

static __always_inline void arch_local_irq_enable(void)
{
    csr_set(sstatus, SSTATUS_SIE);
}

static __always_inline unsigned long arch_local_irq_save(void)
{
    unsigned long flags = csr_read_clear(sstatus, SSTATUS_SIE);
    return flags & SSTATUS_SIE;
}

static __always_inline void arch_local_irq_restore(unsigned long flags)
{
    /* Restore only SIE; other sstatus fields may have changed meanwhile. */
    if (flags & SSTATUS_SIE)
        arch_local_irq_enable();
    else
        arch_local_irq_disable();
}

/**
 * Initialize the RISC-V PLIC and leave all interrupt sources disabled.
 * @return 0 on success, or a negative errno on failure.
 * @pre Boot-only, called after buddy_init() and before SMP.
 */
int plic_init(void);

/**
 * Parse one PLIC interrupt source from device-tree node @p node into @p irq.
 * @return 0 on success, or a negative errno on failure.
 * @pre Boot-only, called after plic_init(); @p irq is non-NULL.
 */
int plic_irq_parse(int node, unsigned int *irq);

/**
 * Return the highest valid PLIC interrupt source ID (sources are numbered from
 * 1).
 * @pre Called after plic_init().
 */
unsigned int plic_nr_irqs(void);

/**
 * Enable PLIC interrupt source @p irq, routed to CPU0.
 * @pre Called after plic_init(); @p irq is within 1..plic_nr_irqs().
 */
void plic_enable(unsigned int irq);

/**
 * Mask PLIC interrupt source @p irq.
 * Does not drain handlers or stop device activity.
 * @pre Called after plic_init(); @p irq is within 1..plic_nr_irqs().
 */
void plic_disable(unsigned int irq);

/**
 * Claim the highest-priority pending PLIC interrupt source for CPU0.
 * @return Pending source ID, or 0 if no interrupt is pending.
 * @pre Runs on CPU0 in hard IRQ context with local IRQs disabled.
 */
unsigned int plic_claim(void);

/**
 * Signal completion of interrupt source @p irq to the PLIC after handling
 * device state.
 * @pre Runs on CPU0 in hard IRQ context with local IRQs disabled; @p irq is a
 *      nonzero source returned by plic_claim().
 */
void plic_complete(unsigned int irq);

#endif /* __ASSEMBLER__ */

#endif /* _ASM_RISCV_IRQ_H */

#ifndef _NUVIX_IRQ_H
#define _NUVIX_IRQ_H

#include <asm/irq.h>

#define local_irq_disable()      arch_local_irq_disable()
#define local_irq_enable()       arch_local_irq_enable()
#define local_irq_save()         arch_local_irq_save()
#define local_irq_restore(flags) arch_local_irq_restore(flags)
#define local_irqs_disabled()    arch_local_irqs_disabled()

typedef void (*irq_handler_t)(void *data);

/**
 * Resolve one device-tree node's interrupt source into @p irq.
 *
 * @return 0 on success, or a negative errno if @p node has no valid IRQ source.
 * @pre Boot-only, called after irq_init(); @p irq is non-NULL.
 */
int irq_parse(int node, unsigned int *irq);

/**
 * Bind @p handler and @p data to interrupt source @p irq.
 * Does not enable the hardware source. @p handler and @p data must remain alive
 * until unregistered, or for the kernel's lifetime.
 *
 * @return 0 on success, or -EEXIST if @p irq is already bound.
 * @pre Called after irq_init(), before SMP, with local IRQs disabled; @p irq is
 *      within the valid source range (1..nr_sources) and @p handler is non-NULL.
 */
int irq_register(unsigned int irq, irq_handler_t handler, void *data);

/**
 * Mask interrupt source @p irq and clear its registered handler and data.
 * Does not stop device activity.
 *
 * @pre Called before SMP with local IRQs disabled; @p irq is within the valid
 *      source range and currently bound.
 */
void irq_unregister(unsigned int irq);

/**
 * Unmask interrupt source @p irq in the interrupt controller.
 *
 * @pre Called after irq_init(); @p irq is within the valid source range.
 */
void irq_enable(unsigned int irq);

/**
 * Mask delivery of interrupt source @p irq.
 * Does not drain handlers or stop device activity.
 *
 * @pre Called after irq_init(); @p irq is within the valid source range.
 */
void irq_disable(unsigned int irq);

/**
 * Dispatch interrupt source @p irq to its registered handler.
 *
 * @pre Hard IRQ context; the registered handler must not sleep; @p irq is
 *      within the valid source range.
 */
void irq_dispatch(unsigned int irq);

#endif /* _NUVIX_IRQ_H */

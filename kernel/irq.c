#include <nuvix/irq.h>
#include <nuvix/module.h>
#include <nuvix/assert.h>
#include <nuvix/errno.h>
#include <nuvix/printk.h>
#include <nuvix/alloc.h>
#include <nuvix/trace.h>

struct irq_action {
    irq_handler_t handler;
    void *data;
};

static struct irq_action *irq_actions;
static unsigned int nr_sources;

/*
 * Boot-only, once after slub_init(), before SMP, with local IRQs off.
 * Initializes the controller and handler table, leaving all sources disabled.
 * IRQs are numbered from one through the architecture's validated range.
 * The handler table remains allocated for the kernel's lifetime.
 */
static int irq_init(void)
{
    struct irq_action *actions __free(kfree) = NULL;
    unsigned int nr_irqs;
    int ret;

    ret = arch_irq_init(&nr_irqs);
    if (ret)
        return ret;
    actions = kmalloc(((size_t)nr_irqs + 1) * sizeof(*actions),
                      ALLOC_NOWAIT | ALLOC_ZERO);
    if (!actions)
        return -ENOMEM;
    irq_actions = move(actions);
    nr_sources = nr_irqs;
    return 0;
}
MODULE_INIT(irq_init, 30);

int irq_parse(int node, unsigned int *irq)
{
    unsigned int source;
    int ret = arch_irq_parse(node, &source);

    if (ret)
        return ret;
    if (!source || source > nr_sources)
        return -EINVAL;
    *irq = source;
    return 0;
}

int irq_register(unsigned int irq, irq_handler_t handler, void *data)
{
    struct irq_action *action;

    if (WARN(!irq || irq > nr_sources || !handler,
             "invalid IRQ registration\n"))
        return -EINVAL;
    action = &irq_actions[irq];
    if (action->handler)
        return -EEXIST;
    action->data = data;
    action->handler = handler;
    return 0;
}

void irq_unregister(unsigned int irq)
{
    struct irq_action *action;

    if (WARN(!irq || irq > nr_sources, "invalid IRQ %u\n", irq))
        return;
    Assert(local_irqs_disabled(), "IRQ unregister requires local IRQs off\n");
    action = &irq_actions[irq];
    if (WARN(!action->handler, "unregistered IRQ %u\n", irq))
        return;
    arch_irq_disable(irq);
    action->handler = NULL;
    action->data = NULL;
}

void irq_enable(unsigned int irq)
{
    if (WARN(!irq || irq > nr_sources, "invalid IRQ %u\n", irq))
        return;
    arch_irq_enable(irq);
}

void irq_disable(unsigned int irq)
{
    if (WARN(!irq || irq > nr_sources, "invalid IRQ %u\n", irq))
        return;
    arch_irq_disable(irq);
}

void irq_dispatch(unsigned int irq)
{
    struct irq_action *action = &irq_actions[irq];

    if (!action->handler) {
        pr_warn("unhandled interrupt source %u\n", irq);
        return;
    }
    IFDEF(CONFIG_TRACE_CPURING, trace_irq_enter(irq));
    action->handler(action->data);
    IFDEF(CONFIG_TRACE_CPURING, trace_irq_leave(irq));
}

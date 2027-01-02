#include <nuvix/alloc.h>
#include <nuvix/task.h>
#include <nuvix/sched.h>
#include <nuvix/page.h>
#include <nuvix/layout.h>
#include <nuvix/string.h>
#include <nuvix/mm.h>
#include <nuvix/pmap.h>
#include <nuvix/module.h>
#include <nuvix/errno.h>
#include <asm/riscv/trap.h>
#include <asm/riscv/signal.h>

extern const char __sigret_start[], __sigret_end[];

static paddr_t ksigret;

static int sigret_init(void)
{
    struct page *page = alloc_page(ALLOC_NOWAIT | ALLOC_ZERO);
    void *code;

    if (!page)
        return -ENOMEM;
    code = page_to_virt(page);
    memcpy(code, __sigret_start, __sigret_end - __sigret_start);
    ksigret = page_to_phys(page);
    return 0;
}
EARLY_INIT(sigret_init, EARLY_ORDER_ARCH);

void arch_ktask_init(struct task_context *ctx, int (*fn)(void *), void *arg)
{
    ctx->ra = (unsigned long)__ktask_entry;
    ctx->s[0] = (unsigned long)fn;
    ctx->s[1] = (unsigned long)arg;
}

int arch_utask_prepare(struct mm_struct *mm)
{
    return pmap_map(&mm->pmap, USER_TRAMPOLINE, ksigret, PMAP_R | PMAP_X);
}

static inline struct trap_frame *task_uframe(const struct task *task)
{
    return (struct trap_frame *)((vaddr_t)task->kstack + KSTACK_SIZE) - 1;
}

unsigned long arch_ustak_pointer(const struct task *task)
{
    return task_uframe(task)->regs[2];
}

void fstate_save(struct task *task, struct trap_frame *frame)
{
    if ((frame->sstatus & SSTATUS_FS) == SSTATUS_FS_DIRTY) {
        __fstate_save(task);
        frame->sstatus = (frame->sstatus & ~SSTATUS_FS) | SSTATUS_FS_CLEAN;
    }
}

void fstate_restore(struct task *task, struct trap_frame *frame)
{
    if ((frame->sstatus & SSTATUS_FS) != SSTATUS_FS_OFF) {
        __fstate_restore(task);
        frame->sstatus = (frame->sstatus & ~SSTATUS_FS) | SSTATUS_FS_CLEAN;
    }
}

struct task *switch_to(struct task *prev, struct task *next)
{
    struct task *last;

    if (prev->mm)
        fstate_save(prev, task_uframe(prev));
    if (next->mm)
        fstate_restore(next, task_uframe(next));
    last = __switch_to(prev, next);
    barrier();
    return last;
}

void arch_utask_init(struct task *task, vaddr_t entry, vaddr_t sp)
{
    struct trap_frame *frame = task_uframe(task);

    preempt_disable();
    memset(frame, 0, sizeof(*frame));
    frame->regs[2] = sp;
    frame->sepc = entry;
    frame->sstatus = SSTATUS_SPIE | SSTATUS_UXL_64 | SSTATUS_FS_INITIAL;
    frame->task = task;

    memset(task->ctx.fregs, 0, sizeof(task->ctx.fregs));
    task->ctx.fcsr = 0;
    if (task == current)
        fstate_restore(task, frame);

    task->ctx.sp = (vaddr_t)frame;
    task->ctx.ra = (unsigned long)__utask_entry;
    preempt_enable();
}

void utask_entry(struct task *prev, struct trap_frame *frame)
{
    sched_finish_switch(prev);
    preempt_enable_no_resched();
    local_irq_enable();
    arch_do_signal(frame, NULL);
    local_irq_disable();
    task_acct_uenter();
}

void arch_task_clone(struct task *task)
{
    struct trap_frame *frame = task_uframe(current);
    struct trap_frame *child = task_uframe(task);

    preempt_disable();
    fstate_save(current, frame);
    *child = *frame;
    memcpy(task->ctx.fregs, current->ctx.fregs, sizeof(task->ctx.fregs));
    task->ctx.fcsr = current->ctx.fcsr;
    preempt_enable();

    child->task = task;
    child->regs[10] = 0;
    if (syscallarg(frame, 1))
        child->regs[2] = syscallarg(frame, 1);
    if (syscallarg(frame, 0) & CLONE_SETTLS)
        child->regs[4] = syscallarg(frame, 3);
    task->ctx.sp = (vaddr_t)child;
    task->ctx.ra = (unsigned long)__utask_entry;
}

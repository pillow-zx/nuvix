#ifndef _ASM_RISCV_TASK_H
#define _ASM_RISCV_TASK_H

#ifndef __ASSEMBLER__

#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/macro.h>

struct task_context {
    unsigned long ra;
    unsigned long sp;
    unsigned long s[12];
    unsigned long fregs[32];
    unsigned long fcsr;
    unsigned long sum;
};

struct task;
struct trap_frame;
struct mm_struct;

struct task *__switch_to(struct task *prev, struct task *next);
struct task *switch_to(struct task *prev, struct task *next);

void __fstate_save(struct task *task);
void __fstate_restore(struct task *task);
void fstate_save(struct task *task, struct trap_frame *frame);
void fstate_restore(struct task *task, struct trap_frame *frame);

int arch_utask_prepare(struct mm_struct *mm);
void arch_utask_init(struct task *task, vaddr_t entry, vaddr_t sp);
void arch_task_clone(struct task *task);
unsigned long arch_ustak_pointer(const struct task *task);
void utask_entry(struct task *prev, struct trap_frame *frame);
__noreturn void __utask_entry(void);

void arch_ktask_init(struct task_context *ctx, int (*fn)(void *), void *arg);
__noreturn void __ktask_entry(void);

static __always_inline struct task *current_task(void)
{
    struct task *task;

    __asm__ volatile("mv %0, tp" : "=r"(task));
    return task;
}

#define current current_task()

#endif /* __ASSEMBLER__ */

#endif /* _ASM_RISCV_TASK_H */

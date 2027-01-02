#ifndef _KERNEL_INTERNAL_H
#define _KERNEL_INTERNAL_H

#include <nuvix/atomic.h>
#include <nuvix/cleanup.h>
#include <nuvix/ctypes.h>

struct file;
struct mm_struct;
struct pid;
struct proc;
struct sighand;
struct sigpending;
struct task;

/* ================================== Boot ================================== */

void early_init(void);

void module_init(void);

int dtb_init(paddr_t paddr);

int cmdline_init(void);

int random_init(void);

/* ================================ Console ================================= */

int console_init(void);

void console_write(const char *buf, size_t len);

/* ================================== CPU =================================== */

typedef int (*dtb_cpu_fn)(unsigned long hart_id, void *arg);

int dtb_scan_cpus(dtb_cpu_fn visit, void *arg);

int cpu_init(unsigned long hart);

int cpu_local_init(void);

#ifdef CONFIG_SMP
int smp_init(void);

unsigned int online_cpus(void);

void cpu_boot_fail(void);

void cpu_send_resched(unsigned int cpu_id);
#else
static inline int smp_init(void)
{
    return 0;
}

static inline unsigned int online_cpus(void)
{
    return 1;
}
#endif

/* ================================== PID =================================== */

struct pid *pid_alloc(void);

void pid_discard(struct pid *pid);

void pid_publish_locked(struct pid *pid);

void pid_release_locked(struct pid *pid);

#ifdef CONFIG_PROC_FS
uint64_t pid_procs_created(void);
#endif

/* ================================ Process ================================= */

extern struct proc *init;

struct proc *proc_alloc(struct task *leader);

struct proc *proc_find(pid_t nr);

void proc_get(struct proc *proc);

void proc_put(struct proc *proc);

DECLARE_FREE(proc_put, struct proc *, if (_T) proc_put(_T))

void proc_reparent(struct proc *proc, struct proc *parent);

struct task *proc_replace_leader(struct task *task);

void proc_kill(struct proc *proc);

int proc_add_thread(struct task *task);

bool proc_remove_thread(struct task *task);

bool proc_finish_stop_locked(struct task *task);

void proc_itreal_init(struct proc *proc);

void proc_itreal_stop(struct proc *proc);

/* ============================= Process group ============================== */

pid_t proc_pgid(const struct proc *proc);

int pgrp_inherit_locked(struct proc *proc);

void pgrp_leave_locked(struct proc *proc);

/* ================================== Task ================================== */

extern atomic_t nr_threads;

void *kstack_alloc(unsigned long flags);

struct task *task_alloc(void);

struct task *ktask_alloc(int (*fn)(void *), void *arg);

void task_free(struct task *task);

DECLARE_FREE(task, struct task *, if (_T) task_free(_T));

int task_prepare_tid(struct task *task);

pid_t task_tid(const struct task *task);

struct task *task_find(pid_t tid);

void task_vfork_done(struct task *task);

void task_finish_exit(struct task *task);

__noreturn void task_exit(int status);

void wake_child_waiters(void);

/* ================================== Exec ================================== */

struct exec_params {
    struct mm_struct *mm;
    const char *path;
    const char *const *argv;
    const char *const *envp;
    vaddr_t sp;
};

int elf_load(struct exec_params *params, struct file *file, vaddr_t *entry);

int init_execve(const char *path, const char *const argv[], const char *const envp[]);

int exec_mm_release(void);

/* ================================= Signal ================================= */

struct sighand *sighand_alloc(void);

struct sighand *sighand_clone(struct sighand *src);

void sighand_get(struct sighand *sighand);

void sighand_put(struct sighand *sighand);

DECLARE_FREE(sighand, struct sighand *, sighand_put(_T));

void signal_task_init(struct task *task);

void signal_task_free(struct task *task);

void signal_exec(struct sighand *new);

void signal_kill(struct task *task);

void flush_sigpending(struct sigpending *pending, sigset_t mask);

/* ================================= Futex ================================== */

#ifdef CONFIG_FUTEX
void futex_release(void);

int futex_wake(uint32_t *addr, unsigned int nr_wake);
#endif

/* =============================== Scheduler ================================ */

void sched_init(void);

void sched_init_idle(unsigned int cpu_id, struct task *idle);

void sched_publish(struct task *task);

bool sched_wake_interruptible(struct task *task);

bool sched_wake_signal(struct task *task, int sig);

void sched_wake_group_exit(struct task *task);

void sched_wake_stop(struct task *task);

bool sched_resume(struct task *task);

void sched_stop_unlock(void);

void preempt_schedule(void);

uint64_t sched_next_deadline(void);

uint64_t sched_tick(uint64_t now);

void switch_mm(struct mm_struct *mm);

__noreturn void sched_exit(void);

__noreturn void sched_idle(void);

/* ================================= Timer ================================== */

long tick_cpu_init(void);

void tick_reprogram(void);

uint64_t timer_next_deadline(void);

uint64_t timer_tick(uint64_t now);

/* ================================= Trace ================================== */

#ifdef CONFIG_TRACE_CPURING
void trace_switch(const struct task *next, unsigned int prev_state);

void trace_wake(const struct task *target, unsigned int old_state);

void trace_irq_enter(unsigned int irq);

void trace_irq_leave(unsigned int irq);

void trace_dump(void);
#endif

#endif

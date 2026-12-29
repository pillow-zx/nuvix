#include <nuvix/ctypes.h>
#include <nuvix/errno.h>
#include <nuvix/printk.h>
#include <nuvix/dtb.h>
#include <nuvix/cmdline.h>
#include <nuvix/random.h>
#include <nuvix/console.h>
#include <nuvix/cpu.h>
#include <nuvix/memblock.h>
#include <nuvix/page.h>
#include <nuvix/assert.h>
#include <nuvix/pmap.h>
#include <nuvix/module.h>
#include <nuvix/sched.h>
#include <nuvix/execve.h>
#include <nuvix/tty.h>
#include <nuvix/vfs.h>
#include <nuvix/alloc.h>

__noreturn void start_kernel(unsigned long hart, paddr_t dtb_pa);

static inline void bootinfo(const char *name, int ret)
{
    if (ret)
        panic("%s: initialization failed (%d)\n", name, ret);
    pr_info("%s: initialization success\n", name);
}

static int run_init(void)
{
    char *path __free(kfree) = kmalloc(PATH_MAX, ALLOC_WAIT);
    const char *const argv[] = {path, NULL};
    const char *const envp[] = {NULL};
    int ret;

    if (!path)
        return -ENOMEM;

    ret = cmdline_get("init", path, PATH_MAX);
    if (ret)
        return ret;
    if (path[0] != '/')
        return -EINVAL;

    return init_execve(path, argv, envp);
}

static int kernel_init(void *args)
{
    (void)args;
    module_init();

    bootinfo("random", random_init());
    bootinfo("tty", tty_init());
    bootinfo("smp", smp_init());
    bootinfo("vfs", vfs_mount());
    bootinfo("init", run_init());

    return 0;
}

__noreturn void start_kernel(unsigned long hart, paddr_t pa)
{
    bootinfo("DTB", dtb_init(pa));
    bootinfo("cmdline", cmdline_init());
    bootinfo("console", console_init());
    bootinfo("CPU", cpu_init(hart));
    bootinfo("memblock", memblock_init());
    bootinfo("page", page_init());
    bootinfo("pmap", pmap_init());

    early_init();
    sched_init();

    bootinfo("cpu_local", cpu_local_init());
    bootinfo("kernel_init", ktask_start(kernel_init, NULL));

    sched_idle();
}

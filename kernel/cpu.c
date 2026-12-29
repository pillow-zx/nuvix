#define pr_fmt(fmt) "cpu: " fmt

#include <nuvix/cpu.h>
#include <nuvix/module.h>
#include <nuvix/dtb.h>
#include <nuvix/errno.h>
#include <nuvix/printk.h>
#include <nuvix/procfs.h>
#include <nuvix/task.h>
#include <nuvix/tick.h>

struct cpu cpus[CONFIG_NR_CPUS];
unsigned int nr_cpus;

static int register_cpu(unsigned long hart_id, void *arg)
{
    bool *found_boot_cpu = arg;

    for (unsigned int i = 0; i < nr_cpus; ++i) {
        if (cpus[i].hart_id != hart_id)
            continue;
        if (i != 0 || *found_boot_cpu) {
            pr_err("duplicate hart ID %p\n", (void *)hart_id);
            return -EEXIST;
        }
        *found_boot_cpu = true;
        return 0;
    }
#ifdef CONFIG_SMP
    if (nr_cpus == CONFIG_NR_CPUS) {
        pr_warn("hart %p skipped: CPU capacity %u reached\n", (void *)hart_id,
                (unsigned int)CONFIG_NR_CPUS);
        return 0;
    }
    cpus[nr_cpus++].hart_id = hart_id;
#endif
    return 0;
}

int cpu_init(unsigned long hart)
{
    bool found = false;
    int ret;

    cpus[0].hart_id = hart;
    nr_cpus = 1;
    ret = dtb_scan_cpus(register_cpu, &found);
    if (ret)
        return ret;
    if (!found) {
        pr_err("boot hart %p missing from available CPUs\n", (void *)hart);
        return -ENODEV;
    }
    for (unsigned int i = 0; i < nr_cpus; ++i)
        pr_info("CPU%u -> hart %p\n", i, (void *)cpus[i].hart_id);
    pr_info("%u CPU(s) selected\n", nr_cpus);
    return 0;
}

int cpu_local_init(void)
{
    int ret;

    ret = tick_cpu_init();
    if (ret)
        return ret;
    arch_cpu_init();
    return 0;
}

#ifdef CONFIG_PROC_FS
static int cpuinfo_show(struct procfs_buf *buf, void *data)
{
    (void)data;
    for (unsigned int cpu = 0; cpu < nr_cpus; ++cpu) {
        int ret = arch_cpuinfo(buf, cpu);

        if (ret < 0)
            return ret;
    }
    return 0;
}

PROC_FILE_INIT(cpuinfo, 0444, cpuinfo_show);
#endif

#include <nuvix/cpu.h>
#include <nuvix/procfs.h>

extern char __alltraps[];

void arch_cpu_init(void)
{
    arch_local_irq_disable();
    csr_clear(sstatus, SSTATUS_FS | SSTATUS_SUM | SSTATUS_MXR);
    csr_write(sscratch, 0);
    IFDEF(CONFIG_SMP, arch_clear_ipi());
    csr_write(stvec, (unsigned long)__alltraps);
    csr_write(sie, SIE_STIE);
    IFDEF(CONFIG_SMP, csr_set(sie, SIE_SSIE));
    /* only allow cpu 0 to handle external irq */
    if (current_cpu_id() == 0)
        csr_set(sie, SIE_SEIE);
}

#ifdef CONFIG_PROC_FS
int arch_cpuinfo(struct procfs_buf *buf, unsigned int cpu)
{
#ifdef CONFIG_RISCV_ISA_ZBB
    const char *isa = "rv64imafdc_zbb";
#else
    const char *isa = "rv64imafdc";
#endif

    procfs_printf(buf, "processor\t: %u\n", cpu);
    procfs_printf(buf, "hart\t\t: %lu\n", cpus[cpu].hart_id);
    procfs_printf(buf, "isa\t\t: %s\n", isa);
    procfs_printf(buf, "mmu\t\t: sv39\n");
    procfs_putc(buf, '\n');
    return 0;
}
#endif

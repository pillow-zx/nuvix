# riscv architecture (rv64gc, LP64).

# -mno-relax: early boot code runs with the PC below KERNEL_VBASE, so linker
# relaxation rewriting auipc+addi pairs would break the address assumptions.
ARCH_ISA := rv64gc
ifeq ($(CONFIG_RISCV_ISA_ZBB),y)
ARCH_ISA := $(ARCH_ISA)_zbb
endif

ARCH_FLAGS := -march=$(ARCH_ISA) -mabi=lp64 -mno-relax -mcmodel=medany
ARCH_FLAGS += -DNUVIX_ARCH_RISCV=1

# MMU-off C must not use jump tables containing linked high code addresses.
CFLAGS-y += -fno-jump-tables

ARCH_LD_EMULATION := elf64lriscv
ARCH_CC_TARGET    := riscv64-unknown-elf

arch/riscv/boot.o arch/riscv/entry.o arch/riscv/switch.o: $(OFFSETS_H)

obj-y += arch/riscv/boot.S
obj-y += arch/riscv/entry.S
obj-y += arch/riscv/switch.S
obj-y += arch/riscv/uaccess.S
obj-y += arch/riscv/sigret.S
obj-y += arch/riscv/trap.c
obj-y += arch/riscv/task.c
obj-y += arch/riscv/irq.c
obj-y += arch/riscv/init.c
obj-y += arch/riscv/pmap.c
obj-y += arch/riscv/cpu.c
obj-y += arch/riscv/signal.c
obj-y += arch/riscv/sys.c

obj-$(CONFIG_SMP) += arch/riscv/smp.c
obj-$(CONFIG_FUTEX) += arch/riscv/futex.S
obj-$(CONFIG_RISCV_ASID) += arch/riscv/asid.c
obj-$(CONFIG_SOC_QEMU_VIRT) += arch/riscv/plic.c

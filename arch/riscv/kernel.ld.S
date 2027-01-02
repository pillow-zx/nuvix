OUTPUT_ARCH(riscv)
ENTRY(_start)

#include <asm/riscv/pmap.h>

PHDRS
{
	text   PT_LOAD FLAGS(5);
	rodata PT_LOAD FLAGS(4);
	data   PT_LOAD FLAGS(6);
	bss    PT_LOAD FLAGS(6);
}

SECTIONS
{
	. = KERNEL_VBASE;

    __start = .;

	.text : 
    AT(KERNEL_PBASE + (ADDR(.text) - KERNEL_VBASE))
    {
        __text_start = .;
        KEEP(*(.text.boot))
        . = ALIGN(PAGE_SIZE);
        *(.text .text.*)
        . = ALIGN(PAGE_SIZE);
        __text_end = .;
	} : text

    .rodata ALIGN(PAGE_SIZE):
    AT(KERNEL_PBASE + (ADDR(.rodata) - KERNEL_VBASE))
    {
        __rodata_start = .;
        *(.rodata .rodata.*)
        *(.srodata .srodata.*)
        . = ALIGN(PAGE_SIZE);
    } : rodata

    .init ALIGN(PAGE_SIZE):
    AT(KERNEL_PBASE + (ADDR(.init) - KERNEL_VBASE))
    {
        __early_init_start = .;
        KEEP(*(SORT_BY_NAME(.early_init.[0-9].*)))
        KEEP(*(SORT_BY_NAME(.early_init.[0-9][0-9].*)))
        KEEP(*(SORT_BY_NAME(.early_init.[0-9][0-9][0-9].*)))
        __early_init_end = .;
        __module_init_start = .;
        KEEP(*(SORT_BY_NAME(.init.[0-9].*)))
        KEEP(*(SORT_BY_NAME(.init.[0-9][0-9].*)))
        KEEP(*(SORT_BY_NAME(.init.[0-9][0-9][0-9].*)))
        __module_init_end = .;
        __procfs_entries_start = .;
        KEEP(*(SORT_BY_NAME(.procfs_entries.*)))
        __procfs_entries_end = .;
        . = ALIGN(PAGE_SIZE);
        __rodata_end = .;
    } : rodata

    .data ALIGN(PAGE_SIZE):
    AT(KERNEL_PBASE + (ADDR(.data) - KERNEL_VBASE))
    {
        __data_start = .;
        *(.data .data.*)
        *(.sdata .sdata.*)
        . = ALIGN(PAGE_SIZE);
        __data_end = .;
	} : data

    .bss ALIGN(PAGE_SIZE) (NOLOAD): 
    AT(KERNEL_PBASE + (ADDR(.bss) - KERNEL_VBASE)) 
    {
        __bss_start = .;
        *(.sbss .sbss.*)
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(PAGE_SIZE);
        __bss_end = .;
	} : bss

    __end = .;

    /DISCARD/ : {
        *(.comment)
        *(.note*)
        *(.eh_frame)
        *(.eh_frame_hdr)
    }

    ASSERT(__start < __end, "empty kernel image")
    ASSERT(KERNEL_VBASE - LINEAR_VBASE == KERNEL_PBASE - LINEAR_PBASE,
           "kernel must lie in the linear mapping")
    ASSERT(__text_end <= LINEAR_VBASE + (1 << PGD_SHIFT),
           "boot mapping only permits execution in the first GiB")
    ASSERT(_start == __start, "boot entry must be first in the image")
}

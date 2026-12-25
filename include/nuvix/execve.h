#ifndef _NUVIX_EXECVE_H
#define _NUVIX_EXECVE_H

#include <nuvix/ctypes.h>

struct file;
struct mm_struct;

struct exec_params {
    struct mm_struct *mm;
    const char *path;
    const char *const *argv;
    const char *const *envp;
    vaddr_t sp;
};

int elf_load(struct exec_params *params, struct file *file, vaddr_t *entry);

int init_execve(const char *path, const char *const argv[],
                const char *const envp[]);

#endif

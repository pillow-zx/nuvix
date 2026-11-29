#include <nuvix/execve.h>
#include <nuvix/errno.h>
#include <nuvix/slab.h>
#include <nuvix/math.h>
#include <nuvix/elf.h>
#include <nuvix/task.h>
#include <nuvix/string.h>
#include <nuvix/pgtable.h>
#include <nuvix/mm.h>
#include <nuvix/page.h>
#include <nuvix/vfs.h>
#include <nuvix/fdtable.h>
#include <nuvix/sched.h>
#include <nuvix/tty.h>
#include <nuvix/uaccess.h>
#include <nuvix/syscall.h>
#include <asm/trap.h>
#include <asm/elf.h>

#define ELF_MAGIC_NUMBER 0x9e3779b97f4a7c15ULL

struct proc *init;

static const uint64_t initial_random[ELF_RANDOM_SIZE / sizeof(uint64_t)] = {
    ELF_MAGIC_NUMBER, ELF_MAGIC_NUMBER};

struct exec_params {
    struct mm_struct *mm;
    const char *path;
    const char *const *argv;
    const char *const *envp;
    vaddr_t sp;
};

struct exec_image {
    struct elf64_ehdr ehdr;
    struct elf64_phdr *phdrs;
    vaddr_t offset;
    vaddr_t phdr_addr;
    vaddr_t end;
};

static int read_exact(struct file *file, void *buffer, size_t size,
                      uint64_t offset)
{
    struct kiocb iocb = {.file = file, .pos = (loff_t)offset};
    struct iovec vec = {.iov_base = buffer, .iov_len = size};
    struct kiov iov;

    kiov_init(&iov, &vec, 1, size, false);
    while (iov.count) {
        ssize_t ret = vfs_read(&iocb, &iov);

        if (ret < 0)
            return (int)ret;
        if (!ret)
            return -ENOEXEC;
    }
    return 0;
}

static int read_image(struct file *file, struct exec_image *image)
{
    struct elf64_phdr *phdrs __free(kfree) = NULL;
    int ret;

    ret = read_exact(file, &image->ehdr, sizeof(image->ehdr), 0);
    if (ret)
        return ret;
    ret = elf_check_ehdr(&image->ehdr, INT64_MAX);
    if (ret)
        return ret;

    size_t phsize = (size_t)image->ehdr.e_phnum * sizeof(*phdrs);

    phdrs = kmalloc(phsize);
    if (!phdrs)
        return -ENOMEM;
    ret = read_exact(file, phdrs, phsize, image->ehdr.e_phoff);
    if (ret)
        return ret;
    ret = elf_check_phdrs(&image->ehdr, phdrs, INT64_MAX);
    if (ret)
        return ret;
    image->phdrs = move(phdrs);
    return 0;
}

static int check_layout(struct exec_image *image)
{
    size_t phsize = (size_t)image->ehdr.e_phnum * sizeof(*image->phdrs);
    vaddr_t load_end = UVADDR_START;

    for (unsigned int i = 0; i < image->ehdr.e_phnum; ++i) {
        const struct elf64_phdr *phdr = &image->phdrs[i];
        vaddr_t start, end;

        if (phdr->p_type != PT_LOAD || !phdr->p_memsz)
            continue;
        if (phdr->p_vaddr + phdr->p_memsz >
                USTACK_BOTTOM - PAGE_SIZE - image->offset ||
            image->offset + phdr->p_vaddr < UVADDR_START ||
            ((phdr->p_vaddr ^ phdr->p_offset) & (PAGE_SIZE - 1)))
            return -ENOEXEC;
        start = ALIGN_DOWN(image->offset + phdr->p_vaddr, (vaddr_t)PAGE_SIZE);
        end = ALIGN_UP(image->offset + phdr->p_vaddr + phdr->p_memsz,
                       (vaddr_t)PAGE_SIZE);
        if (start < load_end)
            return -ENOEXEC;
        load_end = end;
        if ((phdr->p_flags & PF_R) && image->ehdr.e_phoff >= phdr->p_offset &&
            image->ehdr.e_phoff - phdr->p_offset <= phdr->p_filesz &&
            phsize <= phdr->p_filesz - (image->ehdr.e_phoff - phdr->p_offset))
            image->phdr_addr = image->offset + phdr->p_vaddr +
                               (image->ehdr.e_phoff - phdr->p_offset);
    }
    image->end = load_end;
    return 0;
}

static int load_partial_page(struct mm_struct *mm, struct file *file,
                             vaddr_t addr, size_t size, uint64_t offset,
                             unsigned long flags)
{
    struct page *page __free(page) = alloc_page();
    vaddr_t start = ALIGN_DOWN(addr, (vaddr_t)PAGE_SIZE);
    char *data;
    int ret;

    if (!page)
        return -ENOMEM;
    data = (char *)__va(page_to_phys(page));
    memset(data, 0, PAGE_SIZE);
    ret = read_exact(file, data + (addr - start), size, offset);
    if (ret)
        return ret;
    ret = pgtable_map_page(mm, start, page, flags);
    if (!ret)
        keep(page);
    return ret;
}

static int load_segment(struct mm_struct *mm, struct file *file,
                        const struct elf64_phdr *phdr, vaddr_t addr)
{
    vaddr_t start = ALIGN_DOWN(addr, (vaddr_t)PAGE_SIZE);
    vaddr_t end = ALIGN_UP(addr + phdr->p_memsz, (vaddr_t)PAGE_SIZE);
    vaddr_t file_end = addr + phdr->p_filesz;
    vaddr_t full_end = ALIGN_DOWN(file_end, (vaddr_t)PAGE_SIZE);
    unsigned long flags = 0;
    struct vm_struct *vma;
    int ret;

    if (phdr->p_flags & PF_R)
        flags |= VM_READ;
    if (phdr->p_flags & PF_W)
        flags |= VM_READ | VM_WRITE;
    if (phdr->p_flags & PF_X)
        flags |= VM_EXEC;

    if (phdr->p_filesz && addr != start) {
        vaddr_t next = start + PAGE_SIZE;

        vma = map_range(mm, start, next, flags);
        if (IS_ERR(vma))
            return PTR_ERR(vma);
        ret = load_partial_page(mm, file, addr, MIN(file_end, next) - addr,
                                phdr->p_offset, flags);
        if (ret)
            return ret;
        start = next;
    }
    if (start < full_end) {
        vma = map_range(mm, start, full_end, flags);
        if (IS_ERR(vma))
            return PTR_ERR(vma);
        vma->vm_file = fget(file);
        vma->vm_offset = phdr->p_offset + (start - addr);
        start = full_end;
    }
    if (start == end)
        return 0;
    vma = map_range(mm, start, end, flags);
    if (IS_ERR(vma))
        return PTR_ERR(vma);
    if (phdr->p_filesz && start < file_end)
        return load_partial_page(mm, file, start, file_end - start,
                                 phdr->p_offset + (start - addr), flags);
    return 0;
}

static int load_segments(struct mm_struct *mm, struct file *file,
                         const struct exec_image *image)
{
    for (unsigned int i = 0; i < image->ehdr.e_phnum; ++i) {
        const struct elf64_phdr *phdr = &image->phdrs[i];
        int ret;

        if (phdr->p_type != PT_LOAD || !phdr->p_memsz)
            continue;
        ret = load_segment(mm, file, phdr, image->offset + phdr->p_vaddr);
        if (ret)
            return ret;
    }
    return 0;
}

static int load_interp(struct mm_struct *mm, struct file *executable,
                       const struct elf64_phdr *phdr, vaddr_t *base,
                       vaddr_t *entry)
{
    char *path __free(kfree) = kmalloc(phdr->p_filesz);
    struct file *file __free(fput) = NULL;
    struct elf64_phdr *phdrs __free(kfree) = NULL;
    struct exec_image image = {0};
    int ret;

    if (!path)
        return -ENOMEM;
    ret = read_exact(executable, path, phdr->p_filesz, phdr->p_offset);
    if (ret)
        return ret;
    file = vfs_open(AT_FDCWD, path, O_RDONLY);
    if (IS_ERR(file))
        return PTR_ERR(move(file));
    ret = read_image(file, &image);
    if (ret)
        return ret;
    phdrs = image.phdrs;

    if (image.ehdr.e_type == ET_DYN) {
        vaddr_t top = USTACK_BOTTOM - PAGE_SIZE;
        size_t size = 0;

        for (unsigned int i = 0; i < image.ehdr.e_phnum; ++i) {
            const struct elf64_phdr *load = &image.phdrs[i];

            if (load->p_type == PT_LOAD && load->p_memsz)
                size = MAX(size, load->p_vaddr + load->p_memsz);
        }
        for (;;) {
            struct vm_struct *vma;
            vaddr_t start;

            if (size > top - UVADDR_START)
                return -ENOMEM;
            start = ALIGN_DOWN(top - size, (vaddr_t)PAGE_SIZE);
            vma = vma_find_intersection(mm, start, top);
            if (!vma) {
                image.offset = start;
                break;
            }
            top = vma->vm_start;
        }
    }
    ret = check_layout(&image);
    if (ret)
        return ret;
    ret = load_segments(mm, file, &image);
    if (ret)
        return ret;
    *base = image.offset;
    *entry = image.offset + image.ehdr.e_entry;
    return 0;
}

static int stack_copy(struct mm_struct *mm, vaddr_t addr, const void *src,
                      size_t size)
{
    const char *data = src;

    while (size) {
        struct page *page __free(page) = NULL;
        size_t count = MIN(size, PAGE_SIZE - (addr & (PAGE_SIZE - 1)));
        paddr_t paddr;
        int ret = pgtable_lookup(mm, addr, &paddr);

        if (ret) {
            Assert(ret == -ENOENT, "invalid initial stack address\n");
            page = alloc_page();
            if (!page)
                return -ENOMEM;
            paddr = page_to_phys(page);
            memset((void *)__va(paddr), 0, PAGE_SIZE);
            ret = pgtable_map_page(mm, ALIGN_DOWN(addr, (vaddr_t)PAGE_SIZE),
                                   page, VM_READ | VM_WRITE);
            if (ret)
                return ret;
            keep(page);
            paddr += addr & (PAGE_SIZE - 1);
        }
        memcpy((void *)__va(paddr), data, count);
        addr += count;
        data += count;
        size -= count;
    }
    return 0;
}

static int stack_push(struct exec_params *params, const void *src, size_t size)
{
    if (size > params->sp - USTACK_BOTTOM)
        return -E2BIG;
    params->sp -= size;
    return stack_copy(params->mm, params->sp, src, size);
}

static int setup_stack(struct exec_params *params,
                       const struct exec_image *image, vaddr_t interp_base)
{
    struct vm_struct *vma =
        map_range(params->mm, USTACK_BOTTOM, USTACK_TOP, VM_READ | VM_WRITE);
    size_t argc = 0, envc = 0;
    vaddr_t execfn, random_addr, phdr_addr = image->phdr_addr;
    size_t phsize = (size_t)image->ehdr.e_phnum * sizeof(*image->phdrs);
    int ret;

    if (IS_ERR(vma))
        return PTR_ERR(vma);

    params->sp = USTACK_TOP;
    while (params->argv[argc])
        ++argc;
    while (params->envp[envc])
        ++envc;
    if (!phdr_addr) {
        ret = stack_push(params, image->phdrs, phsize);
        if (ret)
            return ret;
        phdr_addr = params->sp;
    }
    ret = stack_push(params, params->path, strlen(params->path) + 1);
    if (ret)
        return ret;
    execfn = params->sp;
    ret = stack_push(params, initial_random, sizeof(initial_random));
    if (ret)
        return ret;
    random_addr = params->sp;

    const unsigned long auxv[] = {
        AT_PHDR,   phdr_addr,
        AT_PHENT,  sizeof(*image->phdrs),
        AT_PHNUM,  image->ehdr.e_phnum,
        AT_PAGESZ, PAGE_SIZE,
        AT_BASE,   interp_base,
        AT_ENTRY,  image->offset + image->ehdr.e_entry,
        AT_UID,    0,
        AT_EUID,   0,
        AT_GID,    0,
        AT_EGID,   0,
        AT_HWCAP,  ELF_HWCAP,
        AT_SECURE, 0,
        AT_RANDOM, random_addr,
        AT_EXECFN, execfn,
        AT_NULL,   0,
    };
    size_t words = 1 + argc + 1 + envc + 1 + ARRLEN(auxv);

    if (words > USTACK_SIZE / sizeof(unsigned long))
        return -E2BIG;
    unsigned long *table __free(kfree) = kzalloc(words * sizeof(*table));

    if (!table)
        return -ENOMEM;
    table[0] = argc;
    for (size_t i = 0; i < argc; ++i) {
        ret = stack_push(params, params->argv[i], strlen(params->argv[i]) + 1);
        if (ret)
            return ret;
        table[1 + i] = params->sp;
    }
    for (size_t i = 0; i < envc; ++i) {
        ret = stack_push(params, params->envp[i], strlen(params->envp[i]) + 1);
        if (ret)
            return ret;
        table[1 + argc + 1 + i] = params->sp;
    }
    memcpy(table + 1 + argc + 1 + envc + 1, auxv, sizeof(auxv));
    size_t bytes = words * sizeof(*table);

    if (bytes > params->sp - USTACK_BOTTOM)
        return -E2BIG;
    params->sp = ALIGN_DOWN(params->sp - bytes, (vaddr_t)USTACK_ALIGN);
    return stack_copy(params->mm, params->sp, table, bytes);
}

static int load_exec(struct exec_params *params, vaddr_t *entry)
{
    struct file *file __free(fput) = NULL;
    struct elf64_phdr *phdrs __free(kfree) = NULL;
    struct exec_image image = {0};
    vaddr_t interp_base = 0;
    int ret;

    file = vfs_open(AT_FDCWD, params->path, O_RDONLY);
    if (IS_ERR(file))
        return PTR_ERR(move(file));

    ret = read_image(file, &image);
    if (ret)
        return ret;
    phdrs = image.phdrs;
    image.offset = image.ehdr.e_type == ET_DYN ? UVADDR_START : 0;

    ret = check_layout(&image);
    if (ret)
        return ret;

    mutex_lock(&params->mm->mmap_lock);

    ret = load_segments(params->mm, file, &image);
    if (ret)
        goto out;

    params->mm->start_brk = params->mm->brk = image.end;
    *entry = image.offset + image.ehdr.e_entry;
    for (unsigned int i = 0; i < image.ehdr.e_phnum; ++i) {
        const struct elf64_phdr *phdr = &image.phdrs[i];

        if (phdr->p_type != PT_INTERP)
            continue;
        ret = load_interp(params->mm, file, phdr, &interp_base, entry);
        if (ret)
            goto out;
        break;
    }
    ret = setup_stack(params, &image, interp_base);

out:
    mutex_unlock(&params->mm->mmap_lock);
    return ret;
}

static void exec_setcomm(struct task *task, const char *path)
{
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
    size_t len = strnlen(name, sizeof(task->name) - 1);

    spin_lock(&task->lock);
    memcpy(task->name, name, len);
    task->name[len] = '\0';
    spin_unlock(&task->lock);
}

int init_execve(const char *path, const char *const argv[],
                const char *const envp[])
{
    struct task *task __free(task) = NULL;
    struct exec_params params = {.path = path, .argv = argv, .envp = envp};
    vaddr_t entry;
    int ret;

    task = task_alloc();
    if (!task)
        return -ENOMEM;
    task->proc = proc_alloc(task);
    if (!task->proc)
        return -ENOMEM;
    task->mm = mm_alloc();
    if (!task->mm)
        return -ENOMEM;
    task->fdtable = fdtable_alloc();
    if (!task->fdtable)
        return -ENOMEM;
    task->sighand = sighand_alloc();
    if (!task->sighand)
        return -ENOMEM;

    ret = pid_prepare(task, NULL);
    if (ret)
        return ret;

    task->fs = fs_alloc();
    if (!task->fs)
        return -ENOMEM;
    ret = vfs_get_root(&task->fs->cwd);
    if (ret)
        return ret;

    params.mm = task->mm;
    ret = load_exec(&params, &entry);
    if (ret)
        return ret;

    ret = arch_utask_prepare(task->mm);
    if (ret)
        return ret;
    arch_utask_init(task, entry, params.sp);

    task_clear_flag(task, TF_FORKNOEXEC);
    ret = init_stdio(task->fdtable);
    if (ret)
        return ret;

    exec_setcomm(task, path);
    init = task->proc;
    ret = proc_add_thread(task);
    if (ret) {
        init = NULL;
        return ret;
    }
    sched_publish(task);
    keep(task);
    return 0;
}

struct arg_buffer {
    char *strings;
    const char **pointers;
    size_t bytes;
    size_t count;
};

static int copy_strings(struct arg_buffer *buf, const char *const *vector)
{
    for (;;) {
        const char *str = NULL;
        size_t capacity = USTACK_SIZE - buf->bytes;
        ssize_t len;

        if (buf->count == USTACK_SIZE / sizeof(*buf->pointers))
            return -E2BIG;
        if (vector && copy_from_user(&str, vector++, sizeof(str)))
            return -EFAULT;
        if (!str) {
            buf->pointers[buf->count++] = NULL;
            return 0;
        }
        len = strncpy_from_user(buf->strings + buf->bytes, str, capacity);
        if (len < 0)
            return len;
        if ((size_t)len == capacity)
            return -E2BIG;
        buf->pointers[buf->count++] = buf->strings + buf->bytes;
        buf->bytes += len + 1;
    }
}

static int exec_program(struct exec_params *params)
{
    struct mm_struct *mm __free(mm_put) = mm_alloc();
    struct fdtable *files __free(fdtable) = NULL;
    struct sighand *sighand __free(sighand) = NULL;
    vaddr_t entry;
    int ret;

    if (!mm)
        return -ENOMEM;

    params->mm = mm;
    ret = load_exec(params, &entry);
    if (ret)
        return ret;

    if (refcount_read(&current->fdtable->refs) > 1) {
        files = fdtable_clone(current->fdtable);
        if (!files)
            return -ENOMEM;
    }
    if (refcount_read(&current->sighand->refs) > 1) {
        sighand = sighand_alloc();
        if (!sighand)
            return -ENOMEM;
    }
    ret = arch_utask_prepare(mm);
    if (ret)
        return ret;
    ret = exec_mm_release();
    if (ret)
        return ret;
    arch_utask_init(current, entry, params->sp);

    if (files) {
        struct fdtable *old = current->fdtable;

        current->fdtable = move(files);
        fdtable_put(old);
    }
    exec_setcomm(current, params->path);
    signal_exec(move(sighand));
    task_clear_flag(current, TF_FORKNOEXEC);
    fdtable_cloexec(current->fdtable);
    switch_mm(move(mm));
    task_vfork_done(current);
    return 0;
}

long sys_execve(struct trap_frame *frame)
{
    const char *upath = (const char *)syscallarg(frame, 0);
    const char *const *uargv = (const void *)syscallarg(frame, 1);
    const char *const *uenvp = (const void *)syscallarg(frame, 2);
    char *path __free(kfree) = get_pathname(upath);
    char *strings __free(kfree) = NULL;
    const char **pointers __free(kfree) = NULL;
    struct exec_params params = {.path = path};
    struct arg_buffer buf = {0};
    int ret;

    if (IS_ERR(path))
        return PTR_ERR(move(path));
    strings = kmalloc(USTACK_SIZE);
    pointers = kmalloc(USTACK_SIZE);
    if (!strings || !pointers)
        return -ENOMEM;
    buf.strings = strings;
    buf.pointers = pointers;
    ret = copy_strings(&buf, uargv);
    if (ret)
        return ret;
    if (buf.count == 1) {
        pointers[0] = "";
        pointers[buf.count++] = NULL;
    }
    params.argv = pointers;
    params.envp = pointers + buf.count;
    ret = copy_strings(&buf, uenvp);
    if (ret)
        return ret;
    return exec_program(&params);
}

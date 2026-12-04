#include <nuvix/assert.h>
#include <nuvix/elf.h>
#include <nuvix/errno.h>
#include <nuvix/execve.h>
#include <nuvix/math.h>
#include <nuvix/mm.h>
#include <nuvix/page.h>
#include <nuvix/pgtable.h>
#include <nuvix/slab.h>
#include <nuvix/string.h>
#include <nuvix/vfs.h>
#include <asm/elf.h>

#define ELF_MAGIC_NUMBER 0x9e3779b97f4a7c15ULL

static_assert(sizeof(struct elf64_ehdr) == 64, "invalid ELF64 header layout");
static_assert(sizeof(struct elf64_phdr) == 56,
              "invalid ELF64 program header layout");

static const uint64_t initial_random[ELF_RANDOM_SIZE / sizeof(uint64_t)] = {
    ELF_MAGIC_NUMBER, ELF_MAGIC_NUMBER};

struct exec_image {
    struct elf64_ehdr ehdr;
    struct elf64_phdr *phdrs;
    vaddr_t offset;
    vaddr_t phdr_addr;
    vaddr_t end;
};

static bool file_range_valid(uint64_t offset, uint64_t length)
{
    return offset <= INT64_MAX && length <= INT64_MAX - offset;
}

static bool segment_valid(const struct elf64_phdr *phdr)
{
    if (phdr->p_filesz > phdr->p_memsz ||
        !file_range_valid(phdr->p_offset, phdr->p_filesz) ||
        phdr->p_memsz > UINT64_MAX - phdr->p_vaddr ||
        (phdr->p_flags & ~(PF_R | PF_W | PF_X)))
        return false;
    if (phdr->p_align > 1) {
        uint64_t mask = phdr->p_align - 1;

        if ((phdr->p_align & mask) ||
            (phdr->p_vaddr & mask) != (phdr->p_offset & mask))
            return false;
    }
    return true;
}

static int elf_check_ehdr(const struct elf64_ehdr *ehdr)
{
    if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) || !elf_check_arch(ehdr) ||
        ehdr->e_ident[EI_VERSION] != EV_CURRENT ||
        ehdr->e_version != EV_CURRENT ||
        (ehdr->e_type != ET_EXEC && ehdr->e_type != ET_DYN) ||
        ehdr->e_ehsize != sizeof(*ehdr) ||
        ehdr->e_phentsize != sizeof(struct elf64_phdr) || !ehdr->e_phnum ||
        ehdr->e_phnum == PN_XNUM || ehdr->e_phoff < sizeof(*ehdr))
        return -ENOEXEC;
    uint64_t phsize = (uint64_t)ehdr->e_phnum * sizeof(struct elf64_phdr);

    if (!file_range_valid(ehdr->e_phoff, phsize))
        return -ENOEXEC;
    return 0;
}

static int elf_check_phdrs(const struct elf64_ehdr *ehdr,
                           const struct elf64_phdr *phdrs)
{
    uint64_t phsize = (uint64_t)ehdr->e_phnum * sizeof(*phdrs);
    uint64_t load_end = 0;
    bool have_entry = false, have_load = false;

    for (unsigned int i = 0; i < ehdr->e_phnum; ++i) {
        const struct elf64_phdr *phdr = &phdrs[i];

        if ((phdr->p_type == PT_DYNAMIC || phdr->p_type == PT_LOAD ||
             phdr->p_type == PT_PHDR || phdr->p_type == PT_TLS ||
             phdr->p_type == PT_GNU_RELRO) &&
            !segment_valid(phdr))
            return -ENOEXEC;

        if (phdr->p_type == PT_SHLIB) {
            return -ENOEXEC;
        } else if (phdr->p_type == PT_LOAD) {
            if (have_load && phdr->p_vaddr < load_end)
                return -ENOEXEC;
            have_load = true;
            load_end = phdr->p_vaddr + phdr->p_memsz;
            if ((phdr->p_flags & PF_X) && ehdr->e_entry >= phdr->p_vaddr &&
                ehdr->e_entry - phdr->p_vaddr < phdr->p_memsz)
                have_entry = true;
        } else if (phdr->p_type == PT_PHDR) {
            if (have_load || phdr->p_offset != ehdr->e_phoff ||
                phdr->p_filesz != phsize || phdr->p_memsz != phsize)
                return -ENOEXEC;
        } else if (phdr->p_type == PT_GNU_STACK) {
            if ((phdr->p_flags & PF_X) ||
                (phdr->p_flags & ~(PF_R | PF_W | PF_X)))
                return -ENOEXEC;
        }
    }
    if (!have_entry)
        return -ENOEXEC;
    return 0;
}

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
    ret = elf_check_ehdr(&image->ehdr);
    if (ret)
        return ret;

    size_t phsize = (size_t)image->ehdr.e_phnum * sizeof(*phdrs);

    phdrs = kmalloc(phsize);
    if (!phdrs)
        return -ENOMEM;
    ret = read_exact(file, phdrs, phsize, image->ehdr.e_phoff);
    if (ret)
        return ret;
    ret = elf_check_phdrs(&image->ehdr, phdrs);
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

        vma = map_range(mm, RANGE_INIT(start, next), flags);
        if (IS_ERR(vma))
            return PTR_ERR(vma);
        ret = load_partial_page(mm, file, addr, MIN(file_end, next) - addr,
                                phdr->p_offset, flags);
        if (ret)
            return ret;
        start = next;
    }
    if (start < full_end) {
        vma = map_range(mm, RANGE_INIT(start, full_end), flags);
        if (IS_ERR(vma))
            return PTR_ERR(vma);
        vma->vm_file = fget(file);
        vma->vm_offset = phdr->p_offset + (start - addr);
        start = full_end;
    }
    if (start == end)
        return 0;
    vma = map_range(mm, RANGE_INIT(start, end), flags);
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
            vma = vma_find_intersection(mm, RANGE_INIT(start, top));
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
        int ret = pgtable_lookup(mm, addr, &paddr, NULL);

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
    struct vm_struct *vma = map_range(
        params->mm, RANGE_INIT(USTACK_BOTTOM, USTACK_TOP), VM_READ | VM_WRITE);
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

int elf_load(struct exec_params *params, vaddr_t *entry)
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

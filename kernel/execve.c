#include <nuvix/errno.h>
#include <nuvix/alloc.h>
#include <nuvix/task.h>
#include <nuvix/string.h>
#include <nuvix/mm.h>
#include <nuvix/vfs.h>
#include <nuvix/fdtable.h>
#include <nuvix/sched.h>
#include <nuvix/uaccess.h>
#include <nuvix/syscall.h>
#include <asm/trap.h>
#include "internal.h"

#define EXEC_MAX_DEPTH  4
#define SHEBANG_BUF_MAX 256

struct proc *init;

static int parse_shebang(struct file *file, char **line_out,
                         const char **interp_out, const char **arg_out)
{
    struct kiocb iocb = {.file = file, .pos = 0};
    char buf[SHEBANG_BUF_MAX];
    struct iovec vec = {.iov_base = buf, .iov_len = SHEBANG_BUF_MAX - 1};
    struct kiov iov;
    size_t got = 0;
    size_t len;
    char *copy __free(kfree) = NULL;
    char *p;
    char *end;
    char *interp;
    char *arg = NULL;

    kiov_init(&iov, &vec, 1, vec.iov_len, false);
    while (iov.count) {
        ssize_t ret = vfs_read(&iocb, &iov);

        if (ret < 0)
            return ret;
        if (!ret)
            break;
        got += ret;
    }

    if (got < 2 || buf[0] != '#' || buf[1] != '!')
        return 0;

    len = 2;
    while (len < got && buf[len] != '\n' && buf[len] != '\0')
        ++len;
    if (len == SHEBANG_BUF_MAX - 1)
        return -ENOEXEC;

    copy = kmalloc(len + 1, ALLOC_WAIT);
    if (!copy)
        return -ENOMEM;
    memcpy(copy, buf, len);
    copy[len] = '\0';

    end = copy + len;
    while (end > copy + 2 &&
           (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r'))
        *--end = '\0';

    p = copy + 2;
    while (*p == ' ' || *p == '\t')
        ++p;
    if (!*p)
        return -ENOEXEC;

    interp = p;
    while (*p && *p != ' ' && *p != '\t')
        ++p;
    if (*p) {
        *p++ = '\0';
        while (*p == ' ' || *p == '\t')
            ++p;
        if (*p)
            arg = p;
    }

    *line_out = move(copy);
    *interp_out = interp;
    *arg_out = arg;
    return 1;
}

static int exec_load(struct exec_params *params, vaddr_t *entry)
{
    struct exec_params cur = *params;
    const char *path = params->path;
    char *lines[EXEC_MAX_DEPTH] = {0};
    const char **argvs[EXEC_MAX_DEPTH] = {0};
    unsigned int depth = 0;
    int ret;

    for (;;) {
        struct file *file __free(fput) = vfs_open_exec(path);
        char *line = NULL;
        const char *interp = NULL;
        const char *arg = NULL;
        const char **argv;
        size_t argc = 0;
        size_t tail = 0;
        size_t pos = 0;

        if (IS_ERR(file)) {
            ret = PTR_ERR(move(file));
            goto out;
        }

        ret = parse_shebang(file, &line, &interp, &arg);
        if (ret < 0)
            goto out;
        if (!ret) {
            ret = elf_load(&cur, file, entry);
            if (!ret)
                params->sp = cur.sp;
            goto out;
        }
        if (depth >= EXEC_MAX_DEPTH) {
            kfree(line);
            ret = -ELOOP;
            goto out;
        }

        while (cur.argv[argc])
            ++argc;
        if (argc > 1)
            tail = argc - 1;

        argv = kmalloc((1 + (arg ? 1 : 0) + 1 + tail + 1) * sizeof(*argv),
                       ALLOC_WAIT);
        if (!argv) {
            kfree(line);
            ret = -ENOMEM;
            goto out;
        }
        lines[depth] = line;
        argvs[depth++] = argv;

        argv[pos++] = interp;
        if (arg)
            argv[pos++] = arg;
        argv[pos++] = path;
        for (size_t i = 0; i < tail; ++i)
            argv[pos++] = cur.argv[1 + i];
        argv[pos] = NULL;

        path = interp;
        cur.argv = argv;
    }

out:
    while (depth--) {
        kfree(argvs[depth]);
        kfree(lines[depth]);
    }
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

static int init_stdio(struct fdtable *fdt)
{
    struct file *console __free(fput) =
        vfs_open(AT_FDCWD, "/dev/console", O_RDWR, 0);

    if (IS_ERR(console))
        return PTR_ERR(move(console));

    for (int i = stdin; i <= stderr; i++) {
        int fd = fd_alloc(fdt);

        if (fd < 0)
            return fd;
        Assert(fd == i, "init_stdio expects an empty fdtable\n");
        fd_install(fdt, fd, fget(console), false);
    }
    return 0;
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

    ret = task_prepare_tid(task);
    if (ret)
        return ret;

    task->fs = fs_alloc();
    if (!task->fs)
        return -ENOMEM;
    ret = vfs_get_root(&task->fs->cwd);
    if (ret)
        return ret;

    params.mm = task->mm;
    ret = exec_load(&params, &entry);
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
    ret = exec_load(params, &entry);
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
        struct fdtable *old;

        spin_lock(&current->lock);
        old = current->fdtable;
        current->fdtable = move(files);
        spin_unlock(&current->lock);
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

DEFINE_SYSCALL(execve, const char *, upath, const char *const *, uargv,
               const char *const *, uenvp)
{
    char *path __free(kfree) = get_pathname(upath);
    char *strings __free(kfree) = NULL;
    const char **pointers __free(kfree) = NULL;
    struct exec_params params = {.path = path};
    struct arg_buffer buf = {0};
    int ret;

    if (IS_ERR(path))
        return PTR_ERR(move(path));
    strings = kmalloc(USTACK_SIZE, ALLOC_WAIT);
    pointers = kmalloc(USTACK_SIZE, ALLOC_WAIT);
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

#include <nuvix/execve.h>
#include <nuvix/errno.h>
#include <nuvix/alloc.h>
#include <nuvix/task.h>
#include <nuvix/string.h>
#include <nuvix/mm.h>
#include <nuvix/vfs.h>
#include <nuvix/fdtable.h>
#include <nuvix/sched.h>
#include <nuvix/tty.h>
#include <nuvix/uaccess.h>
#include <nuvix/syscall.h>
#include <asm/trap.h>

struct proc *init;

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
    ret = elf_load(&params, &entry);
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
    ret = elf_load(params, &entry);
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

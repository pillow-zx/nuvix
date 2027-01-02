#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/module.h>
#include <nuvix/proc.h>
#include <nuvix/sched.h>
#include <nuvix/string.h>
#include "proc.h"

struct procfs_pid_entry {
    const char *name;
    umode_t mode;
    const struct inode_operations *iops;
    const struct file_operations *fops;
    int (*show)(struct procfs_buf *buf, struct task *task);
};

static pid_t procfs_parse_pid(const char *name)
{
    pid_t nr = 0;

    if (*name < '1' || *name > '9')
        return 0;
    for (; *name; ++name) {
        if (*name < '0' || *name > '9')
            return 0;
        nr = 10 * nr + (*name - '0');
        if (nr >= PID_MAX)
            return 0;
    }
    return nr;
}

static bool procfs_pid_valid(struct inode *inode)
{
    bool valid;

    spin_lock(&proctree_lock);
    valid = proc_i(inode)->pid->proc != NULL;
    spin_unlock(&proctree_lock);
    return valid;
}

static bool procfs_pid_revalidate(struct dentry *dentry)
{
    return procfs_pid_valid(dentry->d_inode);
}

static const struct dentry_operations proc_pid_dops = {
    .d_revalidate = procfs_pid_revalidate,
};

static const char *procfs_task_state(struct task *task)
{
    switch (READ_ONCE(task->state)) {
    case TASK_INTERRUPTIBLE:
        return "S (sleeping)";
    case TASK_UNINTERRUPTIBLE:
    case TASK_KILLABLE:
        return "D (disk sleep)";
    case TASK_STOPPED:
        return "T (stopped)";
    case TASK_ZOMBIE:
        return "Z (zombie)";
    default:
        return "R (running)";
    }
}

static void procfs_task_name(struct task *task, char *out)
{
    spin_lock(&task->lock);
    for (const char *name = task->name; *name; ++name) {
        if (*name == '\n' || *name == '\\')
            *out++ = '\\';
        *out++ = *name == '\n' ? 'n' : *name;
    }
    spin_unlock(&task->lock);
    *out = '\0';
}

static struct task *procfs_state_task(struct task *leader)
{
    struct proc *proc = leader->proc;
    struct task *task = leader;
    struct task *thread;

    spin_lock(&proc->lock);
    if (list_empty(&leader->thread) ||
        READ_ONCE(leader->state) == TASK_ZOMBIE) {
        for_each_thread (proc, thread) {
            if (READ_ONCE(thread->state) != TASK_ZOMBIE) {
                task = thread;
                break;
            }
        }
    }
    task_get(task);
    spin_unlock(&proc->lock);
    return task;
}

static int status_show(struct procfs_buf *buf, struct task *task)
{
    struct task *state_task __free(task_put) = procfs_state_task(task);
    char name[2 * TASK_NAME_LEN];
    pid_t nr = proc_pid(task->proc);

    if (!nr)
        return -ESRCH;
    procfs_task_name(task, name);
    procfs_printf(buf, "Name:\t%s\n", name);
    procfs_printf(buf, "State:\t%s\n", procfs_task_state(state_task));
    procfs_printf(buf, "Pid:\t%d\n", nr);
    procfs_printf(buf, "PPid:\t%d\n", proc_ppid(task->proc));
    return 0;
}

static int procfs_pid_show(struct procfs_buf *buf, void *data)
{
    struct inode *inode = data;
    struct proc_inode *pi = proc_i(inode);
    struct task *task __free(task_put) = NULL;

    spin_lock(&proctree_lock);
    if (pi->pid->proc) {
        task = pi->pid->proc->leader;
        task_get(task);
    }
    spin_unlock(&proctree_lock);

    if (!task)
        return -ESRCH;
    return pi->pid_entry->show(buf, task);
}

static int procfs_pid_open(struct file *file)
{
    return procfs_open(file, procfs_pid_show, file->f_inode);
}

static const struct file_operations procfs_pid_file_fops = {
    .open = procfs_pid_open,
    .llseek = generic_llseek,
    .read = procfs_read,
    .release = procfs_release,
};

static const struct procfs_pid_entry procfs_pid_entries[] = {
    {
        .name = "status",
        .mode = S_IFREG | 0444,
        .show = status_show,
    },
};

static struct dentry *procfs_pid_find(struct inode *dir, struct dentry *dentry)
{
    struct pid *pid = proc_i(dir)->pid;

    if (!procfs_pid_valid(dir))
        return ERR_PTR(-ENOENT);
    for (size_t i = 0; i < ARRLEN(procfs_pid_entries); ++i) {
        const struct procfs_pid_entry *entry = &procfs_pid_entries[i];
        struct inode *inode;

        if (strcmp(dentry->d_name, entry->name))
            continue;
        inode = i_alloc(dir->i_sb);
        if (!inode)
            return ERR_PTR(-ENOMEM);
        inode->i_ino = proc_pid_ino(pid->nr, (uint16_t)(i + 1));
        inode->i_mode = entry->mode;
        inode->i_nlink = S_ISDIR(entry->mode) ? 2 : 1;
        inode->i_ops = entry->iops ? entry->iops : &procfs_file_iops;
        inode->i_fops = entry->fops ? entry->fops : &procfs_pid_file_fops;
        proc_i(inode)->pid = pid_get(pid);
        proc_i(inode)->pid_entry = entry;
        dentry->d_inode = inode;
        dentry->d_ops = &proc_pid_dops;
        return dentry;
    }
    return ERR_PTR(-ENOENT);
}

static int procfs_pid_readdir(struct file *file, struct dirctx *ctx)
{
    struct inode *dir = file->f_inode;
    struct pid *pid = proc_i(dir)->pid;

    if (!procfs_pid_valid(dir))
        return -ENOENT;
    if (ctx->pos == 0) {
        if (!dir_emit(ctx, ".", 1, 1, dir->i_ino, DT_DIR))
            return 0;
        ++ctx->pos;
    }
    if (ctx->pos == 1) {
        if (!dir_emit(ctx, "..", 2, 2, PROC_ROOT_INO, DT_DIR))
            return 0;
        ++ctx->pos;
    }
    while ((uint64_t)ctx->pos < 2 + ARRLEN(procfs_pid_entries)) {
        size_t i = (size_t)ctx->pos - 2;
        const struct procfs_pid_entry *entry = &procfs_pid_entries[i];

        if (!dir_emit(ctx, entry->name, strlen(entry->name), ctx->pos + 1,
                      proc_pid_ino(pid->nr, (uint16_t)(i + 1)),
                      proc_mode_dtype(entry->mode)))
            return 0;
        ++ctx->pos;
    }
    return 0;
}

static const struct file_operations procfs_pid_fops = {
    .llseek = generic_llseek,
    .readdir = procfs_pid_readdir,
};

static const struct inode_operations procfs_pid_iops = {
    .lookup = procfs_pid_find,
    .getattr = simple_getattr,
};

struct dentry *procfs_pid_lookup(struct inode *dir, struct dentry *dentry)
{
    pid_t nr = procfs_parse_pid(dentry->d_name);
    struct pid *pid __free(pid_put) = NULL;
    struct inode *inode;

    if (!nr)
        return ERR_PTR(-ENOENT);
    spin_lock(&proctree_lock);
    pid = pid_find_locked(nr);
    pid = pid && pid->proc ? pid_get(pid) : NULL;
    spin_unlock(&proctree_lock);
    if (!pid)
        return ERR_PTR(-ENOENT);
    inode = i_alloc(dir->i_sb);
    if (!inode)
        return ERR_PTR(-ENOMEM);
    inode->i_ino = proc_pid_ino(nr, 0);
    inode->i_mode = S_IFDIR | 0555;
    inode->i_nlink = 2;
    inode->i_ops = &procfs_pid_iops;
    inode->i_fops = &procfs_pid_fops;
    proc_i(inode)->pid = move(pid);
    dentry->d_inode = inode;
    dentry->d_ops = &proc_pid_dops;
    return dentry;
}

static int procfs_format_pid(char *buf, pid_t nr)
{
    int len = 0;
    char tmp[PROC_U64_DIGITS];
    unsigned int val = (unsigned int)nr;

    do {
        tmp[len++] = (char)('0' + val % 10);
        val /= 10;
    } while (val);
    for (int i = 0; i < len; ++i)
        buf[i] = tmp[len - 1 - i];
    buf[len] = '\0';
    return len;
}

void procfs_emit_pids(struct dirctx *ctx, loff_t base)
{
    while (ctx->pos < base + PID_MAX) {
        char name[PROC_U64_DIGITS + 1];
        struct pid *pid;
        pid_t nr;
        int len;

        spin_lock(&proctree_lock);
        pid = pid_next_proc_locked(MAX_T(pid_t, PID_INIT, ctx->pos - base));
        nr = pid ? pid->nr : PID_MAX;
        spin_unlock(&proctree_lock);

        if (nr == PID_MAX) {
            ctx->pos = base + PID_MAX;
            break;
        }
        len = procfs_format_pid(name, nr);
        if (!dir_emit(ctx, name, len, base + nr + 1, proc_pid_ino(nr, 0),
                      DT_DIR))
            break;
        ctx->pos = base + nr + 1;
    }
}

static ssize_t procfs_self_readlink(struct inode *inode, char *buf, size_t size)
{
    pid_t nr = proc_pid(current->proc);
    char name[PROC_U64_DIGITS + 1];
    size_t len;

    (void)inode;
    if (!nr)
        return -ENOENT;
    len = (size_t)procfs_format_pid(name, nr);
    len = MIN(len, size);
    memcpy(buf, name, len);
    return (ssize_t)len;
}

static const struct inode_operations procfs_self_iops = {
    .getattr = simple_getattr,
    .readlink = procfs_self_readlink,
};

static int procfs_self_init(void)
{
    return procfs_symlink("self", NULL, &procfs_self_iops, NULL) ? 0 : -ENOMEM;
}

MODULE_INIT(procfs_self_init, MODULE_ORDER_PROC_ENTRY);

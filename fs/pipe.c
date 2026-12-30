#include <nuvix/assert.h>
#include <nuvix/bitops.h>
#include <nuvix/errno.h>
#include <nuvix/fs.h>
#include <nuvix/math.h>
#include <nuvix/signal.h>
#include <nuvix/string.h>
#include <nuvix/alloc.h>
#include <nuvix/wait.h>
#include <nuvix/fdtable.h>
#include <nuvix/task.h>
#include <nuvix/uaccess.h>
#include <nuvix/syscall.h>
#include <asm/trap.h>

#define PIPE_BUF   PAGE_SIZE
#define PIPE_BUFSZ (16U * PAGE_SIZE)
#define PIPE_MAXSZ MIN_T(unsigned int, BIT(20), (BIT(CONFIG_MAX_ORDER - 1)) * (unsigned int)PAGE_SIZE)

struct pipe {
    struct mutex mutex;
    struct wait_queue wq;
    struct inode *inode;
    char *buffer;
    unsigned int size;
    unsigned int head;
    unsigned int tail;
    unsigned int readers;
    unsigned int writers;
    unsigned int r_counter;
    unsigned int w_counter;
};

static atomic_t pipe_ino = ATOMIC_INIT(1);

static struct pipe *pipe_create(void)
{
    struct pipe *pipe = kmalloc(sizeof(*pipe), ALLOC_WAIT | ALLOC_ZERO);

    if (!pipe)
        return NULL;
    pipe->buffer = kmalloc(PIPE_BUFSZ, ALLOC_WAIT);
    if (!pipe->buffer) {
        kfree(pipe);
        return NULL;
    }
    pipe->size = PIPE_BUFSZ;
    mutex_init(&pipe->mutex);
    wait_queue_init(&pipe->wq);
    return pipe;
}

static void pipe_free(struct pipe *pipe)
{
    kfree(pipe->buffer);
    kfree(pipe);
}

static void pipe_sigpipe(void)
{
    siginfo_t info = {0};

    info.si_signo = SIGPIPE;
    info.si_code = SI_USER;
    info.si_pid = task_pid_nr(current, PIDTYPE_TGID);
    send_signal(current->proc, current, &info);
}

static ssize_t pipe_read(struct kiocb *iocb, struct kiov *iov)
{
    struct file *file = iocb->file;
    struct pipe *pipe = file->f_private;
    unsigned long flags;
    size_t done = 0;
    int ret = 0;

    ret = mutex_lock_interruptible(&pipe->mutex);
    if (ret)
        return ret;

    for (;;) {
        spin_lock_irqsave(&pipe->wq.lock, flags);
        if (pipe->head != pipe->tail || !pipe->writers) {
            spin_unlock_irqrestore(&pipe->wq.lock, flags);
            break;
        }
        spin_unlock_irqrestore(&pipe->wq.lock, flags);
        if (READ_ONCE(file->f_flags) & O_NONBLOCK) {
            mutex_unlock(&pipe->mutex);
            return -EAGAIN;
        }
        mutex_unlock(&pipe->mutex);
        ret = wait_event_interruptible(&pipe->wq, pipe->head != pipe->tail ||
                                                      !pipe->writers);
        if (ret)
            return ret;
        ret = mutex_lock_interruptible(&pipe->mutex);
        if (ret)
            return ret;
    }

    while (iov->count && pipe->head != pipe->tail) {
        unsigned int offset = pipe->tail & (pipe->size - 1);
        size_t count =
            MIN_T(size_t, pipe->head - pipe->tail, pipe->size - offset);
        size_t copied;

        count = MIN(count, iov->count);
        copied = copy_to_kiov(pipe->buffer + offset, count, iov);
        spin_lock_irqsave(&pipe->wq.lock, flags);
        pipe->tail += (unsigned int)copied;
        spin_unlock_irqrestore(&pipe->wq.lock, flags);
        done += copied;
        if (copied != count) {
            ret = -EFAULT;
            break;
        }
    }
    mutex_unlock(&pipe->mutex);

    if (done)
        wake_up_all(&pipe->wq);

    return done ? (ssize_t)done : ret;
}

static ssize_t pipe_write(struct kiocb *iocb, struct kiov *iov)
{
    struct file *file = iocb->file;
    struct pipe *pipe = file->f_private;
    unsigned long flags;
    size_t done = 0;
    int ret;

    ret = mutex_lock_interruptible(&pipe->mutex);
    if (ret)
        return ret;

    while (iov->count) {
        size_t need = iov->count <= PIPE_BUF ? iov->count : 1;
        size_t avail;
        size_t chunk;
        size_t wrote = 0;

        spin_lock_irqsave(&pipe->wq.lock, flags);
        if (!pipe->readers) {
            spin_unlock_irqrestore(&pipe->wq.lock, flags);
            mutex_unlock(&pipe->mutex);
            pipe_sigpipe();
            return done ? (ssize_t)done : -EPIPE;
        }
        avail = pipe->size - (pipe->head - pipe->tail);
        if (avail < need) {
            spin_unlock_irqrestore(&pipe->wq.lock, flags);
            if (READ_ONCE(file->f_flags) & O_NONBLOCK) {
                mutex_unlock(&pipe->mutex);
                return done ? (ssize_t)done : -EAGAIN;
            }
            mutex_unlock(&pipe->mutex);
            ret = wait_event_interruptible(
                &pipe->wq, !pipe->readers ||
                               pipe->size - (pipe->head - pipe->tail) >= need);
            if (ret)
                return done ? (ssize_t)done : ret;
            ret = mutex_lock_interruptible(&pipe->mutex);
            if (ret)
                return done ? (ssize_t)done : ret;
            continue;
        }
        spin_unlock_irqrestore(&pipe->wq.lock, flags);

        chunk = MIN(avail, iov->count);
        while (wrote < chunk) {
            unsigned int offset =
                (pipe->head + (unsigned int)wrote) & (pipe->size - 1);
            size_t count = MIN(chunk - wrote, (size_t)pipe->size - offset);
            size_t copied = copy_from_kiov(pipe->buffer + offset, count, iov);

            wrote += copied;
            if (copied != count)
                break;
        }

        if (wrote) {
            spin_lock_irqsave(&pipe->wq.lock, flags);
            pipe->head += (unsigned int)wrote;
            spin_unlock_irqrestore(&pipe->wq.lock, flags);
            done += wrote;
            wake_up_all(&pipe->wq);
        }
        if (wrote != chunk) {
            mutex_unlock(&pipe->mutex);
            return done ? (ssize_t)done : -EFAULT;
        }
    }

    mutex_unlock(&pipe->mutex);
    return (ssize_t)done;
}

static bool pipe_drop_endpoint(struct pipe *pipe, struct file *file)
{
    unsigned long flags;
    bool dead;

    spin_lock_irqsave(&pipe->wq.lock, flags);
    if (FILE_READ(file))
        --pipe->readers;
    if (FILE_WRITE(file))
        --pipe->writers;
    dead = !pipe->readers && !pipe->writers;
    if (!dead)
        wake_up_all_locked(&pipe->wq);
    spin_unlock_irqrestore(&pipe->wq.lock, flags);
    return dead;
}

static int pipe_release(struct file *file)
{
    struct pipe *pipe = file->f_private;

    if (pipe_drop_endpoint(pipe, file)) {
        iput(pipe->inode);
        pipe_free(pipe);
    }
    return 0;
}

static poll_t pipe_poll(struct file *file, struct poll_table *table)
{
    struct pipe *pipe = file->f_private;
    unsigned long flags;
    poll_t mask = 0;

    spin_lock_irqsave(&pipe->wq.lock, flags);
    poll_add(&pipe->wq, table);
    if (FILE_READ(file)) {
        if (pipe->head != pipe->tail)
            mask |= POLLIN;
        if (!pipe->writers && file->f_pipe != pipe->w_counter)
            mask |= POLLHUP;
    }
    if (FILE_WRITE(file)) {
        if (pipe->size - (pipe->head - pipe->tail) >= PIPE_BUF)
            mask |= POLLOUT;
        if (!pipe->readers)
            mask |= POLLERR;
    }
    spin_unlock_irqrestore(&pipe->wq.lock, flags);
    return mask;
}

static long pipe_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct pipe *pipe = file->f_private;
    unsigned long flags;
    int count;

    switch (cmd) {
    case FIONREAD:
        spin_lock_irqsave(&pipe->wq.lock, flags);
        count = (int)(pipe->head - pipe->tail);
        spin_unlock_irqrestore(&pipe->wq.lock, flags);
        if (copy_to_user((int *)arg, &count, sizeof(count)))
            return -EFAULT;
        return 0;
    default:
        return -ENOTTY;
    }
}

static unsigned int pipe_round_size(unsigned long arg)
{
    unsigned int size;

    if (arg > (1UL << 31))
        return 0;
    size = (unsigned int)arg;
    if (size <= PIPE_BUF)
        return PIPE_BUF;
    return 1U << fls(size - 1);
}

static long pipe_set_size(struct pipe *pipe, unsigned long arg)
{
    unsigned int size = pipe_round_size(arg);
    unsigned int old_size;
    unsigned int used;
    unsigned long flags;
    char *old_buf;
    char *new_buf;

    if (!size)
        return -EINVAL;
    if (size > PIPE_MAXSZ)
        return -ENOMEM;

    used = pipe->head - pipe->tail;
    if (size < used)
        return -EBUSY;
    if (size == pipe->size)
        return (long)size;

    new_buf = kmalloc(size, ALLOC_WAIT);
    if (!new_buf)
        return -ENOMEM;

    if (used) {
        unsigned int offset = pipe->tail & (pipe->size - 1);
        unsigned int first = MIN(used, pipe->size - offset);

        memcpy(new_buf, pipe->buffer + offset, first);
        if (used > first)
            memcpy(new_buf + first, pipe->buffer, used - first);
    }

    old_buf = pipe->buffer;
    old_size = pipe->size;

    spin_lock_irqsave(&pipe->wq.lock, flags);
    pipe->buffer = new_buf;
    pipe->size = size;
    pipe->head = used;
    pipe->tail = 0;
    if (size > old_size)
        wake_up_all_locked(&pipe->wq);
    spin_unlock_irqrestore(&pipe->wq.lock, flags);

    kfree(old_buf);
    return (long)size;
}

static void fifo_detach(struct inode *inode, struct file *file,
                        struct pipe *pipe)
{
    bool dead;

    mutex_lock(&inode->i_mutex);
    dead = pipe_drop_endpoint(pipe, file);
    if (dead)
        inode->i_pipe = NULL;
    mutex_unlock(&inode->i_mutex);

    if (dead)
        pipe_free(pipe);
}

static int fifo_open(struct file *file)
{
    struct inode *inode = file->f_inode;
    unsigned int accmode = file->f_mode & FMODE_RDWR;
    bool nonblock = !!(file->f_flags & O_NONBLOCK);
    struct pipe *pipe;
    unsigned int counter = 0;
    unsigned long flags;
    bool wait = false;
    int ret;

    file->f_pipe = 0;

    ret = mutex_lock_interruptible(&inode->i_mutex);
    if (ret)
        return ret;

    pipe = inode->i_pipe;
    if (!pipe) {
        if (accmode == FMODE_WRITE && nonblock) {
            mutex_unlock(&inode->i_mutex);
            return -ENXIO;
        }
        pipe = pipe_create();
        if (!pipe) {
            mutex_unlock(&inode->i_mutex);
            return -ENOMEM;
        }
        inode->i_pipe = pipe;
    }

    spin_lock_irqsave(&pipe->wq.lock, flags);
    switch (accmode) {
    case FMODE_READ:
        pipe->r_counter++;
        if (pipe->readers++ == 0)
            wake_up_all_locked(&pipe->wq);
        if (!pipe->writers) {
            if (nonblock) {
                file->f_pipe = pipe->w_counter;
            } else {
                counter = pipe->w_counter;
                wait = true;
            }
        }
        break;
    case FMODE_WRITE:
        if (nonblock && !pipe->readers) {
            spin_unlock_irqrestore(&pipe->wq.lock, flags);
            mutex_unlock(&inode->i_mutex);
            return -ENXIO;
        }
        pipe->w_counter++;
        if (pipe->writers++ == 0)
            wake_up_all_locked(&pipe->wq);
        if (!pipe->readers) {
            counter = pipe->r_counter;
            wait = true;
        }
        break;
    case FMODE_RDWR:
        pipe->r_counter++;
        pipe->w_counter++;
        pipe->readers++;
        pipe->writers++;
        if (pipe->readers == 1 || pipe->writers == 1)
            wake_up_all_locked(&pipe->wq);
        break;
    default:
        break;
    }
    spin_unlock_irqrestore(&pipe->wq.lock, flags);

    file->f_private = pipe;
    mutex_unlock(&inode->i_mutex);

    if (wait) {
        if (accmode == FMODE_READ)
            ret = wait_event_interruptible(
                &pipe->wq, pipe->writers > 0 || pipe->w_counter != counter);
        else
            ret = wait_event_interruptible(
                &pipe->wq, pipe->readers > 0 || pipe->r_counter != counter);
        if (ret) {
            fifo_detach(inode, file, pipe);
            file->f_private = NULL;
            return ret;
        }
    }

    return 0;
}

static int fifo_release(struct file *file)
{
    fifo_detach(file->f_inode, file, file->f_private);
    return 0;
}

const struct file_operations fifo_file_operations = {
    .open = fifo_open,
    .read = pipe_read,
    .write = pipe_write,
    .poll = pipe_poll,
    .ioctl = pipe_ioctl,
    .release = fifo_release,
};

static const struct file_operations pipe_fops = {
    .read = pipe_read,
    .write = pipe_write,
    .poll = pipe_poll,
    .ioctl = pipe_ioctl,
    .release = pipe_release,
};

long pipe_fcntl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct pipe *pipe;
    long ret;

    if (file->f_ops != &pipe_fops && file->f_ops != &fifo_file_operations)
        return -EBADF;
    pipe = file->f_private;

    ret = mutex_lock_interruptible(&pipe->mutex);
    if (ret)
        return ret;

    switch (cmd) {
    case F_SETPIPE_SZ:
        ret = pipe_set_size(pipe, arg);
        break;
    case F_GETPIPE_SZ:
        ret = (long)pipe->size;
        break;
    default:
        ret = -EINVAL;
        break;
    }

    mutex_unlock(&pipe->mutex);
    return ret;
}

static int pipe_getattr(struct inode *inode, struct kstat *stat)
{
    mutex_lock(&inode->i_mutex);
    stat->ino = inode->i_ino;
    stat->mode = (inode->i_mode & S_IFMT) | 0777;
    stat->nlink = inode->i_nlink;
    stat->size = 0;
    stat->blksize = PIPE_BUF;
    mutex_unlock(&inode->i_mutex);
    return 0;
}

static const struct inode_operations pipe_inode_ops = {
    .getattr = pipe_getattr,
};

#define PIPEFS_MAGIC 0x50495045

static const struct super_operations pipe_sops = {
    .statfs = simple_statfs,
};

static struct super_block pipe_sb = {
    .s_magic = PIPEFS_MAGIC,
    .s_ops = &pipe_sops,
};

static struct file *pipe_file(unsigned int flags, struct pipe *pipe)
{
    struct file *file = kmalloc(sizeof(*file), ALLOC_WAIT | ALLOC_ZERO);

    if (!file)
        return NULL;
    refcount_set(&file->f_count, 1);
    mutex_init(&file->f_pos_lock);
    file->f_flags = flags;
    file->f_mode = file_mode(flags) | FMODE_STREAM;
    file->f_inode = pipe->inode;
    file->f_ops = pipe->inode->i_fops;
    file->f_private = pipe;
    return file;
}

static int pipe_alloc(struct file **rfile, struct file **wfile,
                      unsigned int flags)
{
    struct pipe *pipe = pipe_create();
    struct file *r;
    struct file *w;

    if (!pipe)
        return -ENOMEM;
    pipe->inode = i_alloc(&pipe_sb);
    if (!pipe->inode)
        goto nomem;
    pipe->inode->i_ino = (uint64_t)atomic_inc_return(&pipe_ino);
    pipe->inode->i_mode = S_IFIFO | 0600;
    pipe->inode->i_nlink = 1;
    pipe->inode->i_ops = &pipe_inode_ops;
    pipe->inode->i_fops = &pipe_fops;
    pipe->readers = 1;
    pipe->writers = 1;
    pipe->r_counter = 1;
    pipe->w_counter = 1;

    r = pipe_file(O_RDONLY | (flags & O_NONBLOCK), pipe);
    if (!r)
        goto nomem;
    w = pipe_file(O_WRONLY | (flags & O_NONBLOCK), pipe);
    if (!w) {
        kfree(r);
        goto nomem;
    }

    *rfile = r;
    *wfile = w;
    return 0;

nomem:
    iput(pipe->inode);
    pipe_free(pipe);
    return -ENOMEM;
}

DEFINE_SYSCALL(pipe2, int *, upipefd, unsigned int, flags)
{
    struct fdtable *fdt = current->fdtable;
    struct file *rfile __free(fput) = NULL;
    struct file *wfile __free(fput) = NULL;
    int fd[2];
    int ret;

    if (flags & ~(O_CLOEXEC | O_NONBLOCK))
        return -EINVAL;

    fd[0] = fd_alloc(fdt);
    if (fd[0] < 0)
        return fd[0];
    fd[1] = fd_alloc(fdt);
    if (fd[1] < 0) {
        fd_release(fdt, (unsigned long)fd[0]);
        return fd[1];
    }

    ret = pipe_alloc(&rfile, &wfile, flags);
    if (ret)
        goto fail;

    if (copy_to_user(upipefd, fd, sizeof(fd))) {
        ret = -EFAULT;
        goto fail;
    }

    fd_install(fdt, (unsigned long)fd[0], move(rfile), flags & O_CLOEXEC);
    fd_install(fdt, (unsigned long)fd[1], move(wfile), flags & O_CLOEXEC);
    return 0;

fail:
    fd_release(fdt, (unsigned long)fd[0]);
    fd_release(fdt, (unsigned long)fd[1]);
    return ret;
}

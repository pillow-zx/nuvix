#include <nuvix/console.h>
#include <nuvix/tty.h>
#include <nuvix/chardev.h>
#include <nuvix/vfs.h>
#include <nuvix/bitops.h>
#include <nuvix/alloc.h>
#include <nuvix/errno.h>
#include <nuvix/layout.h>
#include <nuvix/math.h>
#include <nuvix/string.h>
#include <nuvix/task.h>
#include <nuvix/pgrp.h>
#include <nuvix/signal.h>
#include <nuvix/uaccess.h>

#define TTY_WRITE_CHUNK (PAGE_SIZE / 2)
#define TTY_RX_BATCH    64

static struct tty *tty_get_ctty(void)
{
    struct tty *tty;

    spin_lock(&proctree_lock);
    tty = current->proc->tty;
    spin_unlock(&proctree_lock);
    return tty;
}

static int tty_set_ctty(struct tty *tty)
{
    struct proc *proc = current->proc;
    int ret = -EPERM;

    spin_lock(&proctree_lock);
    if (!proc_is_session_leader(proc))
        goto out;
    if (proc->tty == tty) {
        ret = 0;
        goto out;
    }
    if (proc->tty || tty->session)
        goto out;
    tty->session = proc_session(proc);
    tty->foreground = pid_get(proc->pgrp->pgid);
    proc->tty = tty;
    ret = 0;
out:
    spin_unlock(&proctree_lock);
    return ret;
}

void tty_proc_exit(struct proc *proc)
{
    struct pid *foreground __free(pid_put) = NULL;
    struct tty *tty;

    spin_lock(&proctree_lock);
    tty = move(proc->tty);
    if (tty && proc_is_session_leader(proc)) {
        struct session *session = move(tty->session);
        struct pgrp *group;
        struct proc *member;

        foreground = move(tty->foreground);
        list_for_each_entry (group, &session->groups, sibling) {
            list_for_each_entry (member, &group->members, node)
                member->tty = NULL;
        }
    }
    spin_unlock(&proctree_lock);
}

static struct pid *tty_get_foreground(struct tty *tty)
{
    struct pid *foreground;

    spin_lock(&proctree_lock);
    foreground = pid_get(tty->foreground);
    spin_unlock(&proctree_lock);
    return foreground;
}

static pid_t tty_tcgetpgrp(struct tty *tty)
{
    pid_t pgid = -ENOTTY;

    spin_lock(&proctree_lock);
    if (current->proc->tty == tty)
        pgid = tty->foreground->nr;
    spin_unlock(&proctree_lock);
    return pgid;
}

static int tty_tcsetpgrp(struct tty *tty, pid_t pgid)
{
    struct pid *old __free(pid_put) = NULL;
    struct pid *pid;
    int ret = -ENOTTY;

    spin_lock(&proctree_lock);
    if (current->proc->tty != tty)
        goto out;
    ret = -ESRCH;
    pid = pid_find_locked(pgid);
    if (!pid || !pid->pgrp)
        goto out;
    ret = -EPERM;
    if (pid->pgrp->session != tty->session)
        goto out;
    old = tty->foreground;
    tty->foreground = pid_get(pid);
    ret = 0;
out:
    spin_unlock(&proctree_lock);
    return ret;
}

static size_t tty_opost(unsigned int oflag, char c, char *out)
{
    size_t len = 0;

    if ((oflag & OPOST) && (oflag & ONLCR) && c == '\n')
        out[len++] = '\r';
    out[len++] = c;
    return len;
}

static void tty_receive(struct tty *tty, const char *data, size_t count)
{
    char echo[3 * TTY_RX_BATCH];
    unsigned long flags;
    unsigned int used;
    size_t len = 0;
    bool wake = false;

    if (WARN(count > TTY_RX_BATCH, "TTY receive batch too large\n"))
        return;
    spin_lock_irqsave(&tty->rwait.lock, flags);

    for (size_t i = 0; i < count; ++i) {
        char c = data[i];

        if ((tty->termios.c_lflag & ISIG) && tty->termios.c_cc[VINTR] &&
            (unsigned char)c == tty->termios.c_cc[VINTR]) {
            struct pid *foreground = tty_get_foreground(tty);
            siginfo_t info = {.si_signo = SIGINT, .si_code = SI_KERNEL};

            spin_unlock_irqrestore(&tty->rwait.lock, flags);
            if (foreground) {
                (void)send_group_signal(foreground, &info);
                pid_put(foreground);
            }
            spin_lock_irqsave(&tty->rwait.lock, flags);
            continue;
        }

        if ((tty->termios.c_iflag & ICRNL) && c == '\r')
            c = '\n';

        if ((tty->termios.c_lflag & ICANON) &&
            c == (char)tty->termios.c_cc[VERASE]) {
            if (tty->head != tty->canon) {
                --tty->head;
                if (tty->termios.c_lflag & ECHO) {
                    echo[len++] = '\b';
                    echo[len++] = ' ';
                    echo[len++] = '\b';
                }
            }
            continue;
        }

        used = tty->head - tty->tail;
        if (used >= PAGE_SIZE || (used >= PAGE_SIZE - 1 && c != '\n'))
            continue;

        tty->buffer[tty->head & (PAGE_SIZE - 1)] = c;
        ++tty->head;
        if (tty->termios.c_lflag & ECHO)
            len += tty_opost(tty->termios.c_oflag, c, echo + len);

        if (!(tty->termios.c_lflag & ICANON) || c == '\n') {
            tty->canon = tty->head;
            wake = true;
        }
    }

    if (wake)
        wake_up_all_locked(&tty->rwait);
    spin_unlock_irqrestore(&tty->rwait.lock, flags);

    if (len)
        (void)tty->ops->write(tty, echo, len);
}

static int tty_task(void *arg)
{
    struct tty *tty = arg;
    char buffer[TTY_RX_BATCH];
    unsigned long flags;
    int error;

    for (;;) {
        ssize_t ret = tty->ops->read(tty, buffer, sizeof(buffer));

        if (ret == -EINTR)
            continue;
        if (WARN(ret <= 0, "TTY receive failed (%ld)\n", ret)) {
            error = ret ? (int)ret : -EIO;
            break;
        }
        tty_receive(tty, buffer, (size_t)ret);
    }

    spin_lock_irqsave(&tty->rwait.lock, flags);
    tty->error = error;
    tty->canon = tty->head;
    wake_up_all_locked(&tty->rwait);
    spin_unlock_irqrestore(&tty->rwait.lock, flags);
    return error;
}

static bool tty_read_ready(struct tty *tty)
{
    return tty->tail != tty->canon || tty->error;
}

static ssize_t tty_read(struct kiocb *iocb, struct kiov *iov)
{
    struct tty *tty = iocb->file->f_private;
    unsigned long flags;
    size_t done = 0;
    int ret;

    for (;;) {
        ret = wait_event_interruptible(&tty->rwait, tty_read_ready(tty));
        if (ret)
            return ret;
        ret = mutex_lock_interruptible(&tty->rlock);
        if (ret)
            return ret;
        spin_lock_irqsave(&tty->rwait.lock, flags);
        if (tty_read_ready(tty))
            break;
        spin_unlock_irqrestore(&tty->rwait.lock, flags);
        mutex_unlock(&tty->rlock);
    }

    ret = tty->error;
    while (iov->count) {
        unsigned int offset = tty->tail & (PAGE_SIZE - 1);
        size_t count =
            MIN((size_t)(tty->canon - tty->tail), (size_t)PAGE_SIZE - offset);
        char *buffer = tty->buffer + offset;
        char *newline;
        size_t copied;

        count = MIN(count, iov->count);
        if (!count)
            break;
        newline = memchr(buffer, '\n', count);
        if (newline)
            count = (size_t)(newline - buffer) + 1;
        spin_unlock_irqrestore(&tty->rwait.lock, flags);
        copied = copy_to_kiov(buffer, count, iov);
        spin_lock_irqsave(&tty->rwait.lock, flags);
        tty->tail += copied;
        done += copied;
        if (copied != count) {
            ret = -EFAULT;
            break;
        }
        if (newline)
            break;
    }
    spin_unlock_irqrestore(&tty->rwait.lock, flags);
    mutex_unlock(&tty->rlock);
    return done ? (ssize_t)done : ret;
}

static ssize_t tty_write(struct kiocb *iocb, struct kiov *iov)
{
    struct tty *tty = iocb->file->f_private;
    char *in __free(kfree) = NULL;
    char *out __free(kfree) = NULL;
    unsigned long flags;
    unsigned int oflag;
    size_t done = 0;
    ssize_t ret = 0;

    in = kmalloc(TTY_WRITE_CHUNK, ALLOC_WAIT);
    out = kmalloc(2 * TTY_WRITE_CHUNK, ALLOC_WAIT);
    if (!in || !out)
        return -ENOMEM;

    spin_lock_irqsave(&tty->rwait.lock, flags);
    oflag = tty->termios.c_oflag;
    spin_unlock_irqrestore(&tty->rwait.lock, flags);

    while (iov->count) {
        struct kiov next = *iov;
        size_t count = MIN(iov->count, (size_t)TTY_WRITE_CHUNK);
        size_t copied = copy_from_kiov(in, count, &next);
        size_t consumed = 0;
        size_t sent = 0;
        size_t len = 0;
        ssize_t written;

        if (copied != count) {
            ret = -EFAULT;
            break;
        }

        for (size_t i = 0; i < copied; ++i)
            len += tty_opost(oflag, in[i], out + len);

        written = tty->ops->write(tty, out, len);
        if (written < 0) {
            ret = written;
            break;
        }

        for (size_t i = 0; i < copied; ++i) {
            char expand[2];
            size_t expanded = tty_opost(oflag, in[i], expand);

            if (sent + expanded > (size_t)written)
                break;
            sent += expanded;
            ++consumed;
        }

        kiov_advance(iov, consumed);
        done += consumed;

        if (consumed != copied) {
            ret = -EINTR;
            break;
        }
    }
    return done ? (ssize_t)done : ret;
}

struct tty_baud {
    unsigned int code;
    unsigned int baud;
};

static const struct tty_baud tty_bauds[] = {
    {B50, 50},         {B75, 75},         {B110, 110},     {B134, 134},
    {B150, 150},       {B200, 200},       {B300, 300},     {B600, 600},
    {B1200, 1200},     {B1800, 1800},     {B2400, 2400},   {B4800, 4800},
    {B9600, 9600},     {B19200, 19200},   {B38400, 38400}, {B57600, 57600},
    {B115200, 115200}, {B230400, 230400},
};

#define TTY_BAUDS_COUNT (sizeof(tty_bauds) / sizeof(tty_bauds[0]))

static const struct tty_baud *tty_baud_by_code(unsigned int code)
{
    for (size_t i = 0; i < TTY_BAUDS_COUNT; ++i)
        if (tty_bauds[i].code == code)
            return &tty_bauds[i];
    return NULL;
}

static const struct tty_baud *tty_baud_by_rate(unsigned int baud)
{
    for (size_t i = 0; i < TTY_BAUDS_COUNT; ++i)
        if (tty_bauds[i].baud == baud)
            return &tty_bauds[i];
    return NULL;
}

static void tty_termios_to_user(const struct termios2 *termios,
                                struct termios *ktermios)
{
    *ktermios = (struct termios){
        .c_iflag = termios->c_iflag,
        .c_oflag = termios->c_oflag,
        .c_cflag = termios->c_cflag,
        .c_lflag = termios->c_lflag,
        .c_line = termios->c_line,
    };
    memcpy(ktermios->c_cc, termios->c_cc, NCCS);
}

static int tty_termios_from_user(const struct termios *ktermios,
                                 struct termios2 *termios)
{
    unsigned int code = ktermios->c_cflag & CBAUD;
    const struct tty_baud *baud = tty_baud_by_code(code);

    termios->c_iflag = ktermios->c_iflag;
    termios->c_oflag = ktermios->c_oflag;
    termios->c_cflag = ktermios->c_cflag;
    termios->c_lflag = ktermios->c_lflag;
    termios->c_line = ktermios->c_line;
    memcpy(termios->c_cc, ktermios->c_cc, NCCS);
    if (code == BOTHER)
        return 0;
    if (!baud)
        return -EINVAL;
    termios->c_ispeed = baud->baud;
    termios->c_ospeed = baud->baud;
    return 0;
}

static int tty_termios_normalize(struct termios2 *termios)
{
    const struct tty_baud *baud = tty_baud_by_rate(termios->c_ospeed);

    if (!termios->c_ospeed)
        return -EINVAL;
    termios->c_ispeed = termios->c_ospeed;
    termios->c_cflag =
        (termios->c_cflag & ~CBAUD) | (baud ? baud->code : BOTHER);
    return 0;
}

static int tty_set_termios(struct tty *tty, struct termios2 *termios,
                           bool drain, bool discard)
{
    unsigned long flags;
    int ret;

    if (drain) {
        ret = tty->ops->flush_output(tty);
        if (ret)
            return ret;
    }
    ret = tty->ops->set_termios(tty, termios);
    if (ret)
        return ret;
    if (discard) {
        tty->ops->flush_input(tty);
        mutex_lock(&tty->rlock);
    }
    spin_lock_irqsave(&tty->rwait.lock, flags);
    tty->termios = *termios;
    if (discard)
        tty->head = tty->tail = tty->canon = 0;
    if (!(termios->c_lflag & ICANON)) {
        tty->canon = tty->head;
        wake_up_all_locked(&tty->rwait);
    }
    spin_unlock_irqrestore(&tty->rwait.lock, flags);
    if (discard)
        mutex_unlock(&tty->rlock);
    return 0;
}

static long tty_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct tty *tty = file->f_private;
    struct termios2 termios;
    struct termios ktermios;
    struct winsize winsize;
    unsigned long flags;
    pid_t pgid;
    int ret;

    switch (cmd) {
    case TIOCSCTTY:
        if (!FILE_READ(file))
            return -EPERM;
        return tty_set_ctty(tty);
    case TIOCGPGRP:
        pgid = tty_tcgetpgrp(tty);
        if (pgid < 0)
            return pgid;
        if (copy_to_user((void *)arg, &pgid, sizeof(pgid)))
            return -EFAULT;
        return 0;
    case TIOCSPGRP:
        if (copy_from_user(&pgid, (void *)arg, sizeof(pgid)))
            return -EFAULT;
        if (pgid < 0)
            return -EINVAL;
        return tty_tcsetpgrp(tty, pgid);
    case TCGETS:
        spin_lock_irqsave(&tty->rwait.lock, flags);
        tty_termios_to_user(&tty->termios, &ktermios);
        spin_unlock_irqrestore(&tty->rwait.lock, flags);
        if (copy_to_user((void *)arg, &ktermios, sizeof(ktermios)))
            return -EFAULT;
        return 0;
    case TCGETS2:
        spin_lock_irqsave(&tty->rwait.lock, flags);
        termios = tty->termios;
        spin_unlock_irqrestore(&tty->rwait.lock, flags);
        if (copy_to_user((void *)arg, &termios, sizeof(termios)))
            return -EFAULT;
        return 0;
    case TCSETS:
    case TCSETSW:
    case TCSETSF:
        if (copy_from_user(&ktermios, (void *)arg, sizeof(ktermios)))
            return -EFAULT;
        spin_lock_irqsave(&tty->rwait.lock, flags);
        termios = tty->termios;
        spin_unlock_irqrestore(&tty->rwait.lock, flags);
        ret = tty_termios_from_user(&ktermios, &termios);
        if (ret)
            return ret;
        return tty_set_termios(tty, &termios, cmd != TCSETS, cmd == TCSETSF);
    case TCSETS2:
    case TCSETSW2:
    case TCSETSF2:
        if (copy_from_user(&termios, (void *)arg, sizeof(termios)))
            return -EFAULT;
        ret = tty_termios_normalize(&termios);
        if (ret)
            return ret;
        return tty_set_termios(tty, &termios, cmd != TCSETS2, cmd == TCSETSF2);
    case TIOCGWINSZ:
        spin_lock_irqsave(&tty->rwait.lock, flags);
        winsize = tty->winsize;
        spin_unlock_irqrestore(&tty->rwait.lock, flags);
        if (copy_to_user((void *)arg, &winsize, sizeof(winsize)))
            return -EFAULT;
        return 0;
    case TIOCSWINSZ:
        if (copy_from_user(&winsize, (void *)arg, sizeof(winsize)))
            return -EFAULT;
        spin_lock_irqsave(&tty->rwait.lock, flags);
        tty->winsize = winsize;
        spin_unlock_irqrestore(&tty->rwait.lock, flags);
        return 0;
    default:
        return -ENOTTY;
    }
}

static poll_t tty_poll(struct file *file, struct poll_table *table)
{
    struct tty *tty = file->f_private;
    unsigned long flags;
    poll_t mask = 0;

    spin_lock_irqsave(&tty->rwait.lock, flags);
    if (FILE_READ(file)) {
        if (tty->tail != tty->canon)
            mask |= POLLIN;
        if (tty->error)
            mask |= POLLERR;
        else
            poll_add(&tty->rwait, table);
    }
    if (FILE_WRITE(file))
        mask |= POLLOUT;
    spin_unlock_irqrestore(&tty->rwait.lock, flags);
    return mask;
}

static int tty_open(struct file *file)
{
    struct tty *tty = file->f_private;

    if (!tty) {
        file->f_private = tty_get_ctty();
        return file->f_private ? 0 : -ENXIO;
    }
    if (file->f_inode->i_rdev == tty->cdev.dev && FILE_READ(file) &&
        !(file->f_flags & O_NOCTTY))
        tty_set_ctty(tty);
    return 0;
}

static const struct file_operations tty_fops = {
    .open = tty_open,
    .read = tty_read,
    .write = tty_write,
    .poll = tty_poll,
    .ioctl = tty_ioctl,
};

static const struct termios2 default_termios = {
    .c_iflag = ICRNL | IXON,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = B115200 | CS8 | CREAD,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN,
    .c_cc = {[VINTR] = 3,
             [VQUIT] = 28,
             [VERASE] = 127,
             [VKILL] = 21,
             [VEOF] = 4,
             [VMIN] = 1,
             [VSTART] = 17,
             [VSTOP] = 19,
             [VSUSP] = 26,
             [VREPRINT] = 18,
             [VDISCARD] = 15,
             [VWERASE] = 23,
             [VLNEXT] = 22},
    .c_ispeed = 115200,
    .c_ospeed = 115200,
};

static const struct winsize default_winsize = {.ws_row = 24, .ws_col = 80};

int tty_register(struct tty *tty, const char *name, dev_t dev,
                 const struct tty_operations *ops)
{
    int ret;

    tty->ops = ops;
    tty->cdev = CHARDEV_INIT(name, 0600, dev, &tty_fops, tty);
    wait_queue_init(&tty->rwait);
    mutex_init(&tty->rlock);
    tty->error = 0;
    tty->termios = default_termios;
    tty->winsize = default_winsize;

    ret = ops->set_termios(tty, &tty->termios);
    if (ret)
        return ret;
    ret = ktask_start(tty_task, tty);
    if (ret)
        return ret;
    chardev_register(&tty->cdev);
    return 0;
}

static struct chardev ctty_dev =
    CHARDEV_INIT("tty", 0666, MKDEV(5, 0), &tty_fops, NULL);
static struct chardev console_dev =
    CHARDEV_INIT("console", 0600, MKDEV(5, 1), &tty_fops, NULL);

int tty_init(void)
{
    console_dev.private = console_tty();
    if (!console_dev.private)
        return -ENODEV;
    chardev_register(&ctty_dev);
    chardev_register(&console_dev);
    return 0;
}

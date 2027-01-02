#include <nuvix/alloc.h>
#include <nuvix/errno.h>
#include <nuvix/kiov.h>
#include <nuvix/printk.h>
#include <nuvix/string.h>
#include "proc.h"

#define PROCFS_BUF_CAP 256

struct procfs_buf {
    char *data;
    size_t len;
    size_t cap;
    int err;
};

struct procfs_file {
    struct mutex lock;
    struct procfs_buf buf;
    bool loaded;
    procfs_show_fn show;
    void *data;
};

static bool procfs_buf_reserve(struct procfs_buf *buf, size_t extra)
{
    size_t need;
    size_t new_cap;
    char *new_data;

    if (buf->err < 0)
        return false;
    if (check_add_overflow(buf->len, extra, &need)) {
        buf->err = -EOVERFLOW;
        return false;
    }
    if (need <= buf->cap)
        return true;

    new_cap = buf->cap ? buf->cap : PROCFS_BUF_CAP;
    while (new_cap < need) {
        if (check_mul_overflow(new_cap, (size_t)2, &new_cap)) {
            new_cap = need;
            break;
        }
    }

    new_data = kmalloc(new_cap, ALLOC_WAIT);
    if (!new_data) {
        buf->err = -ENOMEM;
        return false;
    }
    if (buf->len)
        memcpy(new_data, buf->data, buf->len);
    kfree(buf->data);
    buf->data = new_data;
    buf->cap = new_cap;
    return true;
}

void procfs_write(struct procfs_buf *buf, const void *data, size_t len)
{
    if (!len || !procfs_buf_reserve(buf, len))
        return;
    memcpy(buf->data + buf->len, data, len);
    buf->len += len;
}

void procfs_puts(struct procfs_buf *buf, const char *s)
{
    if (!buf->err)
        procfs_write(buf, s, strlen(s));
}

void procfs_putc(struct procfs_buf *buf, char c)
{
    procfs_write(buf, &c, 1);
}

void procfs_printf(struct procfs_buf *buf, const char *fmt, ...)
{
    va_list args;
    size_t avail;
    int len;

    if (buf->err)
        return;
    avail = buf->cap - buf->len;
    va_start(args, fmt);
    len = vsnprintf(avail ? buf->data + buf->len : NULL, avail, fmt, args);
    va_end(args);
    if (len >= 0 && (size_t)len >= avail) {
        if (!procfs_buf_reserve(buf, (size_t)len + 1))
            return;
        avail = buf->cap - buf->len;
        va_start(args, fmt);
        len = vsnprintf(buf->data + buf->len, avail, fmt, args);
        va_end(args);
    }
    if (len < 0)
        buf->err = len;
    else if ((size_t)len >= avail)
        buf->err = -EOVERFLOW;
    else
        buf->len += (size_t)len;
}

int procfs_generic_open(struct file *file, procfs_show_fn show, void *data)
{
    struct procfs_file *pf = NULL;

    pf = kmalloc(sizeof(*pf), ALLOC_WAIT | ALLOC_ZERO);
    if (!pf)
        return -ENOMEM;
    mutex_init(&pf->lock);
    pf->show = show;
    pf->data = data;
    file->f_private = pf;
    return 0;
}

ssize_t procfs_generic_read(struct kiocb *iocb, struct kiov *iov)
{
    struct procfs_file *pf = iocb->file->f_private;
    ssize_t ret = 0;

    mutex_lock(&pf->lock);
    if (!iocb->pos || !pf->loaded) {
        pf->loaded = false;
        pf->buf.len = 0;
        pf->buf.err = 0;
        ret = pf->show(&pf->buf, pf->data);
        if (ret < 0)
            goto out;
        if (pf->buf.err < 0) {
            ret = pf->buf.err;
            goto out;
        }
        pf->loaded = true;
        ret = 0;
    }
    if ((uint64_t)iocb->pos < pf->buf.len) {
        size_t pos = iocb->pos;
        size_t copied =
            copy_to_kiov(pf->buf.data + pos, pf->buf.len - pos, iov);

        iocb->pos += copied;
        ret = copied ? (ssize_t)copied : -EFAULT;
    }
out:
    mutex_unlock(&pf->lock);
    return ret;
}

int procfs_generic_release(struct file *file)
{
    struct procfs_file *pf = file->f_private;

    if (pf) {
        kfree(pf->buf.data);
        kfree(pf);
    }
    return 0;
}

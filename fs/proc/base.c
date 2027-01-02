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

static int procfs_buf_reserve(struct procfs_buf *buf, size_t extra)
{
    size_t need;
    size_t new_cap;
    char *new_data;

    if (buf->err < 0)
        return buf->err;
    if (check_add_overflow(buf->len, extra, &need)) {
        buf->err = -EOVERFLOW;
        return -EOVERFLOW;
    }
    if (need <= buf->cap)
        return 0;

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
        return -ENOMEM;
    }
    if (buf->len)
        memcpy(new_data, buf->data, buf->len);
    kfree(buf->data);
    buf->data = new_data;
    buf->cap = new_cap;
    return 0;
}

int procfs_puts(struct procfs_buf *buf, const char *s)
{
    int ret = 0;
    size_t len = strlen(s);

    if (buf->err < 0)
        return buf->err;
    if (!len)
        return ret;
    ret = procfs_buf_reserve(buf, len);
    if (ret < 0)
        return ret;
    memcpy(buf->data + buf->len, s, len);
    buf->len += len;
    return ret;
}

int procfs_putc(struct procfs_buf *buf, char c)
{
    int ret = 0;

    if (buf->err < 0)
        return buf->err;
    ret = procfs_buf_reserve(buf, 1);
    if (ret < 0)
        return ret;
    memcpy(buf->data + buf->len, &c, 1);
    buf->len += 1;
    return ret;
}

int procfs_printf(struct procfs_buf *buf, const char *fmt, ...)
{
    va_list args;
    va_list measure;
    int len;
    int ret;

    if (buf->err < 0)
        return buf->err;
    va_start(args, fmt);
    va_copy(measure, args);
    len = vsprintf(NULL, fmt, measure);
    va_end(measure);
    if (len < 0) {
        va_end(args);
        buf->err = len;
        return len;
    }
    ret = procfs_buf_reserve(buf, (size_t)len + 1);
    if (ret < 0) {
        va_end(args);
        return ret;
    }
    vsprintf(buf->data + buf->len, fmt, args);
    va_end(args);
    buf->len += (size_t)len;
    return len;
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

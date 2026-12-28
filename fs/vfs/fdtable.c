#include <nuvix/fdtable.h>
#include <nuvix/alloc.h>
#include <nuvix/assert.h>
#include <nuvix/bitmap.h>
#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/spinlock.h>
#include <nuvix/string.h>
#include <nuvix/syscall.h>
#include <nuvix/task.h>
#include <nuvix/vfs.h>
#include <asm/trap.h>

static unsigned int fdtable_size(unsigned int needed)
{
    unsigned int size;

    if (needed <= NR_OPEN_DEFAULT)
        return NR_OPEN_DEFAULT;
    size = 1U << order_base_2(needed);
    return size > NR_OPEN_MAX ? NR_OPEN_MAX : size;
}

struct fd_storage {
    struct file **files;
    unsigned long *maps;
};

static int fd_storage_alloc(struct fd_storage *storage, unsigned int size)
{
    struct file **files __free(kfree) =
        kmalloc(size * sizeof(*files), ALLOC_WAIT | ALLOC_ZERO);
    unsigned long *maps = NULL;

    if (!files)
        return -ENOMEM;
    if (size > NR_OPEN_DEFAULT) {
        maps = kmalloc(2 * BITS_TO_LONGS(size) * sizeof(*maps),
                       ALLOC_WAIT | ALLOC_ZERO);
        if (!maps)
            return -ENOMEM;
    }
    storage->files = move(files);
    storage->maps = maps;
    return 0;
}

static void fd_storage_install(struct fdtable *fdt, struct fd_storage storage,
                               unsigned int size)
{
    fdt->files = storage.files;
    fdt->openfds = storage.maps ? storage.maps : &fdt->openfds_init;
    fdt->cloexec =
        storage.maps ? storage.maps + BITS_TO_LONGS(size) : &fdt->cloexec_init;
    fdt->maxfds = size;
}

static struct fdtable *fdtable_alloc_size(unsigned int maxfds)
{
    struct fdtable *fdt __free(kfree) =
        kmalloc(sizeof(*fdt), ALLOC_WAIT | ALLOC_ZERO);
    struct fd_storage storage;

    if (!fdt || fd_storage_alloc(&storage, maxfds))
        return NULL;
    fd_storage_install(fdt, storage, maxfds);
    refcount_set(&fdt->refs, 1);
    spin_lock_init(&fdt->lock);
    return move(fdt);
}

struct fdtable *fdtable_alloc(void)
{
    return fdtable_alloc_size(NR_OPEN_DEFAULT);
}

void fdtable_get(struct fdtable *fdt)
{
    refcount_inc(&fdt->refs);
}

void fdtable_put(struct fdtable *fdt)
{
    unsigned long fd;

    if (!fdt || !refcount_dec_and_test(&fdt->refs))
        return;
    for_each_set_bit (fd, fdt->openfds, fdt->maxfds)
        fput(fdt->files[fd]);
    if (fdt->openfds != &fdt->openfds_init)
        kfree(fdt->openfds);
    kfree(fdt->files);
    kfree(fdt);
}

unsigned int fdtable_max_fds(struct fdtable *fdt)
{
    unsigned long flags;
    unsigned int maxfds;

    spin_lock_irqsave(&fdt->lock, flags);
    maxfds = fdt->maxfds;
    spin_unlock_irqrestore(&fdt->lock, flags);

    return maxfds;
}

static inline unsigned long fd_limit(void)
{
    rlim_t rlim = current->proc ? proc_rlimit(current->proc, RLIMIT_NOFILE)
                                : NR_OPEN_RLIMIT;

    return rlim < NR_OPEN_MAX ? rlim : NR_OPEN_MAX;
}

static int fdtable_expand(struct fdtable *fdt, unsigned int nr)
{
    unsigned int size = fdtable_size(nr + 1);
    struct fd_storage storage = {0};
    unsigned long flags;
    int err = fd_storage_alloc(&storage, size);

    spin_lock_irqsave(&fdt->lock, flags);
    if (nr < fdt->maxfds) {
        err = 0;
    } else if (!err) {
        unsigned int old = fdt->maxfds;
        struct fd_storage previous = {
            .files = fdt->files,
            .maps = old > NR_OPEN_DEFAULT ? fdt->openfds : NULL,
        };

        memcpy(storage.files, fdt->files, old * sizeof(*storage.files));
        bitmap_copy(storage.maps, fdt->openfds, old);
        bitmap_copy(storage.maps + BITS_TO_LONGS(size), fdt->cloexec, old);
        fd_storage_install(fdt, storage, size);
        storage = previous;
    }
    spin_unlock_irqrestore(&fdt->lock, flags);

    kfree(storage.maps);
    kfree(storage.files);
    return err;
}

int fd_alloc_from(struct fdtable *fdt, unsigned long min)
{
    unsigned long limit = fd_limit();
    unsigned long flags;
    unsigned long fd;
    int err;

    if (min >= limit)
        return -EMFILE;

    for (;;) {
        unsigned long start = min;

        spin_lock_irqsave(&fdt->lock, flags);

        if (start < fdt->nextfd)
            start = fdt->nextfd;
        if (start < fdt->maxfds)
            fd = find_next_zero_bit(
                fdt->openfds, MIN_T(unsigned long, limit, fdt->maxfds), start);
        else
            fd = start;

        if (fd >= limit) {
            spin_unlock_irqrestore(&fdt->lock, flags);
            return -EMFILE;
        }
        if (fd < fdt->maxfds) {
            set_bit(fd, fdt->openfds);
            if (min <= fdt->nextfd)
                fdt->nextfd = fd + 1;
            spin_unlock_irqrestore(&fdt->lock, flags);
            return fd;
        }

        spin_unlock_irqrestore(&fdt->lock, flags);
        err = fdtable_expand(fdt, fd);
        if (err)
            return err;
    }
}

int fd_alloc(struct fdtable *fdt)
{
    return fd_alloc_from(fdt, 0);
}

void fd_release(struct fdtable *fdt, unsigned long fd)
{
    unsigned long flags;

    spin_lock_irqsave(&fdt->lock, flags);
    Assert(fd < fdt->maxfds && test_bit(fd, fdt->openfds) && !fdt->files[fd],
           "fd release requires a reserved slot\n");
    clear_bit(fd, fdt->openfds);
    clear_bit(fd, fdt->cloexec);
    if (fd < fdt->nextfd)
        fdt->nextfd = fd;
    spin_unlock_irqrestore(&fdt->lock, flags);
}

static void fd_set_cloexec_locked(struct fdtable *fdt, unsigned long fd,
                                  bool cloexec)
{
    if (cloexec)
        set_bit(fd, fdt->cloexec);
    else
        clear_bit(fd, fdt->cloexec);
}

void fd_install(struct fdtable *fdt, unsigned long fd, struct file *file,
                bool cloexec)
{
    unsigned long flags;

    spin_lock_irqsave(&fdt->lock, flags);
    Assert(file && !IS_ERR(file) && fd < fdt->maxfds &&
               test_bit(fd, fdt->openfds) && !fdt->files[fd],
           "fd installation requires a reserved slot and an opened file\n");
    fdt->files[fd] = file;
    fd_set_cloexec_locked(fdt, fd, cloexec);
    spin_unlock_irqrestore(&fdt->lock, flags);
}

struct file *fd_open_raw(struct fdtable *fdt, unsigned long fd)
{
    struct file *file = NULL;
    unsigned long flags;

    spin_lock_irqsave(&fdt->lock, flags);
    if (fd < fdt->maxfds)
        file = fget(fdt->files[fd]);
    spin_unlock_irqrestore(&fdt->lock, flags);

    return file;
}

struct file *fd_open(struct fdtable *fdt, unsigned long fd)
{
    struct file *file = NULL;
    unsigned long flags;

    spin_lock_irqsave(&fdt->lock, flags);
    if (fd < fdt->maxfds) {
        struct file *cand = fdt->files[fd];
        if (cand && !(READ_ONCE(cand->f_flags) & O_PATH))
            file = fget(cand);
    }
    spin_unlock_irqrestore(&fdt->lock, flags);

    return file;
}

int fd_close(struct fdtable *fdt, unsigned long fd)
{
    struct file *file = NULL;
    unsigned long flags;

    spin_lock_irqsave(&fdt->lock, flags);
    if (fd < fdt->maxfds && fdt->files[fd]) {
        file = fdt->files[fd];
        fdt->files[fd] = NULL;
        clear_bit(fd, fdt->openfds);
        clear_bit(fd, fdt->cloexec);
        if (fd < fdt->nextfd)
            fdt->nextfd = fd;
    }
    spin_unlock_irqrestore(&fdt->lock, flags);
    if (!file)
        return -EBADF;
    return fput(file);
}

struct fdtable *fdtable_clone(struct fdtable *src)
{
    unsigned int cap;
    unsigned long flags;
    unsigned long last;

    spin_lock_irqsave(&src->lock, flags);
    last = find_last_bit(src->openfds, src->maxfds);
    cap = last < src->maxfds ? fdtable_size(last + 1) : NR_OPEN_DEFAULT;
    spin_unlock_irqrestore(&src->lock, flags);

    for (;;) {
        struct fdtable *dst = fdtable_alloc_size(cap);
        unsigned int needed;
        unsigned long nwords;

        if (!dst)
            return NULL;

        spin_lock_irqsave(&src->lock, flags);
        last = find_last_bit(src->openfds, src->maxfds);
        needed = last < src->maxfds ? fdtable_size(last + 1) : NR_OPEN_DEFAULT;
        if (needed > dst->maxfds) {
            spin_unlock_irqrestore(&src->lock, flags);
            fdtable_put(dst);
            cap = needed;
            continue;
        }

        nwords = BITS_TO_LONGS(needed);
        for (unsigned long i = 0; i < nwords; i++) {
            unsigned long open = src->openfds[i];

            for (unsigned long word = open; word; word &= word - 1) {
                unsigned long fd = i * BITS_PER_LONG + __ffs(word);
                struct file *file = src->files[fd];

                if (file)
                    dst->files[fd] = fget(file);
                else
                    open &= ~BIT_MASK(fd);
            }
            dst->openfds[i] = open;
            dst->cloexec[i] = src->cloexec[i] & open;
        }
        dst->nextfd = find_first_zero_bit(dst->openfds, needed);
        spin_unlock_irqrestore(&src->lock, flags);
        return dst;
    }
}

void fdtable_cloexec(struct fdtable *fdt)
{
    unsigned long fd;

    for_each_set_bit (fd, fdt->cloexec, fdt->maxfds)
        fd_close(fdt, fd);
}

int fd_set_cloexec(struct fdtable *fdt, unsigned long fd, bool cloexec)
{
    unsigned long flags;
    int ret = -EBADF;

    spin_lock_irqsave(&fdt->lock, flags);
    if (fd < fdt->maxfds && fdt->files[fd]) {
        fd_set_cloexec_locked(fdt, fd, cloexec);
        ret = 0;
    }
    spin_unlock_irqrestore(&fdt->lock, flags);
    return ret;
}

int fd_get_cloexec(struct fdtable *fdt, unsigned long fd)
{
    unsigned long flags;
    int ret = -EBADF;

    spin_lock_irqsave(&fdt->lock, flags);
    if (fd < fdt->maxfds && fdt->files[fd])
        ret = test_bit(fd, fdt->cloexec) ? FD_CLOEXEC : 0;
    spin_unlock_irqrestore(&fdt->lock, flags);
    return ret;
}

DEFINE_SYSCALL(dup, unsigned int, oldfd)
{
    struct fdtable *fdt = current->fdtable;
    struct file *file __free(fput) = NULL;
    int newfd;

    file = fd_open_raw(fdt, oldfd);
    if (!file)
        return -EBADF;

    newfd = fd_alloc(fdt);
    if (newfd < 0)
        return newfd;

    fd_install(fdt, newfd, move(file), false);
    return newfd;
}

DEFINE_SYSCALL(dup3, unsigned int, oldfd, unsigned int, newfd, unsigned int,
               flags)
{
    struct fdtable *fdt = current->fdtable;
    struct file *file, *replaced = NULL;
    unsigned long limit = fd_limit();
    unsigned long irqflags;
    long ret;

    if (flags & ~O_CLOEXEC)
        return -EINVAL;
    if (oldfd == newfd)
        return -EINVAL;
    if (newfd >= limit)
        return -EBADF;

    for (;;) {
        spin_lock_irqsave(&fdt->lock, irqflags);
        if (oldfd >= fdt->maxfds || !fdt->files[oldfd]) {
            ret = -EBADF;
            goto out;
        }
        if (newfd < fdt->maxfds)
            break;
        spin_unlock_irqrestore(&fdt->lock, irqflags);
        ret = fdtable_expand(fdt, newfd);
        if (ret)
            return ret;
    }

    file = fdt->files[oldfd];
    if (!fdt->files[newfd] && test_bit(newfd, fdt->openfds)) {
        ret = -EBUSY;
        goto out;
    }
    replaced = fdt->files[newfd];
    fdt->files[newfd] = fget(file);
    set_bit(newfd, fdt->openfds);
    fd_set_cloexec_locked(fdt, newfd, flags & O_CLOEXEC);
    ret = newfd;
out:
    spin_unlock_irqrestore(&fdt->lock, irqflags);
    fput(replaced);
    return ret;
}

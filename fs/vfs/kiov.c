#include <nuvix/kiov.h>
#include <nuvix/math.h>
#include <nuvix/string.h>
#include <nuvix/uaccess.h>

void kiov_advance(struct kiov *iov, size_t count)
{
    iov->count -= count;
    while (iov->segs) {
        size_t len = iov->vec->iov_len - iov->offset;

        if (count < len) {
            iov->offset += count;
            break;
        }
        count -= len;
        ++iov->vec;
        --iov->segs;
        iov->offset = 0;
    }
}

size_t copy_to_kiov(const void *buffer, size_t count, struct kiov *iov)
{
    size_t done = 0;

    count = MIN(count, iov->count);
    kiov_advance(iov, 0);
    while (done < count) {
        size_t len = MIN(count - done, iov->vec->iov_len - iov->offset);
        void *base = (char *)iov->vec->iov_base + iov->offset;
        const char *data = (const char *)buffer + done;
        size_t missing = 0;

        if (iov->user)
            missing = copy_to_user(base, data, len);
        else
            memcpy(base, data, len);
        kiov_advance(iov, len - missing);
        done += len - missing;
        if (missing)
            break;
    }
    return done;
}

size_t copy_from_kiov(void *buffer, size_t count, struct kiov *iov)
{
    size_t done = 0;

    count = MIN(count, iov->count);
    kiov_advance(iov, 0);
    while (done < count) {
        size_t len = MIN(count - done, iov->vec->iov_len - iov->offset);
        const void *base = (const char *)iov->vec->iov_base + iov->offset;
        char *data = (char *)buffer + done;
        size_t missing = 0;

        if (iov->user)
            missing = copy_from_user(data, base, len);
        else
            memcpy(data, base, len);
        kiov_advance(iov, len - missing);
        done += len - missing;
        if (missing)
            break;
    }
    return done;
}

size_t copy_from_kiov_nofault(void *buffer, size_t count, struct kiov *iov)
{
    size_t done = 0;

    count = MIN(count, iov->count);
    kiov_advance(iov, 0);
    while (done < count) {
        size_t len = MIN(count - done, iov->vec->iov_len - iov->offset);
        const void *base = (const char *)iov->vec->iov_base + iov->offset;
        char *data = (char *)buffer + done;
        size_t missing = 0;

        if (iov->user)
            missing = copy_from_user_nofault(data, base, len);
        else
            memcpy(data, base, len);
        kiov_advance(iov, len - missing);
        done += len - missing;
        if (missing)
            break;
    }
    return done;
}

static size_t faultin_readable(const void *uaddr, size_t size)
{
    uintptr_t start = (uintptr_t)uaddr;
    uintptr_t end;
    uintptr_t cur;
    char probe;

    if (!access_ok(uaddr, size))
        return size;
    end = start + size;
    for (cur = start; cur < end;
         cur = ALIGN_DOWN(cur + PAGE_SIZE, (uintptr_t)PAGE_SIZE)) {
        if (copy_from_user(&probe, (const void *)cur, sizeof(probe)))
            return end - cur;
    }
    return 0;
}

size_t faultin_kiov_readable(const struct kiov *iov, size_t count)
{
    const struct iovec *vec = iov->vec;
    size_t offset = iov->offset;
    size_t left;

    if (!iov->user)
        return 0;
    left = MIN(count, iov->count);
    while (left) {
        size_t len = MIN(left, vec->iov_len - offset);
        size_t missing;

        if (!len) {
            ++vec;
            offset = 0;
            continue;
        }
        missing = faultin_readable((const char *)vec->iov_base + offset, len);
        left -= len - missing;
        if (missing)
            break;
        ++vec;
        offset = 0;
    }
    return left;
}

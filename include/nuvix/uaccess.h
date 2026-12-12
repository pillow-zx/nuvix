#ifndef _NUVIX_UACCESS_H
#define _NUVIX_UACCESS_H

#include <nuvix/assert.h>
#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/layout.h>
#include <nuvix/preempt.h>
#include <nuvix/task.h>

static __always_inline void pagefault_disable(void)
{
    int count = READ_ONCE(current->pagefault_disabled);

#ifdef CONFIG_DEBUG_CONTEXT
    Assert(count < __INT_MAX__, "pagefault_disabled overflow\n");
#endif
    WRITE_ONCE(current->pagefault_disabled, count + 1);
    barrier();
}

static __always_inline void pagefault_enable(void)
{
    int count;

    barrier();
    count = READ_ONCE(current->pagefault_disabled);
#ifdef CONFIG_DEBUG_CONTEXT
    Assert(count > 0, "pagefault_disabled underflow\n");
#endif
    WRITE_ONCE(current->pagefault_disabled, count - 1);
}

static __always_inline bool pagefault_disabled(void)
{
    return READ_ONCE(current->pagefault_disabled) != 0;
}

static __always_inline bool faulthandler_disabled(void)
{
    return pagefault_disabled() || preempt_count() != 0;
}

/**
 * Check whether [@p addr, @p addr + @p size) lies within user address space.
 * Range check only; mapping and permissions are checked by the actual access.
 */
static __always_inline __must_check bool access_ok(const void *addr, size_t size)
{
    uintptr_t start = (uintptr_t)addr;

    return start >= UVADDR_START && start < UVADDR_END &&
           size <= UVADDR_END - start;
}

/**
 * Copy @p size bytes from user pointer @p src into kernel buffer @p dst.
 * Zeroes any uncopied tail of @p dst on failure. Zero @p size succeeds without
 * accessing either pointer. Copies of 1, 2, 4, or 8 bytes use a single load/store
 * pair when both pointers are naturally aligned; other copies do not guarantee
 * a coherent snapshot.
 *
 * @return Number of bytes not copied (0 on success, @p size for an invalid
 *         user range).
 * @pre Current task has a valid user address space (current->mm != NULL);
 *      @p dst is valid for @p size bytes.
 */
size_t __must_check copy_from_user(void *dst, const void *src, size_t size);

/**
 * Copy @p size bytes from user pointer @p src into kernel buffer @p dst with
 * page faults disabled. Zero @p size succeeds without accessing either pointer.
 * Does not zero @p dst on failure.
 *
 * @return Number of bytes not copied (0 on success, @p size for an invalid
 *         user range).
 * @pre Current task has a valid user address space (current->mm != NULL);
 *      @p dst is valid for @p size bytes.
 */
size_t __must_check copy_from_user_nofault(void *dst, const void *src,
                                           size_t size);

/**
 * Copy @p size bytes from kernel buffer @p src into user pointer @p dst.
 * Zero @p size succeeds without accessing either pointer. Copies of 1, 2, 4, or
 * 8 bytes use a single load/store pair when both pointers are naturally aligned;
 * other copies do not guarantee a coherent snapshot.
 *
 * @return Number of bytes not copied (0 on success, @p size for an invalid
 *         user range).
 * @pre Current task has a valid user address space (current->mm != NULL);
 *      @p src is valid for @p size bytes.
 */
size_t __must_check copy_to_user(void *dst, const void *src, size_t size);

/**
 * Copy a NUL-terminated string from user pointer @p src into kernel buffer
 * @p dst. At most @p count bytes are written, including the terminating NUL.
 *
 * @return String length excluding the NUL on success, @p count if no NUL was
 *         found within @p count bytes, or -EFAULT if user memory cannot be read.
 * @pre Current task has a valid user address space (current->mm != NULL);
 *      @p dst is valid for @p count bytes.
 */
ssize_t __must_check strncpy_from_user(char *dst, const char *src,
                                       size_t count);

#endif /* _NUVIX_UACCESS_H */

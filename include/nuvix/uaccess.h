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

    IFDEF(CONFIG_DEBUG_CONTEXT,
          Assert(count < __INT_MAX__, "pagefault_disabled overflow\n"));
    WRITE_ONCE(current->pagefault_disabled, count + 1);
    barrier();
}

static __always_inline void pagefault_enable(void)
{
    int count;

    barrier();
    count = READ_ONCE(current->pagefault_disabled);
    IFDEF(CONFIG_DEBUG_CONTEXT,
          Assert(count > 0, "pagefault_disabled underflow\n"));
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

/* Range check only; mapping and permissions are checked by the actual access. */
static inline bool access_ok(const void *addr, size_t size)
{
    uintptr_t start = (uintptr_t)addr;

    return start >= UVADDR_START && start < UVADDR_END &&
           size <= UVADDR_END - start;
}

/*
 * Copy in the current user task's address space; kernel buffers must be valid
 * for size bytes. Return the number of bytes not copied, including size for an
 * invalid user range or a kernel task. Zero size succeeds without accessing
 * either pointer. copy_from_user zeroes the destination
 * when rejecting the copy. Copies of exactly 1, 2, 4 or 8 bytes use one
 * load/store pair when both pointers are naturally aligned to that size.
 * Other copies do not guarantee a coherent snapshot.
 */
size_t __must_check copy_from_user(void *dst, const void *src, size_t size);
size_t __must_check copy_from_user_nofault(void *dst, const void *src,
                                           size_t size);
size_t __must_check copy_to_user(void *dst, const void *src, size_t size);

/*
 * Copy a NUL-terminated string from the current user task into a kernel
 * buffer. At most count bytes are written, including the terminating NUL.
 * Return the string length excluding the NUL on success, -EFAULT if user
 * memory cannot be read, or count if no NUL was found within count bytes.
 */
ssize_t __must_check strncpy_from_user(char *dst, const char *src,
                                       size_t count);

#endif /* _NUVIX_UACCESS_H */

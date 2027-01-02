#include <nuvix/syscall.h>
#include <nuvix/errno.h>
#include <nuvix/uaccess.h>
#include <nuvix/layout.h>
#include <nuvix/string.h>
#include <nuvix/sys.h>
#include <nuvix/time.h>
#include <nuvix/vmstat.h>
#include <nuvix/version.h>
#include <asm/sys.h>
#include "internal.h"

DEFINE_SYSCALL(uname, struct utsname *, name)
{
    if (copy_to_user(name, &nuvix_utsname, sizeof(nuvix_utsname)))
        return -EFAULT;
    return 0;
}

DEFINE_SYSCALL(sysinfo, struct sysinfo *, uinfo)
{
    struct sysinfo info;
    struct timespec64 ts;
    struct vm_meminfo mem;

    memset(&info, 0, sizeof(info));
    time_get_monotonic(&ts);
    info.uptime = ts.tv_sec + (ts.tv_nsec != 0);
    info.procs = atomic_read(&nr_threads);
    vmstat_meminfo(&mem);
    info.totalram = mem.total * PAGE_SIZE;
    info.freeram = mem.free * PAGE_SIZE;
    info.sharedram = mem.shared * PAGE_SIZE;
    info.bufferram = mem.buffers * PAGE_SIZE;
    info.mem_unit = 1;

    if (copy_to_user(uinfo, &info, sizeof(info)))
        return -EFAULT;
    return 0;
}

DEFINE_SYSCALL(getegid)
{
    return 0;
}

DEFINE_SYSCALL(geteuid)
{
    return 0;
}

DEFINE_SYSCALL(getuid)
{
    return 0;
}

DEFINE_SYSCALL(getgid)
{
    return 0;
}

DEFINE_SYSCALL(getresuid, uint32_t *, ruid, uint32_t *, euid, uint32_t *, suid)
{
    const uint32_t root = 0;

    if (copy_to_user(ruid, &root, sizeof(root)) ||
        copy_to_user(euid, &root, sizeof(root)) ||
        copy_to_user(suid, &root, sizeof(root)))
        return -EFAULT;
    return 0;
}

DEFINE_SYSCALL(getresgid, uint32_t *, rgid, uint32_t *, egid, uint32_t *, sgid)
{
    const uint32_t root = 0;

    if (copy_to_user(rgid, &root, sizeof(root)) ||
        copy_to_user(egid, &root, sizeof(root)) ||
        copy_to_user(sgid, &root, sizeof(root)))
        return -EFAULT;
    return 0;
}

DEFINE_SYSCALL(setuid)
{
    return 0;
}

DEFINE_SYSCALL(setgid)
{
    return 0;
}

DEFINE_SYSCALL(setreuid)
{
    return 0;
}

DEFINE_SYSCALL(setregid)
{
    return 0;
}

DEFINE_SYSCALL(setresuid)
{
    return 0;
}

DEFINE_SYSCALL(setresgid)
{
    return 0;
}

DEFINE_SYSCALL(getgroups, int, size, uint32_t *, list)
{
    const uint32_t root = 0;

    if (size < 0)
        return -EINVAL;
    if (size && copy_to_user(list, &root, sizeof(root)))
        return -EFAULT;
    return 1;
}

DEFINE_SYSCALL(setgroups)
{
    return 0;
}

DEFINE_SYSCALL(reboot, unsigned int, magic1, unsigned int, magic2,
               unsigned int, cmd)
{
    if (magic1 != LINUX_REBOOT_MAGIC1 ||
        (magic2 != LINUX_REBOOT_MAGIC2 && magic2 != LINUX_REBOOT_MAGIC2A &&
         magic2 != LINUX_REBOOT_MAGIC2B && magic2 != LINUX_REBOOT_MAGIC2C))
        return -EINVAL;

    switch (cmd) {
    case LINUX_REBOOT_CMD_RESTART:
        return arch_reboot();
    case LINUX_REBOOT_CMD_HALT:
    case LINUX_REBOOT_CMD_POWER_OFF:
        return arch_poweroff();
    default:
        return -EINVAL;
    }
}

#include <nuvix/syscall.h>
#include <nuvix/errno.h>
#include <nuvix/uaccess.h>
#include <nuvix/sys.h>
#include <asm/sys.h>

DEFINE_SYSCALL(uname, struct utsname *, name)
{
    static const struct utsname info = {
        .sysname = "Nuvix",
        .nodename = "nuvix",
        .release = "0.0.0",
        .version = "development",
        .machine = UTS_MACHINE,
        .domainname = "(none)",
    };

    if (copy_to_user(name, &info, sizeof(info)))
        return -EFAULT;
    return 0;
}

DEFINE_SYSCALL(umask)
{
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

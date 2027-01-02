#include <nuvix/assert.h>
#include <nuvix/procfs.h>
#include <nuvix/version.h>
#include <asm/sys.h>
#include <generated/version.h>

#define UTS_SYSNAME "Nuvix"
#define UTS_RELEASE NUVIX_VERSION CONFIG_LOCALVERSION
#define UTS_VERSION "development" IFDEF(CONFIG_SMP, " SMP")

static_assert(sizeof(UTS_RELEASE) <= sizeof(nuvix_utsname.release),
              "kernel release exceeds 64 bytes");
static_assert(sizeof(CONFIG_HOSTNAME) <= sizeof(nuvix_utsname.nodename),
              "default hostname exceeds 64 bytes");

const struct utsname nuvix_utsname = {
    .sysname = UTS_SYSNAME,
    .nodename = CONFIG_HOSTNAME,
    .release = UTS_RELEASE,
    .version = UTS_VERSION,
    .machine = UTS_MACHINE,
    .domainname = "(none)",
};

const char nuvix_banner[] =
    UTS_SYSNAME " version " UTS_RELEASE " (" NUVIX_COMPILER ") " UTS_VERSION;

#ifdef CONFIG_PROC_FS
static int version_show(struct procfs_buf *buf, void *data)
{
    procfs_puts(buf, data);
    procfs_putc(buf, '\n');
    return 0;
}

PROCFS_FILE_DATA("version", 0444, version_show, (void *)nuvix_banner);
PROCFS_FILE_DATA("sys/kernel/ostype", 0444, version_show, UTS_SYSNAME);
PROCFS_FILE_DATA("sys/kernel/osrelease", 0444, version_show, UTS_RELEASE);
PROCFS_FILE_DATA("sys/kernel/version", 0444, version_show, UTS_VERSION);
PROCFS_FILE_DATA("sys/kernel/hostname", 0444, version_show, CONFIG_HOSTNAME);

#endif

#include <nuvix/cmdline.h>
#include <nuvix/procfs.h>
#include <nuvix/module.h>

static int cmdline_show(struct procfs_buf *buf, void *data)
{
    (void)data;
    procfs_printf(buf, "%s\n", cmdline_raw());
    return 0;
}

PROC_FILE_INIT(cmdline, 0444, cmdline_show);

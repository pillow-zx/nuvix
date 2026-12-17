#include <nuvix/procfs.h>
#include <nuvix/module.h>

static int cmdline_show(struct procfs_buf *buf, void *data)
{
    (void)buf;
    (void)data;
    return 0;
}

PROC_FILE_INIT(cmdline, 0444, cmdline_show);

#include <nuvix/cmdline.h>
#include <nuvix/console.h>
#include <nuvix/errno.h>
#include <nuvix/printk.h>
#include <nuvix/string.h>
#include "internal.h"

static struct {
    char name[32];
    struct console *active;
} console = {
    .active = &early_console,
};

int console_init(void)
{
    int ret = cmdline_get("console", console.name, sizeof(console.name));

    if (ret)
        return ret;
    return console.name[0] ? 0 : -EINVAL;
}

void console_register(struct console *con)
{
    if (strcmp(console.name, con->name))
        return;
    console.active = con;
    pr_info("console: switched from %s to %s\n", early_console.name, con->name);
}

struct tty *console_tty(void)
{
    if (!console.active->tty)
        pr_err("console: device %s not found\n", console.name);
    return console.active->tty;
}

void console_write(const char *buf, size_t len)
{
    struct console *con = console.active;

    con->write(con, buf, len);
}

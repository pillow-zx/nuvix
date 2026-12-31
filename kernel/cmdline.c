#include <nuvix/cmdline.h>
#include <nuvix/dtb.h>
#include <nuvix/errno.h>
#include <nuvix/string.h>
#include "internal.h"

static struct {
    const char *raw;
    size_t len;
} cmdline;

int cmdline_init(void)
{
    int ret = dtb_get_string("/chosen", "bootargs", &cmdline.raw);

    if (ret == -ENOENT)
        cmdline.raw = "";
    else if (ret)
        return ret;
    cmdline.len = strlen(cmdline.raw);
    return 0;
}

const char *cmdline_raw(void)
{
    return cmdline.raw;
}

static bool cmdline_space(char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r');
}

static const char *cmdline_find(const char *name, size_t *len)
{
    const char *p = cmdline.raw + cmdline.len;
    size_t n = strlen(name);

    while (p > cmdline.raw) {
        const char *end;

        while (p > cmdline.raw && cmdline_space(p[-1]))
            p--;
        end = p;
        while (p > cmdline.raw && !cmdline_space(p[-1]))
            p--;
        size_t size = end - p;

        if (size >= n && (size == n || p[n] == '=') && !memcmp(p, name, n)) {
            *len = size - n;
            return p + n;
        }
    }
    return NULL;
}

bool cmdline_has(const char *name)
{
    size_t len;

    return cmdline_find(name, &len) != NULL;
}

int cmdline_get(const char *name, char *buf, size_t size)
{
    size_t len;
    const char *suffix = cmdline_find(name, &len);

    if (!suffix)
        return -ENOENT;
    if (!len)
        return -EINVAL;
    if (len > size)
        return -ENOSPC;
    memcpy(buf, suffix + 1, len - 1);
    buf[len - 1] = '\0';
    return 0;
}

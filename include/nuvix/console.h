#ifndef _NUVIX_CONSOLE_H
#define _NUVIX_CONSOLE_H

#include <nuvix/ctypes.h>

struct tty;

struct console {
    const char *name;
    void (*write)(struct console *con, const char *buf, size_t len);
    struct tty *tty;
};

extern struct console early_console;

int console_init(void);
void console_register(struct console *con);
void console_write(const char *buf, size_t len);
struct tty *console_tty(void);

#endif

#include <nuvix/console.h>
#include <asm/riscv/sbi.h>

static void early_write(struct console *con, const char *buf, size_t len)
{
    (void)con;
    for (size_t i = 0; i < len; i++)
        sbi_putchar(buf[i]);
}

struct console early_console = {
    .name = "SBI DBCN",
    .write = early_write,
};

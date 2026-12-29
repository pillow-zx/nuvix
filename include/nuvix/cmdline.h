#ifndef _NUVIX_CMDLINE_H
#define _NUVIX_CMDLINE_H

#include <nuvix/ctypes.h>

int cmdline_init(void);

const char *cmdline_raw(void);

bool cmdline_has(const char *name);

int cmdline_get(const char *name, char *buf, size_t size);

#endif

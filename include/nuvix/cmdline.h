#ifndef _NUVIX_CMDLINE_H
#define _NUVIX_CMDLINE_H

#include <nuvix/ctypes.h>

const char *cmdline_raw(void);

bool cmdline_has(const char *name);

int cmdline_get(const char *name, char *buf, size_t size);

#endif

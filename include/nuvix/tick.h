#ifndef _NUVIX_TICK_H
#define _NUVIX_TICK_H

long tick_cpu_init(void);
void tick_reprogram(void);
void tick_handle(void);

#endif /* _NUVIX_TICK_H */

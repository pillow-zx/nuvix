#ifndef _NUVIX_TICK_H
#define _NUVIX_TICK_H

/**
 * Handle a local hardware timer interrupt: expire due timers, run the
 * scheduler tick, and program the next hardware deadline.
 *
 * @pre Hard IRQ context with local IRQs disabled.
 */
void tick_handle(void);

#endif /* _NUVIX_TICK_H */

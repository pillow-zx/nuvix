#ifndef _NUVIX_TICK_H
#define _NUVIX_TICK_H

/**
 * Program the local CPU's hardware timer for the earliest pending timer or
 * scheduler deadline during CPU bring-up.
 *
 * @return 0 on success, or a negative error code.
 * @pre Local IRQs disabled.
 */
long tick_cpu_init(void);

/**
 * Recompute the local CPU's earliest deadline across timers and the scheduler
 * and reprogram the hardware comparator if it changed.
 */
void tick_reprogram(void);

/**
 * Handle a local hardware timer interrupt: expire due timers, run the
 * scheduler tick, and program the next hardware deadline.
 *
 * @pre Hard IRQ context with local IRQs disabled.
 */
void tick_handle(void);

#endif /* _NUVIX_TICK_H */

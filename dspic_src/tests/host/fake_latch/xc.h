/* Host stand-in for <xc.h> with a T2/T3 that keeps counting, for
 * test_epoch_late. As on the chip, reading TMR2 latches TMR3 into TMR3HLD,
 * and time goes by between one register access and the next, so code that
 * reads the two halves in the wrong order, or not through the latch, gets
 * a wrong count. Everything else is fake_xc's plain variables. */
#ifndef FAKE_LATCH_XC_H
#define FAKE_LATCH_XC_H
#include "../fake_xc/xc.h"

volatile uint16_t *sim_tmr2(void);
volatile uint16_t *sim_tmr3(void);
volatile uint16_t *sim_tmr3hld(void);

#define TMR2    (*sim_tmr2())
#define TMR3    (*sim_tmr3())
#define TMR3HLD (*sim_tmr3hld())

#endif

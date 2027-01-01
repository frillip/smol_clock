/*
 * Host test of a late T3 interrupt (restart_scheduler(), timing/epoch_timer.c):
 * up to 1 ms late changes nothing, later is counted in handler_late however
 * late it is, the slots start again from 0 and the measurement still runs.
 * T2/T3 counts on while it is read (fake_latch/xc.h).
 */
#include <stdbool.h>
#include <stdio.h>

#include <xc.h>
#include "../../timing/epoch_timer.h"

void _T3Interrupt(void);
void _T4Interrupt(void);

static int failures, checks;
#define CHECK(cond)                                                              \
    do                                                                           \
    {                                                                            \
        checks++;                                                                \
        if (!(cond))                                                             \
        {                                                                        \
            failures++;                                                          \
            printf("  FAIL line %d, %lu ticks late: %s\n", __LINE__,             \
                   (unsigned long)late_ticks, #cond);                            \
        }                                                                        \
    } while (0)

#define TICKS_PER_ACCESS 2UL

static uint32_t late_ticks;  // the case being run
static uint32_t count;       // T3:T2, cycles since the period match
static volatile uint16_t latch, low, high;

volatile uint16_t *sim_tmr2(void)
{
    low = (uint16_t)count;
    latch = (uint16_t)(count >> 16);
    count += TICKS_PER_ACCESS;
    return &low;
}


volatile uint16_t *sim_tmr3(void)
{
    high = (uint16_t)(count >> 16);
    count += TICKS_PER_ACCESS;
    return &high;
}


volatile uint16_t *sim_tmr3hld(void)
{
    count += TICKS_PER_ACCESS;
    return &latch;
}


// An epoch whose interrupt runs this late. The latch holds what slot 700 of
// the second before would have left there (epoch_timer_resume()).
static uint32_t epoch_late(uint32_t ticks)
{
    EpochTimerSample before;
    EpochTimerSample after;

    epoch_timer_sample(&before); // clears the measurement flag
    late_ticks = ticks;
    count = ticks;
    latch = (uint16_t)((700UL * EPOCH_SLOT_TICKS) >> 16);
    TMR4 = (uint16_t)(ticks % EPOCH_SLOT_TICKS); // it wrapped at the epoch
    IFS1bits.T4IF = ticks >= EPOCH_SLOT_TICKS;
    IFS0bits.T3IF = 1;
    _T3Interrupt();
    epoch_timer_sample(&after);
    CHECK(after.sequence == before.sequence + 1U);
    CHECK(IFS0bits.T3IF == 0 && epoch_timer_slot() == 0U);
    return after.handler_late - before.handler_late;
}


int main(void)
{
    static const uint32_t in_time[] = {0UL, 10UL, 20000UL, EPOCH_SLOT_TICKS - 10UL};
    // 1 ms, either side of TMR2's wraps (1.638 ms, 3.277 ms), a page erase.
    static const uint32_t too_late[] = {EPOCH_SLOT_TICKS, 65534UL,  65535UL,   65536UL, 70000UL,
                                        131071UL,         131072UL, 1000000UL, 1200000UL};
    unsigned index;

    epoch_timer_init();
    (void)epoch_late(10UL);
    for (index = 0; index < sizeof in_time / sizeof in_time[0]; index++)
    {
        CHECK(epoch_late(in_time[index]) == 0U);
        // Slot 1 is 1 ms after the epoch, to the few ticks the reads took.
        CHECK(TMR4 >= in_time[index] && TMR4 <= in_time[index] + 2UL * TICKS_PER_ACCESS);
    }
    for (index = 0; index < sizeof too_late / sizeof too_late[0]; index++)
    {
        CHECK(epoch_late(too_late[index]) == 1U);
        CHECK(TMR4 == EPOCH_SLOT_TICKS - 1UL); // slot 1 at once
        CHECK(!epoch_timer_measure_due());
        _T4Interrupt();
        CHECK(epoch_timer_slot() == EPOCH_MEASURE_SLOT && epoch_timer_measure_due());
    }
    // The next epoch on time: back to normal, nothing more counted.
    CHECK(epoch_late(10UL) == 0U);
    CHECK(TMR4 >= 10U && TMR4 <= 10U + 2UL * TICKS_PER_ACCESS);

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

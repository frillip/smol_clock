#ifndef CRITICAL_H
#define CRITICAL_H

#include <xc.h>

/*
 * ISR: a section the interrupts cannot split. DISI holds off priorities 1-6
 * (ours are 1-4, timing_config.h and the drivers' headers) for up to 0x3FFF
 * cycles, 410 us at 40 MIPS: far longer than any section here takes.
 *
 * The compiler barriers keep every memory access inside the section,
 * volatile or not, whatever the optimisation level. Without them only the
 * order of volatile accesses around the DISI instruction is promised, by
 * how XC16 treats its builtin rather than by the C standard. Checked in the
 * -O1 build of 0.5.4: the accesses stay inside either way.
 */
#define CRITICAL_ENTER()                   \
    do                                     \
    {                                      \
        __builtin_disi(0x3FFF);            \
        __asm__ volatile("" ::: "memory"); \
    } while (0)

#define CRITICAL_EXIT()                    \
    do                                     \
    {                                      \
        __asm__ volatile("" ::: "memory"); \
        __builtin_disi(0);                 \
    } while (0)

#endif

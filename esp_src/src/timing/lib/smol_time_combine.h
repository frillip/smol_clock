/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phil Martin
 *
 * SmolTime: one time and one frequency from the servers that agree. Which of them agree, and which one is
 * followed, is decided elsewhere and handed in.
 *
 * No allocation, no I/O, no globals. Call it from one task, or lock around it.
 */
#ifndef SMOL_TIME_COMBINE_H
#define SMOL_TIME_COMBINE_H

#include <stdbool.h>
#include <stdint.h>

#include "smol_time_line.h"

#ifdef __cplusplus
extern "C" {
#endif

// Specification, section 1: one to five servers. The limits in the .c file are worked out for up to five.
#define SMOL_TIME_COMBINE_SLOTS 5


// Remembers who is in, so that a server near a limit does not come and go. Treat the contents as private.
typedef struct
{
    bool in[SMOL_TIME_COMBINE_SLOTS];
} SmolTimeCombine;


// A server keeps its slot for as long as it is polled.
typedef struct
{
    const SmolTimeLine *lines[SMOL_TIME_COMBINE_SLOTS]; // NULL for an empty slot
    bool    agrees[SMOL_TIME_COMBINE_SLOTS];            // its interval is with the majority's
    int     followed;                                   // the slot of the one followed
    bool    majority;                                   // more than half agree
    int64_t local_us;                                   // the time the answer is for
} SmolTimeCombineInput;


typedef struct
{
    int64_t  offset_us;           // UTC - local at local_us
    double   frequency_ppb;       // + = local slow
    double   frequency_bound_ppb; // as smol_time_line_frequency_bound_ppb: the crystal's movement is NOT in it
    unsigned used;                // bit n is set if slot n is in the answer
} SmolTimeCombineResult;


// Nobody is in.
void smol_time_combine_reset(SmolTimeCombine *combine);

// Forgets one slot. Call it when the server there is replaced.
void smol_time_combine_forget(SmolTimeCombine *combine, int slot);

/*
 * Combines the servers that agree, are settled, and are not far worse than the best: the followed one too may be
 * left out. The followed one alone when there is no majority, or when none is settled. False, and a result of zeros, if the followed slot is empty.
 *
 * Poll near servers at the same interval. On a moving crystal one polled much less often lags by more than its
 * scatter shows, and counts for too much: results/sim-combine.txt, table 4.
 *
 * The followed server's distance does not belong to this offset. One that does is that distance plus the
 * difference between the two offsets.
 */
bool smol_time_combine_update(SmolTimeCombine *combine, const SmolTimeCombineInput *input, SmolTimeCombineResult *result);

#ifdef __cplusplus
}
#endif

#endif

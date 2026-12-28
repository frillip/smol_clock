/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phil Martin
 *
 * SmolTime: how often to poll a server. Less often while its line predicts well, more often when it does not.
 *
 * No allocation, no I/O, no globals. Call it from one task, or lock around it.
 */
#ifndef SMOL_TIME_POLL_H
#define SMOL_TIME_POLL_H

#include <stdint.h>

#include "smol_time_line.h"

#ifdef __cplusplus
extern "C" {
#endif


// One for each server. Treat the contents as private.
typedef struct
{
    uint32_t shortest_s;
    uint32_t longest_s;
    uint32_t interval_s;
    int      here;     // samples judged at this interval, counting no further than is needed
    int      missed;   // of those, how many in a row missed the prediction
    int      calm;     // and how many in a row did not, with the line good enough to lengthen
    double   quiet_us; // the server's scatter without the crystal's part, 0 when not known
} SmolTimePoll;


// Starts at the shortest. The limits are as for smol_time_poll_set_limits.
void smol_time_poll_reset(SmolTimePoll *poll, uint32_t shortest_s, uint32_t longest_s);

/*
 * May be called at any time. The interval changes at the next smol_time_poll_update, and not before. What was
 * learnt of the server is kept.
 *
 * Intervals are powers of two, so the shortest is rounded up to one and the longest down. If they cross, the
 * shortest wins: it is what a server's operator asks for, and the longest is only the clock's own wish.
 */
void smol_time_poll_set_limits(SmolTimePoll *poll, uint32_t shortest_s, uint32_t longest_s);

// Judges a new sample. Call it BEFORE smol_time_line_add, as it compares the sample with what the line
// predicted without it.
void smol_time_poll_update(SmolTimePoll *poll, const SmolTimeLine *line, const SmolTimeLineSample *sample);

// Seconds from the last poll to the next.
uint32_t smol_time_poll_interval_s(const SmolTimePoll *poll);

#ifdef __cplusplus
}
#endif

#endif

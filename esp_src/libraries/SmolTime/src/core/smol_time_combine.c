/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phil Martin
 *
 * See smol_time_combine.h. READING-GUIDE.md ties each function to its section of the primer.
 */
#include "smol_time_combine.h"

#include <math.h>
#include <string.h>

#define SLOTS SMOL_TIME_COMBINE_SLOTS

/*
 * D-4: what averaging cannot remove, as a fraction of the round trip. If one way takes a share r of the round
 * trip, the offset is wrong by (r - 1/2) of it. Pathak and others, "A Measurement Study of Internet Delay
 * Asymmetry" (PAM 2008, section 3 and figure 2b), found r from below 0.4 to above 0.6 on commercial paths, and
 * near 0.5 on academic ones. 0.6 gives 0.1. They give no percentiles, so taking it as one standard deviation is
 * a judgement. sim_combine, table 2, shows what happens when it is wrong.
 */
#ifndef COMBINE_PATH
#define COMBINE_PATH 0.1
#endif

/*
 * "Far worse than the best", as a ratio of errors k. Take one good server and m others, each k times worse.
 * With D-4's weights, and the others' errors wholly shared among themselves (one uplink) but not with the good
 * one's (on the LAN), the combined error over the good one's alone is
 *     sqrt(1 + m^2 / k^2) / (1 + m / k^2)
 * That is never above 1 for m = 1 or 2, and for m = 4 it is at most 1 while k is at most sqrt(2). So a server
 * that joins below sqrt(2) can do no harm, however much is shared, with up to five servers.
 */
#ifndef COMBINE_JOIN
#define COMBINE_JOIN 1.4142
#endif

/*
 * It leaves at a higher ratio, so as not to come and go. By simulation (sim_combine, table 3) a server near the
 * limit changes about 12 times a day with no gap, once with a limit of 2, and at most once in four days with 3.
 *
 * What the gap costs: by the formula above the harm is worst at a ratio of 2.8, with four others that share
 * everything, and is 15 % of the error there. So from 2.8 up a wider gap costs no more in the worst case. If the
 * errors are not shared, four such servers are a gain of 17 % at a ratio of 3.
 */
#ifndef COMBINE_LEAVE
#define COMBINE_LEAVE 3.0
#endif

/*
 * Two lines over different spans of a moving crystal truly have different frequencies, so their bounds alone
 * would turn away honest servers. This much more is allowed: to join, the 0.5 ppm a crystal may move in an hour
 * (specification, section 1). To leave, the 1 ppm agreed for module one's LINE_MOVEMENT_PPM, which is that
 * swing from end to end.
 */
#ifndef COMBINE_JOIN_PPB
#define COMBINE_JOIN_PPB 500.0
#endif
#ifndef COMBINE_LEAVE_PPB
#define COMBINE_LEAVE_PPB 1000.0
#endif


// D-4: the variance of a server's error, us^2. The weight is one over this. At least 1 us^2, as offsets come in
// whole microseconds.
static double combine_variance(const SmolTimeLine *line)
{
    double scatter = smol_time_line_scatter_us(line);
    double path = COMBINE_PATH * (double)smol_time_line_delay_us(line);
    return fmax(scatter * scatter + path * path, 1);
}


// Whether a server's error is near enough to the best one's, by the tighter limit if it is out and the wider one if
// it is in.
static bool combine_near_best(const SmolTimeLine *line, double best, bool in)
{
    double ratio = in ? COMBINE_LEAVE : COMBINE_JOIN;
    return combine_variance(line) <= ratio * ratio * best;
}


// Whether a server's frequency is compatible with the reference's, by the same rule.
static bool combine_same_frequency(const SmolTimeLine *line, const SmolTimeLine *reference, bool in)
{
    double apart = fabs(smol_time_line_frequency_ppb(line) - smol_time_line_frequency_ppb(reference));
    double allowed = smol_time_line_frequency_bound_ppb(line) + smol_time_line_frequency_bound_ppb(reference)
                     + (in ? COMBINE_LEAVE_PPB : COMBINE_JOIN_PPB);
    return apart <= allowed;
}


void smol_time_combine_reset(SmolTimeCombine *combine)
{
    memset(combine, 0, sizeof *combine);
}


void smol_time_combine_forget(SmolTimeCombine *combine, int slot)
{
    if (slot >= 0 && slot < SLOTS)
    {
        combine->in[slot] = false;
    }
}


bool smol_time_combine_update(SmolTimeCombine *combine, const SmolTimeCombineInput *input, SmolTimeCombineResult *result)
{
    bool usable[SLOTS];
    double best = INFINITY, total = 0, offset = 0;
    const SmolTimeLine *followed, *reference = NULL;
    int64_t base;
    memset(result, 0, sizeof *result);
    if (input->followed < 0 || input->followed >= SLOTS || input->lines[input->followed] == NULL)
    {
        return false;
    }
    followed = input->lines[input->followed];
    base = smol_time_line_offset_at(followed, input->local_us);
    for (int i = 0; i < SLOTS; i++)
    {
        const SmolTimeLine *line = input->lines[i];
        usable[i] = line != NULL && (input->agrees[i] || i == input->followed)
                    && smol_time_line_settled(line, input->local_us);
        if (usable[i] && combine_variance(line) < best)
        {
            best = combine_variance(line);
            reference = line;
        }
    }
    /*
     * Frequencies are held against the followed server's, unless it is itself far worse than the best. When a
     * server's clock is set, its line is nonsense for some minutes, and if it is the followed one it would shut out
     * every good server. Then the best one is the reference.
     */
    if (usable[input->followed] && combine_near_best(followed, best, combine->in[input->followed]))
    {
        reference = followed;
    }
    // Who is in is kept up to date even without a majority, so that losing it for a poll changes nothing after.
    for (int i = 0; i < SLOTS; i++)
    {
        const SmolTimeLine *line = input->lines[i];
        combine->in[i] = usable[i] && combine_near_best(line, best, combine->in[i])
                         && combine_same_frequency(line, reference, combine->in[i]);
        if (combine->in[i] && input->majority)
        {
            double weight = 1 / combine_variance(line);
            total += weight;
            offset += weight * (double)(smol_time_line_offset_at(line, input->local_us) - base);
            result->frequency_ppb += weight * smol_time_line_frequency_ppb(line);
            result->frequency_bound_ppb += weight * smol_time_line_frequency_bound_ppb(line);
            result->used |= 1u << i;
        }
    }
    if (result->used == 0)
    {
        result->offset_us = base;
        result->frequency_ppb = smol_time_line_frequency_ppb(followed);
        result->frequency_bound_ppb = smol_time_line_frequency_bound_ppb(followed);
        result->used = 1u << input->followed;
        return true;
    }
    /*
     * The bound is the average of the bounds, by the same weights. If every server's frequency is within its
     * own bound, the average is within this one, however their errors are related. Dividing by the square root
     * of their number would claim that nothing is shared, and the crystal and the uplink are.
     */
    result->offset_us = base + (int64_t)llround(offset / total);
    result->frequency_ppb /= total;
    result->frequency_bound_ppb /= total;
    return true;
}

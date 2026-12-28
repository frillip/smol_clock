/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phil Martin
 *
 * See smol_time_poll.h. READING-GUIDE.md ties each function to its section of the primer.
 */
#include "smol_time_poll.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>

/*
 * D-6: "more than their expected error", as a multiple c of it. Not 1, because a sample held up one way by e is out
 * by e / 2, which is all of its expected error, so any noise at all would tip it over half the time.
 *
 * With h = e / 2, noise of standard deviation s has to be over c sqrt(h^2 + s^2) - h to make it miss. The hold-up
 * for which that is easiest makes it s sqrt(c^2 - 1). For normal noise, on one side, the chance at c = 1.5 is
 * 13.2 %. A fast sample misses, on either side, 13.4 % of the time. So at 1.5 no hold-up, of any size, makes a
 * miss more likely than none. Below it one can, and above it the rule is only slower.
 */
#ifndef POLL_FACTOR
#define POLL_FACTOR 1.5
#endif

/*
 * D-6: "several in a row". For normal noise a sample misses with a chance of p = 0.13, and if misses were
 * independent the wait for n in a row would be (1 - p^n) / (p^n (1 - p)) samples: 63 for two, 479 for three and
 * 3600 for four. A day at 512 s has 169. So two in a row would come by chance three times a day, three in three
 * days, and four in three weeks.
 *
 * sim_poll, table 4, has it as measured, with p from 0.01 to 0.11 on a steady crystal: for two, three and four in a
 * row, 0.33, 0.02 and 0 false alarms a day on a quiet path, and 2.3, 0.4 and 0.1 on a noisy one. Each one more
 * waits another poll, up to 8.5 minutes, while the crystal moves: 140, 174 and 220 us RMS on the quiet path. Three
 * is where false alarms stop mattering, and a false alarm costs only about ten polls.
 */
#ifndef POLL_MISSES
#define POLL_MISSES 3
#endif

/*
 * How many in a row must predict well before the interval is doubled. The test for lengthening, an expected
 * error at twice the interval below one sample's scatter, is first passed by a line of 8 equal samples:
 *     1/n + 12 (2 + (n - 1)/2)^2 / (n (n^2 - 1))  =  1.04 at n = 7, 0.85 at n = 8
 * So 8 is the fewest samples taken at this interval that could pass it by themselves, without those from before.
 *
 * It also keeps the interval from swinging. On a LAN server and a crystal that swings hard, 30 to 60 % of samples
 * miss at 256 s and more, and 8 in a row without one take over 50 samples to come. On a steady crystal, with 1 to
 * 11 %, they take 8 to 14.
 */
#ifndef POLL_CALM
#define POLL_CALM 8
#endif

/*
 * How many samples at the shortest interval before the scatter there is believed over a smaller one from
 * before. The scatter is a median over the 46 misses of 48 samples, and a median follows the majority: 24.
 */
#ifndef POLL_FRESH
#define POLL_FRESH 24
#endif


// The largest power of two that is not above. At least 1.
static uint32_t poll_power_below(uint32_t seconds)
{
    uint32_t power = 1;
    while (power <= seconds / 2)
    {
        power *= 2;
    }
    return power;
}


static void poll_change(SmolTimePoll *poll, uint32_t interval_s)
{
    poll->interval_s = interval_s;
    poll->here = 0;
    poll->missed = 0;
    poll->calm = 0;
}


/*
 * The server's scatter, without what a moving crystal adds. The line cannot tell the two apart, and what the
 * crystal adds grows with the square of the interval. Judged by the scatter of the moment, a prediction that has
 * gone wrong at a long interval would look no worse than it should.
 *
 * But the server's own scatter does not depend on the interval. So the smallest seen is kept, and it is only
 * allowed to rise at the shortest interval, where the crystal adds the least. If a server truly gets noisier while
 * polled seldom, the interval falls to the shortest, the scatter is learnt again, and it rises again.
 */
static double poll_quiet(SmolTimePoll *poll, double scatter)
{
    bool believed = poll->interval_s == poll->shortest_s && poll->here >= POLL_FRESH;
    if (poll->quiet_us <= 0 || scatter < poll->quiet_us || believed)
    {
        poll->quiet_us = scatter;
    }
    return poll->quiet_us;
}


/*
 * Whether a sample misses the prediction. Three variances make up its expected error: the line's at that time, one
 * sample's scatter, and (excess delay / 2)^2 for a slow one, which is D-2's. The first two come from sigma0, so
 * they are scaled to the quiet scatter.
 *
 * With POLL_FACTOR, a burst of slow samples misses no more often than fast ones do. The limit is when every reply is
 * slow for more than ten polls: smol_time_line_delay_us then takes it for a slower route.
 */
static bool poll_missed(SmolTimePoll *poll, const SmolTimeLine *line, const SmolTimeLineSample *sample)
{
    double scatter = smol_time_line_scatter_us(line);
    double error = smol_time_line_offset_se_us(line, sample->local_us);
    double quiet = poll_quiet(poll, scatter) / scatter;
    double held_up = fmax((double)sample->delay_us - (double)smol_time_line_delay_us(line), 0) / 2;
    double expected = sqrt(quiet * quiet * (error * error + scatter * scatter) + held_up * held_up);
    double miss = (double)(sample->offset_us - smol_time_line_offset_at(line, sample->local_us));
    return fabs(miss) > POLL_FACTOR * expected;
}


// D-6: whether the error expected at twice the interval is under one sample's scatter. The time is from the
// line's newest sample, so this asks how well the sample now in hand would have been predicted at twice the gap.
static bool poll_can_lengthen(const SmolTimePoll *poll, const SmolTimeLine *line)
{
    int64_t newest_us = line->samples[line->held - 1].local_us;
    int64_t twice_us = 2 * (int64_t)poll->interval_s * 1000000;
    return smol_time_line_offset_se_us(line, newest_us + twice_us) < smol_time_line_scatter_us(line);
}


void smol_time_poll_reset(SmolTimePoll *poll, uint32_t shortest_s, uint32_t longest_s)
{
    memset(poll, 0, sizeof *poll);
    smol_time_poll_set_limits(poll, shortest_s, longest_s);
    poll->interval_s = poll->shortest_s;
}


void smol_time_poll_set_limits(SmolTimePoll *poll, uint32_t shortest_s, uint32_t longest_s)
{
    uint32_t below = poll_power_below(shortest_s);
    poll->shortest_s = below < shortest_s && below <= UINT32_MAX / 2 ? below * 2 : below;
    poll->longest_s = poll_power_below(longest_s);
    if (poll->longest_s < poll->shortest_s)
    {
        poll->longest_s = poll->shortest_s;
    }
}


void smol_time_poll_update(SmolTimePoll *poll, const SmolTimeLine *line, const SmolTimeLineSample *sample)
{
    if (poll->interval_s < poll->shortest_s)
    {
        poll_change(poll, poll->shortest_s);
    }
    if (poll->interval_s > poll->longest_s)
    {
        poll_change(poll, poll->longest_s);
    }
    // Too few samples to predict from, or none for so long that a miss would say nothing about the interval.
    if (!smol_time_line_settled(line, sample->local_us))
    {
        poll->missed = 0;
        poll->calm = 0;
        return;
    }
    if (poll_missed(poll, line, sample))
    {
        poll->calm = 0;
        poll->missed += poll->missed < POLL_MISSES;
    }
    else
    {
        poll->missed = 0;
        poll->calm = poll_can_lengthen(poll, line) ? poll->calm + (poll->calm < POLL_CALM) : 0;
    }
    poll->here += poll->here < POLL_FRESH;
    // Straight to the shortest: the crystal is moving now, and a step at a time would need three misses for each.
    if (poll->missed >= POLL_MISSES && poll->interval_s > poll->shortest_s)
    {
        poll_change(poll, poll->shortest_s);
    }
    else if (poll->calm >= POLL_CALM && poll->interval_s < poll->longest_s)
    {
        poll_change(poll, poll->interval_s * 2);
    }
}


uint32_t smol_time_poll_interval_s(const SmolTimePoll *poll)
{
    return poll->interval_s;
}

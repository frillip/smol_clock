/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phil Martin
 *
 * Any calls in any order, with any values, on all three modules: nothing may crash, and what must always hold is
 * checked after each. The bytes given choose the calls.
 *
 *     fuzz [runs] [first]    random bytes, from a fixed start, so that a failure can be repeated
 *
 * Built with clang -fsanitize=fuzzer -DLIBFUZZER, libFuzzer chooses the bytes instead, and looks for new paths.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "smol_time_combine.h"
#include "smol_time_line.h"
#include "smol_time_poll.h"

#define SERVERS SMOL_TIME_COMBINE_SLOTS

#define HOLDS(what) ((what) ? (void)0 : broken(#what, __LINE__))


static void broken(const char *what, int at)
{
    fprintf(stderr, "BROKEN line %d: %s\n", at, what);
    abort();
}


typedef struct
{
    const uint8_t *data;
    size_t left;
} Bytes;


// The next `count` bytes as a number, and zeros when they run out.
static uint64_t take(Bytes *bytes, int count)
{
    uint64_t value = 0;
    while (count-- > 0)
    {
        value = value << 8 | (bytes->left > 0 ? *bytes->data : 0);
        bytes->data += bytes->left > 0;
        bytes->left -= bytes->left > 0;
    }
    return value;
}


static bool power_of_two(uint32_t x)
{
    return x != 0 && (x & (x - 1)) == 0;
}


static void check_line(const SmolTimeLine *line, int64_t at_us, int64_t least_hard_us)
{
    double se = smol_time_line_frequency_se_ppb(line);
    double here = smol_time_line_offset_se_us(line, at_us);
    int used = smol_time_line_samples(line);
    int64_t distance = smol_time_line_distance_us(line, at_us);
    SmolTimeLine moved = *line;
    HOLDS(used == 0 || (used >= 3 && used <= SMOL_TIME_LINE_HELD));
    HOLDS(isfinite(smol_time_line_frequency_ppb(line)));
    HOLDS(isfinite(se) && se > 0 && se <= 20000);
    HOLDS(isfinite(here) && here > 0);
    HOLDS(smol_time_line_frequency_bound_ppb(line) >= se && isfinite(smol_time_line_frequency_bound_ppb(line)));
    HOLDS(used > 0 || smol_time_line_frequency_bound_ppb(line) >= 20000);
    HOLDS(isfinite(smol_time_line_scatter_us(line)) && smol_time_line_scatter_us(line) >= 0);
    // No path can be better than half its round trip.
    HOLDS(distance >= least_hard_us || distance == SMOL_TIME_LINE_UNKNOWN_US);
    // Moving every offset moves the answer by as much, and nothing else.
    smol_time_line_shift(&moved, 123456789);
    HOLDS(smol_time_line_samples(line) == smol_time_line_samples(&moved));
    HOLDS(smol_time_line_distance_us(&moved, at_us) == distance);
    HOLDS(smol_time_line_delay_us(line) == 0 || smol_time_line_offset_at(&moved, at_us)
                                                == smol_time_line_offset_at(line, at_us) + 123456789);
}


static void check_poll(const SmolTimePoll *poll, uint32_t before, bool moved)
{
    uint32_t now = smol_time_poll_interval_s(poll);
    HOLDS(power_of_two(now));
    HOLDS(now >= poll->shortest_s && now <= poll->longest_s);
    HOLDS(moved || now == before || now == before * 2 || now == poll->shortest_s);
}


static void check_combine(const SmolTimeCombineInput *input, const SmolTimeCombineResult *result, bool good)
{
    double low = INFINITY, high = -INFINITY, bound_low = INFINITY, bound_high = 0;
    int64_t offset_low = INT64_MAX, offset_high = INT64_MIN;
    if (!good)
    {
        HOLDS(result->used == 0 && result->offset_us == 0);
        return;
    }
    HOLDS(result->used != 0 && result->used < 1u << SERVERS);
    HOLDS(input->majority || result->used == 1u << input->followed);
    for (int i = 0; i < SERVERS; i++)
    {
        if (result->used >> i & 1u)
        {
            const SmolTimeLine *line = input->lines[i];
            int64_t offset;
            HOLDS(line != NULL);
            HOLDS(input->agrees[i] || i == input->followed);
            HOLDS(smol_time_line_settled(line, input->local_us) || result->used == 1u << input->followed);
            offset = smol_time_line_offset_at(line, input->local_us);
            offset_low = offset < offset_low ? offset : offset_low;
            offset_high = offset > offset_high ? offset : offset_high;
            low = fmin(low, smol_time_line_frequency_ppb(line));
            high = fmax(high, smol_time_line_frequency_ppb(line));
            bound_low = fmin(bound_low, smol_time_line_frequency_bound_ppb(line));
            bound_high = fmax(bound_high, smol_time_line_frequency_bound_ppb(line));
        }
    }
    // An average lies among what it averages. In particular the bound claims no more than the best server's.
    // A little is allowed for rounding.
    HOLDS(result->offset_us >= offset_low - 1 - llabs(offset_low) / (INT64_C(1) << 50)
          && result->offset_us <= offset_high + 1 + llabs(offset_high) / (INT64_C(1) << 50));
    HOLDS(result->frequency_ppb >= low - 1e-9 * (1 + fabs(low)) && result->frequency_ppb <= high + 1e-9 * (1 + fabs(high)));
    HOLDS(result->frequency_bound_ppb >= bound_low * (1 - 1e-9) && result->frequency_bound_ppb <= bound_high * (1 + 1e-9));
}


int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);


int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    Bytes bytes = {data, size};
    SmolTimeLine lines[SERVERS];
    SmolTimePoll polls[SERVERS];
    SmolTimeCombine combine;
    bool moved[SERVERS] = {false};
    int64_t hard_us[SERVERS], now_us = (int64_t)take(&bytes, 5), base = (int64_t)(take(&bytes, 1) % 3) * 900000000000000;
    // Resets must work on memory that was never set.
    memset(lines, 0xA5, sizeof lines);
    memset(polls, 0xA5, sizeof polls);
    memset(&combine, 0xA5, sizeof combine);
    smol_time_combine_reset(&combine);
    for (int i = 0; i < SERVERS; i++)
    {
        smol_time_line_reset(&lines[i]);
        smol_time_poll_reset(&polls[i], 128, 512);
        hard_us[i] = INT64_MAX; // the least that any sample since the reset guarantees
    }
    while (bytes.left > 0)
    {
        int what = (int)take(&bytes, 1), i = what % SERVERS;
        uint32_t before = smol_time_poll_interval_s(&polls[i]);
        switch (what / SERVERS % 16)
        {
        case 0:
            smol_time_line_reset(&lines[i]);
            smol_time_combine_forget(&combine, i);
            hard_us[i] = INT64_MAX;
            break;
        case 1:
            smol_time_line_shift(&lines[i], (int64_t)take(&bytes, 6) - (INT64_C(1) << 47));
            break;
        case 2:
            smol_time_line_set_least_span(&lines[i], (uint32_t)take(&bytes, what & 128 ? 4 : 2));
            break;
        case 3:
            smol_time_poll_set_limits(&polls[i], (uint32_t)take(&bytes, 2), (uint32_t)take(&bytes, what & 128 ? 4 : 2));
            HOLDS(smol_time_poll_interval_s(&polls[i]) == before); // not before the next decision
            moved[i] = true;
            break;
        case 4:
        case 5:
        {
            SmolTimeCombineInput input;
            SmolTimeCombineResult result;
            unsigned who = (unsigned)take(&bytes, 1);
            memset(&input, 0, sizeof input);
            for (int k = 0; k < SERVERS; k++)
            {
                input.lines[k] = who >> k & 1u ? &lines[k] : NULL;
                input.agrees[k] = (what >> 3 & 1) || (who + (unsigned)k) % 3;
            }
            input.followed = (int)(who >> 5) - 1;
            input.majority = take(&bytes, 1) % 8 != 0;
            input.local_us = now_us + (int64_t)take(&bytes, 4);
            memset(&result, 0xA5, sizeof result);
            check_combine(&input, &result, smol_time_combine_update(&combine, &input, &result));
            break;
        }
        default:
        {
            // A poll. Usually a plausible one, on a crystal of its own; now and then anything at all.
            SmolTimeLineSample s;
            bool wild = what >= 240;
            now_us += wild ? (int64_t)take(&bytes, 5) : (int64_t)(1 + take(&bytes, 1)) * 4000000;
            s.local_us = wild && what & 1 ? (int64_t)take(&bytes, 5) : now_us;
            s.delay_us = (uint32_t)take(&bytes, wild ? 4 : 2);
            s.offset_us = base + (wild ? (int64_t)take(&bytes, 6) - (INT64_C(1) << 47) : s.local_us / 300000 + (int64_t)take(&bytes, 1) * 8);
            s.server_error_us = (uint32_t)take(&bytes, wild ? 4 : 1);
            smol_time_poll_update(&polls[i], &lines[i], &s);
            check_poll(&polls[i], before, moved[i]);
            moved[i] = false;
            smol_time_line_add(&lines[i], &s);
            if ((int64_t)s.delay_us / 2 + s.server_error_us < hard_us[i])
            {
                hard_us[i] = (int64_t)s.delay_us / 2 + s.server_error_us;
            }
            break;
        }
        }
        check_line(&lines[i], now_us, hard_us[i]);
        check_line(&lines[i], now_us + (int64_t)take(&bytes, 3) * 1000, hard_us[i]);
    }
    return 0;
}


#ifndef LIBFUZZER
#ifndef FUZZ_RUNS
#define FUZZ_RUNS 20000 // for a target with no command line
#endif


// SplitMix64 (Steele, Lea and Flood, 2014).
static uint64_t scramble(uint64_t *state)
{
    uint64_t z = (*state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}


int main(int argc, char **argv)
{
    static uint8_t data[4096];
    uint64_t runs = argc > 1 ? strtoull(argv[1], NULL, 10) : FUZZ_RUNS, first = argc > 2 ? strtoull(argv[2], NULL, 10) : 1;
    for (uint64_t run = first; run < first + runs; run++)
    {
        uint64_t state = run;
        size_t size = (size_t)(scramble(&state) % sizeof data);
        for (size_t i = 0; i < size; i++)
        {
            data[i] = (uint8_t)scramble(&state);
        }
        LLVMFuzzerTestOneInput(data, size);
    }
    printf("fuzz: %llu runs from %llu, nothing broken\n", (unsigned long long)runs, (unsigned long long)first);
    return 0;
}
#endif

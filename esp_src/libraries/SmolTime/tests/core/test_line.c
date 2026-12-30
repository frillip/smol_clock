/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phil Martin
 *
 * Unit tests for smol_time_line. The module is included whole, so that its private functions can be tested.
 */
#include "../../src/core/smol_time_line.c"

#include <stdio.h>
#include <stdlib.h>

#define SECOND INT64_C(1000000)
#define BIG INT64_C(1800000000000000) // offsets are near this in use

static int checks, failures;

#define CHECK(what) check((what), #what, __LINE__)


static void check(bool ok, const char *what, int at)
{
    checks++;
    if (!ok)
    {
        failures++;
        printf("FAILED line %d: %s\n", at, what);
    }
}


// SplitMix64 (Steele, Lea and Flood, 2014), as a share from 0 to 1.
static double chance(uint64_t *state)
{
    uint64_t z = (*state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return (double)((z ^ (z >> 31)) >> 11) / 9007199254740992.0;
}


static void add(SmolTimeLine *line, double at_s, int64_t offset_us, uint32_t delay_us)
{
    SmolTimeLineSample sample = {0, 0, 0, 20};
    sample.local_us = (int64_t)llround(at_s * 1e6);
    sample.offset_us = offset_us;
    sample.delay_us = delay_us;
    smol_time_line_add(line, &sample);
}


// n samples `every` seconds apart on a line of `ppm`, with even noise of +- noise us.
static void steady(SmolTimeLine *line, int n, double every, double ppm, double noise, int64_t base, uint64_t *seed)
{
    smol_time_line_reset(line);
    for (int i = 0; i < n; i++)
    {
        double t = 1000 + i * every;
        add(line, t, base + llround(ppm * t + noise * (2 * chance(seed) - 1)), 2500);
    }
}


// Behaviour 1: before there is a line.
static void test_before_a_line(void)
{
    SmolTimeLine line;
    smol_time_line_reset(&line);
    CHECK(smol_time_line_offset_at(&line, 5 * SECOND) == 0);
    CHECK(smol_time_line_distance_us(&line, 0) == SMOL_TIME_LINE_UNKNOWN_US);
    CHECK(smol_time_line_distance_us(&line, 0) + BIG > 0);
    CHECK(smol_time_line_frequency_bound_ppb(&line) >= 20000);
    CHECK(smol_time_line_frequency_ppb(&line) == 0.0);
    CHECK(smol_time_line_delay_us(&line) == 0);
    CHECK(smol_time_line_samples(&line) == 0);
    CHECK(!smol_time_line_settled(&line, 0));
    add(&line, 100, BIG + 7, 2500);
    CHECK(smol_time_line_offset_at(&line, 200 * SECOND) == BIG + 7);
    CHECK(smol_time_line_frequency_bound_ppb(&line) >= 20000);
    // Half the round trip, the server's 20, 2 for rounding, and 100 s at 20 ppm.
    CHECK(smol_time_line_distance_us(&line, 200 * SECOND) == 1250 + 20 + 2 + 2000);
    add(&line, 164, BIG + 99, 2500);
    CHECK(smol_time_line_offset_at(&line, 200 * SECOND) == BIG + 99);
    CHECK(smol_time_line_samples(&line) == 0);
    CHECK(smol_time_line_delay_us(&line) == 2500);
}


// Five polls worked by hand: slope 2.97, height now -2, and errors of 0.10 ppm and 25 us.
static void test_by_hand(void)
{
    static const int64_t y[5] = {-1180, -920, -560, -330, 10};
    SmolTimeLine line;
    smol_time_line_reset(&line);
    for (int i = 0; i < 5; i++)
    {
        add(&line, 100.0 * i, y[i], 2500);
    }
    CHECK(smol_time_line_samples(&line) == 5);
    // The prior draws the slope towards 0, but here by a thousandth, and the height with it by under 1 us.
    CHECK(fabs(smol_time_line_frequency_ppb(&line) - 2970) < 2970 * 0.002);
    CHECK(llabs(smol_time_line_offset_at(&line, 400 * SECOND) + 2) <= 1);
    // By hand the scatter is 32.8. The module's may be larger, as it starts from the round trip.
    CHECK(smol_time_line_scatter_us(&line) >= 32.8);
    CHECK(fabs(smol_time_line_frequency_se_ppb(&line) / (smol_time_line_scatter_us(&line) / sqrt(1e5) * 1000) - 1) < 0.001);
    CHECK(fabs(smol_time_line_offset_se_us(&line, 400 * SECOND) / (smol_time_line_scatter_us(&line) * sqrt(0.6)) - 1) < 0.001);
    CHECK(fabs(smol_time_line_frequency_bound_ppb(&line) / smol_time_line_frequency_se_ppb(&line) - 12.924) < 0.001);
}


// Behaviour 2: a slow exchange counts for less, smoothly.
static void test_slow_exchanges(void)
{
    static const uint32_t slower_by[5] = {0, 200, 1000, 5000, 20000};
    double effect[5];
    bool smooth = true;
    for (int k = 0; k < 5; k++)
    {
        // How far one more sample, 1 ms out, moves the prediction: against the same sample not out at all.
        effect[k] = 0;
        for (uint64_t run = 1; run <= 300; run++)
        {
            SmolTimeLine good, bad;
            uint64_t seed = run;
            steady(&good, 20, 128, 3, 100, 0, &seed);
            bad = good;
            add(&good, 3560, 3 * 3560, 2500 + slower_by[k]);
            add(&bad, 3560, 3 * 3560 + 1000, 2500 + slower_by[k]);
            effect[k] += fabs((double)(smol_time_line_offset_at(&bad, 3624 * SECOND)
                                       - smol_time_line_offset_at(&good, 3624 * SECOND))) / 300;
        }
    }
    printf("  one sample 1000 us out moves the prediction by %.0f, %.0f, %.0f, %.0f, %.0f us\n"
           "    when slower by 0, 200, 1000, 5000, 20000 us\n", effect[0], effect[1], effect[2], effect[3], effect[4]);
    CHECK(effect[0] > effect[1] && effect[1] > effect[2] && effect[2] > effect[3] && effect[3] > effect[4]);
    CHECK(effect[4] < 10);
    CHECK(effect[4] > 0); // still counted
    // The weight has no step anywhere: 1 us more delay never changes it by over 1 %.
    for (uint32_t extra = 1; extra < 20000; extra++)
    {
        SmolTimeLineSample a = {0, 0, 0, 0}, b = {0, 0, 0, 0};
        double ratio;
        a.delay_us = 2500 + extra - 1;
        b.delay_us = 2500 + extra;
        ratio = (1e4 + line_held_up(&a, 2500)) / (1e4 + line_held_up(&b, 2500));
        smooth = smooth && ratio < 1 && ratio > 0.99;
    }
    CHECK(smooth);
}


// Behaviour 3: long on a steady crystal, short when it moves.
static void test_length_adapts(void)
{
    static const double every[2] = {128, 512};
    uint64_t seed = 7;
    for (int k = 0; k < 2; k++)
    {
        double steady_length = 0, moving_length = 0;
        for (int run = 0; run < 400; run++)
        {
            SmolTimeLine line;
            steady(&line, 48, every[k], -3, 130, 0, &seed);
            steady_length += line.used / 400.0;
            smol_time_line_reset(&line);
            for (int i = 0; i < 48; i++)
            {
                double t = i * every[k];
                double crystal = -3 * t - 0.5 * 3600 / 6.2832 * cos(6.2832 * t / 3600 + run);
                add(&line, t + 1, llround(crystal + 130 * (2 * chance(&seed) - 1)), 2500);
            }
            moving_length += line.used / 400.0;
        }
        printf("  mean length, %.0f s polls: %.1f of 48 on a steady crystal, %.1f swinging 0.5 ppm in an hour\n",
               every[k], steady_length, moving_length);
        CHECK(steady_length > 1.4 * moving_length);
    }
}


// Behaviour 4: a path that shifts by 200 us for six polls, with scenario I's noise. It is met only in part: the
// line cannot tell the shift from the crystal moving until it is over. This holds it to what it does do, that
// the pull stays under the 0.5 ppm the crystal itself may move, and has all but gone 20 polls after the shift ends.
static void test_path_shift(void)
{
    double worst = 0, usual = 0, after = 0, offset_worst = 0;
    int runs = 2000;
    double frequency2[76] = {0}, offset2[76] = {0};
    uint64_t seed = 3;
    for (int run = 0; run < runs; run++)
    {
        SmolTimeLine line;
        smol_time_line_reset(&line);
        for (int i = 0; i < 76; i++)
        {
            double t = 1000 + i * 128.0;
            add(&line, t, llround(2 * t + 140 * (2 * chance(&seed) - 1)) + (i >= 48 && i < 54 ? 200 : 0), 2500);
            frequency2[i] += pow(smol_time_line_frequency_ppb(&line) - 2000, 2) / runs;
            offset2[i] += pow((double)smol_time_line_offset_at(&line, llround((t + 64) * 1e6)) - 2 * (t + 64), 2) / runs;
        }
    }
    usual = sqrt(frequency2[47]);
    for (int i = 48; i < 64; i++)
    {
        worst = fmax(worst, sqrt(frequency2[i]));
        offset_worst = fmax(offset_worst, sqrt(offset2[i]));
    }
    after = sqrt(frequency2[74]);
    printf("  path +200 us for 6 polls: frequency error %.0f ppb RMS before, %.0f at worst, %.0f 20 polls after it ends\n"
           "    offset error at worst %.0f us RMS\n", usual, worst, after, offset_worst);
    CHECK(worst < 500);
    CHECK(after < 1.25 * usual);
    CHECK(offset_worst < 270);
}


// Behaviour 5: the truth is inside, at the worst a path can do, before, between and after the polls.
static void test_distance(void)
{
    long outside = 0, asked = 0;
    uint64_t seed = 11;
    for (int run = 0; run < 400; run++)
    {
        SmolTimeLine line;
        double rate = 40 * chance(&seed) - 20, swing = 0.49 * chance(&seed), period = 1800 + 40000 * chance(&seed);
        double t = 10, usual = run % 2 ? 2500 : 20000;
        if (fabs(rate) + swing > 20)
        {
            rate *= 0.95;
        }
        smol_time_line_reset(&line);
        for (int i = 0; i < 80; i++)
        {
            double delay = usual * (1 + chance(&seed)) + (chance(&seed) < 0.25 ? 10000 * chance(&seed) : 0);
            double side = run % 4 < 2 ? 1 : chance(&seed) < 0.5 ? -1 : 1; // all one way, always or at random
            double truth = rate * t - swing * period / 6.283185 * cos(6.283185 * t / period);
            // The server too is out by all it admits to, on the same side.
            add(&line, t, llround(truth + side * (floor(delay) / 2 + 20)), (uint32_t)delay);
            for (double ahead = -3000; ahead < 20000; ahead += 397)
            {
                double at = t + ahead;
                double there = rate * at - swing * period / 6.283185 * cos(6.283185 * at / period);
                double error = (double)smol_time_line_offset_at(&line, llround(at * 1e6)) - there;
                asked++;
                outside += fabs(error) > (double)smol_time_line_distance_us(&line, llround(at * 1e6));
            }
            t += chance(&seed) < 0.05 ? 9000 : 64 + 960 * chance(&seed);
        }
    }
    printf("  truth outside the distance: %ld of %ld, worst paths, crystal within the assumption\n", outside, asked);
    CHECK(outside == 0);
}


// A crystal that breaks the assumption, by enough for the samples to prove it.
static void test_distance_falls_back(void)
{
    SmolTimeLine line;
    double truth = 0;
    smol_time_line_reset(&line);
    for (int i = 0; i < 40; i++)
    {
        add(&line, i * 128.0 + 1, llround(truth), 2500);
        truth += 128 * (i < 20 ? 0 : 8);
        if (i == 19)
        {
            CHECK(line.rate_high_ppm < 3);
        }
    }
    CHECK(line.rate_low_ppm == -20.0 && line.rate_high_ppm == 20.0);
    for (int i = 40; i < 125; i++)
    {
        add(&line, i * 128.0 + 1, llround(truth), 2500);
        truth += 128 * 8;
    }
    CHECK(line.rate_low_ppm > 6 && line.rate_high_ppm < 10); // believed again once the proof is old
}


// Behaviour 6: the same answers near 1.8e15 as near 0, to the microsecond.
static void test_large_offsets(void)
{
    SmolTimeLine near_zero, far_out;
    uint64_t a = 5, b = 5;
    for (int n = 1; n < 60; n++)
    {
        a = b = (uint64_t)n;
        steady(&near_zero, n, 200, -2.9, 300, 0, &a);
        steady(&far_out, n, 200, -2.9, 300, BIG, &b);
        CHECK(smol_time_line_offset_at(&far_out, 99999 * SECOND) - BIG
              == smol_time_line_offset_at(&near_zero, 99999 * SECOND));
        CHECK(smol_time_line_frequency_ppb(&far_out) == smol_time_line_frequency_ppb(&near_zero));
        CHECK(smol_time_line_distance_us(&far_out, 99999 * SECOND)
              == smol_time_line_distance_us(&near_zero, 99999 * SECOND));
    }
}


static void test_shift(void)
{
    SmolTimeLine line, moved;
    uint64_t seed = 9;
    steady(&line, 30, 128, 4, 200, BIG, &seed);
    moved = line;
    smol_time_line_shift(&moved, -3600 * SECOND);
    CHECK(smol_time_line_offset_at(&moved, 9000 * SECOND) == smol_time_line_offset_at(&line, 9000 * SECOND) - 3600 * SECOND);
    CHECK(smol_time_line_frequency_ppb(&moved) == smol_time_line_frequency_ppb(&line));
    CHECK(smol_time_line_distance_us(&moved, 9000 * SECOND) == smol_time_line_distance_us(&line, 9000 * SECOND));
    // And the next sample still fits.
    add(&moved, 1000 + 30 * 128, BIG - 3600 * SECOND + 4 * (1000 + 30 * 128), 2500);
    CHECK(fabs(smol_time_line_frequency_ppb(&moved) - 4000) < 500);
}


// Point 3 of the review: a steady crystal leaves no miss, however the polls are spaced, and the scale is right.
static void test_uneven_spacing(void)
{
    static const double at[8] = {10, 74, 202, 458, 970, 1994, 2506, 3018}; // the start-up, then a lost reply
    double sum2[6] = {0};
    uint64_t seed = 21;
    SmolTimeLine line;
    LineMisses misses;
    smol_time_line_reset(&line);
    for (int i = 0; i < 8; i++)
    {
        add(&line, at[i], llround(-20 * at[i] * 1000) / 1000, 2500);
    }
    line_find_misses(&line, 2500, &misses);
    CHECK(misses.count == 6);
    for (int i = 0; i < 6; i++)
    {
        CHECK(misses.size[i] < 1.5); // offsets come in whole microseconds
    }
    for (int run = 0; run < 20000; run++)
    {
        smol_time_line_reset(&line);
        for (int i = 0; i < 8; i++)
        {
            line.samples[i].local_us = llround(at[i] * 1e6);
            line.samples[i].offset_us = llround(-20 * at[i] + 1000 * (2 * chance(&seed) - 1));
        }
        line.held = 8;
        line_find_misses(&line, 0, &misses);
        for (int i = 0; i < 6; i++)
        {
            sum2[i] += misses.size[i] * misses.size[i] / 20000;
        }
    }
    for (int i = 0; i < 6; i++)
    {
        CHECK(fabs(sqrt(sum2[i]) / (1000 / sqrt(3)) - 1) < 0.02); // each miss: one sample's standard deviation
    }
}


// Point 2 of the review: how much the answer depends on where the search starts.
static void test_sigma_start(void)
{
    int same = 0, finished = 0, runs = 2000;
    uint64_t seed = 31;
    for (int run = 0; run < runs; run++)
    {
        SmolTimeLine line;
        LineMisses misses;
        double low = 1, high = 1e6, start, two, thirty, clean;
        smol_time_line_reset(&line);
        for (int i = 0; i < 48; i++)
        {
            double held_up = chance(&seed) < 0.25 ? 10000 * chance(&seed) : 0;
            double side = chance(&seed) < 0.5 ? -0.5 : 0.5;
            add(&line, 10 + i * 128.0, llround(240 * (2 * chance(&seed) - 1) + side * held_up),
                (uint32_t)(2500 + held_up));
        }
        line_find_misses(&line, line_fastest_recent(&line), &misses);
        start = line_sigma_start(&misses);
        two = line_sigma_round(&misses, line_sigma_round(&misses, start, &clean), &clean);
        thirty = two;
        for (int round = 0; round < 30; round++)
        {
            low = fmax(line_sigma_round(&misses, low, &clean), 1);
            high = line_sigma_round(&misses, high, &clean);
            thirty = line_sigma_round(&misses, thirty, &clean);
        }
        same += fabs(high / low - 1) < 0.1;
        finished += fabs(two / thirty - 1) < 0.02;
    }
    printf("  sigma0, a quarter held up: absurd starts of 1 us and 1 s end within 10 %% in %.1f %% of runs\n"
           "    from the start used, two rounds are within 2 %% of thirty in %.1f %%\n",
           100.0 * same / runs, 100.0 * finished / runs);
    CHECK(same > runs * 0.9);
    CHECK(finished > runs * 0.95);
}


// Several equal samples, or few, must not make the scatter vanish.
static void test_sigma_does_not_collapse(void)
{
    for (int n = 1; n <= 48; n++)
    {
        SmolTimeLine line;
        smol_time_line_reset(&line);
        for (int i = 0; i < n; i++)
        {
            add(&line, 10 + 128.0 * i, 1234, 2500);
        }
        CHECK(line.sigma0_us >= 8);
        CHECK(isfinite(smol_time_line_frequency_bound_ppb(&line)) && smol_time_line_frequency_bound_ppb(&line) > 0);
        CHECK(smol_time_line_offset_at(&line, 10000 * SECOND) == 1234);
    }
}


// Point 5 of the review: settled needs samples, and fresh ones.
static void test_settled(void)
{
    SmolTimeLine line;
    uint64_t seed = 41;
    int64_t last;
    steady(&line, 7, 128, 1, 100, 0, &seed);
    last = (1000 + 6 * 128) * SECOND;
    CHECK(!smol_time_line_settled(&line, last));
    steady(&line, 8, 128, 1, 100, 0, &seed);
    last += 128 * SECOND;
    CHECK(smol_time_line_settled(&line, last));
    CHECK(smol_time_line_settled(&line, last + 3600 * SECOND));
    CHECK(!smol_time_line_settled(&line, last + 3601 * SECOND));
    // After five hours the first reply settles it again. It is fresh for an hour, and not for four times the gap.
    last += 18000 * SECOND;
    CHECK(!smol_time_line_settled(&line, last));
    add(&line, (double)(last / SECOND), last / SECOND, 2500);
    CHECK(smol_time_line_settled(&line, last));
    CHECK(smol_time_line_settled(&line, last + 3600 * SECOND));
    CHECK(!smol_time_line_settled(&line, last + 3601 * SECOND));
    // Two replies in a row after the outage make the gap an ordinary one again.
    add(&line, (double)(last / SECOND) + 1024, last / SECOND + 1024, 2500);
    CHECK(smol_time_line_settled(&line, last + (1024 + 4096) * SECOND));
    CHECK(!smol_time_line_settled(&line, last + (1024 + 4097) * SECOND));
    // At 1024 s polls three replies running may be lost.
    steady(&line, 12, 1024, 1, 100, 0, &seed);
    last = line_newest(&line)->local_us;
    CHECK(smol_time_line_settled(&line, last + 4 * 1024 * SECOND));
    add(&line, (double)(last / SECOND) + 4096, last / SECOND + 4096, 2500);
    CHECK(smol_time_line_settled(&line, last + 4096 * SECOND));
    // A crystal that moves shortens the line but does not unsettle the server.
    steady(&line, 48, 128, 1, 20, 0, &seed);
    for (int i = 48; i < 60; i++)
    {
        double t = 1000 + 128.0 * i;
        add(&line, t, llround(t + 3 * (t - 1000 - 128.0 * 47)), 2500);
        CHECK(smol_time_line_settled(&line, llround(t * 1e6)));
    }
}


// The prior on the slope: by hand, three equal samples of variance v at -128, 0 and 128 s with a slope of 40 ppm
// give Sxx = 2 x 128^2 / v, and the slope 40 Sxx / (Sxx + 3 / 20^2).
static void test_slope_prior(void)
{
    SmolTimeLine line;
    double v, sxx;
    smol_time_line_reset(&line);
    for (int i = 0; i < 3; i++)
    {
        add(&line, 100 + 128.0 * i, 40 * 128 * i, 10000);
    }
    CHECK(smol_time_line_samples(&line) == 3);
    v = line.sigma0_us * line.sigma0_us;
    sxx = 2 * 128.0 * 128.0 / v;
    CHECK(fabs(smol_time_line_frequency_ppb(&line) - 40000 * sxx / (sxx + 0.0075)) < 0.01);
    CHECK(fabs(smol_time_line_frequency_se_ppb(&line) - 1000 / sqrt(sxx + 0.0075)) < 0.01);
    CHECK(smol_time_line_frequency_se_ppb(&line) < 20000 / sqrt(3));
    CHECK(smol_time_line_offset_se_us(&line, 484 * SECOND) > smol_time_line_offset_se_us(&line, 356 * SECOND));
}


// The errors by hand where there is no line yet, or only just.
static void test_first_errors(void)
{
    SmolTimeLine line;
    double sigma0 = 10000 / 3.4641; // of a path that could be lopsided by anything
    smol_time_line_reset(&line);
    add(&line, 100, 0, 10000);
    CHECK(fabs(line.sigma0_us - sigma0) < 0.01);
    // One sample, 1000 s later: its scatter, and 1000 s at 20 / sqrt(3) ppm.
    CHECK(fabs(smol_time_line_offset_se_us(&line, 1100 * SECOND) - sqrt(sigma0 * sigma0 + 400e6 / 3)) < 0.1);
    add(&line, 228, 0, 18000); // held up by 8000, so 4000 more
    CHECK(fabs(smol_time_line_offset_se_us(&line, 228 * SECOND) - sqrt(line.sigma0_us * line.sigma0_us + 16e6)) < 0.1);
    // Three samples: a line, with one degree of freedom and Student's 636.6.
    add(&line, 356, 0, 10000);
    CHECK(smol_time_line_samples(&line) == 3);
    CHECK(fabs(smol_time_line_frequency_bound_ppb(&line) / smol_time_line_frequency_se_ppb(&line) - 636.62) < 0.01);
}


// The weighted median, and the hold-up in a miss, by hand.
static void test_sigma_parts(void)
{
    double value[4] = {4, 1, 3, 2}, equal[4] = {1, 1, 1, 1}, again[4] = {4, 1, 3, 2}, heavy[4] = {9, 1, 1, 1};
    double hold;
    SmolTimeLine line;
    LineMisses misses;
    CHECK(line_weighted_median(value, equal, 4) == 2.0); // the lower of the two in the middle
    CHECK(value[0] == 1.0 && value[3] == 4.0);
    CHECK(line_weighted_median(again, heavy, 4) == 4.0);
    // Gaps of 100 and 300 s: the first neighbour counts for 3/4 and the second for 1/4.
    smol_time_line_reset(&line);
    add(&line, 100, 0, 2500 + 2000);
    add(&line, 200, 0, 2500 + 400);
    add(&line, 500, 0, 2500 + 6000);
    line_find_misses(&line, 2500, &misses);
    hold = (200.0 * 200 + 0.5625 * 1000 * 1000 + 0.0625 * 3000 * 3000) / (1 + 0.5625 + 0.0625);
    CHECK(misses.count == 1 && fabs(misses.hold[0] / hold - 1) < 1e-9);
}


// The length rule by hand. Eleven quiet samples at 100 s, flat for the newest six and before that on a slope. The
// error bars are worked out here the long way, and the rule's length must be half of what they give.
static void test_length_by_hand(void)
{
    for (int bend = 20; bend <= 400; bend += 20)
    {
        SmolTimeLine line;
        double low = -INFINITY, high = INFINITY;
        int found = 11, half;
        smol_time_line_reset(&line);
        for (int i = 0; i < 11; i++)
        {
            add(&line, 100.0 * i + 100, i < 5 ? bend * (5 - i) : 0, 1000);
        }
        line.sigma0_us = 50;
        for (int n = 5; n <= 11; n++)
        {
            double sx = 0, sy = 0, sxx = 0, sxy = 0, mx, my, slope, at, bar, precision;
            for (int k = 0; k < n; k++)
            {
                double y = (double)line.samples[10 - k].offset_us, x = -100.0 * k;
                sx += x;
                sy += y;
                sxx += x * x;
                sxy += x * y;
            }
            mx = sx / n;
            my = sy / n;
            precision = (sxx - n * mx * mx) / 2500 + 0.0075;
            slope = (sxy - n * mx * my) / 2500 / precision;
            at = my + slope * (50 - mx);
            bar = 1.2 * sqrt(2500.0 / n + (50 - mx) * (50 - mx) / precision);
            low = fmax(low, at - bar);
            high = fmin(high, at + bar);
            if (low > high)
            {
                found = n - 1;
                break;
            }
        }
        half = (int)(found * 0.5 + 0.5);
        CHECK(line_choose_length(&line, 1000) == (half > 5 ? half : 5));
    }
}


// The first hour, which bench_line leaves out: polls at 64, 128 s and on, a tenth held up.
static double first_hour(double delay, double jitter, double lopsided, double widest, uint64_t *seed)
{
    double total = 0;
    long asked = 0;
    for (int run = 0; run < 1000; run++)
    {
        SmolTimeLine line;
        double rate = widest * (2 * chance(seed) - 1), next = 10, gap = 64;
        smol_time_line_reset(&line);
        for (int t = 1; t < 3600; t++)
        {
            if (t >= next)
            {
                double took = delay + jitter * chance(seed);
                double offset = rate * t + (2 * chance(seed) - 1) * lopsided * took / 2;
                if (chance(seed) < 0.1)
                {
                    double held_up = 10000 * chance(seed);
                    took += held_up;
                    offset += (chance(seed) < 0.5 ? -0.5 : 0.5) * held_up;
                }
                add(&line, t, llround(offset), (uint32_t)took);
                next += gap;
                gap = 128;
            }
            if (t > 10 && t % 16 == 0)
            {
                total += pow((double)smol_time_line_offset_at(&line, t * SECOND) - rate * t, 2);
                asked++;
            }
        }
    }
    return sqrt(total / (double)asked);
}


static void test_first_hour(void)
{
    uint64_t seed = 71;
    double lan = first_hour(2500, 500, 0.1, 3, &seed), net = first_hour(10000, 3000, 1, 3, &seed);
    double lan_far = first_hour(2500, 500, 0.1, 20, &seed), net_far = first_hour(10000, 3000, 1, 20, &seed);
    printf("  first hour: %.0f us RMS on a LAN, %.0f on the Internet, crystal within 3 ppm\n"
           "    %.0f and %.0f with it anywhere within 20 ppm\n", lan, net, lan_far, net_far);
    // Without the prior these are 272 and 2656 us (within 3 ppm), 317 and 2665 (within 20).
    CHECK(lan < 260);
    CHECK(net < 2450);
    CHECK(lan_far < 330);
    CHECK(net_far < 2660);
}


// The least span: the shortest line that may be used, or veto, while a longer one is held.
static void test_least_span(void)
{
    SmolTimeLine line, plain;
    uint64_t seed = 81;
    int shortest = HELD;
    bool same = true;
    smol_time_line_reset(&plain);
    CHECK(plain.least_span_us == 0);
    smol_time_line_reset(&line);
    smol_time_line_set_least_span(&line, 1800);
    for (int i = 0; i < 300; i++)
    {
        // A crystal that swings hard, so that the line wants to be short.
        double t = 10 + 128.0 * i;
        int64_t y = llround(300 * sin(t / 573) + 100 * (2 * chance(&seed) - 1));
        add(&line, t, y, 2500);
        add(&plain, t, y, 2500);
        if (i >= 2 && t - 10 < 1800)
        {
            CHECK(smol_time_line_samples(&line) == i + 1); // none is long enough: all there are
        }
        else if (i >= 2)
        {
            shortest = line.used < shortest ? line.used : shortest;
        }
    }
    CHECK(shortest == 16); // 15 gaps of 128 s are 1920 s, and 14 are too few
    CHECK(smol_time_line_samples(&plain) < 16);
    // It takes effect at once, both ways, and moves nothing else.
    smol_time_line_set_least_span(&plain, 1800);
    CHECK(plain.used == line.used && smol_time_line_offset_at(&plain, 40000 * SECOND) == smol_time_line_offset_at(&line, 40000 * SECOND));
    smol_time_line_set_least_span(&line, 0);
    CHECK(line.used < 16);
    // A reset puts it back to 0, even on memory never set.
    memset(&line, 0xA5, sizeof line);
    smol_time_line_reset(&line);
    CHECK(line.least_span_us == 0);
    // Longer than can ever be held: every sample, always.
    smol_time_line_set_least_span(&line, UINT32_MAX);
    for (int i = 0; i < 100; i++)
    {
        add(&line, 10 + 128.0 * i, llround(300 * sin(i / 4.0)), 2500);
        same = same && (i < 2 || line.used == line.held);
    }
    CHECK(same);
}


// A lasting change of route: ten polls later the old, faster ones no longer make the new ones look slow.
static void test_route_change(void)
{
    SmolTimeLine line;
    uint64_t seed = 51;
    steady(&line, 30, 128, 1, 100, 0, &seed);
    for (int i = 30; i < 40; i++)
    {
        CHECK(smol_time_line_delay_us(&line) == 2500);
        add(&line, 1000 + 128.0 * i, 1000 + 128 * i, 6500);
    }
    CHECK(smol_time_line_delay_us(&line) == 6500);
    CHECK(line_held_up(line_newest(&line), line_fastest_recent(&line)) == 0.0);
}


static void test_odd_input(void)
{
    SmolTimeLine line, before;
    uint64_t seed = 61;
    steady(&line, 20, 128, 1, 100, BIG, &seed);
    before = line;
    add(&line, 1000 + 19 * 128, 5, 5);  // the same time again
    add(&line, 500, 5, 5);              // out of order
    CHECK(memcmp(&line, &before, sizeof line) == 0);
    smol_time_line_reset(&line);
    for (int i = 0; i < 60; i++)        // the largest values the types hold
    {
        SmolTimeLineSample wild = {0, 0, 0, 0};
        wild.local_us = (int64_t)i * 1000000000000;
        wild.offset_us = i % 2 ? BIG : -BIG;
        wild.delay_us = i % 3 ? UINT32_MAX : 0;
        wild.server_error_us = i % 5 ? UINT32_MAX : 0;
        smol_time_line_add(&line, &wild);
        CHECK(smol_time_line_distance_us(&line, wild.local_us + 1000) > 0);
        CHECK(isfinite(smol_time_line_offset_se_us(&line, wild.local_us + 1000)));
        CHECK(isfinite(smol_time_line_scatter_us(&line)));
        (void)smol_time_line_offset_at(&line, wild.local_us + 1000);
    }
}


int main(void)
{
    CHECK(sizeof(SmolTimeLine) <= 1536);
    printf("  state: %u bytes a server on this machine\n", (unsigned)sizeof(SmolTimeLine));
    CHECK(LINE_T_MOST >= HELD - 2);
    // Against a printed table of Student's t, two of them to its digits.
    CHECK(fabs((double)line_t_999[0] - 636.6) < 0.1 && fabs((double)line_t_999[1] - 31.6) < 0.05);
    CHECK(fabs((double)line_t_999[3] - 8.61) < 0.01 && fabs((double)line_t_999[5] - 5.96) < 0.01);
    CHECK(fabs((double)line_t_999[13] - 4.14) < 0.01);
    test_before_a_line();
    test_by_hand();
    test_slow_exchanges();
    test_length_adapts();
    test_path_shift();
    test_distance();
    test_distance_falls_back();
    test_large_offsets();
    test_shift();
    test_uneven_spacing();
    test_sigma_start();
    test_sigma_does_not_collapse();
    test_settled();
    test_slope_prior();
    test_first_errors();
    test_length_by_hand();
    test_sigma_parts();
    test_first_hour();
    test_least_span();
    test_route_change();
    test_odd_input();
    printf("%d checks, %d failed\n", checks, failures);
    return failures != 0;
}

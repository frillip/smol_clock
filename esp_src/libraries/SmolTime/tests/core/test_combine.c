/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phil Martin
 *
 * Unit tests for smol_time_combine, one or more for each thing it promises. The modules are included whole.
 */
#include "../../src/core/smol_time_line.c"
#include "../../src/core/smol_time_combine.c"

#include <stdio.h>
#include <stdlib.h>

#define SECOND INT64_C(1000000)
#define BIG INT64_C(1800000000000000)
#define NOW (INT64_C(10000) * SECOND)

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


// A settled line ending at NOW, with the scatter set by hand. The path term is 0.1 of `delay`.
static SmolTimeLine line_of(int64_t offset_us, double ppm, double scatter_us, uint32_t delay_us)
{
    SmolTimeLine line;
    smol_time_line_reset(&line);
    for (int i = 0; i < 30; i++)
    {
        SmolTimeLineSample s = {0, 0, 0, 20};
        double back = 128.0 * (29 - i);
        s.local_us = NOW - llround(back * 1e6);
        s.offset_us = offset_us - llround(ppm * back);
        s.delay_us = delay_us;
        smol_time_line_add(&line, &s);
    }
    line.sigma0_us = scatter_us;
    line.stretch = 1;
    return line;
}


// Servers that all agree, the first of them followed.
static SmolTimeCombineInput input_of(const SmolTimeLine *lines, int count)
{
    SmolTimeCombineInput input;
    memset(&input, 0, sizeof input);
    for (int i = 0; i < count; i++)
    {
        input.lines[i] = &lines[i];
        input.agrees[i] = true;
    }
    input.majority = true;
    input.local_us = NOW;
    return input;
}


// Behaviour 1: weights of 1 / (scatter^2 + (delay / 10)^2), by hand.
static void test_weights(void)
{
    SmolTimeCombine combine;
    SmolTimeCombineResult result;
    SmolTimeLine lines[2];
    SmolTimeCombineInput input;
    double expected;
    // Variances of 300^2 + 400^2 = 500^2 and 360^2 + 480^2 = 600^2, so weights of 36 and 25.
    lines[0] = line_of(BIG, 1, 300, 4000);
    lines[1] = line_of(BIG + 610, 1.3, 360, 4800);
    input = input_of(lines, 2);
    smol_time_combine_reset(&combine);
    CHECK(smol_time_combine_update(&combine, &input, &result));
    CHECK(result.used == 3u);
    CHECK(llabs(result.offset_us - (BIG + 250)) <= 1);
    expected = (36 * smol_time_line_frequency_ppb(&lines[0]) + 25 * smol_time_line_frequency_ppb(&lines[1])) / 61;
    CHECK(fabs(result.frequency_ppb - expected) < 0.01);
    CHECK(fabs(result.frequency_ppb - (36 * 1000 + 25 * 1300) / 61.0) < 10);
    // The same scatter, but nearer: counts for more.
    lines[0] = line_of(BIG, 1, 300, 2500);
    lines[1] = line_of(BIG + 1000, 1, 300, 4000);
    CHECK(smol_time_combine_update(&combine, &input, &result));
    CHECK(result.used == 3u && result.offset_us > BIG && result.offset_us < BIG + 500);
}


// Behaviour 2: far worse than the best is left out, whichever the best is.
static void test_far_worse(void)
{
    SmolTimeCombine combine;
    SmolTimeCombineResult result;
    SmolTimeLine lines[3];
    SmolTimeCombineInput input;
    lines[0] = line_of(BIG, 1, 100, 2500);
    lines[1] = line_of(BIG + 900, 1, 1000, 10000);
    lines[2] = line_of(BIG + 90, 1, 110, 2600);
    input = input_of(lines, 3);
    smol_time_combine_reset(&combine);
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 5u);
    // It makes no difference if the bad one is followed, nor if its frequency is nonsense.
    input.followed = 1;
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 5u);
    lines[1] = line_of(BIG + 900, 19, 5000, 2500);
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 5u);
    CHECK(llabs(result.offset_us - (BIG + 45)) < 20);
    // Also from nobody in.
    smol_time_combine_reset(&combine);
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 5u);
    // But without a majority it is all there is.
    input.majority = false;
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 2u && result.offset_us == smol_time_line_offset_at(&lines[1], NOW));
}


// Behaviour 2: a frequency that contradicts the followed one's by more than the bounds, and the crystal, allow.
static void test_contradiction(void)
{
    SmolTimeCombine combine;
    SmolTimeCombineResult result;
    SmolTimeLine lines[3];
    SmolTimeCombineInput input;
    double bounds;
    lines[0] = line_of(BIG, 1, 100, 2500);
    lines[1] = line_of(BIG, 6, 100, 2500);
    lines[2] = line_of(BIG, 1.3, 100, 2500);
    input = input_of(lines, 3);
    smol_time_combine_reset(&combine);
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 5u);
    CHECK(fabs(result.frequency_ppb - 1150) < 20);
    // Hysteresis here too: 0.5 ppm over the bounds to join and 1 ppm to leave.
    bounds = 2 * smol_time_line_frequency_bound_ppb(&lines[0]) / 1000;
    for (int step = 0; step < 3; step++)
    {
        static const double over[3] = {0.7, 0.3, 0.7}, last = 1.2;
        lines[1] = line_of(BIG, 1 + bounds + over[step], 100, 2500);
        smol_time_combine_update(&combine, &input, &result);
        CHECK(result.used == (step == 0 ? 5u : 7u));
        if (step == 2)
        {
            lines[1] = line_of(BIG, 1 + bounds + last, 100, 2500);
            smol_time_combine_update(&combine, &input, &result);
            CHECK(result.used == 5u);
        }
    }
}


// The bounds of both servers count towards what is allowed, and not only the crystal's share.
static void test_wide_bounds(void)
{
    SmolTimeCombine combine;
    SmolTimeCombineResult result;
    SmolTimeLine lines[2];
    SmolTimeCombineInput input;
    lines[0] = line_of(BIG, 1, 100, 2500);
    lines[1] = line_of(BIG, 2.4, 100, 2500);
    for (int i = 0; i < 2; i++)
    {
        // Bounds of 0.5 ppm each, so 1.5 ppm apart may join.
        lines[i].precision *= pow(smol_time_line_frequency_bound_ppb(&lines[i]) / 500, 2);
        CHECK(fabs(smol_time_line_frequency_bound_ppb(&lines[i]) - 500) < 1);
    }
    input = input_of(lines, 2);
    smol_time_combine_reset(&combine);
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 3u);
    lines[1].slope_ppm += 0.2;
    smol_time_combine_reset(&combine);
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 1u);
}


// Behaviour 3: it joins under sqrt(2) times the best error and leaves over 3.
static void test_hysteresis(void)
{
    static const double ratio[] = {2.9, 1.5, 1.35, 1.5, 2.9, 1.5, 2.9, 3.1, 2.9, 1.5, 1.35};
    static const bool in[] = {false, false, true, true, true, true, true, false, false, false, true};
    SmolTimeCombine combine;
    SmolTimeCombineResult result;
    SmolTimeLine lines[2];
    SmolTimeCombineInput input;
    lines[0] = line_of(BIG, 1, 300, 4000); // 500 us
    input = input_of(lines, 2);
    smol_time_combine_reset(&combine);
    for (size_t i = 0; i < sizeof ratio / sizeof ratio[0]; i++)
    {
        lines[1] = line_of(BIG, 1, sqrt(pow(500 * ratio[i], 2) - 160000), 4000);
        smol_time_combine_update(&combine, &input, &result);
        CHECK((result.used == 3u) == in[i]);
    }
}


// Behaviour 4: too few samples, or stale ones, are not combined.
static void test_unsettled(void)
{
    SmolTimeCombine combine;
    SmolTimeCombineResult result;
    SmolTimeLine lines[2], young;
    SmolTimeCombineInput input;
    lines[0] = line_of(BIG, 1, 100, 2500);
    smol_time_line_reset(&young);
    lines[1] = young;
    input = input_of(lines, 2);
    smol_time_combine_reset(&combine);
    for (int i = 0; i < 8; i++)
    {
        SmolTimeLineSample s = {0, 0, 2500, 20};
        s.local_us = NOW - (7 - i) * 128 * SECOND;
        s.offset_us = BIG + 50 - (7 - i) * 128;
        smol_time_line_add(&lines[1], &s);
        lines[1].sigma0_us = 100;
        smol_time_combine_update(&combine, &input, &result);
        CHECK(result.used == (i < 7 ? 1u : 3u));
    }
    // Both go stale together. The followed one is all there is, and is used alone.
    input.local_us = NOW + 3601 * SECOND;
    CHECK(smol_time_combine_update(&combine, &input, &result));
    CHECK(result.used == 1u);
    CHECK(result.offset_us == smol_time_line_offset_at(&lines[0], input.local_us));
    CHECK(!combine.in[0] && !combine.in[1]);
    // The followed one is unsettled and another is not: the settled one answers.
    input.local_us = NOW;
    lines[0] = young;
    CHECK(smol_time_combine_update(&combine, &input, &result));
    CHECK(result.used == 2u);
}


// Behaviour 5: without a majority, the followed server alone. And nothing is forgotten meanwhile.
static void test_no_majority(void)
{
    SmolTimeCombine combine;
    SmolTimeCombineResult result;
    SmolTimeLine lines[2];
    SmolTimeCombineInput input;
    lines[0] = line_of(BIG, 1, 300, 4000);
    lines[1] = line_of(BIG + 400, 1.1, 300, 4000);
    input = input_of(lines, 2);
    smol_time_combine_reset(&combine);
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 3u);
    lines[1] = line_of(BIG + 400, 1.1, 900, 4000); // now between the limits
    input.majority = false;
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 1u);
    CHECK(result.offset_us == smol_time_line_offset_at(&lines[0], NOW));
    CHECK(result.frequency_ppb == smol_time_line_frequency_ppb(&lines[0]));
    CHECK(result.frequency_bound_ppb == smol_time_line_frequency_bound_ppb(&lines[0]));
    input.majority = true;
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 3u);
}


// Behaviour 6: more servers never make the bound tighter than the best one's own.
static void test_bound(void)
{
    SmolTimeCombine combine;
    SmolTimeCombineResult result;
    SmolTimeLine lines[5];
    SmolTimeCombineInput input;
    double least = INFINITY, most = 0;
    for (int i = 0; i < 5; i++)
    {
        lines[i] = line_of(BIG, 1, 300, 4000);
        lines[i].precision *= 1 + i;
        least = fmin(least, smol_time_line_frequency_bound_ppb(&lines[i]));
        most = fmax(most, smol_time_line_frequency_bound_ppb(&lines[i]));
    }
    input = input_of(lines, 5);
    smol_time_combine_reset(&combine);
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 31u);
    CHECK(result.frequency_bound_ppb >= least && result.frequency_bound_ppb <= most);
    // Five the same: exactly one's bound, and not one's over sqrt(5).
    for (int i = 0; i < 5; i++)
    {
        lines[i] = line_of(BIG, 1, 300, 4000);
    }
    smol_time_combine_update(&combine, &input, &result);
    CHECK(fabs(result.frequency_bound_ppb / smol_time_line_frequency_bound_ppb(&lines[0]) - 1) < 1e-12);
}


// A server that stops agreeing goes at once, and has to earn its way back.
static void test_disagreement(void)
{
    SmolTimeCombine combine;
    SmolTimeCombineResult result;
    SmolTimeLine lines[2];
    SmolTimeCombineInput input;
    lines[0] = line_of(BIG, 1, 300, 4000);
    lines[1] = line_of(BIG, 1, 300, 4000);
    input = input_of(lines, 2);
    smol_time_combine_reset(&combine);
    smol_time_combine_update(&combine, &input, &result);
    lines[1] = line_of(BIG, 1, 900, 4000);
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 3u);
    input.agrees[1] = false;
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 1u);
    input.agrees[1] = true;
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 1u);
    // Forgetting a slot does the same.
    lines[1] = line_of(BIG, 1, 300, 4000);
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 3u);
    lines[1] = line_of(BIG, 1, 900, 4000);
    smol_time_combine_forget(&combine, 1);
    smol_time_combine_update(&combine, &input, &result);
    CHECK(result.used == 1u);
}


static void test_odd_input(void)
{
    SmolTimeCombine combine;
    SmolTimeCombineResult result;
    SmolTimeLine lines[2], empty;
    SmolTimeCombineInput input;
    smol_time_combine_reset(&combine);
    lines[0] = line_of(BIG, 1, 100, 2500);
    lines[1] = line_of(BIG + 100, 1, 100, 2500);
    input = input_of(lines, 2);
    input.followed = 3; // an empty slot
    CHECK(!smol_time_combine_update(&combine, &input, &result) && result.used == 0u && result.offset_us == 0);
    input.followed = -1;
    CHECK(!smol_time_combine_update(&combine, &input, &result));
    input.followed = SLOTS;
    CHECK(!smol_time_combine_update(&combine, &input, &result));
    smol_time_combine_forget(&combine, -1);
    smol_time_combine_forget(&combine, SLOTS);
    // Followed but not marked as agreeing: still followed.
    input.followed = 0;
    input.agrees[0] = false;
    CHECK(smol_time_combine_update(&combine, &input, &result) && result.used == 3u);
    // A gap between slots.
    input.lines[4] = input.lines[1];
    input.agrees[4] = true;
    input.lines[1] = NULL;
    CHECK(smol_time_combine_update(&combine, &input, &result) && result.used == 17u);
    // A line with no samples at all.
    smol_time_line_reset(&empty);
    memset(&input, 0, sizeof input);
    input.lines[0] = &empty;
    CHECK(smol_time_combine_update(&combine, &input, &result) && result.used == 1u && result.offset_us == 0);
    CHECK(result.frequency_bound_ppb >= 20000);
}


int main(void)
{
    test_weights();
    test_far_worse();
    test_contradiction();
    test_wide_bounds();
    test_hysteresis();
    test_unsettled();
    test_no_majority();
    test_bound();
    test_disagreement();
    test_odd_input();
    printf("%d checks, %d failed\n", checks, failures);
    return failures != 0;
}

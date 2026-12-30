/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phil Martin
 *
 * Unit tests for smol_time_poll. The modules are included whole.
 */
#include "../../src/core/smol_time_line.c"
#include "../../src/core/smol_time_poll.c"

#include <stdio.h>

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


// One server, polled as the module says.
typedef struct
{
    SmolTimeLine line;
    SmolTimePoll poll;
    double   t, noise_us;
    uint64_t seed;
} Server;


static Server server(uint32_t shortest_s, uint32_t longest_s)
{
    Server s;
    memset(&s, 0, sizeof s);
    smol_time_line_reset(&s.line);
    smol_time_poll_reset(&s.poll, shortest_s, longest_s);
    s.t = 10;
    s.noise_us = 100;
    s.seed = 1;
    return s;
}


// One poll, `out_us` away from the steady line of -3 ppm and held up by `slow_us`. Then on to the next.
static uint32_t poll_once(Server *s, double out_us, uint32_t slow_us)
{
    SmolTimeLineSample sample = {0, 0, 0, 20};
    sample.local_us = llround(s->t * 1e6);
    sample.offset_us = INT64_C(1800000000000000) + llround(-3 * s->t + out_us + s->noise_us * (2 * chance(&s->seed) - 1));
    sample.delay_us = 2500 + slow_us;
    smol_time_poll_update(&s->poll, &s->line, &sample);
    smol_time_line_add(&s->line, &sample);
    s->t += smol_time_poll_interval_s(&s->poll);
    return smol_time_poll_interval_s(&s->poll);
}


static void test_limits(void)
{
    SmolTimePoll poll;
    smol_time_poll_reset(&poll, 128, 512);
    CHECK(smol_time_poll_interval_s(&poll) == 128 && poll.longest_s == 512);
    smol_time_poll_reset(&poll, 100, 1000); // up, and down, to powers of two
    CHECK(poll.shortest_s == 128 && poll.longest_s == 512);
    smol_time_poll_reset(&poll, 1024, 1024);
    CHECK(smol_time_poll_interval_s(&poll) == 1024);
    smol_time_poll_reset(&poll, 1024, 128); // crossed: the shortest wins
    CHECK(smol_time_poll_interval_s(&poll) == 1024 && poll.longest_s == 1024);
    smol_time_poll_reset(&poll, 0, 0);
    CHECK(smol_time_poll_interval_s(&poll) == 1 && poll.longest_s == 1);
    smol_time_poll_reset(&poll, UINT32_MAX, UINT32_MAX);
    CHECK(smol_time_poll_interval_s(&poll) == UINT32_C(1) << 31);
}


// Longer when the line predicts well: 8 judged samples to settle, 8 more at each step, and never past the longest.
static void test_lengthens(void)
{
    double total = 0;
    int prompt = 0;
    for (uint64_t seed = 1; seed <= 50; seed++)
    {
        Server s = server(128, 1024);
        uint32_t before = 128;
        int here = 0;
        s.seed = seed;
        for (int i = 0; i < 200; i++)
        {
            uint32_t now = poll_once(&s, 0, 0);
            here++;
            CHECK(now == before || now == 2 * before || now == 128); // the last is a false alarm
            if (now > before)
            {
                CHECK(here >= (i < 20 ? 16 : 8));
            }
            here = now == before ? here : 0;
            total += now;
            before = now;
            prompt += i == 24 && now > 128;
        }
    }
    printf("  mean interval of the first 200 polls, 128 to 1024 s, on a steady crystal: %.0f s\n", total / 10000);
    // 16 polls is the least it can take. If the scatter had to be learnt first, none would be there by the 25th.
    CHECK(prompt >= 10);
    CHECK(total / 10000 > 4 * 128); // a quarter of the polls, start and false alarms included
}


// A server settled at 512 s, with a quiet scatter that is known.
static Server settled_at_512(uint64_t seed)
{
    Server s = server(128, 512);
    s.seed = seed;
    for (int i = 0; i < 80; i++)
    {
        poll_once(&s, 0, 0);
    }
    s.poll.interval_s = 512;
    s.poll.missed = 0;
    s.poll.calm = 0;
    return s;
}


// Shorter after three misses in a row, all the way, and not after two.
static void test_shortens(void)
{
    for (uint64_t seed = 1; seed < 50; seed++)
    {
        Server s = settled_at_512(seed);
        s.noise_us = 0;
        CHECK(poll_once(&s, 1000, 0) == 512);
        CHECK(poll_once(&s, -1000, 0) == 512);
        CHECK(s.poll.missed == 2);
        s.poll.missed = 0; // as after one that did not miss
        CHECK(poll_once(&s, 1500, 0) == 512);
        CHECK(poll_once(&s, -1500, 0) == 512);
        CHECK(poll_once(&s, 1500, 0) == 128);
    }
}


// What counts as a miss, by hand: 1.5 times the root of the three variances.
static void test_what_is_a_miss(void)
{
    static const uint32_t slow[3] = {0, 300, 4000};
    for (int k = 0; k < 3; k++)
    {
        for (int over = 0; over < 2; over++)
        {
            Server s = settled_at_512(3);
            SmolTimeLineSample sample = {0, 0, 0, 20};
            double scatter = smol_time_line_scatter_us(&s.line), error, expected;
            s.poll.quiet_us = scatter / 2; // as after a crystal that moved: judged by half of what the line says
            sample.local_us = llround(s.t * 1e6);
            sample.delay_us = 2500 + slow[k];
            error = smol_time_line_offset_se_us(&s.line, sample.local_us);
            expected = sqrt((scatter * scatter + error * error) / 4 + pow(slow[k] / 2.0, 2));
            sample.offset_us = smol_time_line_offset_at(&s.line, sample.local_us)
                               + llround((over ? -1.03 : 0.97) * 1.5 * expected);
            smol_time_poll_update(&s.poll, &s.line, &sample);
            CHECK(s.poll.missed == over);
        }
    }
}


// A burst of held-up exchanges, each out by all it can be, does not. The same without the delay to show for it does.
static void test_held_up(void)
{
    int fell[3] = {0, 0, 0};
    for (int k = 0; k < 3; k++)
    {
        for (int run = 0; run < 200; run++)
        {
            Server s = settled_at_512((uint64_t)run);
            for (int i = 0; i < 8; i++)
            {
                double held_up = k == 2 ? 0 : 2000 + 8000 * chance(&s.seed);
                bool shorter = poll_once(&s, held_up / 2, k == 1 ? 0 : (uint32_t)held_up) < 512;
                if (shorter)
                {
                    fell[k]++;
                    break;
                }
            }
        }
    }
    printf("  eight held up running shorten it in %d of 200 runs, in %d with their delays hidden, and eight fast ones in %d\n",
           fell[0], fell[1], fell[2]);
    CHECK(fell[0] <= fell[2]);
    CHECK(fell[1] >= 190);
}


// The scatter of the moment is overstated by a moving crystal. It still shortens, because the quiet one is kept.
static void test_overstated_scatter(void)
{
    int arrived = 0;
    double overstated = 0;
    for (int run = 0; run < 100; run++)
    {
        Server s = server(128, 512);
        double quiet, began;
        s.seed = (uint64_t)run + 77;
        for (int i = 0; i < 80; i++)
        {
            poll_once(&s, 0, 0);
        }
        quiet = smol_time_line_scatter_us(&s.line);
        began = s.t;
        // Twelve polls at 512 s on a crystal swinging 0.5 ppm in an hour, whatever the module says.
        for (int i = 0; i < 12; i++)
        {
            s.poll.interval_s = 512;
            s.poll.missed = 0;
            poll_once(&s, 286 * cos(6.2832 * (s.t - began) / 3600) - 286, 0);
            s.t += 512 - smol_time_poll_interval_s(&s.poll);
        }
        overstated += smol_time_line_scatter_us(&s.line) / quiet / 100;
        CHECK(s.poll.quiet_us <= quiet * 1.05);
        for (int i = 0; i < 20 && s.poll.interval_s > 128; i++)
        {
            poll_once(&s, 286 * cos(6.2832 * (s.t - began) / 3600) - 286, 0);
        }
        arrived += s.poll.interval_s == 128;
    }
    printf("  scatter overstated %.1f times, and the interval still falls within 20 polls in %d of 100 runs\n", overstated, arrived);
    CHECK(overstated > 1.2);
    CHECK(arrived >= 90);
}


// A server that truly becomes noisier: once, down to the shortest, and up again when it is learnt.
static void test_noisier_server(void)
{
    Server s = server(128, 512);
    double quiet;
    int longest = 0;
    for (int i = 0; i < 80; i++)
    {
        poll_once(&s, 0, 0);
    }
    quiet = s.poll.quiet_us;
    s.noise_us = 500;
    for (int i = 0; i < 400; i++)
    {
        longest += poll_once(&s, 0, 0) == 512;
    }
    CHECK(s.poll.quiet_us > 2.5 * quiet);
    CHECK(longest > 150);
}


// The caller moves the limits at any time. It takes effect at the next decision, and not before.
static void test_moving_limits(void)
{
    Server s = settled_at_512(5);
    // The temperature is moving: the longest comes down.
    smol_time_poll_set_limits(&s.poll, 128, 128);
    CHECK(smol_time_poll_interval_s(&s.poll) == 512);
    CHECK(poll_once(&s, 0, 0) == 128);
    for (int i = 0; i < 20; i++)
    {
        CHECK(poll_once(&s, 0, 0) == 128);
    }
    // And back. It has been calm, so it goes up a step at a time, starting at once.
    s.poll.calm = POLL_CALM;
    smol_time_poll_set_limits(&s.poll, 128, 512);
    CHECK(smol_time_poll_interval_s(&s.poll) == 128);
    s.noise_us = 0;
    s.poll.missed = 0;
    CHECK(poll_once(&s, 0, 0) == 256);
    // The server asks for fewer polls: past the longest too. (No noise from here on.)
    smol_time_poll_set_limits(&s.poll, 1024, 512);
    CHECK(smol_time_poll_interval_s(&s.poll) == 256);
    CHECK(poll_once(&s, 0, 0) == 1024);
    // Three misses cannot take it under what the server asks.
    for (int i = 0; i < 6; i++)
    {
        CHECK(poll_once(&s, i % 2 ? 3000 : -3000, 0) == 1024);
    }
    // When it no longer asks, those misses count at once.
    smol_time_poll_set_limits(&s.poll, 128, 1024);
    CHECK(poll_once(&s, 3000, 0) == 128);
}


// Unsettled, or back after an outage: no judgement, and the interval stays.
static void test_unsettled(void)
{
    Server s = server(128, 512);
    for (int i = 0; i < 8; i++)
    {
        CHECK(poll_once(&s, i % 2 ? 4000 : -4000, 0) == 128);
        CHECK(s.poll.missed == 0 && s.poll.calm == 0 && s.poll.here == 0);
    }
    s = server(128, 512);
    for (int i = 0; i < 80; i++)
    {
        poll_once(&s, 0, 0);
    }
    s.poll.missed = 2;
    s.poll.interval_s = 512;
    s.t += 8 * 3600;
    CHECK(poll_once(&s, 9000, 0) == 512);
    CHECK(s.poll.missed == 0);
    // A line with nothing in it at all.
    s = server(128, 512);
    CHECK(poll_once(&s, 0, 0) == 128);
}


int main(void)
{
    test_limits();
    test_lengthens();
    test_shortens();
    test_what_is_a_miss();
    test_held_up();
    test_overstated_scatter();
    test_noisier_server();
    test_moving_limits();
    test_unsettled();
    printf("%d checks, %d failed\n", checks, failures);
    return failures != 0;
}

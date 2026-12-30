/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phil Martin
 *
 * All three modules together, as a clock would use them: up to five servers, each polled as smol_time_poll says, a
 * line for each, and one answer from smol_time_combine. One crystal, one Wi-Fi link, one uplink.
 *
 *     sim_clock            the table of results, 40 runs of each scenario
 *     sim_clock 1000       the same with other random numbers
 *     sim_clock check      fewer runs, and fails if one of the limits beside the scenarios is passed. For CI
 *
 * Choosing which servers agree, and which to follow, is not the library's job. What does it here is a plain
 * stand-in. The client's own is ../../src/smol_time_select.h.
 */
#include "../../src/core/smol_time_line.c"
#include "../../src/core/smol_time_combine.c"
#include "../../src/core/smol_time_poll.c"

#include <stdio.h>
#include <stdlib.h>

#define TURN 6.283185307179586
#define DAY 86400
#define BASE INT64_C(1800000000000000) // offsets are near this in use
#define BOOT INT64_C(7000000)          // the local timer when the simulation starts


// SplitMix64 (Steele, Lea and Flood, 2014), as a share from 0 to 1.
static double chance(uint64_t *state)
{
    uint64_t z = (*state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return (double)((z ^ (z >> 31)) >> 11) / 9007199254740992.0;
}


// Normal, by Box and Muller (1958).
static double normal(uint64_t *state)
{
    double radius = sqrt(-2 * log(1 - chance(state)));
    return radius * cos(TURN * chance(state));
}


typedef struct
{
    double   delay_us;    // fastest round trip
    double   noise;       // each exchange lopsided by up to this share of the round trip, afresh
    bool     internet;    // behind the uplink
    uint32_t shortest_s, longest_s;
} Server;

#define LAN {2500, 0.1, false, 128, 512}
#define NET(delay) {delay, 0.3, true, 128, 512}


typedef enum
{
    STEADY,
    ROOM,   // 0.2 ppm in 6 h
    SUN,    // steady but for 0.5 ppm in 1 h from 9 h to 15 h
    SHOCK   // as ROOM, and heated by 5 ppm over five minutes at noon, for an hour
} Crystal;


typedef enum
{
    NOTHING,
    LAN_GONE,     // server 0 does not answer from 9 h to 14 h
    ALL_GONE,     // nobody does from 9 h to 12 h
    LIAR,         // server 1's own clock goes 20 ppm wrong from 9 h, and it admits to nothing
    JUMP,         // server 0's clock steps by 50 ms at 9 h, and back at 12 h
    ROUTE,        // the Internet servers' round trip is 8 ms longer from 9 h, all of it one way
    WIFI,         // two exchanges in five are held up from 9 h to 15 h
    LOSSY,        // a third of the replies are lost
    RATE_LIMIT,   // from 9 h the Internet servers ask for 1024 s
    SHIFTS        // server 0's path is 200 us longer for 6 polls every 3 h
} Event;


// How the clock does it.
typedef enum
{
    MODULES,      // as the library is meant to be used
    HINTED,       // and the clock cuts the longest interval while its temperature moves
    FIXED_128,    // the same, with every server at 128 s
    FOLLOWED      // the modules' intervals, but the followed server alone
} Method;


typedef struct
{
    const char *name;
    int     count;
    Server  servers[5];
    Crystal crystal;
    Event   event;
    double  most_rms_us; // the limits for "check": a quarter over the worse of two sets of runs
    double  most_misses; // share of the time the truth may be outside the distance. Not 0 only where the crystal or
                         // a server breaks what the distance assumes
} Scenario;


static const Scenario scenarios[] = {
    {"1 LAN, 3 Internet", 4, {LAN, NET(10000), NET(15000), NET(25000)}, STEADY, NOTHING, 325, 0},
    {"  room", 4, {LAN, NET(10000), NET(15000), NET(25000)}, ROOM, NOTHING, 350, 0},
    {"  sun", 4, {LAN, NET(10000), NET(15000), NET(25000)}, SUN, NOTHING, 345, 0},
    {"  room, LAN gone 5 h", 4, {LAN, NET(10000), NET(15000), NET(25000)}, ROOM, LAN_GONE, 780, 0},
    {"  room, all gone 3 h", 4, {LAN, NET(10000), NET(15000), NET(25000)}, ROOM, ALL_GONE, 700, 0},
    {"  room, bad Wi-Fi 6 h", 4, {LAN, NET(10000), NET(15000), NET(25000)}, ROOM, WIFI, 360, 0},
    {"  room, a third lost", 4, {LAN, NET(10000), NET(15000), NET(25000)}, ROOM, LOSSY, 375, 0},
    {"  room, LAN path shifts", 4, {LAN, NET(10000), NET(15000), NET(25000)}, ROOM, SHIFTS, 385, 0},
    {"  room, LAN jumps 50 ms", 4, {LAN, NET(10000), NET(15000), NET(25000)}, ROOM, JUMP, 695, 0},
    {"  room, shock 5 ppm", 4, {LAN, NET(10000), NET(15000), NET(25000)}, SHOCK, NOTHING, 615, 0.01},
    {"2 LAN, 3 Internet, room", 5, {LAN, LAN, NET(10000), NET(15000), NET(25000)}, ROOM, NOTHING, 240, 0},
    {"5 Internet", 5, {NET(10000), NET(12000), NET(15000), NET(20000), NET(30000)}, STEADY, NOTHING, 1330, 0},
    {"  room", 5, {NET(10000), NET(12000), NET(15000), NET(20000), NET(30000)}, ROOM, NOTHING, 1360, 0},
    {"  sun", 5, {NET(10000), NET(12000), NET(15000), NET(20000), NET(30000)}, SUN, NOTHING, 1330, 0},
    {"  room, one goes wrong", 5, {NET(10000), NET(12000), NET(15000), NET(20000), NET(30000)}, ROOM, LIAR, 1515, 0.001},
    {"  room, route changes", 5, {NET(10000), NET(12000), NET(15000), NET(20000), NET(30000)}, ROOM, ROUTE, 4800, 0},
    {"  room, asked for 1024 s", 5, {NET(10000), NET(12000), NET(15000), NET(20000), NET(30000)}, ROOM, RATE_LIMIT, 1460, 0},
    {"1 LAN alone, room", 1, {LAN}, ROOM, NOTHING, 350, 0},
    {"1 Internet alone, room", 1, {NET(15000)}, ROOM, NOTHING, 2380, 0},
};
#define SCENARIOS (sizeof scenarios / sizeof scenarios[0])


typedef struct
{
    double rms, worst;     // of the offset, us
    double frequency_ppb;  // RMS
    double misses;         // share of the time the truth was outside the distance
    double distance;       // mean
    double polls;          // a day, over all servers
    double changes;        // of who is in, a day
    double steps;          // the mean jump of the answer at such a change, us
    double hour_rms;       // of the offset over the first hour
} Outcome;


static double crystal_ppm(Crystal crystal, double t, double phase)
{
    double day = fmod(t, DAY), room = 0.2 * sin(TURN * t / 21600 + phase);
    switch (crystal)
    {
    case ROOM:
        return room;
    case SUN:
        return day > 32400 && day < 54000 ? 0.5 * sin(TURN * (day - 32400) / 3600) : 0;
    case SHOCK:
        return room + 5 * (fmin(fmax((day - 43200) / 300, 0), 1) - fmin(fmax((day - 46800) / 300, 0), 1));
    default:
        return 0;
    }
}


// The stand-in for selection. The most-held stretch by Marzullo's method: it begins at some
// interval's lower end, so only those are tried. Fills in who holds it, and gives how many do.
static int agree(const SmolTimeLine *lines, const bool *heard, int count, int64_t now_us, bool *agrees)
{
    int64_t low[5], high[5], at = 0;
    int most = 0;
    for (int i = 0; i < count; i++)
    {
        int64_t offset = smol_time_line_offset_at(&lines[i], now_us), distance = smol_time_line_distance_us(&lines[i], now_us);
        low[i] = offset - distance;
        high[i] = offset + distance;
    }
    for (int i = 0; i < count; i++)
    {
        int held = 0;
        for (int j = 0; j < count && heard[i]; j++)
        {
            held += heard[j] && low[j] <= low[i] && high[j] >= low[i];
        }
        if (held > most)
        {
            most = held;
            at = low[i];
        }
    }
    for (int i = 0; i < count; i++)
    {
        agrees[i] = heard[i] && low[i] <= at && high[i] >= at;
    }
    return most;
}


static Outcome simulate(const Scenario *scenario, Method method, int runs, int days, uint64_t first_seed)
{
    Outcome out;
    double sum2 = 0, frequency2 = 0, distances = 0, steps = 0, hour2 = 0;
    long asked = 0, missed = 0, polls = 0, changes = 0, hour = 0;
    memset(&out, 0, sizeof out);
    for (int run = 0; run < runs; run++)
    {
        SmolTimeLine lines[5];
        SmolTimePoll poll[5];
        SmolTimeCombine combine;
        SmolTimeCombineResult before = {0, 0, 0, 0};
        uint64_t seed = (first_seed + (uint64_t)run) * 1000003;
        double lasting[5], phase = TURN * chance(&seed), rate = fmax(fmin(3 * normal(&seed), 10), -10);
        double truth = 0, queue = 0; // UTC - local, over BASE
        double extra = 0;
        long next[5];
        int followed = 0, shifted = 0;
        bool heard[5] = {false};
        smol_time_combine_reset(&combine);
        for (int i = 0; i < scenario->count; i++)
        {
            const Server *s = &scenario->servers[i];
            smol_time_line_reset(&lines[i]);
            smol_time_poll_reset(&poll[i], s->shortest_s, method == FIXED_128 ? s->shortest_s : s->longest_s);
            lasting[i] = fmax(fmin(0.1 * normal(&seed), 0.45), -0.45);
            next[i] = 5 + 3 * i;
        }
        for (long t = 1; t < (long)days * DAY; t++)
        {
            long day = t % DAY;
            int64_t now_us = BOOT + (int64_t)t * US_PER_S;
            double ppm = rate + crystal_ppm(scenario->crystal, (double)t, phase);
            bool eventful = day >= 32400;
            bool polled = false;
            truth += ppm;
            if (t % 60 == 0)
            {
                // The uplink's queue: 1 ms as a rule, all one way, wandering with a memory of half an hour.
                queue = fmax(queue + (1000 - queue) / 30 + 500 * sqrt(2.0 / 30) * normal(&seed), 0);
                if (method == HINTED)
                {
                    // It knows ten minutes late, both ways.
                    bool moving = (scenario->crystal == SUN && day > 33000 && day < 54600)
                                  || (scenario->crystal == SHOCK && day > 43800 && day < 47700);
                    for (int i = 0; i < scenario->count; i++)
                    {
                        smol_time_poll_set_limits(&poll[i], scenario->servers[i].shortest_s,
                                                  moving ? scenario->servers[i].shortest_s : scenario->servers[i].longest_s);
                    }
                }
            }
            if (scenario->event == RATE_LIMIT && day == 32400)
            {
                for (int i = 0; i < scenario->count; i++)
                {
                    smol_time_poll_set_limits(&poll[i], 1024, 1024);
                }
            }
            for (int i = 0; i < scenario->count; i++)
            {
                const Server *s = &scenario->servers[i];
                SmolTimeLineSample sample;
                double delay = s->delay_us * (1 + 0.2 * chance(&seed));
                double offset = truth + lasting[i] * s->delay_us + (2 * chance(&seed) - 1) * s->noise * delay / 2;
                double held = scenario->event == WIFI && eventful && day < 54000 ? 0.4 : 0.1;
                if (t < next[i])
                {
                    continue;
                }
                polls++;
                next[i] = t + (lines[i].held == 0 ? 64 : smol_time_poll_interval_s(&poll[i]));
                if ((scenario->event == LAN_GONE && i == 0 && eventful && day < 50400)
                    || (scenario->event == ALL_GONE && eventful && day < 43200)
                    || (scenario->event == LOSSY && chance(&seed) < 0.333))
                {
                    continue;
                }
                if (s->internet)
                {
                    delay += queue;
                    offset += queue / 2;
                    if (scenario->event == ROUTE && eventful)
                    {
                        delay += 8000;
                        offset += 4000;
                    }
                }
                if (chance(&seed) < held)
                {
                    double held_up = 10000 * chance(&seed);
                    delay += held_up;
                    offset += (chance(&seed) < 0.5 ? -0.5 : 0.5) * held_up;
                }
                if (scenario->event == LIAR && i == 1)
                {
                    extra = eventful ? 20.0 * (double)(day - 32400) : 0;
                    offset += extra;
                }
                if (scenario->event == JUMP && i == 0 && eventful && day < 43200)
                {
                    offset += 50000;
                }
                if (scenario->event == SHIFTS && i == 0)
                {
                    shifted = t % 10800 < 1 + (long)smol_time_poll_interval_s(&poll[i]) ? 6 : shifted;
                    offset += shifted > 0 ? 200 : 0;
                    shifted -= shifted > 0;
                }
                sample.local_us = now_us;
                sample.offset_us = BASE + llround(offset);
                sample.delay_us = (uint32_t)delay;
                sample.server_error_us = 22;
                smol_time_poll_update(&poll[i], &lines[i], &sample); // before the line has it
                smol_time_line_add(&lines[i], &sample);
                next[i] = t + (lines[i].held == 1 ? 64 : smol_time_poll_interval_s(&poll[i]));
                heard[i] = true;
                polled = true;
            }
            if (polled || t % 32 == 0)
            {
                SmolTimeCombineInput input;
                SmolTimeCombineResult result;
                int answering = 0, best = -1, most;
                memset(&input, 0, sizeof input);
                most = agree(lines, heard, scenario->count, now_us, input.agrees);
                for (int i = 0; i < scenario->count; i++)
                {
                    input.lines[i] = heard[i] ? &lines[i] : NULL;
                    answering += heard[i];
                    if (input.agrees[i] && (best < 0 || smol_time_line_distance_us(&lines[i], now_us)
                                                        < smol_time_line_distance_us(&lines[best], now_us)))
                    {
                        best = i;
                    }
                }
                if (best < 0)
                {
                    continue;
                }
                // Keep to one server while it agrees, unless another's distance is under half of its.
                if (!input.agrees[followed] || smol_time_line_distance_us(&lines[best], now_us)
                                               < smol_time_line_distance_us(&lines[followed], now_us) / 2)
                {
                    followed = best;
                }
                input.followed = followed;
                input.majority = 2 * most > answering;
                input.local_us = now_us;
                smol_time_combine_update(&combine, &input, &result);
                if (method == FOLLOWED)
                {
                    result.offset_us = smol_time_line_offset_at(&lines[followed], now_us);
                    result.frequency_ppb = smol_time_line_frequency_ppb(&lines[followed]);
                    result.used = 1u << followed;
                }
                if (t > 7200 && result.used != before.used)
                {
                    double total = 0, old = 0;
                    for (int i = 0; i < scenario->count; i++)
                    {
                        if (before.used >> i & 1u)
                        {
                            double weight = 1 / combine_variance(&lines[i]);
                            total += weight;
                            old += weight * (double)(smol_time_line_offset_at(&lines[i], now_us) - result.offset_us);
                        }
                    }
                    steps += fabs(old / total);
                    changes++;
                }
                before = result;
                if (t % 32 == 0)
                {
                    double error = (double)(result.offset_us - BASE) - truth;
                    int64_t apart = llabs(result.offset_us - smol_time_line_offset_at(&lines[followed], now_us));
                    double distance = (double)(smol_time_line_distance_us(&lines[followed], now_us) + apart);
                    if (t <= 3600)
                    {
                        hour2 += error * error;
                        hour++;
                        continue;
                    }
                    sum2 += error * error;
                    out.worst = fmax(out.worst, fabs(error));
                    frequency2 += pow(result.frequency_ppb - 1000 * ppm, 2);
                    missed += fabs(error) > distance;
                    distances += distance;
                    asked++;
                }
            }
        }
    }
    out.rms = sqrt(sum2 / (double)asked);
    out.frequency_ppb = sqrt(frequency2 / (double)asked);
    out.misses = (double)missed / (double)asked;
    out.distance = distances / (double)asked;
    out.polls = (double)polls / runs / days;
    out.changes = (double)changes / runs / (days - 1.0 / 12);
    out.steps = changes > 0 ? steps / (double)changes : 0;
    out.hour_rms = sqrt(hour2 / (double)hour);
    return out;
}


static void results_table(uint64_t first_seed)
{
    printf("All three modules together, 40 runs of two days. Offset error of the answer, us RMS after the first hour, by how\n"
           "the clock works: every server at 128 s; the followed server alone; the modules; and the modules with a clock that\n"
           "cuts the longest interval ten minutes after its temperature starts to move. The rest is for the modules.\n"
           "'outside' is the share of the time the truth was outside the distance.\n\n");
    printf("%-26s | %6s %8s %7s %6s | %6s %5s | %5s %5s | %8s %8s | %7s %6s | %5s\n", "", "128 s", "followed", "modules",
           "hinted", "worst", "ppb", "polls", "128 s", "distance", "outside", "changes", "step", "hour 1");
    printf("%-26s | %30s | %6s %5s | %11s | %8s %8s | %7s %6s | %5s\n", "servers", "us RMS", "us", "RMS", "a day", "us", "%",
           "a day", "us", "us");
    for (size_t i = 0; i < SCENARIOS; i++)
    {
        Outcome fixed = simulate(&scenarios[i], FIXED_128, 40, 2, first_seed);
        Outcome alone = simulate(&scenarios[i], FOLLOWED, 40, 2, first_seed);
        Outcome all = simulate(&scenarios[i], MODULES, 40, 2, first_seed);
        printf("%-26s | %6.0f %8.0f %7.0f", scenarios[i].name, fixed.rms, alone.rms, all.rms);
        if (scenarios[i].crystal == SUN || scenarios[i].crystal == SHOCK)
        {
            Outcome hinted = simulate(&scenarios[i], HINTED, 40, 2, first_seed);
            printf(" %6.0f |", hinted.rms);
        }
        else
        {
            printf(" %6s |", "");
        }
        printf(" %6.0f %5.0f | %5.0f %5.0f | %8.0f %8.3f | %7.1f %6.0f | %5.0f\n", all.worst, all.frequency_ppb, all.polls,
               fixed.polls, all.distance, 100 * all.misses, all.changes, all.steps, all.hour_rms);
        fflush(stdout);
    }
}


// For CI. The random numbers are fixed, so it gives the same answer every time.
static int check(void)
{
    int failed = 0;
    printf("%-26s | %15s | %17s | %15s\n", "", "us RMS, at most", "outside %, at most", "polls, at most");
    for (size_t i = 0; i < SCENARIOS; i++)
    {
        const Scenario *s = &scenarios[i];
        Outcome all = simulate(s, MODULES, 10, 2, 1), fixed = simulate(s, FIXED_128, 10, 2, 1);
        // Fewer polls for the same error is the point of smol_time_poll: at most half of those at 128 s.
        double most_polls = s->event == RATE_LIMIT ? fixed.polls : fixed.polls / 2;
        bool good = all.rms <= s->most_rms_us && all.misses <= s->most_misses && all.polls <= most_polls;
        printf("%-26s | %7.0f %7.0f | %8.3f %8.3f | %7.0f %7.0f | %s\n", s->name, all.rms, s->most_rms_us, 100 * all.misses,
               100 * s->most_misses, all.polls, most_polls, good ? "pass" : "FAIL");
        failed += !good;
    }
    printf("%d of %d scenarios failed\n", failed, (int)SCENARIOS);
    return failed != 0;
}


int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "check") == 0)
    {
        return check();
    }
    results_table(argc > 1 ? strtoull(argv[1], NULL, 10) : 1);
    return 0;
}

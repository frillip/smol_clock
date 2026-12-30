/*
 * smol_time_line alone, against a simulated crystal and path: each poll's sample goes in, and until the next poll
 * its prediction of UTC - local, its frequency and its bounds are compared with the truth.
 *
 *     bench_line        the figures, seeds 1 to 40
 *     bench_line 41     the same, seeds 41 to 80
 *     bench_line check  both, and fails if one of the limits beside the scenarios is passed
 *
 * Whichever way it is run, no true time may be outside the distance.
 */
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#include "smol_time_line.h"

struct Scenario {
    const char *name;
    double wander_ppm, wander_s, step_ppm; // the crystal: a sine, a step at 12 h
    double delay_us, jitter_us, asymmetry; // round trip, added noise, lopsided share
    double burst_share, burst_us;          // exchanges held up one way
    int interval_s;
    double shift_us; int shift_polls, shift_every_s; // the path moved for a few polls
    int limit_us[2]; // the most RMS error allowed, for each set of seeds
    int in_bound;    // the least share of the time that the frequency is within its bound, %
};
static const Scenario scenarios[] = {
    {"A LAN, steady, 512 s", 0, 21600, 0, 2500, 500, 0.3, 0, 0, 512, 0, 0, 0, {154, 151}, 99},
    {"B LAN, wander 0.2 ppm / 6 h, 512 s", 0.2, 21600, 0, 2500, 500, 0.3, 0, 0, 512, 0, 0, 0, {236, 235}, 0},
    {"C as B, 0.4 ppm step at 12 h", 0.2, 21600, 0.4, 2500, 500, 0.3, 0, 0, 512, 0, 0, 0, {245, 244}, 0},
    {"D Internet, 512 s", 0.1, 21600, 0, 10000, 3000, 1.0, 0, 0, 512, 0, 0, 0, {2108, 2063}, 99},
    {"E LAN, bursts, 0.5 ppm / 1 h, 128 s", 0.5, 3600, 0, 2500, 500, 0.1, 0.1, 10000, 128, 0, 0, 0, {135, 137}, 0},
    {"F as E, 512 s", 0.5, 3600, 0, 2500, 500, 0.1, 0.1, 10000, 512, 0, 0, 0, {330, 325}, 0},
    {"G LAN, bursts, 0.2 ppm / 6 h, 128 s", 0.2, 21600, 0, 2500, 500, 0.1, 0.1, 10000, 128, 0, 0, 0, {58, 61}, 0},
    {"H as G, 512 s", 0.2, 21600, 0, 2500, 500, 0.1, 0.1, 10000, 512, 0, 0, 0, {135, 133}, 0},
    {"I path +200 us x 6 polls / 90 min, 128 s", 0.2, 21600, 0, 2300, 800, 0.1, 0.05, 10000, 128, 200, 6, 5400, {112, 113}, 0},
};

// Returns how many scenarios passed a limit; limits is which set of them, -1 for none.
static int run(const int FIRST, int limits) {
    const int SEEDS = 40;
    int failed = 0;
    printf("%-42s %7s %7s %8s %9s %9s %9s\n", "scenario (40 seeds, a day each)", "RMS us", "p99 us",
           "worst us", "f RMS ppb", "f in bnd", "UTC misses");
    for (const Scenario &s : scenarios) {
        double sq = 0, fsq = 0, worst = 0; long n = 0, fin = 0, in = 0; // every 8 s: n checks, in = UTC inside the distance
        std::vector<float> all;
        for (int seed = FIRST; seed < FIRST + SEEDS; seed++) {
            std::mt19937_64 rng(seed);
            std::uniform_real_distribution<double> u(0, 1);
            SmolTimeLine est; smol_time_line_reset(&est);
            // From 0: near 1.8e15 a double's step is 0.25 us, and the crystal's rate would be rounded to it.
            double truth = 0; int polls = 0; int64_t next = 10;
            for (int64_t t = 1; t <= 86400; t++) {
                double ppm = -2.9 + s.wander_ppm * sin(2 * M_PI * t / s.wander_s) + (t > 43200 ? s.step_ppm : 0);
                truth += ppm;
                if (t == next) {
                    double delay = s.delay_us + s.jitter_us * u(rng);
                    double off = truth + (2 * u(rng) - 1) * s.asymmetry * delay / 2;
                    if (s.shift_every_s && t > 3600 && t % s.shift_every_s < s.shift_polls * s.interval_s) off += s.shift_us;
                    if (u(rng) < s.burst_share) { double e = s.burst_us * u(rng); delay += e; off += (u(rng) < .5 ? -.5 : .5) * e; }
                    SmolTimeLineSample x = {t * 1000000, llround(off), (uint32_t)delay, 22};
                    smol_time_line_add(&est, &x);
                    polls++; next += polls < 4 ? 64 << (polls - 1) : s.interval_s;
                }
                if (t > 3600 && t % 8 == 0) {
                    double e = (double)smol_time_line_offset_at(&est, t * 1000000) - truth;
                    double f = smol_time_line_frequency_ppb(&est) - ppm * 1000, fb = smol_time_line_frequency_bound_ppb(&est);
                    double d = (double)smol_time_line_distance_us(&est, t * 1000000);
                    n++; sq += e * e; fsq += f * f; worst = std::max(worst, fabs(e));
                    fin += fabs(f) <= fb; in += fabs(e) <= d; all.push_back(fabs(e));
                }
            }
        }
        std::nth_element(all.begin(), all.begin() + all.size() * 99 / 100, all.end());
        const double rms = sqrt(sq / n), share = 100.0 * fin / n;
        const bool good = n == in && (limits < 0 || (rms <= s.limit_us[limits] && share >= s.in_bound));
        failed += !good;
        printf("%-42s %7.0f %7.0f %8.0f %9.0f %8.1f%% %10ld%s\n", s.name, rms, all[all.size() * 99 / 100],
               worst, sqrt(fsq / n), share, n - in, good ? "" : "  FAILED");
    }
    return failed;
}


int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "check") == 0)
        return run(1, 0) + run(41, 1) != 0;
    return run(argc > 1 ? atoi(argv[1]) : 1, -1) != 0;
}

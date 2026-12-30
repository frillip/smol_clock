/*
 * smol_time_clock against a simulated crystal and server, every second for a day:
 * its uncertainty must bound its true error, whatever each path's asymmetry
 * (within half the round trip, as NTP assumes), with the crystal wandering
 * and stepping in frequency, and Wi-Fi delaying some exchanges a lot, one
 * way. Each run twice: steered by the clock's own window (no estimate), and
 * by the server's line (core/smol_time_line.h) as smol_time_client.cpp steers it, to compare the
 * true error.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include <smol_time_clock.h>
#include <core/smol_time_line.h>

static SmolTimeClock esp_clock;
static int failures, checks;
#define CHECK(cond)                                          \
    do                                                       \
    {                                                        \
        checks++;                                            \
        if (!(cond))                                         \
        {                                                    \
            failures++;                                      \
            printf("  FAIL line %d: %s\n", __LINE__, #cond); \
        }                                                    \
    } while (0)

#define COMPENSATED_SPAN_S 1800U // as smol_time_client.cpp
#define EPOCH_US 1800000000000000LL

typedef struct
{
    const char *name;
    double ppm;          // the crystal's error, local slow
    double wander_ppm;   // a swing on top of it ...
    double wander_s;     // ... over this period
    double step_ppm;     // a step at 12 h (the room warms)
    double delay_us;     // round trip
    double jitter_us;    // added to it, at random
    double asymmetry;    // of the half round trip, the share the path is lopsided, +/-
    bool worst;          // the asymmetry always at its full extent, one way
    double burst_share;  // exchanges Wi-Fi holds up ...
    double burst_us;     // ... by up to this, all one way
    int interval_s;
    double shift_us;     // the path shifted by this, one way, ...
    int shift_polls;     // ... for this many polls ...
    int shift_every_s;   // ... this often (as seen 2026-11-22 on the LAN)
    bool compensated;    // temp_comp active: lines at least COMPENSATED_SPAN_S long
} Scenario;

typedef struct
{
    double rms_us;
    double worst_us;
    double bound_us;
    long violations;
    double worst_ratio;
} Result;

static double uniform(void)
{
    return (double)rand() / RAND_MAX;
}


static Result run(const Scenario *s, bool lines, unsigned seed)
{
    // Truth: UTC - local less EPOCH_US, in us, as the crystal runs. Kept near
    // zero, as a double near 1.8e15 moves in steps of 0.25 us: a crystal's 0.05 ppm
    // a second was lost in them, and its wander ran in jumps.
    double truth = 0.0;
    double squares = 0.0, bound_sum = 0.0;
    long seconds = 0;
    int64_t next_poll = 10;
    int polls = 0;
    int64_t local;
    SmolTimeLine line;
    Result result = {0.0, 0.0, 0.0, 0, 0.0};

    srand(seed);
    smol_time_clock_init(&esp_clock);
    smol_time_line_reset(&line);
    smol_time_line_set_least_span(&line, s->compensated ? COMPENSATED_SPAN_S : 0U);
    for (local = 1; local <= 86400; local++)
    {
        double ppm = s->ppm + s->wander_ppm * sin(2.0 * M_PI * local / s->wander_s) +
                     (local > 43200 ? s->step_ppm : 0.0);

        truth += ppm; // a second of local time: UTC runs ppm us further
        if (local == next_poll)
        {
            SmolTimeClockSample sample;
            double delay = s->delay_us + s->jitter_us * uniform();
            double lopsided = s->worst ? 1.0 : (2.0 * uniform() - 1.0) * s->asymmetry;
            double offset = truth + lopsided * delay / 2.0;

            if (s->shift_every_s > 0 && local > 3600 &&
                local % s->shift_every_s < (int64_t)s->shift_polls * s->interval_s)
            {
                offset += s->shift_us;
            }

            if (uniform() < s->burst_share)
            {
                // Held up one way: the offset is off by half the extra.
                double extra = s->burst_us * uniform();

                delay += extra;
                offset += (uniform() < 0.5 ? -0.5 : 0.5) * extra;
            }
            sample.local_us = local * 1000000LL;
            sample.offset_us = EPOCH_US + (int64_t)llround(offset);
            sample.delay_us = (int64_t)delay;
            sample.root_delay_us = 15;
            sample.root_dispersion_us = 15;
            sample.stratum = 1;
            if (lines)
            {
                SmolTimeLineSample entry = {sample.local_us, sample.offset_us, (uint32_t)sample.delay_us,
                                            15 / 2 + 15};
                SmolTimeClockEstimate estimate;

                smol_time_line_add(&line, &entry);
                estimate.offset_us = smol_time_line_offset_at(&line, sample.local_us);
                estimate.frequency_known = smol_time_line_samples(&line) > 0;
                estimate.frequency_ppb = (int32_t)llround(smol_time_line_frequency_ppb(&line));
                estimate.skew_ppb = (int32_t)llround(smol_time_line_frequency_bound_ppb(&line));
                (void)smol_time_clock_update(
                    &esp_clock, &sample, sample.local_us, 2LL * s->interval_s * 1000000,
                    smol_time_clock_is_valid(&esp_clock) ? &estimate : NULL);
            }
            else
            {
                (void)smol_time_clock_update(&esp_clock, &sample, sample.local_us,
                                             2LL * s->interval_s * 1000000, NULL);
            }
            polls++;
            next_poll += polls < 4 ? 64 << (polls - 1) : s->interval_s;
        }
        // Judged from the second hour, once both have learnt the frequency.
        if (local > 3600)
        {
            int64_t now = local * 1000000LL;
            double error =
                (double)(smol_time_clock_utc_us(&esp_clock, now) - now - EPOCH_US) - truth;
            double bound = smol_time_clock_uncertainty_ns(&esp_clock, now) / 1000.0;

            seconds++;
            squares += error * error;
            if (fabs(error) > result.worst_us)
            {
                result.worst_us = fabs(error);
            }
            if (fabs(error) > bound)
            {
                result.violations++;
            }
            if (fabs(error) / bound > result.worst_ratio)
            {
                result.worst_ratio = fabs(error) / bound;
            }
            bound_sum += bound;
        }
    }
    result.rms_us = sqrt(squares / seconds);
    result.bound_us = bound_sum / seconds;
    return result;
}


int main(void)
{
    static const Scenario scenarios[] = {
        {"LAN, steady, 512 s", -2.9, 0.0, 21600, 0.0, 2500, 500, 0.3, false, 0.0, 0, 512, 0.0, 0, 0, false},
        {"LAN, wander 0.2 ppm / 6 h, 512 s", -2.9, 0.2, 21600, 0.0, 2500, 500, 0.3, false, 0.0, 0,
         512},
        {"LAN, wander, 0.4 ppm step, 512 s", 0.9, 0.2, 21600, 0.4, 2500, 500, 0.3, false, 0.0, 0,
         512},
        {"Internet, lopsided at random, 512 s", 1.0, 0.1, 21600, 0.0, 10000, 3000, 1.0, false, 0.0,
         0, 512, 0.0, 0, 0, false},
        {"Internet, always lopsided, 512 s", 1.0, 0.1, 21600, 0.0, 10000, 3000, 1.0, true, 0.0, 0,
         512},
        {"LAN, wander, 1024 s", -2.9, 0.2, 21600, 0.0, 2500, 500, 0.3, false, 0.0, 0, 1024, 0.0, 0, 0, false},
        // As seen: the crystal swinging 0.5 ppm over an hour, a tenth of the
        // exchanges held up by Wi-Fi by up to 10 ms.
        {"LAN, Wi-Fi bursts, swinging, 128 s", -2.9, 0.5, 3600, 0.0, 2500, 500, 0.1, false, 0.1,
         10000, 128, 0.0, 0, 0, false},
        {"LAN, Wi-Fi bursts, swinging, 512 s", -2.9, 0.5, 3600, 0.0, 2500, 500, 0.1, false, 0.1,
         10000, 512, 0.0, 0, 0, false},
        {"LAN, Wi-Fi bursts, slow wander, 128 s", -2.9, 0.2, 21600, 0.0, 2500, 500, 0.1, false, 0.1,
         10000, 128, 0.0, 0, 0, false},
        {"LAN, Wi-Fi bursts, slow wander, 512 s", -2.9, 0.2, 21600, 0.0, 2500, 500, 0.1, false, 0.1,
         10000, 512, 0.0, 0, 0, false},
        // As seen 2026-11-22: the path shifting by 200 us for a few polls,
        // every hour or two, with the crystal compensated.
        {"LAN, path shifts 200 us x 3 polls, 128 s", -2.9, 0.2, 21600, 0.0, 2300, 800, 0.1, false,
         0.05, 10000, 128, 200, 3, 7200, true},
        {"LAN, path shifts 200 us x 6 polls, 128 s", -2.9, 0.2, 21600, 0.0, 2300, 800, 0.1, false,
         0.05, 10000, 128, 200, 6, 5400, true},
        {"LAN, path shifts 200 us x 1 poll, 512 s", -2.9, 0.2, 21600, 0.0, 2300, 800, 0.1, false,
         0.05, 10000, 512, 200, 1, 7200, true},
    };
    unsigned seed = 7;

    printf("esp_clock, a day each: RMS and worst true error, mean bound; window -> lines\n");
    for (const Scenario &s : scenarios)
    {
        Result window = run(&s, false, seed);
        Result line = run(&s, true, seed);

        printf("  %-38s RMS %5.0f -> %5.0f us, worst %6.0f -> %6.0f us, bound %6.0f -> %6.0f us, "
               "error / bound <= %.2f\n",
               s.name, window.rms_us, line.rms_us, window.worst_us, line.worst_us, window.bound_us,
               line.bound_us, line.worst_ratio > window.worst_ratio ? line.worst_ratio
                                                                    : window.worst_ratio);
        CHECK(window.violations == 0);
        CHECK(line.violations == 0);
        // Where Wi-Fi holds exchanges up, the lines do much better. (With
        // the crystal wandering slowly through steady noise the window can
        // do better: a line lags the wander.)
        if (s.burst_share > 0.0)
        {
            CHECK(line.rms_us < window.rms_us * 0.9 && line.worst_us < window.worst_us * 0.7);
        }
        seed++;
    }

    printf("Drift allowance: a young line's skew believed up to the crystal's tolerance\n");
    {
        SmolTimeClockSample sample = {};
        SmolTimeClockEstimate estimate = {};

        smol_time_clock_init(&esp_clock);
        sample.local_us = 1000000;
        sample.offset_us = 1000;
        sample.delay_us = 2000;
        smol_time_clock_update(&esp_clock, &sample, sample.local_us, 256000000, NULL);
        CHECK(smol_time_clock_drift_ppb(&esp_clock) == 50000); // no frequency yet
        estimate.offset_us = 1000;
        estimate.frequency_known = true;
        estimate.skew_ppb = 600000; // three samples: Student's t on one degree of freedom
        sample.local_us = 65000000;
        smol_time_clock_update(&esp_clock, &sample, sample.local_us, 256000000, &estimate);
        CHECK(smol_time_clock_drift_ppb(&esp_clock) == SMOL_TIME_CLOCK_DRIFT_YOUNG_PPB);
        estimate.skew_ppb = 300; // a full line
        sample.local_us = 129000000;
        smol_time_clock_update(&esp_clock, &sample, sample.local_us, 256000000, &estimate);
        CHECK(smol_time_clock_drift_ppb(&esp_clock) == 300 + SMOL_TIME_CLOCK_DRIFT_FLOOR_PPB);
    }

    printf("Drift allowance, window fits: up to the crystal's tolerance below six samples\n");
    {
        // A crystal at 0 ppm, the exchanges +/-2 ms lopsided by turns: the
        // fit's standard error is ppm-sized while it has few samples.
        static const int64_t lopsided_us[] = {0, 2000, -2000, 2000, -2000, 2000, -2000, 2000};
        SmolTimeClockSample sample = {};
        int64_t young = -1;
        int64_t grown = -1;

        smol_time_clock_init(&esp_clock);
        for (int index = 0; index < 8; index++)
        {
            sample.local_us = 1000000 + index * 64000000LL;
            sample.offset_us = 1000 + lopsided_us[index];
            sample.delay_us = 2000;
            smol_time_clock_update(&esp_clock, &sample, sample.local_us, 256000000, NULL);
            const SmolTimeClockStatus *status = smol_time_clock_status(&esp_clock);
            if (status->frequency_samples >= 2 &&
                status->frequency_used < SMOL_TIME_CLOCK_YOUNG_SAMPLES && young < 0)
            {
                young = smol_time_clock_drift_ppb(&esp_clock);
                printf("  %u samples: 3 x SE + floor %lld ppb\n", status->frequency_used,
                       (long long)young);
            }
            if (status->frequency_used >= SMOL_TIME_CLOCK_YOUNG_SAMPLES)
            {
                grown = smol_time_clock_drift_ppb(&esp_clock);
            }
        }
        CHECK(young > SMOL_TIME_CLOCK_DRIFT_MAX_PPB && young <= SMOL_TIME_CLOCK_DRIFT_YOUNG_PPB);
        printf("  %u samples: %lld ppb\n", smol_time_clock_status(&esp_clock)->frequency_used,
               (long long)grown);
        CHECK(grown > 0 && grown <= SMOL_TIME_CLOCK_DRIFT_MAX_PPB);
    }
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

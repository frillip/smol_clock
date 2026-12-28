/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phil Martin
 *
 * See smol_time_line.h. READING-GUIDE.md ties each function to its section of the primer.
 */
#include "smol_time_line.h"

#include <math.h>
#include <string.h>

#include "smol_time_line_t.h"

#define HELD SMOL_TIME_LINE_HELD
#define US_PER_S 1000000

// The crystal's tolerance. Specification, section 1.
#define LINE_TOLERANCE_PPM 20.0

// How far the crystal's mean rate may stray from its recent average. Specification, section 1, has 0.5 ppm in
// an hour, and the bench's scenario E swings 1 ppm from end to end. Agreed with Phil for normal use: a crystal
// that is deliberately heated or knocked goes beyond it.
#define LINE_MOVEMENT_PPM 1.0

// The span of that "recent average". An Internet server's 10 ms round trip pins the mean rate over 10 000 s to
// +- 10 ms / 10 000 s = 1 ppm, which is as much as LINE_MOVEMENT_PPM allows anyway. A longer span would
// tighten little, and would ask the crystal to stay put for longer.
#define LINE_RECENT_S 10000.0

// What whole microseconds can hide: 0.5 us in half the round trip, 0.5 us in the offset, 0.5 us in the
// prediction, rounded up.
#define LINE_ROUNDING_US 2.0

// Excess delay is measured from the fastest of this many newest samples, so that a lasting change of route is
// forgotten. If all of them were held up the measure would be wrong. With a quarter held up (the worst D-2
// asks about) that is 0.25^10, about once in four years of polls at 128 s. With 0.25^9 it is once a year.
#define LINE_FASTEST_OF 10

// The median of |x| for normal noise of standard deviation 1, which turns a median into a standard deviation.
// Any table of the normal distribution: it is the 75 % point. Used so by Huber, Robust Statistics (1981).
#define LINE_NORMAL_MEDIAN 0.6745

// With no samples to go by, a path may be lopsided by anything from all one way to all the other. The error is
// then uniform over +- delay / 2, whose standard deviation is delay / sqrt(12).
#define LINE_UNIFORM 3.4641

// How many misses that starting value counts for. By simulation (sim_line, table 1) the logarithm of the
// estimate from K misses has a variance of about 2.2 / K. The starting value is taken as good to a factor of
// 4.5, one standard deviation, or 1.5 in the logarithm: 2.2 / 1.5^2 = 1.
#ifndef LINE_PRIOR_MISSES
#define LINE_PRIOR_MISSES 1.0
#endif

// The estimate from the misses is never taken below the starting value by more than three of those standard
// deviations, exp(3 * 1.5) = 90. It matters only when over half the misses are zero.
#define LINE_PRIOR_LEAST 90.0

// Rounds of reweighting. By simulation one round after the start already agrees with thirty; the second is a
// margin (sim_line, table 1). Fixed, so that the time taken is too.
#define LINE_SIGMA_ROUNDS 2

// Two samples always fit a line exactly, so three is the fewest that say anything about it.
#define LINE_LEAST 3

// Lines with fewer effective samples than this may not veto a longer one. A line through n equal, evenly
// spaced samples, used half a poll ahead, has an error of 1.02 samples at n = 4 and 0.91 at n = 5. So 5 is the
// first that predicts better than a single sample does. The 0.0001 is for rounding.
#ifndef LINE_ENOUGH
#define LINE_ENOUGH 4.9999
#endif

/*
 * D-1, as changed by agreement on 2026-12-27: the line uses half the length the rule finds, with wider bars.
 *
 * By the time the bars part, the line is already too long. Its lag grows as the square of the length n and its
 * noise falls as 1 / sqrt(n), so the total is least when the lag is half the noise. The bars part when the lag
 * is about 2.4 x LINE_ICI_WIDTH of the noise (the longer line's bar and a half-length one's), 2.9 for a width
 * of 1.2. That makes the best length (1 / (2 x 2.9))^(1 / 2.5) = 0.5 of the one found.
 *
 * The width, half that of the bars, in standard errors: every scenario of the bench passes on seeds 1 to 40
 * from 0.9 to 1.5 (tools/sweep.sh), and this is the middle. Lower favours a moving crystal, higher a
 * steady one.
 */
#ifndef LINE_SHARE
#define LINE_SHARE 0.5
#endif
#ifndef LINE_ICI_WIDTH
#define LINE_ICI_WIDTH 1.2
#endif

/*
 * What is known of the slope before any sample. The crystal is anywhere within its tolerance, so evenly spread
 * over +- 20 ppm, which has a standard deviation of 20 / sqrt(3) = 11.5 ppm. Its precision, 1 / variance, adds
 * to that of the samples (Bayes with normal errors: Gelman et al., Bayesian Data Analysis, chapter 2; the same
 * sum is known as ridge regression, Hoerl and Kennard, 1970). It matters while three or four samples span a
 * few minutes. Over an hour or more it is lost beside theirs.
 */
#ifndef LINE_PRIOR_PRECISION
#define LINE_PRIOR_PRECISION (3 / (LINE_TOLERANCE_PPM * LINE_TOLERANCE_PPM))
#endif

// Student's t at 99.9 % is within a factor of two of its value for endless samples (3.29) from 6 degrees of
// freedom, which is 8 samples.
#define LINE_SETTLED_SAMPLES 8

/*
 * The newest sample is stale after an hour, in which the crystal may move 0.5 ppm (specification, section 1), or
 * after four poll gaps if that is longer, so that a lost reply or two at a long poll interval does not unsettle a
 * server. The gap is the shorter of the last two, or one reply after a night's outage would pass for fresh all
 * the next day.
 */
#define LINE_STALE_US (INT64_C(3600) * US_PER_S)
#define LINE_STALE_GAPS 4


static double line_seconds(int64_t later_us, int64_t earlier_us)
{
    return (double)(later_us - earlier_us) / US_PER_S;
}


static const SmolTimeLineSample *line_newest(const SmolTimeLine *line)
{
    return &line->samples[line->held - 1];
}


static uint32_t line_fastest_recent(const SmolTimeLine *line)
{
    int first = line->held > LINE_FASTEST_OF ? line->held - LINE_FASTEST_OF : 0;
    uint32_t fastest = UINT32_MAX;
    for (int i = first; i < line->held; i++)
    {
        if (line->samples[i].delay_us < fastest)
        {
            fastest = line->samples[i].delay_us;
        }
    }
    return fastest;
}


// D-2: a sample held up one way by e is wrong by e / 2. This is the square of that.
static double line_held_up(const SmolTimeLineSample *sample, uint32_t fastest)
{
    double half = sample->delay_us > fastest ? (double)(sample->delay_us - fastest) / 2 : 0;
    return half * half;
}


// The value with half the weight on either side. Sorts both arrays by value on the way. At most 46 values, so
// an insertion sort will do.
static double line_weighted_median(double *value, double *weight, int count)
{
    double total = 0, so_far = 0;
    for (int i = 0; i < count; i++)
    {
        double v = value[i], w = weight[i];
        int j = i;
        for (; j > 0 && value[j - 1] > v; j--)
        {
            value[j] = value[j - 1];
            weight[j] = weight[j - 1];
        }
        value[j] = v;
        weight[j] = w;
        total += w;
    }
    for (int i = 0; i < count; i++)
    {
        so_far += weight[i];
        if (so_far >= total / 2)
        {
            return value[i];
        }
    }
    return value[count - 1];
}


// How far each sample is from the straight line between its two neighbours.
typedef struct
{
    int    count;
    double size[HELD]; // |miss|, scaled so that its standard deviation is one sample's, whatever the spacing
    double hold[HELD]; // the variance that hold-ups may have added to it, on the same scale
} LineMisses;


/*
 * Gasser, Sroka and Jennen-Steinmetz (1986). With neighbours at shares a and b of the way (a + b = 1, the
 * nearer counting for more), the miss is y1 - a y0 - b y2 and its variance is (1 + a^2 + b^2) times a
 * sample's. A steady frequency cancels, for any spacing.
 *
 * A changing one does not. It leaves (rate of change) x (gap before) x (gap after) / 2. At 512 s polls that
 * is up to 114 us for a crystal swinging 0.5 ppm in an hour, and it is taken for noise. See the limit
 * described in READING-GUIDE.md.
 */
static void line_find_misses(const SmolTimeLine *line, uint32_t fastest, LineMisses *misses)
{
    misses->count = line->held > 2 ? line->held - 2 : 0;
    for (int i = 0; i < misses->count; i++)
    {
        const SmolTimeLineSample *s = &line->samples[i];
        double b = line_seconds(s[1].local_us, s[0].local_us) / line_seconds(s[2].local_us, s[0].local_us);
        double a = 1 - b;
        double scale = 1 + a * a + b * b;
        double miss = a * (double)(s[1].offset_us - s[0].offset_us) + b * (double)(s[1].offset_us - s[2].offset_us);
        misses->size[i] = fabs(miss) / sqrt(scale);
        misses->hold[i] = (line_held_up(&s[1], fastest) + a * a * line_held_up(&s[0], fastest)
                           + b * b * line_held_up(&s[2], fastest)) / scale;
    }
}


// Where the search for sigma0 starts: the median of the quarter of the misses with the least hold-up. That
// needs only their order and not sigma0, which is what breaks the circle. A quarter, because with a quarter of
// the samples held up 0.75^3 = 42 % of the misses contain none.
static double line_sigma_start(const LineMisses *misses)
{
    double hold[HELD], size[HELD], equal[HELD];
    int quarter = (misses->count + 3) / 4;
    memcpy(hold, misses->hold, sizeof hold[0] * (size_t)misses->count);
    memcpy(size, misses->size, sizeof size[0] * (size_t)misses->count);
    line_weighted_median(hold, size, misses->count); // for its sorting: carries size along
    for (int i = 0; i < quarter; i++)
    {
        equal[i] = 1;
    }
    return line_weighted_median(size, equal, quarter) / LINE_NORMAL_MEDIAN;
}


// One round: weigh each miss as D-2 does, taking sigma as sigma0, and give the median that results. The
// hold-up only weighs a miss and never shrinks it. Shrinking was tried, and let sigma0 settle at half its true
// value, or elsewhere, depending on the start. `clean` is what the misses amount to in clean ones.
static double line_sigma_round(const LineMisses *misses, double sigma, double *clean)
{
    double size[HELD], weight[HELD];
    *clean = 0;
    memcpy(size, misses->size, sizeof size[0] * (size_t)misses->count);
    for (int i = 0; i < misses->count; i++)
    {
        weight[i] = sigma * sigma / (sigma * sigma + misses->hold[i]);
        *clean += weight[i];
    }
    return line_weighted_median(size, weight, misses->count) / LINE_NORMAL_MEDIAN;
}


// The scatter of a fast exchange.
static double line_sigma0(const SmolTimeLine *line, uint32_t fastest)
{
    LineMisses misses;
    double prior = fmax((double)fastest / LINE_UNIFORM, 1); // 1 us: offsets come in whole ones
    double least = fmax(prior / LINE_PRIOR_LEAST, 1);
    double sigma, clean = 0;
    line_find_misses(line, fastest, &misses);
    if (misses.count == 0)
    {
        return prior;
    }
    sigma = fmax(line_sigma_start(&misses), least);
    for (int round = 0; round < LINE_SIGMA_ROUNDS; round++)
    {
        sigma = fmax(line_sigma_round(&misses, sigma, &clean), least);
    }
    // Averaged as logarithms, as each is good to a factor and not to an amount.
    return exp((clean * log(sigma) + LINE_PRIOR_MISSES * log(prior)) / (clean + LINE_PRIOR_MISSES));
}


// The sums of a weighted least-squares line. Kept up to date a sample at a time (West, 1979), so that trying
// every length costs no more than fitting the longest.
typedef struct
{
    int    count;
    double weight, weight2; // sum of the weights, and of their squares
    double mean_x, mean_y;
    double sxx, sxy, syy;
} LineSums;


// Takes in the sample `back` places before the newest. x in seconds and y in us, both from the newest.
static void line_sums_add(LineSums *sums, const SmolTimeLine *line, uint32_t fastest, int back)
{
    const SmolTimeLineSample *newest = line_newest(line), *s = newest - back;
    double x = line_seconds(s->local_us, newest->local_us);
    double y = (double)(s->offset_us - newest->offset_us);
    double w = 1 / (line->sigma0_us * line->sigma0_us + line_held_up(s, fastest));
    double dx = x - sums->mean_x, dy = y - sums->mean_y;
    sums->count++;
    sums->weight += w;
    sums->weight2 += w * w;
    sums->mean_x += w / sums->weight * dx;
    sums->mean_y += w / sums->weight * dy;
    sums->sxx += w * dx * (x - sums->mean_x);
    sums->sxy += w * dx * (y - sums->mean_y);
    sums->syy += w * dy * (y - sums->mean_y);
}


// D-1, intersecting confidence intervals. Each length predicts the offset half a poll ahead, with an error
// bar. While all the bars share some stretch, a longer line is only removing noise. When the newest bar misses
// that stretch, the line has begun to lag. The length is the last one before that.
static int line_choose_length(const SmolTimeLine *line, uint32_t fastest)
{
    const SmolTimeLineSample *newest = line_newest(line);
    LineSums sums = {0, 0, 0, 0, 0, 0, 0, 0};
    double low = -INFINITY, high = INFINITY, ahead;
    int first = 0, length = line->held, share;
    // The shorter of the last two gaps, as a lost reply doubles one.
    ahead = fmin(line_seconds(newest[0].local_us, newest[-1].local_us),
                 line_seconds(newest[-1].local_us, newest[-2].local_us)) / 2;
    for (int back = 0; back < line->held; back++)
    {
        double at, error, precision;
        line_sums_add(&sums, line, fastest, back);
        // Effective samples (Kish, 1965): n for equal weights, and a held-up sample adds next to nothing.
        if (first == 0 && (sums.count < LINE_LEAST || sums.weight * sums.weight < LINE_ENOUGH * sums.weight2
                           || newest->local_us - newest[-back].local_us < line->least_span_us))
        {
            continue;
        }
        if (first == 0)
        {
            first = sums.count;
        }
        ahead -= sums.mean_x;
        precision = sums.sxx + LINE_PRIOR_PRECISION;
        at = sums.mean_y + sums.sxy / precision * ahead;
        error = sqrt(1 / sums.weight + ahead * ahead / precision);
        ahead += sums.mean_x;
        low = fmax(low, at - LINE_ICI_WIDTH * error);
        high = fmin(high, at + LINE_ICI_WIDTH * error);
        if (low > high)
        {
            length = sums.count - 1;
            break;
        }
    }
    if (first == 0)
    {
        return length; // none was long enough to judge by, so all there are
    }
    share = (int)(length * LINE_SHARE + 0.5);
    return share > first ? share : first;
}


/*
 * Primer, sections 2 to 4: the line through the newest `length` samples, and its errors. Two things are added.
 *
 * The primer's s, here `stretch`, is in units of what the weights promise. Stretching every error by it divides
 * every weight by its square. It is never below 1, as a few samples can lie close to a line by luck.
 *
 * The slope's precision is the samples' (Sxx, so stretched) plus the prior's. The prior is centred on no error
 * at all, so it adds nothing to the top of the fraction, and the slope is drawn towards 0 by as much as the
 * samples fall short. The height at the mean time is independent of the slope and is left alone.
 */
static void line_fit(SmolTimeLine *line, uint32_t fastest, int length)
{
    LineSums sums = {0, 0, 0, 0, 0, 0, 0, 0};
    double left;
    line->used = 0;
    line->stretch = 1;
    if (length < LINE_LEAST)
    {
        return;
    }
    for (int back = 0; back < length; back++)
    {
        line_sums_add(&sums, line, fastest, back);
    }
    left = fmax(sums.syy - sums.sxy * sums.sxy / sums.sxx, 0);
    line->used = length;
    line->stretch = fmax(1, sqrt(left / (length - 2)));
    line->height_us = sums.mean_y;
    line->mean_s = sums.mean_x;
    line->weight = sums.weight / (line->stretch * line->stretch);
    line->precision = sums.sxx / (line->stretch * line->stretch) + LINE_PRIOR_PRECISION;
    line->slope_ppm = sums.sxy / (line->stretch * line->stretch) / line->precision;
}


// What one sample guarantees by itself: the truth was within this of its offset. Primer, section 1.
static double line_hard_us(const SmolTimeLineSample *sample)
{
    return (double)sample->delay_us / 2 + (double)sample->server_error_us + LINE_ROUNDING_US;
}


/*
 * Limits on the crystal's true mean rate from any recent sample to the time asked about. They do not use the
 * line's slope, which may be wrong.
 *
 * Two samples s seconds apart, each good to a hard bound, pin the crystal's mean rate between them:
 *     (difference of offsets +- sum of the bounds) / s
 * If the mean rates over all such spans, and the one from a sample to the time asked about, are within
 * LINE_MOVEMENT_PPM of each other, the last lies within LINE_MOVEMENT_PPM of every pair's limits. So take the
 * highest of the lower limits and the lowest of the upper ones, and widen each by LINE_MOVEMENT_PPM.
 *
 * Where a lower limit is above an upper one by more than LINE_MOVEMENT_PPM, two mean rates did differ by more,
 * and the assumption is proved false. Only the crystal's tolerance is left, until the samples that prove it
 * are older than LINE_RECENT_S. A smaller breach can go unseen.
 */
static void line_rate_limits(SmolTimeLine *line)
{
    const SmolTimeLineSample *newest = line_newest(line);
    double low = -INFINITY, high = INFINITY;
    for (int i = 0; i < line->held; i++)
    {
        const SmolTimeLineSample *a = &line->samples[i];
        if (line_seconds(newest->local_us, a->local_us) > LINE_RECENT_S)
        {
            continue;
        }
        for (int j = i + 1; j < line->held; j++)
        {
            const SmolTimeLineSample *b = &line->samples[j];
            double span = line_seconds(b->local_us, a->local_us);
            double rate = (double)(b->offset_us - a->offset_us) / span;
            double either = (line_hard_us(a) + line_hard_us(b)) / span;
            low = fmax(low, rate - either);
            high = fmin(high, rate + either);
        }
    }
    line->rate_low_ppm = fmax(low - LINE_MOVEMENT_PPM, -LINE_TOLERANCE_PPM);
    line->rate_high_ppm = fmin(high + LINE_MOVEMENT_PPM, LINE_TOLERANCE_PPM);
    if (low - high > LINE_MOVEMENT_PPM || line->rate_low_ppm > line->rate_high_ppm)
    {
        line->rate_low_ppm = -LINE_TOLERANCE_PPM;
        line->rate_high_ppm = LINE_TOLERANCE_PPM;
    }
}


// The prediction, from the newest sample's offset.
static double line_at(const SmolTimeLine *line, int64_t local_us)
{
    if (line->used == 0)
    {
        return 0;
    }
    return line->height_us + line->slope_ppm * (line_seconds(local_us, line_newest(line)->local_us) - line->mean_s);
}


void smol_time_line_reset(SmolTimeLine *line)
{
    memset(line, 0, sizeof *line);
    line->stretch = 1;
}


void smol_time_line_add(SmolTimeLine *line, const SmolTimeLineSample *sample)
{
    uint32_t fastest;
    int64_t gap_us = 0;
    if (line->held > 0)
    {
        gap_us = sample->local_us - line_newest(line)->local_us;
        if (gap_us <= 0)
        {
            return;
        }
    }
    if (line->held > 1)
    {
        int64_t before_us = line_newest(line)[0].local_us - line_newest(line)[-1].local_us;
        gap_us = before_us < gap_us ? before_us : gap_us;
    }
    if (line->held == HELD)
    {
        memmove(line->samples, line->samples + 1, sizeof line->samples[0] * (HELD - 1));
        line->held--;
    }
    line->samples[line->held++] = *sample;
    line->stale_us = gap_us > LINE_STALE_US / LINE_STALE_GAPS ? gap_us * LINE_STALE_GAPS : LINE_STALE_US;
    fastest = line_fastest_recent(line);
    line->sigma0_us = line_sigma0(line, fastest);
    line_fit(line, fastest, line->held < LINE_LEAST ? 0 : line_choose_length(line, fastest));
    line_rate_limits(line);
}


void smol_time_line_set_least_span(SmolTimeLine *line, uint32_t span_s)
{
    line->least_span_us = (int64_t)span_s * US_PER_S;
    if (line->held >= LINE_LEAST)
    {
        uint32_t fastest = line_fastest_recent(line);
        line_fit(line, fastest, line_choose_length(line, fastest));
    }
}


void smol_time_line_shift(SmolTimeLine *line, int64_t delta_us)
{
    for (int i = 0; i < line->held; i++)
    {
        line->samples[i].offset_us += delta_us;
    }
}


int64_t smol_time_line_offset_at(const SmolTimeLine *line, int64_t local_us)
{
    if (line->held == 0)
    {
        return 0;
    }
    return line_newest(line)->offset_us + (int64_t)llround(line_at(line, local_us));
}


double smol_time_line_offset_se_us(const SmolTimeLine *line, int64_t local_us)
{
    double from_mean, age;
    if (line->held == 0)
    {
        return (double)SMOL_TIME_LINE_UNKNOWN_US;
    }
    age = line_seconds(local_us, line_newest(line)->local_us);
    if (line->used == 0)
    {
        // One sample, carried on at a frequency of which only the prior is known.
        double held_up = line_held_up(line_newest(line), line_fastest_recent(line));
        return sqrt(line->sigma0_us * line->sigma0_us + held_up + age * age / LINE_PRIOR_PRECISION);
    }
    from_mean = age - line->mean_s;
    return sqrt(1 / line->weight + from_mean * from_mean / line->precision);
}


/*
 * Why this holds the truth. Write T(t) for the true UTC - local, P(t) for the prediction, and take any recent
 * sample: at t_i it measured o_i, good to +- B (line_hard_us). Then
 *     T(t_i) lies within o_i +- B                          the server is honest
 *     T(t)   =  T(t_i) + r (t - t_i)                       r is the crystal's true mean rate since the sample
 *     r      lies within rate_low to rate_high             line_rate_limits
 * so T(t) lies between o_i - B + rate_low (t - t_i) and o_i + B + rate_high (t - t_i). The distance is from
 * P(t) to the further end. Both of the line's faults are in it: that it passes to one side of the sample, and
 * that its slope is not r. The slope does not have to be right, because r is bounded without it.
 *
 * Every sample gives such a distance and each is good, so the smallest is good too.
 *
 * The limits on r are for spans of up to LINE_RECENT_S. Any more than that is taken at the full tolerance.
 */
int64_t smol_time_line_distance_us(const SmolTimeLine *line, int64_t local_us)
{
    double at, least = (double)SMOL_TIME_LINE_UNKNOWN_US;
    if (line->held == 0)
    {
        return SMOL_TIME_LINE_UNKNOWN_US;
    }
    at = line_at(line, local_us);
    for (int i = 0; i < line->held; i++)
    {
        const SmolTimeLineSample *s = &line->samples[i];
        double age = line_seconds(local_us, s->local_us);
        double within = fmin(fabs(age), LINE_RECENT_S);
        double beyond = (fabs(age) - within) * LINE_TOLERANCE_PPM;
        double hard = line_hard_us(s);
        double offset = (double)(s->offset_us - line_newest(line)->offset_us);
        double low, high;
        if (line_seconds(line_newest(line)->local_us, s->local_us) > LINE_RECENT_S)
        {
            continue;
        }
        // Before the sample, time runs the other way and so do the limits.
        low = offset - hard - beyond + within * (age < 0 ? -line->rate_high_ppm : line->rate_low_ppm);
        high = offset + hard + beyond + within * (age < 0 ? -line->rate_low_ppm : line->rate_high_ppm);
        least = fmin(least, fmax(at - low, high - at));
    }
    return least < (double)SMOL_TIME_LINE_UNKNOWN_US ? (int64_t)ceil(least) : SMOL_TIME_LINE_UNKNOWN_US;
}


double smol_time_line_frequency_ppb(const SmolTimeLine *line)
{
    return line->used > 0 ? line->slope_ppm * 1000 : 0;
}


double smol_time_line_frequency_se_ppb(const SmolTimeLine *line)
{
    return line->used > 0 ? 1000 / sqrt(line->precision) : LINE_TOLERANCE_PPM * 1000;
}


double smol_time_line_frequency_bound_ppb(const SmolTimeLine *line)
{
    if (line->used < LINE_LEAST)
    {
        return LINE_TOLERANCE_PPM * 1000;
    }
    return (double)line_t_999[line->used - LINE_LEAST] * smol_time_line_frequency_se_ppb(line);
}


double smol_time_line_scatter_us(const SmolTimeLine *line)
{
    return line->sigma0_us * line->stretch;
}


uint32_t smol_time_line_delay_us(const SmolTimeLine *line)
{
    return line->held > 0 ? line_fastest_recent(line) : 0;
}


int smol_time_line_samples(const SmolTimeLine *line)
{
    return line->used;
}


bool smol_time_line_settled(const SmolTimeLine *line, int64_t local_us)
{
    return line->used > 0 && line->held >= LINE_SETTLED_SAMPLES
           && local_us - line_newest(line)->local_us <= line->stale_us;
}

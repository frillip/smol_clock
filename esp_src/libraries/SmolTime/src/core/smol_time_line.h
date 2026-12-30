/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phil Martin
 *
 * SmolTime: a server's line. Each NTP exchange gives one noisy value of UTC - local. This fits a line
 * through the recent ones, and says how far the line can be trusted.
 *
 * No allocation, no I/O, no globals. Call it from one task, or lock around it.
 */
#ifndef SMOL_TIME_LINE_H
#define SMOL_TIME_LINE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 48 samples of 24 bytes are 1152 bytes, which leaves room for the results well inside the 1.5 KB allowed. At
// 512 s they span 6.7 hours.
#define SMOL_TIME_LINE_HELD 48

// What distance_us gives with no samples. Adding an offset near 1.8e15 to it does not overflow.
#define SMOL_TIME_LINE_UNKNOWN_US (INT64_MAX / 2)


typedef struct
{
    int64_t  local_us;        // local timer at the exchange's midpoint
    int64_t  offset_us;       // UTC - local there, as measured
    uint32_t delay_us;        // round trip
    uint32_t server_error_us; // the server's own bound: root delay / 2 + root dispersion
} SmolTimeLineSample;


// Treat the contents as private. Times are in seconds and offsets in us, both from the newest sample.
typedef struct
{
    SmolTimeLineSample samples[SMOL_TIME_LINE_HELD]; // oldest first
    int     held;         // samples in the array
    int     used;         // newest samples in the line, 0 when there is no line
    int64_t stale_us;     // the newest sample is stale at this age
    int64_t least_span_us; // see smol_time_line_set_least_span
    double  sigma0_us;    // scatter of a fast exchange
    double  stretch;      // residuals against what the weights promise, at least 1
    double  height_us;    // the line at its mean time
    double  slope_ppm;    // the line's slope, us per s
    double  mean_s;       // weighted mean time
    double  weight;       // sum of weights, 1 / us^2: 1 / the variance of the height
    double  precision;    // 1 / the variance of the slope, 1 / ppm^2: Sxx in the primer, and the prior's
    double  rate_low_ppm; // the crystal's true mean rate since any recent sample lies between these
    double  rate_high_ppm;
} SmolTimeLine;


// An empty line. It may be called on memory that was never set, so it keeps nothing: the least span goes back
// to 0.
void smol_time_line_reset(SmolTimeLine *line);

/*
 * Default 0. A line spanning less than this may not veto a longer one, and is not used while a longer one is
 * held. Set it again after a reset; it takes effect at once.
 *
 * For a caller that has taken the crystal's temperature movement out by other means, who might use 1800. A path
 * that shifts for a few polls then pulls the frequency far less. It costs a lot when the crystal does move, so
 * leave it at 0 otherwise: see results/sim-line.txt, table 7.
 */
void smol_time_line_set_least_span(SmolTimeLine *line, uint32_t span_s);

// Takes in one poll. A sample no later than the newest is ignored.
void smol_time_line_add(SmolTimeLine *line, const SmolTimeLineSample *sample);

// Moves every offset, when a setting changed. The frequency and the errors stay as they are.
void smol_time_line_shift(SmolTimeLine *line, int64_t delta_us);

// UTC - local at that time. The newest sample's until there is a line, and 0 with no samples.
int64_t smol_time_line_offset_at(const SmolTimeLine *line, int64_t local_us);

// The expected error of offset_at there, from noise alone. Neither the crystal's movement nor a lopsided
// path is in it.
double smol_time_line_offset_se_us(const SmolTimeLine *line, int64_t local_us);

/*
 * offset_at +- this holds the true UTC, however lopsided the path, if
 *   - the server is honest (its own error is within server_error_us)
 *   - the crystal is within 20 ppm
 *   - the crystal's mean rate stays within 1 ppm of its recent average: see line_rate_limits in the .c file
 * The last can be false when the crystal is heated or knocked. If the samples prove it false, the full 20 ppm is
 * allowed for until they agree again, but not before the next poll, and a small breach can go unseen.
 */
int64_t smol_time_line_distance_us(const SmolTimeLine *line, int64_t local_us);

// The crystal's error, + = local slow. 0 until there is a line.
double smol_time_line_frequency_ppb(const SmolTimeLine *line);

// Its standard error.
double smol_time_line_frequency_se_ppb(const SmolTimeLine *line);

// Student's t at 99.9 %, two-sided. It covers noise about a line and NOT the crystal's movement: the caller
// adds an allowance for that. At least 20 ppm until there is a line.
double smol_time_line_frequency_bound_ppb(const SmolTimeLine *line);

// The typical error of one fast sample, about the line.
double smol_time_line_scatter_us(const SmolTimeLine *line);

// The fastest recent round trip. A sample slower than this by e can be e / 2 further out. 0 with no samples.
uint32_t smol_time_line_delay_us(const SmolTimeLine *line);

// Samples in the line now.
int smol_time_line_samples(const SmolTimeLine *line);

// Enough samples to be judged by, and the newest not stale at local_us. After an outage the first reply settles it
// again, as the older samples still hold the line: results/sim-line.txt, table 9.
bool smol_time_line_settled(const SmolTimeLine *line, int64_t local_us);

#ifdef __cplusplus
}
#endif

#endif

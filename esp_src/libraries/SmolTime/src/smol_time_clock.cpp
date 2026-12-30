#include "smol_time_clock.h"

#include <math.h>
#include <string.h>

// After a step, the edge is reported as correcting for this long.
#define STEP_CORRECTING_US 2000000LL

static int64_t magnitude(int64_t value)
{
    return value < 0 ? -value : value;
}


void smol_time_clock_init(SmolTimeClock *clock)
{
    memset(clock, 0, sizeof(*clock));
    clock->status.skew_ppb = -1;
    clock->status.frequency_error_ppb = -1;
}


void smol_time_clock_set_compensation(SmolTimeClock *clock, const SmolTimeCompensation *wanted)
{
    clock->compensation = wanted;
}


// What it adds at local_us, us, and its rate now, ppb.
static int64_t correction_us(const SmolTimeClock *clock, int64_t local_us)
{
    return clock->compensation != NULL
               ? clock->compensation->correction_us(clock->compensation->context, local_us)
               : 0;
}


static int64_t correction_ppb(const SmolTimeClock *clock)
{
    return clock->compensation != NULL ? clock->compensation->rate_ppb(clock->compensation->context)
                                       : 0;
}


bool smol_time_clock_is_valid(const SmolTimeClock *clock)
{
    return clock->status.valid;
}


// The part of the slew applied by local_us.
static int64_t slewed(const SmolTimeClock *clock, int64_t local_us)
{
    int64_t elapsed = local_us - clock->slew_start_us;
    int64_t slew = clock->status.slew_us;

    if (slew == 0 || elapsed <= 0)
    {
        return 0;
    }
    if (elapsed >= clock->slew_duration_us)
    {
        return slew;
    }
    return slew * elapsed / clock->slew_duration_us;
}


// UTC as the model has it, without the compensation: what the
// NTP samples, with the compensation taken off, are judged against.
static int64_t model_utc(const SmolTimeClock *clock, int64_t local_us)
{
    int64_t elapsed = local_us - clock->anchor_local_us;

    return clock->anchor_utc_us + elapsed +
           elapsed * clock->status.frequency_ppb / 1000000000LL + slewed(clock, local_us);
}


int64_t smol_time_clock_model_utc_us(const SmolTimeClock *clock, int64_t local_us)
{
    return model_utc(clock, local_us);
}


int64_t smol_time_clock_utc_us(const SmolTimeClock *clock, int64_t local_us)
{
    return model_utc(clock, local_us) + correction_us(clock, local_us);
}


int64_t smol_time_clock_local_us(const SmolTimeClock *clock, int64_t utc_us)
{
    int64_t local = clock->anchor_local_us + (utc_us - clock->anchor_utc_us);
    int pass;

    // Newton steps: the clock's slope is 1 to within a few hundred ppm.
    for (pass = 0; pass < 3; pass++)
    {
        local -= smol_time_clock_utc_us(clock, local) - utc_us;
    }
    return local;
}


// ---- Frequency --------------------------------------------------------------

static void remember(SmolTimeClock *clock, const SmolTimeClockSample *sample)
{
    SmolTimeClockRaw *slot = &clock->window[clock->window_next];

    slot->local_us = sample->local_us;
    slot->offset_us = sample->offset_us;
    slot->delay_us = sample->delay_us;
    slot->server_us = (int64_t)sample->root_delay_us / 2 + (int64_t)sample->root_dispersion_us;
    clock->window_next = (uint8_t)((clock->window_next + 1) % SMOL_TIME_CLOCK_WINDOW);
    if (clock->window_count < SMOL_TIME_CLOCK_WINDOW)
    {
        clock->window_count++;
    }
}


/*
 * The raw offset (UTC - local) drifts at the frequency error, whatever the
 * model does, so a line through the raw offsets measures it directly. Only
 * samples whose round trip is near the window's best are used: queueing
 * adds delay on one side, so the slower exchanges carry the most asymmetry.
 * True with *ppb set if the samples span enough time.
 */
static bool estimate_frequency(const SmolTimeClock *clock, int64_t now_us, int64_t *ppb,
                               int64_t *error_ppb, uint8_t *used)
{
    int64_t best_delay = INT64_MAX;
    int64_t limit;
    int64_t first = INT64_MAX;
    int64_t last = INT64_MIN;
    double sum_t = 0.0, sum_x = 0.0, sum_tt = 0.0, sum_tx = 0.0;
    double t0 = 0.0, x0 = 0.0;
    double n;
    uint8_t index;
    uint8_t count = 0;

    for (index = 0; index < clock->window_count; index++)
    {
        const SmolTimeClockRaw *raw = &clock->window[index];

        if (now_us - raw->local_us <= SMOL_TIME_CLOCK_WINDOW_MAX_US && raw->delay_us < best_delay)
        {
            best_delay = raw->delay_us;
        }
    }
    if (best_delay == INT64_MAX)
    {
        return false;
    }
    // Within half the best round trip again, or 1 ms, of the best.
    limit = best_delay + (best_delay / 2 > 1000 ? best_delay / 2 : 1000);
    for (index = 0; index < clock->window_count; index++)
    {
        const SmolTimeClockRaw *raw = &clock->window[index];
        double t;
        double x;

        if (now_us - raw->local_us > SMOL_TIME_CLOCK_WINDOW_MAX_US || raw->delay_us > limit)
        {
            continue;
        }
        if (count == 0)
        {
            t0 = (double)raw->local_us; // centred, for precision
            x0 = (double)raw->offset_us;
        }
        t = (double)raw->local_us - t0;
        x = (double)raw->offset_us - x0;
        sum_t += t;
        sum_x += x;
        sum_tt += t * t;
        sum_tx += t * x;
        first = raw->local_us < first ? raw->local_us : first;
        last = raw->local_us > last ? raw->local_us : last;
        count++;
    }
    if (count < 2 || last - first < SMOL_TIME_CLOCK_FREQUENCY_MIN_US)
    {
        return false;
    }
    n = (double)count;
    // Slope in us per us, as ppb.
    {
        double slope = (n * sum_tx - sum_t * sum_x) / (n * sum_tt - sum_t * sum_t);
        double intercept = (sum_x - slope * sum_t) / n;
        double spread = sum_tt - sum_t * sum_t / n; // sum of (t - mean)^2
        double squares = 0.0;

        // Its standard error, from the residuals about the line: -1 (not
        // known) with only two samples.
        for (index = 0; index < clock->window_count && count > 2; index++)
        {
            const SmolTimeClockRaw *raw = &clock->window[index];
            double residual;

            if (now_us - raw->local_us > SMOL_TIME_CLOCK_WINDOW_MAX_US || raw->delay_us > limit)
            {
                continue;
            }
            residual = ((double)raw->offset_us - x0) -
                       (intercept + slope * ((double)raw->local_us - t0));
            squares += residual * residual;
        }
        *ppb = (int64_t)(slope * 1e9);
        *error_ppb = count > 2 && spread > 0.0
                         ? (int64_t)(sqrt(squares / (n - 2.0) / spread) * 1e9)
                         : -1;
    }
    *used = count;
    return true;
}


// ---- Updates ----------------------------------------------------------------

static void step(SmolTimeClock *clock, int64_t offset_us, int64_t now_us)
{
    // The offset holds at now as well, to within the frequency error over
    // the few seconds since the sample: negligible next to a step.
    clock->anchor_local_us = now_us;
    clock->anchor_utc_us = now_us + offset_us;
    clock->status.slew_us = 0;
    clock->status.slew_end_us = now_us;
    clock->status.fast = false;
    clock->step_local_us = now_us;
    clock->status.valid = true;
    clock->status.steps++;
}


static int64_t clamp_frequency(int64_t ppb)
{
    if (ppb > SMOL_TIME_CLOCK_FREQUENCY_MAX_PPB)
    {
        return SMOL_TIME_CLOCK_FREQUENCY_MAX_PPB;
    }
    if (ppb < -SMOL_TIME_CLOCK_FREQUENCY_MAX_PPB)
    {
        return -SMOL_TIME_CLOCK_FREQUENCY_MAX_PPB;
    }
    return ppb;
}


SmolTimeClockAction smol_time_clock_update(SmolTimeClock *clock, const SmolTimeClockSample *sample,
                                           int64_t now_us, int64_t time_constant_us,
                                           const SmolTimeClockEstimate *estimate)
{
    SmolTimeClockStatus *status = &clock->status;
    int64_t error;
    int64_t old_ppb = status->frequency_ppb;
    int64_t new_ppb = old_ppb;
    int64_t utc_now;
    int64_t correction;
    int64_t duration;
    int64_t error_ppb = 0;
    uint8_t used = 0;
    int64_t target = estimate != NULL ? estimate->offset_us : sample->offset_us;

    status->updates++;
    status->last = *sample;
    status->last_update_local_us = sample->local_us;
    // As the sample measured it, not the model run back later: a later step
    // would move that by the step.
    status->last_update_utc_us = sample->local_us + sample->offset_us;
    status->estimated = estimate != NULL;
    remember(clock, sample);
    if (now_us < sample->local_us)
    {
        now_us = sample->local_us;
    }
    if (!status->valid)
    {
        status->last_error_us = 0;
        status->last_correction_us = 0;
        step(clock, target, now_us);
        return SMOL_TIME_CLOCK_STEPPED;
    }

    error = sample->local_us + sample->offset_us - model_utc(clock, sample->local_us);
    status->last_error_us = error;
    utc_now = model_utc(clock, now_us);
    if (estimate != NULL)
    {
        // The estimate is for now: what is wrong at now, whatever the old
        // slew and frequency did.
        correction = now_us + estimate->offset_us - utc_now;
    }
    else
    {
        correction = error;
    }
    if (magnitude(correction) > SMOL_TIME_CLOCK_STEP_US)
    {
        status->last_correction_us = correction;
        step(clock, target, now_us);
        return SMOL_TIME_CLOCK_STEPPED;
    }

    if (estimate != NULL && estimate->frequency_known)
    {
        new_ppb = clamp_frequency(estimate->frequency_ppb);
        status->skew_ppb = estimate->skew_ppb < 0 ? 0 : estimate->skew_ppb;
        status->frequency_error_ppb = -1;
        status->frequency_samples++;
        status->frequency_used = 0;
    }
    else if (estimate_frequency(clock, now_us, &new_ppb, &error_ppb, &used))
    {
        status->skew_ppb = -1;
        status->frequency_error_ppb = (int32_t)(error_ppb < INT32_MAX ? error_ppb : INT32_MAX);
        new_ppb = clamp_frequency(new_ppb);
        status->frequency_samples++;
        status->frequency_used = used;
    }

    /*
     * Without an estimate, what is still wrong at now: the error at the
     * sample, less what the old slew has applied since the sample, plus the
     * old frequency's error since the sample (taking the new estimate as the
     * truth).
     */
    if (estimate == NULL)
    {
        correction = error - (slewed(clock, now_us) - slewed(clock, sample->local_us)) +
                     (now_us - sample->local_us) * (new_ppb - old_ppb) / 1000000000LL;
    }
    // Re-anchor where the model stands now, so the clock does not jump.
    clock->anchor_local_us = now_us;
    clock->anchor_utc_us = utc_now;
    status->frequency_ppb = (int32_t)new_ppb;
    status->last_correction_us = correction;

    status->slew_us = correction;
    clock->slew_start_us = now_us;
    status->fast = magnitude(correction) > SMOL_TIME_CLOCK_GENTLE_US;
    if (status->fast)
    {
        duration = magnitude(correction) * (1000000 / SMOL_TIME_CLOCK_FAST_SLEW_PPM);
        status->fast_slews++;
    }
    else
    {
        duration = magnitude(correction) * (1000000 / SMOL_TIME_CLOCK_GENTLE_PPM);
        if (duration < time_constant_us)
        {
            duration = time_constant_us;
        }
    }
    if (duration < 1000000)
    {
        duration = 1000000;
    }
    clock->slew_duration_us = duration;
    status->slew_end_us = now_us + duration;
    return status->fast ? SMOL_TIME_CLOCK_SLEWED_FAST : SMOL_TIME_CLOCK_SLEWED;
}


int64_t smol_time_clock_drift_ppb(const SmolTimeClock *clock)
{
    const SmolTimeClockStatus *status = &clock->status;
    int64_t ppb;

    if (status->frequency_samples == 0)
    {
        return 50000;
    }
    if (status->skew_ppb >= 0)
    {
        // A young line's skew is large (Student's t on one or two degrees
        // of freedom): believed up to the crystal's tolerance.
        ppb = (int64_t)status->skew_ppb + SMOL_TIME_CLOCK_DRIFT_FLOOR_PPB;
        return ppb > SMOL_TIME_CLOCK_DRIFT_YOUNG_PPB ? SMOL_TIME_CLOCK_DRIFT_YOUNG_PPB : ppb;
    }
    if (status->frequency_samples == 1 || status->frequency_error_ppb < 0)
    {
        return SMOL_TIME_CLOCK_DRIFT_YOUNG_PPB; // one estimate: as good as two samples
    }
    ppb = 3LL * status->frequency_error_ppb + SMOL_TIME_CLOCK_DRIFT_FLOOR_PPB;
    if (status->frequency_used < SMOL_TIME_CLOCK_YOUNG_SAMPLES)
    {
        // A fit of three to five samples: its standard error is believed up
        // to the crystal's tolerance, as a young line's skew is. Capped at
        // 2 ppm, a second estimate from three samples with one held up by
        // Wi-Fi could understate the drift several times over.
        return ppb > SMOL_TIME_CLOCK_DRIFT_YOUNG_PPB ? SMOL_TIME_CLOCK_DRIFT_YOUNG_PPB : ppb;
    }
    return ppb > SMOL_TIME_CLOCK_DRIFT_MAX_PPB ? SMOL_TIME_CLOCK_DRIFT_MAX_PPB : ppb;
}


void smol_time_clock_new_reference(SmolTimeClock *clock)
{
    clock->window_count = 0;
    clock->window_next = 0;
}


uint8_t smol_time_clock_window_samples(const SmolTimeClock *clock)
{
    return clock->window_count;
}


/*
 * What one sample bounds the clock's error at local_us to, ns: the model
 * at the sample's time, moved on by the slew applied by local_us, against
 * the sample's offset; half its round trip and the server's share, as the
 * truth could be anywhere in them; and the drift since.
 */
static int64_t bound_from(const SmolTimeClock *clock, const SmolTimeClockRaw *raw, int64_t local_us,
                          int64_t drift_ppb)
{
    int64_t age = local_us - raw->local_us;
    int64_t deviation = model_utc(clock, raw->local_us) + slewed(clock, local_us) -
                        slewed(clock, raw->local_us) - (raw->local_us + raw->offset_us);

    if (age < 0)
    {
        age = 0;
    }
    return magnitude(deviation) * 1000 + magnitude(raw->delay_us) * 500 + raw->server_us * 1000 +
           age * drift_ppb / 1000000;
}


uint32_t smol_time_clock_uncertainty_ns(const SmolTimeClock *clock, int64_t local_us)
{
    const SmolTimeClockStatus *status = &clock->status;
    int64_t drift_ppb = smol_time_clock_drift_ppb(clock);
    int64_t ns = INT64_MAX;
    uint8_t index;

    if (!status->valid)
    {
        return UINT32_MAX;
    }
    for (index = 0; index < clock->window_count; index++)
    {
        int64_t bound = bound_from(clock, &clock->window[index], local_us, drift_ppb);

        ns = bound < ns ? bound : ns;
    }
    if (ns == INT64_MAX)
    {
        // No window (just started again on another server): the latest
        // sample, as the window would hold it.
        SmolTimeClockRaw latest;

        latest.local_us = status->last.local_us;
        latest.offset_us = status->last.offset_us;
        latest.delay_us = status->last.delay_us;
        latest.server_us =
            (int64_t)status->last.root_delay_us / 2 + (int64_t)status->last.root_dispersion_us;
        ns = bound_from(clock, &latest, local_us, drift_ppb);
    }
    return ns > (int64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)ns;
}


bool smol_time_clock_correcting(const SmolTimeClock *clock, int64_t local_us)
{
    const SmolTimeClockStatus *status = &clock->status;

    if (!status->valid)
    {
        return false;
    }
    if (status->steps != 0 && local_us - clock->step_local_us < STEP_CORRECTING_US)
    {
        return true;
    }
    return status->fast && local_us < status->slew_end_us;
}


int32_t smol_time_clock_period_adjust_q16(const SmolTimeClock *clock)
{
    // A UTC second lasts 1e6 / (1 + f) local microseconds, about 1e6 x (1 - f),
    // f the model's and the compensation's rates together.
    return (int32_t)(-((int64_t)clock->status.frequency_ppb + correction_ppb(clock)) * 65536 /
                     1000);
}


const SmolTimeClockStatus *smol_time_clock_status(const SmolTimeClock *clock)
{
    return &clock->status;
}

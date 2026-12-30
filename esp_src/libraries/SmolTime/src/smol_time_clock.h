/*
 * The ESP's UTC: a model of UTC against the local microsecond timer
 * (esp_timer, the APB crystal), disciplined by NTP samples. Portable, no
 * Arduino dependency, so it can be driven by a host simulation.
 *
 *   utc(t) = anchor_utc + (t - anchor) x (1 + frequency) + slew(t)
 *
 * Each sample is the best exchange of an NTP poll: the offset UTC - local at
 * the local midpoint of the exchange, and its round trip. The sample is
 * judged against the model at its own time, but every change takes effect
 * from the moment of the update, never retroactively: an update moves the
 * clock (and so the ESP PPS edge) only as fast as the slew allows.
 *
 *   - The first sample, or one more than SMOL_TIME_CLOCK_STEP_US from the model,
 *     steps the clock.
 *   - A correction up to SMOL_TIME_CLOCK_GENTLE_US is slewed in over the time
 *     constant the caller gives (about two poll intervals), but never faster
 *     than SMOL_TIME_CLOCK_GENTLE_PPM: slow enough for what is locked to the
 *     PPS to follow without stepping, and the next sample replaces what is left of it, so
 *     each sample's noise is only half applied.
 *   - A larger one is slewed in at SMOL_TIME_CLOCK_FAST_SLEW_PPM, reported as
 *     correcting until done: what is locked to the PPS cannot follow it in
 *     any case, so it might as well be quick.
 *   - With an estimate from the caller (the servers' fitted lines,
 *     core/smol_time_combine.h), the correction is that estimate's offset at the update
 *     against the model, and the frequency is the estimate's.
 *   - Without one, or before it knows the frequency: the sample's offset,
 *     and a least-squares line through the raw offsets of the latest
 *     SMOL_TIME_CLOCK_WINDOW samples, those with a round trip well above the
 *     window's best left out (their asymmetry is unknown). Needs
 *     SMOL_TIME_CLOCK_FREQUENCY_MIN_US of span; two samples give a first estimate.
 *
 * A compensation (smol_time_compensation.h; for the crystal's temperature, say) sits
 * outside the model: samples come in with it taken off, so the model fits what it does
 * not explain, and smol_time_clock_utc_us() adds it back.
 *
 * The uncertainty is a +/- bound, the tightest that any
 * sample in the frequency window gives: how far the model, run back to the
 * sample's time and on by what is still being slewed in, is from the
 * sample, plus half its round trip, the server's root delay / 2 and root
 * dispersion, and a drift allowance for the time since. The drift allowance
 * is 50 ppm until the frequency is known, SMOL_TIME_CLOCK_DRIFT_YOUNG_PPB after
 * one estimate, then the estimate's skew (or three times the window's
 * standard error of the frequency) plus SMOL_TIME_CLOCK_DRIFT_FLOOR_PPB (the
 * crystal's wander with temperature), at most SMOL_TIME_CLOCK_DRIFT_MAX_PPB
 * (SMOL_TIME_CLOCK_DRIFT_YOUNG_PPB for the skew, large while the lines are
 * young). That cap is the crystal's own tolerance (the ESP32 needs one
 * within 10 ppm, and temperature adds as much): a frequency from two or
 * three samples a minute or two apart can be that far off when one
 * exchange met a Wi-Fi burst (1 ms one way in 64 s is 15 ppm), and a
 * smaller cap (5 ppm until 2026-11-15) let the bound grow too slowly
 * between the first polls.
 */
#ifndef SMOL_TIME_CLOCK_H
#define SMOL_TIME_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

#include "smol_time_compensation.h"

#define SMOL_TIME_CLOCK_STEP_US           128000LL
#define SMOL_TIME_CLOCK_GENTLE_US         8000LL
#define SMOL_TIME_CLOCK_GENTLE_PPM        5
#define SMOL_TIME_CLOCK_FAST_SLEW_PPM     100
#define SMOL_TIME_CLOCK_WINDOW            8
#define SMOL_TIME_CLOCK_WINDOW_MAX_US     (6LL * 3600 * 1000000)
#define SMOL_TIME_CLOCK_FREQUENCY_MIN_US  120000000LL
#define SMOL_TIME_CLOCK_FREQUENCY_MAX_PPB 500000
#define SMOL_TIME_CLOCK_DRIFT_FLOOR_PPB   500
#define SMOL_TIME_CLOCK_DRIFT_MAX_PPB     2000
#define SMOL_TIME_CLOCK_DRIFT_YOUNG_PPB   20000 // the cap on the lines' skew + floor
// A window fit of fewer samples is young too: its 3 x standard error + floor
// capped at SMOL_TIME_CLOCK_DRIFT_YOUNG_PPB, not SMOL_TIME_CLOCK_DRIFT_MAX_PPB.
#define SMOL_TIME_CLOCK_YOUNG_SAMPLES 6

typedef struct
{
    int64_t local_us;  // local time of the exchange midpoint
    int64_t offset_us; // UTC - local, at local_us
    int64_t delay_us;  // round trip minus the server's processing
    uint32_t root_delay_us;
    uint32_t root_dispersion_us;
    uint8_t stratum;
} SmolTimeClockSample;

// The caller's best estimate at the update, from its fitted lines.
typedef struct
{
    int64_t offset_us; // UTC - local at the update's now_us
    bool frequency_known;
    int32_t frequency_ppb; // + = local slow
    int32_t skew_ppb;      // the frequency's bound
} SmolTimeClockEstimate;

typedef enum
{
    SMOL_TIME_CLOCK_STEPPED,
    SMOL_TIME_CLOCK_SLEWED,      // gently
    SMOL_TIME_CLOCK_SLEWED_FAST, // faster than SMOL_TIME_CLOCK_GENTLE_PPM
} SmolTimeClockAction;

typedef struct
{
    bool valid;
    uint32_t updates;
    uint32_t steps;
    uint32_t fast_slews;
    uint32_t frequency_samples;   // estimates made
    uint8_t frequency_used;       // samples in the latest estimate
    int32_t frequency_ppb;        // UTC rate against the local timer: + = local slow
    int32_t frequency_error_ppb;  // the latest estimate's standard error, -1 if not known
    int32_t skew_ppb;             // the caller's bound on it, -1 if none
    int64_t last_update_local_us; // local time of the latest sample
    int64_t last_update_utc_us;   // ... and UTC then, as that sample measured it
    int64_t last_error_us;        // that sample against the model before it
    int64_t last_correction_us;   // what that update corrected at the time of it
    bool estimated;               // the latest update was given an estimate
    int64_t slew_us;              // the correction being slewed in
    int64_t slew_end_us;          // local time it completes
    bool fast;                    // ... at the fast rate
    SmolTimeClockSample last;     // the latest sample
} SmolTimeClockStatus;

// The clock. Its fields are its own: smol_time_clock_status() is for the rest.
typedef struct
{
    int64_t local_us;
    int64_t offset_us;
    int64_t delay_us;
    int64_t server_us; // root delay / 2 + root dispersion
} SmolTimeClockRaw;

typedef struct
{
    int64_t anchor_local_us;
    int64_t anchor_utc_us;
    int64_t slew_start_us;
    int64_t slew_duration_us;
    int64_t step_local_us; // local time of the latest step
    SmolTimeClockRaw window[SMOL_TIME_CLOCK_WINDOW];
    uint8_t window_count;
    uint8_t window_next;
    SmolTimeClockStatus status;
    const SmolTimeCompensation *compensation; // NULL for none
} SmolTimeClock;

void smol_time_clock_init(SmolTimeClock *clock);
// What is added to the model from now on (smol_time_compensation.h), NULL for nothing,
// as at first. Before the clock is set: its phase would step the clock.
void smol_time_clock_set_compensation(SmolTimeClock *clock,
                                      const SmolTimeCompensation *compensation);
// now_us: local time of the update. time_constant_us: how long a gentle
// correction should take (the slew is never faster than SMOL_TIME_CLOCK_GENTLE_PPM).
// estimate: the caller's, or NULL. The sample is kept either way, for the
// uncertainty and the fallback frequency.
SmolTimeClockAction smol_time_clock_update(SmolTimeClock *clock, const SmolTimeClockSample *sample,
                                           int64_t now_us, int64_t time_constant_us,
                                           const SmolTimeClockEstimate *estimate);

bool smol_time_clock_is_valid(const SmolTimeClock *clock);
// Valid only while smol_time_clock_is_valid(). With the compensation, if any,
// added: the clock's UTC.
int64_t smol_time_clock_utc_us(const SmolTimeClock *clock, int64_t local_us);
// ... without it: the model alone, which the samples (given with the
// compensation taken off, smol_time_client.cpp) are judged against.
int64_t smol_time_clock_model_utc_us(const SmolTimeClock *clock, int64_t local_us);
// The local time at which UTC reaches utc_us.
int64_t smol_time_clock_local_us(const SmolTimeClock *clock, int64_t utc_us);
uint32_t smol_time_clock_uncertainty_ns(const SmolTimeClock *clock, int64_t local_us);
// A step or fast slew is moving the clock at local_us.
bool smol_time_clock_correcting(const SmolTimeClock *clock, int64_t local_us);
// Local microseconds to add to 1 000 000 for one UTC second, Q16 (the PPS
// uses it to run on while the loop is busy).
// With the compensation's rate now.
int32_t smol_time_clock_period_adjust_q16(const SmolTimeClock *clock);

// The drift allowed for since a sample, ppb (see above).
int64_t smol_time_clock_drift_ppb(const SmolTimeClock *clock);
// Samples from now on come from another server: the frequency is kept, but
// the window starts again, as raw offsets from two servers differ by their
// paths' asymmetry and would read as a frequency error.
void smol_time_clock_new_reference(SmolTimeClock *clock);
// The samples the frequency window and the bound are taken from now.
uint8_t smol_time_clock_window_samples(const SmolTimeClock *clock);

const SmolTimeClockStatus *smol_time_clock_status(const SmolTimeClock *clock);

#endif // SMOL_TIME_CLOCK_H

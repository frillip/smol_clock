/*
 * The epoch control loop: decides the length of each next second.
 *
 *   ACQUIRE  wait for a few reference periods, then step the epoch onto the
 *            reference edge in one interval;
 *   STEP     the step is loaded; follow it at the estimated frequency;
 *   TRACK    steer the phase with the PI servo on top of the Kalman
 *            frequency estimate, gating outliers; fall back to ACQUIRE if
 *            the reference has really moved.
 *
 * The reference is the edge captured by IC1/IC2. Whether it may be used is
 * decided above this loop (sync/): when it may not, the loop neither learns
 * from it nor steers to it, and holds the frequency it has (holdover once
 * tracking, free run before). It still reports the measured phase.
 *
 * How hard the loop follows its reference depends on the reference: a
 * profile (EpochProfile) sets the servo gains and limits, the phase gate,
 * and whether reference periods may teach the Kalman filter the oscillator's
 * frequency. GNSS edges are good to a few ns and steer tightly; the ESP's
 * NTP-aligned edges carry microseconds of jitter and are slewed by the ESP
 * itself, so they steer gently and teach the filter nothing period by
 * period. If nothing ever has (a clock without GNSS), the filter is seeded
 * once, in ACQUIRE, from the reference's average period over
 * EPOCH_SEED_PERIODS: otherwise the servo's slow integral would have to
 * find the oscillator's frequency error alone, a phase excursion of
 * offset / Kp (~280 us for 4 ppm with the NTP gains).
 *
 * A period requested after measuring epoch N runs from epoch N+1, so the
 * loop acts on the phase predicted for N+1 (servo_phase_predict_q16). A
 * period is requested every epoch, so nothing ever runs twice by default.
 */
#ifndef EPOCH_CONTROL_H
#define EPOCH_CONTROL_H

#include <stdbool.h>
#include <stdint.h>

#include "servo.h"
#include "kalman.h"
#include "timing.h"
#include "../sync/osc_k.h"

/*
 * Holdover after a profile that teaches the filter (GNSS): the loop's
 * frequency (the Kalman estimate less the servo integral) and the board
 * temperature (epoch_control_set_temperature), averaged in blocks of
 * EPOCH_MEAN_BLOCK_EPOCHS measured epochs, the latest EPOCH_MEAN_RING_BLOCKS
 * kept (12 h): the latest EPOCH_MEAN_BLOCKS (6 h) for holdover, all of them
 * for learning the oscillator's temperature coefficient (sync/osc_k.h).
 * Kept as measured, not referred: the coefficient is applied when used, so
 * a new one leaves nothing referred with the old. Holdover holds the
 * latest 6 h's mean at the temperature now, as NTP holdover
 * holds osc_ntp's: the frequency at the moment of loss is one sample of a
 * value the board's heating cycles move by tens of ppb within minutes. On
 * the GNSS clock's 38 h (2026-12-04/06), holding the 6 h mean left a phase
 * RMS / worst of 97 / 198 us after 6 h and 152 / 329 after 12, the value
 * at the loss 152 / 365 and 288 / 674. Measured epochs count only after
 * EPOCH_MEAN_SETTLE_EPOCHS of usable reference since the loop restarted
 * (the filter settling), with a temperature, and not while the integral is
 * held after a reference step. One block is enough to hold the mean.
 */
#ifndef EPOCH_MEAN_BLOCK_EPOCHS
#define EPOCH_MEAN_BLOCK_EPOCHS 600U // 10 min
#endif
#ifndef EPOCH_MEAN_BLOCKS
#define EPOCH_MEAN_BLOCKS 36U
#endif
#ifndef EPOCH_MEAN_RING_BLOCKS
#define EPOCH_MEAN_RING_BLOCKS OSC_K_WINDOW_BLOCKS
#endif
#ifndef EPOCH_MEAN_SETTLE_EPOCHS
#define EPOCH_MEAN_SETTLE_EPOCHS 600U
#endif

// How the loop treats its reference (see above).
typedef struct
{
    const char *name;
    int32_t kp_q16; // PI gains, Q16
    int32_t ki_q16;
    int32_t integral_limit_ticks;   // the integral: frequency the servo may add
    int32_t correction_limit_ticks; // the whole correction: the fastest slew
    int32_t gate_ticks;             // phase gate (servo.h)
    uint8_t reject_limit;           // ... rejections in a row before re-acquiring
    bool learn_frequency;           // reference periods feed the Kalman filter
} EpochProfile;

// GNSS-grade: the loop as tuned against a NEO-M9N.
extern const EpochProfile epoch_profile_precise;

typedef enum
{
    EPOCH_STATE_ACQUIRE = 0,
    EPOCH_STATE_STEP_ACTIVE,
    EPOCH_STATE_TRACK
} EpochSyncState;

typedef enum
{
    EPOCH_UPDATE_MEASURED,  // phase measured against the reference and acted on
    EPOCH_UPDATE_HOLDOVER,  // tracking without a usable edge: frequency held
    EPOCH_UPDATE_FREE_RUN,  // not tracking, no usable reference: frequency held
    EPOCH_UPDATE_INCOMPLETE // reference usable, but a capture is missing
} EpochUpdateKind;

typedef struct
{
    EpochUpdateKind kind;
    bool phase_valid;         // both captures in, whatever the kind
    int32_t utc_offset_ticks; // epoch - reference edge, when phase_valid
} EpochUpdate;

// The loop's whole state, readable for reporting and tests.
typedef struct
{
    EpochSyncState state;
    uint32_t last_resync;       // epoch sequence when tracking began
    uint32_t last_pps_sequence; // last reference period fed to the filter
    uint32_t holdover_epochs;   // consecutive epochs without a usable edge
    uint32_t reference_epochs;  // usable epochs since the last restart
    bool discard_period;        // the next period spans a reference change
    const EpochProfile *profile;

    // Seeding the Kalman filter once, for a profile that never teaches it,
    // when nothing has (see EPOCH_SEED_PERIODS).
    bool seed_started;
    uint32_t seed_first;    // capture the baseline starts at
    uint32_t seed_sequence; // reference period count at the latest capture
    uint32_t seed_periods;  // consecutive periods since

    // After the reference corrected its own time: the integral is held
    // while the servo works the phase jump off (epoch_control_source_stepped).
    uint32_t step_hold;     // epochs left at most
    uint32_t step_hold_min; // ... before settling may end it

    int32_t free_run_step;       // epoch_control_free_run_step(), pending
    int32_t free_run_step_taken; // the last one applied, ticks

    KalmanFilter pps_kf;
    EpochPiServo pi;
    EpochPhaseGate gate;
    EpochFractionalAccumulator fractional;

    // For a profile that never teaches the filter (NTP): the oscillator as
    // measured against it over hours (epoch_control_set_hold), held in
    // holdover in place of the Kalman estimate less the integral.
    bool hold_valid;
    int32_t hold_offset_q16;
    bool holding; // the latest period requested is it

    // The board temperature (epoch_control_set_temperature), now and at the
    // latest epoch with a usable reference: holdover after a profile that
    // teaches the filter (GNSS) adds the coefficient's effect of the
    // difference to the Kalman estimate, which is the frequency at that
    // epoch's temperature.
    bool temperature_valid;
    int32_t temperature_centic;
    bool reference_temperature_valid;
    int32_t reference_centic;

    // The loop's frequency and the board temperature, for holdover after a
    // profile that teaches the filter and for learning the coefficient
    // (EPOCH_MEAN_*): the block being filled, and the latest closed, oldest
    // overwritten.
    uint32_t mean_clock;   // epochs since the loop restarted, every one
    int64_t mean_sum_q16;
    int32_t mean_centic_sum;
    uint16_t mean_count;
    uint32_t mean_open;    // mean_clock at the block's first epoch
    uint8_t mean_blocks;   // closed, up to EPOCH_MEAN_RING_BLOCKS
    uint8_t mean_next;     // the next to overwrite
    uint32_t mean_closed;  // since the loop restarted
    OscKBlock mean_ring[EPOCH_MEAN_RING_BLOCKS];
    bool holding_mean; // the latest period requested is the mean at T now

    uint32_t filtered_pps_period; // Kalman estimate, whole ticks
    int32_t predicted_phase_q16;  // phase acted on, Q16 ticks
    int32_t commanded_offset_q16; // period - nominal, Q16 ticks
    uint32_t commanded_period;    // whole ticks, as requested
} EpochControl;

void epoch_control_init(void);

/*
 * One epoch: feeds the filter, runs the state machine and requests the next
 * period from the epoch timer. reference_usable: the captured reference edge
 * may be learnt from and steered to this epoch. reference_offset_ticks: the
 * reference edge minus the UTC second it marks, as far as its source knows
 * (0 for GNSS; the ESP's own estimate of its edge for NTP). The loop steers
 * the epoch to the edge minus this offset.
 */
EpochUpdate epoch_control_update(const TimingSnapshot *snapshot, bool reference_usable,
                                 int32_t reference_offset_ticks);

/*
 * A different reference from now on, followed with profile. The Kalman
 * frequency estimate is kept either way: it describes the oscillator, not
 * the reference.
 *
 * slew false: drops the phase servo's state, including its integral, and
 * acquires afresh, stepping onto the new edge.
 * slew true, and only if the loop is tracking: carries on tracking the new
 * reference, keeping the integral, so the servo slews the epoch onto it at
 * no more than the profile's correction limit. For a reference already
 * within the profile's gate of the epoch: a handover with no step.
 */
void epoch_control_restart(const EpochProfile *profile, bool slew);

/*
 * The reference is correcting its own time (an ESP step or fast slew,
 * TIME-NTP CORRECTING): call every epoch it lasts. The phase jump is the
 * reference moving, not our frequency error. The servo works it off with its proportional term only, the
 * integral held, until the predicted phase is back within 1/32 of the gate
 * (after at least EPOCH_STEP_HOLD_MIN epochs, for the reference's own slew
 * to happen, and at most EPOCH_STEP_HOLD_MAX). Without the hold the
 * integral takes the jump for a frequency error, then has to unwind it:
 * an overshoot and minutes of tail.
 */
void epoch_control_source_stepped(void);

/*
 * Free run only, before any reference has been used: moves the epoch by
 * ticks (|ticks| up to half a second) in one interval, the next to be
 * requested, on top of the frequency held. For a time-of-day source without
 * an edge the loop could steer by (the RTC on V2): the epoch is put on its
 * second once, at start-up, so the second shown changes with it. Dropped
 * if the loop is not free running when the next period is requested.
 */
void epoch_control_free_run_step(int32_t ticks);

// At start-up, before the first epoch_control_update(): the oscillator's
// frequency as last learnt (period - nominal, Q16 ticks, from the settings
// store). The loop holds it while free running, and a profile that never
// teaches the filter steps with it instead of seeding from its reference.
// A reference that teaches the filter refines it from there; one far from
// it is re-acquired after KALMAN_REJECT_LIMIT rejections.
void epoch_control_seed(int32_t offset_q16);

// Each epoch, before epoch_control_update(): what holdover from a profile
// that never teaches the filter (NTP) holds, period - nominal, Q16 ticks
// (osc_ntp_hold_q16: the 6 h mean, at the board temperature now). Rate
// only: the phase is left as it is. Not valid: the Kalman estimate less the
// servo integral, as for GNSS.
void epoch_control_set_hold(bool valid, int32_t offset_q16);
// The latest period requested was the hold.
bool epoch_control_holding_ntp(void);
// Each epoch, before epoch_control_update(): the board temperature (0.01
// C); not valid without one. Holdover from GNSS holds the mean (EPOCH_MEAN_*)
// at it by the coefficient (osc_k_tcomp_q16); without a block yet, the
// Kalman estimate plus the coefficient's effect of how far it has moved
// since the last epoch with a usable reference: rate only.
void epoch_control_set_temperature(bool valid, int32_t centic);
// Holdover now would hold the hold: there is one, and the profile never
// teaches the filter (sync.c: the holdover bound).
bool epoch_control_hold_available(void);
// Holdover now would hold the mean (EPOCH_MEAN_*): the profile teaches the
// filter, a block is closed and there is a temperature now (sync.c: the
// holdover bound).
bool epoch_control_mean_available(void);
// The mean of the latest EPOCH_MEAN_BLOCKS closed, Q16 ticks at the
// reference temperature by the coefficient now, and how many; false with
// none.
bool epoch_control_mean_q16(int32_t *offset_q16, uint8_t *blocks);
// The ring of blocks (EPOCH_MEAN_RING_BLOCKS), for learning the coefficient:
// how many are closed, the oldest's index, and how many have closed since
// the loop restarted.
const OscKBlock *epoch_control_mean_ring(uint8_t *count, uint8_t *first, uint32_t *closed);
// The latest period requested was the mean.
bool epoch_control_holding_mean(void);
// The temperature's effect now less at the latest epoch with a usable
// reference, Q16 ticks by the coefficient now: false unless both are known.
bool epoch_control_tcomp_change_q16(int32_t *change_q16);
// The temperature now less at that epoch, 0.01 C: false unless both are
// known (sync.c: the holdover bound allows for an error in the coefficient
// in proportion to it).
bool epoch_control_temperature_change(int32_t *centic);

// The offset from nominal the loop would hold in holdover now: the hold
// (above), the mean at the temperature now, or the Kalman estimate less the
// servo integral, corrected for the temperature since the reference was
// last usable, Q16 ticks.
int32_t epoch_control_holdover_offset_q16(void);

const EpochControl *epoch_control_state(void);
const char *epoch_control_state_name(EpochSyncState state);

#endif // EPOCH_CONTROL_H

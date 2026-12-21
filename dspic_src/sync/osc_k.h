/*
 * The oscillator's temperature coefficient, k (ppb/C, + = fast when
 * warmer), learnt on this board while the loop tracks GNSS.
 *
 * One k for every V2 was wrong: two boards of the same design, GNSS-locked
 * over 30-37 C, -19.3 to -20 (.146) and +6.1 ppb/C (.173), 2026-12-04 to
 * 12-20. The SG-8101's datasheet gives no coefficient (only +/-15 ppm over
 * -40 to +85 C, everything included): the crystals sit on the flat of
 * their curve near room temperature, each a little differently placed.
 *
 * Learning, as the ESP learns its crystal's (esp_src temp_comp.h): the
 * loop's frequency less the integral (what holdover holds) and the board
 * temperature, in the 10-min blocks the loop keeps (epoch_control.h,
 * EPOCH_MEAN_*). Every OSC_K_NEW_BLOCKS new blocks, the latest
 * OSC_K_WINDOW_BLOCKS (12 h) fitted to f = a + b t + k (T - mean T): b the
 * drift, which a one-way ramp of temperature would otherwise pass for
 * temperature. k's standard error widened by sqrt((1 + r) / (1 - r)), r
 * the residuals' lag-1 autocorrelation (at most 0.95): neighbouring blocks
 * err together. An estimate counts with a range of OSC_K_MIN_RANGE_CENTIC,
 * a rise and a fall of OSC_K_MIN_TURN_CENTIC each, the widened error within
 * OSC_K_MAX_SE_X10, no block short of 90 % of its epochs and no gap over
 * OSC_K_MAX_GAP_EPOCHS, and within OSC_K_LIMIT_X10. The first is taken
 * alone, then k moves by the difference over n (n up to OSC_K_WEIGHT_LIMIT),
 * at most OSC_K_STEP_X10 a time. Replayed on the logs (k_learn_replay.py):
 * .146 -18.5 after 8, .173 +6.3 after 4, the first 12 h in.
 *
 * Set by hand (esp_link, SML_USER_OSC_K): taken as k with the weight of
 * OSC_K_HAND_WEIGHT estimates, learning carrying on from it. Nothing
 * learnt: k 0 (no correction). Kept with the oscillator entries
 * (settings.h), and not by DEFAULTS: it is the oscillator's.
 *
 * Its uncertainty, for the holdover bound (sync.h): OSC_K_E_UNKNOWN ppb/C
 * with nothing learnt (twice the largest seen), OSC_K_E_FEW under
 * OSC_K_SETTLED estimates, OSC_K_E_SETTLED from then.
 *
 * Every use of k takes it from here at that moment, from temperatures kept
 * (the loop's blocks, osc_ntp's sums), so a change of k changes the model,
 * never leaves something referred with the old one behind; osc_ntp's
 * combined estimate is re-referred (osc_k_take_change).
 */
#ifndef OSC_K_H
#define OSC_K_H

#include <stdbool.h>
#include <stdint.h>

#define OSC_K_T_REF_CENTIC     3000L // the temperature frequencies are referred to
#define OSC_K_WINDOW_BLOCKS    72U   // 12 h of 10-min blocks
#define OSC_K_NEW_BLOCKS       24U   // a fit every 4 h
#define OSC_K_MIN_RANGE_CENTIC 200   // 2 C ...
#define OSC_K_MIN_TURN_CENTIC  100   // ... with 1 C each way
#define OSC_K_MAX_SE_X10       40    // 4.0 ppb/C, widened
#define OSC_K_MAX_RHO          0.95
#define OSC_K_LIMIT_X10        2000  // 200 ppb/C: an estimate beyond is not believed
#define OSC_K_MAX_GAP_EPOCHS   1800U // 30 min between blocks
#define OSC_K_WEIGHT_LIMIT     8U
#define OSC_K_STEP_X10         100   // 10 ppb/C an estimate at most
#define OSC_K_HAND_WEIGHT      2U
#define OSC_K_SETTLED          3U
#define OSC_K_E_UNKNOWN        50U   // ppb/C
#define OSC_K_E_FEW            6U
#define OSC_K_E_SETTLED        3U

// One 10-min block of the loop (epoch_control.h): its mean frequency less
// the integral (period - nominal, Q16 ticks), its mean board temperature,
// the loop's epoch count when it closed and the epochs it took (600 when
// none were left out).
typedef struct
{
    int32_t offset_q16;
    uint32_t close;
    uint16_t span;
    int16_t centic;
} OscKBlock;

typedef enum
{
    OSC_K_NONE = 0,    // nothing learnt: k 0
    OSC_K_LEARNT = 1,
    OSC_K_BY_HAND = 2, // set by hand (perhaps learnt from since)
} OscKSource;

typedef enum
{
    OSC_K_FIT_NONE = 0, // none yet
    OSC_K_FIT_OK,
    OSC_K_FIT_RANGE,
    OSC_K_FIT_TURN,
    OSC_K_FIT_SE,
    OSC_K_FIT_GAP,
    OSC_K_FIT_LIMIT,
    OSC_K_FIT_SINGULAR,
} OscKVerdict;

typedef struct
{
    OscKVerdict verdict;
    int32_t k_x10;  // the estimate, 0.1 ppb/C
    int32_t se_x10; // its widened standard error
    int32_t range_centic;
    int32_t rise_centic;
    int32_t fall_centic;
} OscKFit;

typedef struct
{
    int32_t k_x10;       // 0.1 ppb/C
    uint8_t n;           // estimates it carries (a hand setting counts OSC_K_HAND_WEIGHT)
    uint8_t source;      // OscKSource
    uint32_t utc;        // the latest estimate or setting, UTC seconds (0: unknown)
    uint32_t changes;    // since start: settings and osc_ntp follow it
    uint32_t fits;       // windows fitted since start
    uint32_t accepted;   // ... of them counted
    uint32_t fitted_at;  // the loop's blocks closed at the latest fit
    bool fitted_once;
    OscKFit last;        // the latest window's
    int32_t reported_x10; // k as osc_k_take_change last reported it
    bool now_known;      // the UTC second at the latest osc_k_window
    uint32_t now_utc;
} OscKState;

void osc_k_init(void);
// From flash at start-up (settings.c); out of range or unknown: nothing.
void osc_k_restore(int32_t k_x10, uint8_t n, uint8_t source, uint32_t utc);
const OscKState *osc_k_state(void);
int32_t osc_k_x10(void);
// For the holdover bound, ppb/C.
uint32_t osc_k_e_ppb_per_c(void);

// k x (centic - T_ref) as Q16 ticks a second: add it to a frequency at
// T_ref for one at centic.
int32_t osc_k_tcomp_q16(int32_t centic);
// ... for the mean of n temperatures summing to centic_sum (0.01 C), in one
// rounding (the mean of k x dT is k x the mean dT).
int32_t osc_k_tcomp_mean_q16(int64_t centic_sum, uint32_t n);
// ppb at centic referred to T_ref with k now.
int32_t osc_k_at_ref(int32_t ppb, int32_t centic);
// ... with another k, 0.1 ppb/C (stored entries).
int32_t osc_k_at_ref_with(int32_t ppb, int32_t centic, int32_t k_x10);

// The fit of count blocks of a ring (first the oldest), as above; the
// verdict, the fit filled in either way.
OscKVerdict osc_k_fit(const OscKBlock *ring, uint8_t ring_size, uint8_t first, uint8_t count,
                      OscKFit *fit);
// An estimate counted into k.
void osc_k_accept(int32_t estimate_x10, bool utc_known, uint32_t utc);
// The loop's ring (epoch_control_mean_ring), at a quiet moment: fitted when
// it is full and OSC_K_NEW_BLOCKS have closed since the latest fit.
void osc_k_window(const OscKBlock *ring, uint8_t ring_size, uint8_t first, uint8_t count,
                  uint32_t closed, bool utc_known, uint32_t utc);

// By hand, stamped with the UTC second osc_k_window last saw.
void osc_k_set_by_hand(int32_t k_x10);
void osc_k_forget(void);
// k has changed since the last call: from what, to what (osc_ntp follows).
bool osc_k_take_change(int32_t *old_x10, int32_t *new_x10);

// "Tcomp: learnt +6.3 ppb/C (4 estimates, last ...), +/-3 ppb/C" and, with
// verbose, the latest window.
void osc_k_print(bool verbose);
// "+6.3" and the like.
void osc_k_print_x10(int32_t value_x10);

#endif // OSC_K_H

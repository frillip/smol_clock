/*
 * The oscillator's frequency against NTP, measured over hours: the first
 * part of learning it from NTP. Diagnostic for now: shown in "osc", nothing
 * here feeds back into the clock (start-up and NTP holdover come later, once
 * the GNSS clock has shown it agrees with its Kalman filter's GNSS frequency).
 *
 * The ESP places each PPS edge at its UTC second, so the oscillator's ticks
 * between two of its edges are one NTP second counted by the oscillator,
 * whatever the loop does to the epoch. The PPS watch timestamps every edge
 * (pps_monitor.h, the capture timebase: the free-running oscillator), and
 * each TIME-NTP labels one (source_ntp.c): from label to label the ticks
 * over the edges between are added up, while the ESP says its NTP time is
 * good:
 *
 *   - TIME-NTP source NTP and lock LOCKED, for both edges;
 *   - not CORRECTING (a step or fast slew moves the edge) at either;
 *   - the ESP's own edge count gone on by as many as the PIC's (no edge
 *     missed on either side), at most OSC_NTP_GAP_EDGES apart;
 *   - the ESP up OSC_NTP_SETTLE_EDGES seconds (its own count is its
 *     uptime in edges, so a restart starts it again);
 *   - each second within OSC_NTP_LIMIT_PPM of nominal.
 *
 * And, from an ESP that sends TIME-ESP (SML 2.9), not for
 * OSC_NTP_SETTLE_EDGES seconds after a change of its reference (another
 * server followed, its address or line, the combined set, a step, a
 * setting): the ESP then slews to the new reference over minutes.
 *
 * The ESP's gentle slews (at most SML_NTP_GENTLE_SLEW_PPM while they last,
 * a few hundred microseconds a poll) are left in: over hours a few ppb.
 * The jitter of an edge (tens of ticks) only matters at the two ends of a
 * run, so over hours it is nothing; what remains is NTP's own error, about
 * 25 ppb over 6 h on the clocks measured.
 *
 * Sums, kept in 10-minute blocks: the mean over the last 6 h of blocks
 * (what NTP holdover holds), and an estimate each time 6 h of seconds
 * have been counted, combined as the ESP's temperature coefficient is (the
 * first alone, then each with weight 1/n, n at most 8). Each with its mean
 * board temperature (the BME280): a second counts only with a temperature
 * under OSC_NTP_TEMPERATURE_MS old, so the mean of the seconds' temperatures
 * is exact and the sum can be referred to OSC_T_REF_CENTIC with the
 * oscillator's coefficient, k (osc_k.h, learnt on GNSS per board), whole:
 * f(T_ref) = f(mean T) - k x (mean T - T_ref). Estimates are combined, and
 * stored (settings.h), at T_ref, the combined temperature kept beside so a
 * new k re-refers them (osc_ntp_k_changed).
 *
 * NTP holdover (epoch_control_set_hold, main.c): once the blocks span 6 h,
 * the mean at T_ref brought to the board temperature now. Rate only.
 *
 * Positive = the oscillator fast (more ticks than nominal in a second), as
 * the Kalman filter's frequency is shown.
 */
#ifndef OSC_NTP_H
#define OSC_NTP_H

#include <stdbool.h>
#include <stdint.h>

#include "../../common/sml_proto.h"
#include "osc_k.h"

#define OSC_NTP_BLOCK_SECONDS  600UL   // 10 min
#define OSC_NTP_BLOCKS         36U     // 6 h of blocks: the running mean
#define OSC_NTP_WINDOW_SECONDS 21600UL // 6 h: an estimate
#define OSC_NTP_SETTLE_EDGES   600UL   // the ESP's first 10 min left out
#define OSC_NTP_GAP_EDGES      4UL     // labels at most this many edges apart
#define OSC_NTP_LIMIT_PPM      100L
#define OSC_NTP_WEIGHT_LIMIT   8L
// A board temperature counts for this long after its reading.
#define OSC_NTP_TEMPERATURE_MS 120000UL

// The temperature the oscillator's frequency is referred to (its
// coefficient: osc_k.h).
#define OSC_T_REF_CENTIC OSC_K_T_REF_CENTIC

// One TIME-NTP, and the edge it labels.
typedef struct
{
    uint32_t edge;         // the PIC's edge number (pps_monitor)
    uint32_t stamp;        // its timestamp, capture timebase ticks
    uint32_t esp_sequence; // the ESP's own edge number
    uint16_t flags;        // SML_NTP_*
    uint8_t source;        // SML_SOURCE_*
    uint8_t lock_state;    // SML_LOCK_*
    uint32_t now_ms;
} OscNtpLabel;

// 32 bits suffice for 6 h: at most OSC_NTP_LIMIT_PPM (4000 ticks) and
// 85.00 C a second, over 21600 s, under 2^31 (12 B a block, 36 kept).
typedef struct
{
    int32_t ticks;       // seconds' ticks less nominal, added up
    int32_t temperature; // 0.01 C x seconds, for those with one
    uint16_t seconds;
    uint16_t temperature_seconds;
} OscNtpSum;

typedef struct
{
    // Seconds counted, and labels or seconds left out, and why.
    uint32_t counted;
    uint32_t not_ntp;      // not NTP LOCKED
    uint32_t correcting;
    uint32_t settling;     // the ESP's first OSC_NTP_SETTLE_EDGES
    uint32_t gaps;         // labels too far apart, or the edge counts apart
    uint32_t out_of_range; // a second beyond OSC_NTP_LIMIT_PPM
    uint32_t after_change; // within OSC_NTP_SETTLE_EDGES of a reference change
    uint32_t no_temperature; // seconds with no board temperature

    // The ESP's TIME-ESP, the latest (none from an ESP before SML 2.9).
    bool have_esp;
    SML_TIME_ESP_PAYLOAD esp;
    uint32_t esp_ms;          // when received
    uint32_t settle_until;    // the ESP's edge from which seconds count again
    bool settling_change;     // settle_until applies
    uint32_t changes_seen;    // reference changes seen since this PIC started
    uint32_t change_ms;       // ... the latest when
    uint32_t blocks_closed;   // since start: a new "last 10 min" each

    OscNtpSum block; // filling
    OscNtpSum blocks[OSC_NTP_BLOCKS];
    uint8_t block_next;
    uint8_t block_count;
    OscNtpSum window; // filling, towards an estimate

    uint32_t windows; // estimates made
    int32_t last_ppb; // the latest window's, at its own temperature
    bool last_temperature_valid;
    int32_t last_temperature_centic;
    int32_t last_ref_ppb; // ... at OSC_T_REF_CENTIC
    int32_t estimate_ppb; // combined, at OSC_T_REF_CENTIC
    int32_t estimate_centic; // ... the windows' temperatures combined alike (T_ref for one without)

    bool have_previous;
    uint32_t previous_edge;
    uint32_t previous_stamp;
    uint32_t previous_esp_sequence;

    bool temperature_valid;
    int32_t temperature_centic;
    uint32_t temperature_ms;
    uint32_t now_ms; // the latest label's or temperature's: for osc_ntp_print
} OscNtpState;

void osc_ntp_init(void);
// Each TIME-NTP paired with its edge (source_ntp_service).
void osc_ntp_label(const OscNtpLabel *label);
// Each board temperature read (the BME280).
void osc_ntp_temperature(bool valid, int32_t centic, uint32_t now_ms);
// Each TIME-ESP (esp_link): a change of the ESP's reference leaves the next
// OSC_NTP_SETTLE_EDGES seconds out.
void osc_ntp_esp(const SML_TIME_ESP_PAYLOAD *esp, uint32_t now_ms);
// The ESP's NTP is confirmed: a TIME-ESP within OSC_NTP_ESP_FRESH_MS
// following a server, with two or more usable, no DISAGREE (a majority
// holds the one followed) and no SPLIT (2.14: no group of the others away
// from it). For the check of holdover against NTP (sync.h).
#define OSC_NTP_ESP_FRESH_MS 5000UL
bool osc_ntp_esp_confirmed(uint32_t now_ms);

// The mean over the blocks kept: false with none.
bool osc_ntp_mean(int32_t *ppb, uint32_t *seconds);
// ppb at its mean temperature (centic) referred to OSC_T_REF_CENTIC by k
// now (osc_k_at_ref).
int32_t osc_ntp_at_ref(int32_t ppb, int32_t centic);
// k has changed (osc_k_take_change, main.c): the estimates referred with
// the old one, re-referred with the new.
void osc_ntp_k_changed(int32_t old_x10, int32_t new_x10);
// ppb a second as Q16 ticks (period - nominal), rounded, and back.
int32_t osc_ntp_ppb_q16(int32_t ppb);
int32_t osc_ntp_q16_ppb(int32_t offset_q16);
// The temperature's effect, k x (centic - T_ref), as Q16 ticks
// (osc_k_tcomp_q16): add it to a frequency at T_ref for one at centic.
int32_t osc_ntp_tcomp_q16(int32_t centic);
// The board temperature, if under OSC_NTP_TEMPERATURE_MS old.
bool osc_ntp_temperature_now(uint32_t now_ms, int32_t *centic);
// What NTP holdover holds now (Q16 ticks): the 6 h mean at T_ref brought to
// the board temperature now (or as measured, with none). False until the
// blocks span 6 h.
bool osc_ntp_hold_q16(uint32_t now_ms, int32_t *offset_q16);
// ppb of a sum (period - nominal, per second), rounded.
int32_t osc_ntp_ppb(const OscNtpSum *sum);
// ... in 10^-12 (STAT-OSC); TIMING_NOMINAL_TICKS a multiple of 1000.
int32_t osc_ntp_ppt(const OscNtpSum *sum);
// The blocks kept, added up (the mean's); false with none.
bool osc_ntp_blocks(OscNtpSum *sum);
// The latest block closed; false with none yet.
bool osc_ntp_last_block(OscNtpSum *sum);
// A sum's mean board temperature, if most of its seconds had one.
bool osc_ntp_mean_temperature(const OscNtpSum *sum, int32_t *centic);
const OscNtpState *osc_ntp_state(void);

// For osc: "NTP:", "  Last 10 min:", "  ESP:" (once TIME-ESP is heard) and
// "  Estimate:", the last; verbose, what was left out.
void osc_ntp_print(bool verbose);

#endif // OSC_NTP_H

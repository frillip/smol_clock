/*
 * sync/osc_ntp.c: the oscillator's frequency against NTP, from the ESP's
 * labelled edges, against a simulated oscillator: the sums, what is left
 * out and why, the 6 h windows and their combining, the running mean.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../../common/sml_proto.h"
#include "../../sync/osc_ntp.h"
#include "../../timing/timing_config.h"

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

// The simulated oscillator: ticks per true second as nominal + offset (in
// 1/1000 tick, so ppb-sized offsets are exact), each edge's stamp jittered.
typedef struct
{
    double offset_ticks; // per second
    double time_ticks;   // since the start, exact
    uint32_t edge;
    uint32_t esp_sequence;
    uint32_t now_ms;
    int jitter;          // +/- ticks on each stamp
    int32_t temperature; // 0.01 C, given each second
} Sim;

static OscNtpLabel next(Sim *sim)
{
    OscNtpLabel label;
    int jitter = sim->jitter != 0 ? rand() % (2 * sim->jitter + 1) - sim->jitter : 0;

    sim->time_ticks += TIMING_NOMINAL_TICKS + sim->offset_ticks;
    sim->edge++;
    sim->esp_sequence++;
    sim->now_ms += 1000U;
    memset(&label, 0, sizeof(label));
    label.edge = sim->edge;
    label.stamp = (uint32_t)((uint64_t)(sim->time_ticks + jitter) & 0xFFFFFFFFULL);
    label.esp_sequence = sim->esp_sequence;
    label.flags = SML_NTP_TIME_VALID | SML_NTP_UNCERTAINTY_VALID;
    label.source = SML_SOURCE_NTP;
    label.lock_state = SML_LOCK_LOCKED;
    label.now_ms = sim->now_ms;
    return label;
}


static void run(Sim *sim, uint32_t seconds)
{
    for (uint32_t index = 0; index < seconds; index++)
    {
        OscNtpLabel label = next(sim);

        osc_ntp_temperature(true, sim->temperature, sim->now_ms);
        osc_ntp_label(&label);
    }
}


static Sim fresh(double ppm)
{
    Sim sim;

    memset(&sim, 0, sizeof(sim));
    sim.offset_ticks = ppm * TIMING_NOMINAL_TICKS / 1e6;
    sim.esp_sequence = OSC_NTP_SETTLE_EDGES; // the ESP up 10 min already
    sim.edge = 1000U;
    sim.time_ticks = 4.0e9; // wraps 32 bits soon
    sim.jitter = 60;
    sim.temperature = 3120;
    osc_ntp_init();
    return sim;
}


static void steady(void)
{
    Sim sim = fresh(-2.35);
    const OscNtpState *state = osc_ntp_state();
    int32_t ppb;
    uint32_t seconds;

    printf("A steady oscillator, 6 h and a bit\n");
    CHECK(!osc_ntp_mean(&ppb, &seconds));
    run(&sim, 599);
    CHECK(state->counted == 598 && !osc_ntp_mean(&ppb, &seconds)); // first label: a start only
    run(&sim, 2);
    CHECK(osc_ntp_mean(&ppb, &seconds) && seconds == 600U && ppb >= -2355 && ppb <= -2345);
    run(&sim, (uint32_t)OSC_NTP_WINDOW_SECONDS - 600U);
    CHECK(state->windows == 1U);
    // At 31.20 C, referred to 30.00 C at -20 ppb/C: 24 ppb faster there.
    CHECK(state->last_ppb == -2350 && state->last_ref_ppb == -2326 &&
          state->estimate_ppb == -2326);
    CHECK(state->last_temperature_valid && state->last_temperature_centic == 3120);
    CHECK(osc_ntp_mean(&ppb, &seconds) && seconds == 21600U && ppb == -2350);
    CHECK(state->not_ntp == 0U && state->gaps == 0U && state->out_of_range == 0U);
    osc_ntp_print(true);
}


static void left_out(void)
{
    Sim sim = fresh(+1.0);
    const OscNtpState *state = osc_ntp_state();
    OscNtpLabel label;

    printf("What is left out\n");
    run(&sim, 10);
    CHECK(state->counted == 9U);
    // Not NTP LOCKED: neither the second before nor after it counts.
    label = next(&sim);
    label.lock_state = SML_LOCK_ACQUIRING;
    osc_ntp_label(&label);
    run(&sim, 3);
    CHECK(state->not_ntp == 1U && state->counted == 11U);
    label = next(&sim);
    label.source = SML_SOURCE_ESP;
    osc_ntp_label(&label);
    run(&sim, 1);
    CHECK(state->not_ntp == 2U && state->counted == 11U);
    // CORRECTING.
    label = next(&sim);
    label.flags |= SML_NTP_CORRECTING;
    osc_ntp_label(&label);
    run(&sim, 2);
    CHECK(state->correcting == 1U && state->counted == 12U);
    // A label missed: the two seconds counted, as two.
    (void)next(&sim);
    run(&sim, 1);
    CHECK(state->counted == 14U && state->gaps == 0U);
    // Too far apart.
    for (int index = 0; index < 5; index++)
    {
        (void)next(&sim);
    }
    run(&sim, 1);
    CHECK(state->gaps == 1U && state->counted == 14U);
    run(&sim, 1);
    CHECK(state->counted == 15U);
    // The ESP's count and ours apart (an edge missed on one side).
    label = next(&sim);
    label.esp_sequence++;
    sim.esp_sequence++;
    osc_ntp_label(&label);
    CHECK(state->gaps == 2U && state->counted == 15U);
    run(&sim, 1);
    CHECK(state->counted == 16U);
    // The ESP skipped a second (its plan in the past): one edge, 2 s.
    sim.time_ticks += TIMING_NOMINAL_TICKS;
    run(&sim, 1);
    CHECK(state->out_of_range == 1U && state->counted == 16U);
    run(&sim, 1);
    CHECK(state->counted == 17U);
    // The ESP restarted: its count from 0 again, the first 10 min left out.
    sim.esp_sequence = 0;
    run(&sim, (uint32_t)OSC_NTP_SETTLE_EDGES - 1U);
    CHECK(state->settling == OSC_NTP_SETTLE_EDGES - 1U && state->counted == 17U);
    run(&sim, 2);
    CHECK(state->counted == 18U);
    osc_ntp_print(true);
}


static void windows(void)
{
    Sim sim = fresh(-2.0);
    const OscNtpState *state = osc_ntp_state();
    int32_t ppb;
    uint32_t seconds;

    printf("Windows combined, and the running mean following a change\n");
    sim.jitter = 0;
    sim.temperature = OSC_T_REF_CENTIC; // at T_ref: as measured
    run(&sim, (uint32_t)OSC_NTP_WINDOW_SECONDS + 1U);
    CHECK(state->windows == 1U && state->estimate_ppb == -2000);
    sim.offset_ticks = -1.0 * TIMING_NOMINAL_TICKS / 1e6;
    run(&sim, (uint32_t)OSC_NTP_WINDOW_SECONDS);
    CHECK(state->windows == 2U && state->last_ppb == -1000 && state->estimate_ppb == -1500);
    CHECK(state->last_temperature_centic == OSC_T_REF_CENTIC);
    // The mean holds the last 6 h only: the change shows whole.
    CHECK(osc_ntp_mean(&ppb, &seconds) && ppb == -1000 && seconds == 21600U);
    // The third at 1/3, ...
    sim.offset_ticks = +1.0 * TIMING_NOMINAL_TICKS / 1e6;
    run(&sim, (uint32_t)OSC_NTP_WINDOW_SECONDS);
    CHECK(state->windows == 3U && state->estimate_ppb == -1500 + (1000 + 1500) / 3);
    // ... and from the eighth on, 1/8.
    for (int index = 0; index < 6; index++)
    {
        run(&sim, (uint32_t)OSC_NTP_WINDOW_SECONDS);
    }
    {
        int32_t before = state->estimate_ppb;

        sim.offset_ticks = 0.0;
        run(&sim, (uint32_t)OSC_NTP_WINDOW_SECONDS);
        CHECK(state->windows == 10U && state->last_ppb == 0 &&
              state->estimate_ppb == before + (0 - before) / 8);
    }
    // No temperature: nothing counted (it could not be referred to T_ref).
    {
        uint32_t counted = state->counted;

        osc_ntp_temperature(false, 0, sim.now_ms);
        for (uint32_t index = 0; index < 100U; index++)
        {
            OscNtpLabel label = next(&sim);

            osc_ntp_label(&label);
        }
        CHECK(state->counted == counted && state->no_temperature == 100U);
        // Nor with one too old.
        osc_ntp_temperature(true, 3000, sim.now_ms);
        sim.now_ms += OSC_NTP_TEMPERATURE_MS;
        for (uint32_t index = 0; index < 3U; index++)
        {
            OscNtpLabel label = next(&sim);

            osc_ntp_label(&label);
        }
        CHECK(state->counted == counted && state->no_temperature == 103U);
    }
    osc_ntp_print(false);
}


// The oscillator's frequency at T_ref + k x (T - T_ref), the board swinging:
// the estimate at T_ref is the oscillator's own, and holdover follows the
// temperature now.
static void temperature(void)
{
    Sim sim = fresh(-2.0);
    const OscNtpState *state = osc_ntp_state();
    int32_t hold;
    int32_t ppb;
    uint32_t seconds;

    printf("Temperature: estimates at T_ref, holdover at the temperature now\n");
    // The conversions: 25 ppb is a tick a second, -20 ppb/C over 1 C is
    // -20 ppb.
    CHECK(osc_ntp_ppb_q16(25) == 65536 && osc_ntp_ppb_q16(-25) == -65536);
    CHECK(osc_ntp_q16_ppb(65536) == 25 && osc_ntp_q16_ppb(osc_ntp_ppb_q16(-2326)) == -2326);
    CHECK(osc_ntp_tcomp_q16(OSC_T_REF_CENTIC) == 0 &&
          osc_ntp_tcomp_q16(OSC_T_REF_CENTIC + 100) == osc_ntp_ppb_q16(-20));
    CHECK(osc_ntp_at_ref(-2000, OSC_T_REF_CENTIC + 500) == -2000 + 20 * 5);
    sim.jitter = 0;
    CHECK(!osc_ntp_hold_q16(sim.now_ms, &hold));
    // A day of a 6 C swing, an hour each way, the oscillator following it
    // with the coefficient assumed.
    // (A few more: the first label only starts the count.)
    for (uint32_t second = 0; second < 4U * OSC_NTP_WINDOW_SECONDS + 10U; second++)
    {
        uint32_t phase = second % 7200U;
        int32_t centic = 3000 + (int32_t)(phase < 3600U ? phase : 7200U - phase) / 6;

        sim.temperature = centic;
        sim.offset_ticks = (-2000.0 - 20.0 * (centic - 3000) / 100.0) *
                           TIMING_NOMINAL_TICKS / 1e9;
        run(&sim, 1);
    }
    CHECK(state->windows == 4U);
    printf("  estimate %ld ppb at T_ref, last %ld at %ld (%ld at T_ref)\n", (long)state->estimate_ppb,
           (long)state->last_ppb, (long)state->last_temperature_centic, (long)state->last_ref_ppb);
    CHECK(state->estimate_ppb >= -2001 && state->estimate_ppb <= -1999);
    CHECK(state->last_ref_ppb >= -2001 && state->last_ref_ppb <= -1999);
    CHECK(state->last_ppb < -2050); // warmer than T_ref on average: slower
    // Holdover now: the mean at T_ref brought to the board now.
    CHECK(osc_ntp_mean(&ppb, &seconds) && seconds >= 21600U);
    osc_ntp_temperature(true, 3400, sim.now_ms);
    CHECK(osc_ntp_hold_q16(sim.now_ms, &hold));
    printf("  hold at 34.00 C: %ld ppb\n", (long)osc_ntp_q16_ppb(hold));
    CHECK(osc_ntp_q16_ppb(hold) >= -2081 && osc_ntp_q16_ppb(hold) <= -2079);
    osc_ntp_temperature(true, 2600, sim.now_ms);
    CHECK(osc_ntp_hold_q16(sim.now_ms, &hold) && osc_ntp_q16_ppb(hold) >= -1921 &&
          osc_ntp_q16_ppb(hold) <= -1919);
    // No temperature now: the mean as measured.
    osc_ntp_temperature(false, 0, sim.now_ms);
    CHECK(osc_ntp_hold_q16(sim.now_ms, &hold) && osc_ntp_q16_ppb(hold) == ppb);
    osc_ntp_temperature(true, 3400, sim.now_ms);
    osc_ntp_print(true);
}


// Each second's TIME-ESP, after its label, as the ESP sends them.
static void run_with_esp(Sim *sim, uint32_t seconds, SML_TIME_ESP_PAYLOAD *esp)
{
    for (uint32_t index = 0; index < seconds; index++)
    {
        OscNtpLabel label = next(sim);

        osc_ntp_temperature(true, sim->temperature, sim->now_ms);
        osc_ntp_label(&label);
        esp->pps_sequence = label.esp_sequence;
        osc_ntp_esp(esp, sim->now_ms);
    }
}


static void reference_changes(void)
{
    Sim sim = fresh(-2.0);
    const OscNtpState *state = osc_ntp_state();
    SML_TIME_ESP_PAYLOAD esp;
    uint32_t counted;

    printf("The ESP's reference changing: the next 10 min left out\n");
    memset(&esp, 0, sizeof(esp));
    esp.flags = SML_ESP_FOLLOWING | SML_ESP_TCOMP_ON | SML_ESP_TCOMP_ACTIVE;
    esp.followed = 1;
    esp.combined = 0x03;
    esp.reference_changes = 5; // the ESP's own count: none seen by the PIC yet
    esp.crystal_ppb = -812;
    esp.tcomp_ppb = -112;
    esp.tcomp_ppb_per_c = -166;
    run_with_esp(&sim, 100, &esp);
    CHECK(state->counted == 99U && state->changes_seen == 0U && state->after_change == 0U);
    // Another server followed.
    esp.reference_changes = 6;
    esp.change_cause = SML_ESP_CHANGE_FOLLOWED;
    esp.followed = 2;
    run_with_esp(&sim, (uint32_t)OSC_NTP_SETTLE_EDGES + 10U, &esp);
    CHECK(state->changes_seen == 1U);
    CHECK(state->after_change == OSC_NTP_SETTLE_EDGES - 1U);
    // Counting again since: 10 labels, 9 seconds (the first starts the run).
    CHECK(state->counted == 99U + 1U + 9U);
    osc_ntp_print(true);
    // The ESP restarted meanwhile (its count from 0, its changes too): the
    // ESP's own 10 min apply, then counting resumes (no wait on the old
    // count's edge numbers).
    esp.reference_changes = 7;
    run_with_esp(&sim, 5, &esp);
    counted = state->counted;
    sim.esp_sequence = 0;
    esp.reference_changes = 0;
    run_with_esp(&sim, (uint32_t)OSC_NTP_SETTLE_EDGES + 20U, &esp);
    CHECK(state->counted > counted && state->counted <= counted + 21U);
    // No TIME-ESP at all (an ESP before SML 2.9): counted as before.
    sim = fresh(-2.0);
    run(&sim, 50);
    CHECK(state->counted == 49U && !state->have_esp);
}


static void limits(void)
{
    Sim sim = fresh(+99.0);
    const OscNtpState *state = osc_ntp_state();

    printf("The limits: 99 ppm counts, 101 ppm does not\n");
    sim.jitter = 0;
    run(&sim, 100);
    CHECK(state->counted == 99U && state->out_of_range == 0U);
    sim.offset_ticks = 101.0 * TIMING_NOMINAL_TICKS / 1e6;
    run(&sim, 10);
    CHECK(state->counted == 99U && state->out_of_range == 10U);
    sim.offset_ticks = -101.0 * TIMING_NOMINAL_TICKS / 1e6;
    run(&sim, 10);
    CHECK(state->counted == 99U && state->out_of_range == 20U);
}


// The ESP's NTP confirmed for the check of holdover against NTP (sync.h):
// following a server, two or more usable, no DISAGREE, and fresh.
static void confirmation(void)
{
    SML_TIME_ESP_PAYLOAD esp;

    printf("confirmation\n");
    osc_ntp_init();
    CHECK(!osc_ntp_esp_confirmed(1000U)); // none yet
    memset(&esp, 0, sizeof esp);
    esp.flags = SML_ESP_FOLLOWING;
    esp.followed = 0;
    esp.usable = 0x01; // the DHCP server alone
    osc_ntp_esp(&esp, 1000U);
    CHECK(!osc_ntp_esp_confirmed(1000U));
    esp.usable = 0x0D; // and two WAN servers vouching: followed alone, combined with none
    esp.combined = 0x01;
    osc_ntp_esp(&esp, 2000U);
    CHECK(osc_ntp_esp_confirmed(2000U));
    CHECK(osc_ntp_esp_confirmed(2000U + OSC_NTP_ESP_FRESH_MS));
    CHECK(!osc_ntp_esp_confirmed(2001U + OSC_NTP_ESP_FRESH_MS)); // stale
    esp.flags = SML_ESP_FOLLOWING | SML_ESP_DISAGREE; // no majority
    osc_ntp_esp(&esp, 3000U);
    CHECK(!osc_ntp_esp_confirmed(3000U));
    esp.flags = SML_ESP_FOLLOWING | SML_ESP_SPLIT; // a group of the others away from it
    osc_ntp_esp(&esp, 3000U);
    CHECK(!osc_ntp_esp_confirmed(3000U));
    esp.flags = 0; // following none
    osc_ntp_esp(&esp, 4000U);
    CHECK(!osc_ntp_esp_confirmed(4000U));
    esp.flags = SML_ESP_FOLLOWING;
    esp.usable = 0x12; // two
    osc_ntp_esp(&esp, 5000U);
    CHECK(osc_ntp_esp_confirmed(5000U));
}


// A new coefficient (osc_k_take_change, main.c): the combined estimate and
// the latest window re-referred, as if they had been made with it.
static void k_change(void)
{
    const OscNtpState *state = osc_ntp_state();
    int32_t estimate = state->estimate_ppb;
    int32_t at = state->estimate_centic;

    printf("A new coefficient: the estimates re-referred\n");
    CHECK(state->windows != 0U && at > 3000);
    // From -20 to +6 ppb/C: at T_ref, 26 ppb/C x (T - T_ref) less.
    osc_k_set_by_hand(60);
    osc_ntp_k_changed(-200, 60);
    printf("  estimate %ld -> %ld ppb at T_ref (combined at %ld)\n", (long)estimate,
           (long)state->estimate_ppb, (long)at);
    CHECK(labs((long)(state->estimate_ppb - (estimate - 26 * (at - 3000) / 100))) <= 1);
    CHECK(state->last_ref_ppb == osc_k_at_ref(state->last_ppb, state->last_temperature_centic));
    // And back: as it was.
    osc_k_set_by_hand(-200);
    osc_ntp_k_changed(60, -200);
    CHECK(labs((long)(state->estimate_ppb - estimate)) <= 1);
}


int main(void)
{
    osc_k_init();
    osc_k_set_by_hand(-200); // -20.0 ppb/C, as the figures below
    srand(1);
    steady();
    left_out();
    windows();
    limits();
    reference_changes();
    temperature();
    k_change();
    confirmation();
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

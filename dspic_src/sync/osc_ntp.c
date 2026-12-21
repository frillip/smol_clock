#include "osc_ntp.h"

#include <stdio.h>
#include "../platform/format.h" // our printf (format.h: the library's is slow)
#include <string.h>

#include "../timing/timing_config.h"

// Ticks a second may be off nominal and still count.
#define LIMIT_TICKS ((int32_t)(TIMING_NOMINAL_TICKS / 1000000UL) * OSC_NTP_LIMIT_PPM)

static OscNtpState state;

void osc_ntp_init(void)
{
    memset(&state, 0, sizeof(state));
}


void osc_ntp_temperature(bool valid, int32_t centic, uint32_t now_ms)
{
    state.temperature_valid = valid;
    state.temperature_centic = centic;
    state.temperature_ms = now_ms;
    state.now_ms = now_ms;
}


static void sum_add(OscNtpSum *sum, const OscNtpSum *more)
{
    sum->ticks += more->ticks;
    sum->seconds = (uint16_t)(sum->seconds + more->seconds);
    sum->temperature += more->temperature;
    sum->temperature_seconds = (uint16_t)(sum->temperature_seconds + more->temperature_seconds);
}


int32_t osc_ntp_ppb(const OscNtpSum *sum)
{
    // ticks per second x 1e9 / nominal, rounded half away from zero.
    int64_t denominator = (int64_t)sum->seconds * (int64_t)TIMING_NOMINAL_TICKS;
    int64_t numerator = (int64_t)sum->ticks * 1000000000LL;

    if (sum->seconds == 0U)
    {
        return 0;
    }
    return (int32_t)((numerator + (numerator < 0 ? -denominator : denominator) / 2) / denominator);
}


bool osc_ntp_mean_temperature(const OscNtpSum *sum, int32_t *centic)
{
    // Only if most of the seconds had one.
    if (sum->temperature_seconds == 0U || sum->temperature_seconds < sum->seconds / 2U)
    {
        return false;
    }
    *centic = sum->temperature / (int32_t)sum->temperature_seconds;
    return true;
}


// Divided, rounded half away from zero.
static int64_t divide_rounded(int64_t numerator, int64_t denominator)
{
    return (numerator + (numerator < 0 ? -denominator : denominator) / 2) / denominator;
}


int32_t osc_ntp_at_ref(int32_t ppb, int32_t centic)
{
    return osc_k_at_ref(ppb, centic);
}


void osc_ntp_k_changed(int32_t old_x10, int32_t new_x10)
{
    // At T_ref by the old k, back to the temperature and on by the new one.
    if (state.windows != 0U)
    {
        state.estimate_ppb = osc_k_at_ref_with(
            state.estimate_ppb + (int32_t)divide_rounded(
                                     (int64_t)old_x10 * (state.estimate_centic - OSC_T_REF_CENTIC), 1000),
            state.estimate_centic, new_x10);
    }
    if (state.windows != 0U && state.last_temperature_valid)
    {
        state.last_ref_ppb = osc_k_at_ref_with(state.last_ppb, state.last_temperature_centic, new_x10);
    }
}


int32_t osc_ntp_ppb_q16(int32_t ppb)
{
    // ppb x nominal / 1e9 ticks, x 65536.
    return (int32_t)divide_rounded((int64_t)ppb * (int64_t)(TIMING_NOMINAL_TICKS / 1000UL) * 65536,
                                   1000000);
}


int32_t osc_ntp_q16_ppb(int32_t offset_q16)
{
    return (int32_t)divide_rounded((int64_t)offset_q16 * 1000000,
                                   (int64_t)(TIMING_NOMINAL_TICKS / 1000UL) * 65536);
}


int32_t osc_ntp_tcomp_q16(int32_t centic)
{
    return osc_k_tcomp_q16(centic);
}


bool osc_ntp_temperature_now(uint32_t now_ms, int32_t *centic)
{
    if (!state.temperature_valid ||
        (uint32_t)(now_ms - state.temperature_ms) > OSC_NTP_TEMPERATURE_MS)
    {
        return false;
    }
    *centic = state.temperature_centic;
    return true;
}


// A window of 6 h counted: an estimate, combined with the earlier ones at
// OSC_T_REF_CENTIC (every second counted has a temperature).
static void close_window(void)
{
    int32_t ppb = osc_ntp_ppb(&state.window);
    int32_t centic = OSC_T_REF_CENTIC; // none: taken as at T_ref, as before
    int32_t weight;

    state.windows++;
    state.last_ppb = ppb;
    state.last_temperature_valid =
        osc_ntp_mean_temperature(&state.window, &state.last_temperature_centic);
    if (state.last_temperature_valid)
    {
        ppb = osc_ntp_at_ref(ppb, state.last_temperature_centic);
        centic = state.last_temperature_centic;
    }
    state.last_ref_ppb = ppb;
    weight = state.windows < (uint32_t)OSC_NTP_WEIGHT_LIMIT ? (int32_t)state.windows
                                                             : OSC_NTP_WEIGHT_LIMIT;
    if (state.windows == 1U)
    {
        state.estimate_ppb = ppb;
        state.estimate_centic = centic;
    }
    else
    {
        state.estimate_ppb += (ppb - state.estimate_ppb) / weight;
        state.estimate_centic += (centic - state.estimate_centic) / weight;
    }
    memset(&state.window, 0, sizeof(state.window));
}


static void close_block(void)
{
    state.blocks_closed++;
    state.blocks[state.block_next] = state.block;
    state.block_next = (uint8_t)((state.block_next + 1U) % OSC_NTP_BLOCKS);
    if (state.block_count < OSC_NTP_BLOCKS)
    {
        state.block_count++;
    }
    memset(&state.block, 0, sizeof(state.block));
}


// seconds, their ticks less nominal added up, counted if there is a board
// temperature to refer them to T_ref by.
static void count(uint32_t seconds, int32_t ticks, uint32_t now_ms)
{
    OscNtpSum more;
    int32_t centic;

    if (!osc_ntp_temperature_now(now_ms, &centic))
    {
        state.no_temperature += seconds;
        return;
    }
    memset(&more, 0, sizeof(more));
    more.ticks = ticks;
    more.seconds = (uint16_t)seconds;
    more.temperature = centic * (int32_t)seconds;
    more.temperature_seconds = (uint16_t)seconds;
    state.counted += seconds;
    sum_add(&state.block, &more);
    sum_add(&state.window, &more);
    if (state.block.seconds >= OSC_NTP_BLOCK_SECONDS)
    {
        close_block();
    }
    if (state.window.seconds >= OSC_NTP_WINDOW_SECONDS)
    {
        close_window();
    }
}


void osc_ntp_esp(const SML_TIME_ESP_PAYLOAD *esp, uint32_t now_ms)
{
    if (state.have_esp && esp->reference_changes != state.esp.reference_changes)
    {
        // The ESP slews to its new reference over the next minutes.
        state.changes_seen++;
        state.change_ms = now_ms;
        state.settle_until = esp->pps_sequence + OSC_NTP_SETTLE_EDGES;
        state.settling_change = true;
        state.have_previous = false;
    }
    state.have_esp = true;
    state.esp = *esp;
    state.esp_ms = now_ms;
}


bool osc_ntp_esp_confirmed(uint32_t now_ms)
{
    uint8_t usable = state.esp.usable;
    uint8_t count = 0;

    if (!state.have_esp || now_ms - state.esp_ms > OSC_NTP_ESP_FRESH_MS ||
        (state.esp.flags & SML_ESP_FOLLOWING) == 0U ||
        (state.esp.flags & (SML_ESP_DISAGREE | SML_ESP_SPLIT)) != 0U)
    {
        return false;
    }
    for (; usable != 0U; usable = (uint8_t)(usable & (usable - 1U)))
    {
        count++;
    }
    return count >= 2U;
}


void osc_ntp_label(const OscNtpLabel *label)
{
    uint32_t edges;
    uint32_t ticks;
    int32_t off;

    state.now_ms = label->now_ms;
    if (label->source != SML_SOURCE_NTP || label->lock_state != SML_LOCK_LOCKED)
    {
        state.not_ntp++;
        state.have_previous = false;
        return;
    }
    if ((label->flags & SML_NTP_CORRECTING) != 0U)
    {
        state.correcting++;
        state.have_previous = false;
        return;
    }
    if (label->esp_sequence < OSC_NTP_SETTLE_EDGES)
    {
        state.settling++;
        state.have_previous = false;
        return;
    }
    // After a change of the ESP's reference (within the window: an ESP
    // restarted since has its own count again, and the rule above).
    if (state.settling_change && label->esp_sequence < state.settle_until &&
        state.settle_until - label->esp_sequence <= OSC_NTP_SETTLE_EDGES)
    {
        state.after_change++;
        state.have_previous = false;
        return;
    }
    state.settling_change = false;
    if (state.have_previous)
    {
        edges = label->edge - state.previous_edge;
        if (edges == 0U || edges > OSC_NTP_GAP_EDGES ||
            label->esp_sequence - state.previous_esp_sequence != edges)
        {
            state.gaps++;
        }
        else
        {
            // Wraps harmlessly: OSC_NTP_GAP_EDGES seconds fit 32 bits.
            ticks = label->stamp - state.previous_stamp;
            off = (int32_t)(ticks - edges * TIMING_NOMINAL_TICKS);
            if (off > LIMIT_TICKS * (int32_t)edges || off < -LIMIT_TICKS * (int32_t)edges)
            {
                state.out_of_range++;
            }
            else
            {
                count(edges, off, label->now_ms);
            }
        }
    }
    state.have_previous = true;
    state.previous_edge = label->edge;
    state.previous_stamp = label->stamp;
    state.previous_esp_sequence = label->esp_sequence;
}


int32_t osc_ntp_ppt(const OscNtpSum *sum)
{
    // ticks x 1e9 / (seconds x nominal / 1000): within 64 bits for 6 h at
    // the 100 ppm limit (8.6e7 ticks).
    int64_t denominator = (int64_t)sum->seconds * (int64_t)(TIMING_NOMINAL_TICKS / 1000UL);
    int64_t numerator = (int64_t)sum->ticks * 1000000000LL;

    if (sum->seconds == 0U)
    {
        return 0;
    }
    return (int32_t)((numerator + (numerator < 0 ? -denominator : denominator) / 2) / denominator);
}


bool osc_ntp_blocks(OscNtpSum *sum)
{
    uint8_t index;

    memset(sum, 0, sizeof(*sum));
    for (index = 0; index < state.block_count; index++)
    {
        sum_add(sum, &state.blocks[index]);
    }
    return sum->seconds != 0U;
}


bool osc_ntp_last_block(OscNtpSum *sum)
{
    if (state.blocks_closed == 0U)
    {
        memset(sum, 0, sizeof(*sum));
        return false;
    }
    *sum = state.blocks[(state.block_next + OSC_NTP_BLOCKS - 1U) % OSC_NTP_BLOCKS];
    return true;
}


bool osc_ntp_hold_q16(uint32_t now_ms, int32_t *offset_q16)
{
    OscNtpSum sum;
    int32_t mean_centic;
    int32_t now_centic;
    int32_t ppb;

    if (state.block_count < OSC_NTP_BLOCKS || !osc_ntp_blocks(&sum))
    {
        return false;
    }
    ppb = osc_ntp_ppb(&sum);
    if (!osc_ntp_mean_temperature(&sum, &mean_centic) ||
        !osc_ntp_temperature_now(now_ms, &now_centic))
    {
        *offset_q16 = osc_ntp_ppb_q16(ppb); // as measured
        return true;
    }
    *offset_q16 = osc_ntp_ppb_q16(osc_ntp_at_ref(ppb, mean_centic)) + osc_ntp_tcomp_q16(now_centic);
    return true;
}


bool osc_ntp_mean(int32_t *ppb, uint32_t *seconds)
{
    OscNtpSum sum;
    uint8_t index;

    memset(&sum, 0, sizeof(sum));
    for (index = 0; index < state.block_count; index++)
    {
        sum_add(&sum, &state.blocks[index]);
    }
    if (sum.seconds == 0U)
    {
        return false;
    }
    *ppb = osc_ntp_ppb(&sum);
    *seconds = sum.seconds;
    return true;
}


const OscNtpState *osc_ntp_state(void)
{
    return &state;
}


static void print_ppm(int32_t ppb)
{
    uint32_t magnitude = (uint32_t)(ppb < 0 ? -ppb : ppb);

    printf("%c%lu.%03u ppm", ppb < 0 ? '-' : '+', (unsigned long)(magnitude / 1000U),
           (unsigned)(magnitude % 1000U));
}


static void print_hours(uint32_t seconds)
{
    printf("%lu.%lu h", (unsigned long)(seconds / 3600UL),
           (unsigned long)(seconds % 3600UL / 360UL));
}


static void print_celsius(int32_t centic)
{
    uint32_t magnitude = (uint32_t)(centic < 0 ? -centic : centic);

    printf("%s%lu.%02u C", centic < 0 ? "-" : "", (unsigned long)(magnitude / 100U),
           (unsigned)(magnitude % 100U));
}


static void print_servers(uint8_t mask)
{
    bool first = true;
    uint8_t index;

    for (index = 0; index < 8U; index++)
    {
        if ((mask & (1U << index)) != 0U)
        {
            printf("%s%u", first ? "" : " ", (unsigned)index);
            first = false;
        }
    }
    if (first)
    {
        printf("none");
    }
}


static const char *change_name(uint8_t cause)
{
    switch (cause)
    {
        case SML_ESP_CHANGE_FOLLOWED: return "another server";
        case SML_ESP_CHANGE_ADDRESS: return "new address";
        case SML_ESP_CHANGE_RESTART: return "line restarted";
        case SML_ESP_CHANGE_COMBINED: return "servers combined";
        case SML_ESP_CHANGE_STEP: return "step";
        case SML_ESP_CHANGE_SETTING: return "setting";
        default: return "none";
    }
}


// "  ESP: following 1, combining 0 1, 3 reference changes (another server,
// 12 min ago); crystal -0.812 ppm, of it temperature -0.112 ppm (-166 ppb/C)"
static void print_esp(void)
{
    const SML_TIME_ESP_PAYLOAD *esp = &state.esp;

    printf("  ESP: ");
    if ((esp->flags & SML_ESP_FOLLOWING) != 0U)
    {
        printf("following %u, combining ", (unsigned)esp->followed);
        print_servers(esp->combined);
    }
    else
    {
        printf("following none");
    }
    printf(", %lu reference change%s", (unsigned long)state.changes_seen,
           state.changes_seen == 1U ? "" : "s");
    if (state.changes_seen != 0U)
    {
        printf(" (%s, %lu min ago)", change_name(esp->change_cause),
               (unsigned long)((state.esp_ms - state.change_ms) / 60000UL));
    }
    printf("; crystal ");
    print_ppm(esp->crystal_ppb);
    if ((esp->flags & SML_ESP_TCOMP_ACTIVE) != 0U)
    {
        printf(", of it temperature ");
        print_ppm(esp->tcomp_ppb);
        printf(" (%d ppb/C)", (int)esp->tcomp_ppb_per_c);
    }
    printf("\r\n");
}


void osc_ntp_print(bool verbose)
{
    int32_t ppb;
    uint32_t seconds;
    OscNtpSum blocks;
    int32_t centic;
    uint8_t index;

    printf("NTP: ");
    if (osc_ntp_mean(&ppb, &seconds))
    {
        memset(&blocks, 0, sizeof(blocks));
        for (index = 0; index < state.block_count; index++)
        {
            sum_add(&blocks, &state.blocks[index]);
        }
        print_ppm(ppb);
        printf(" mean over ");
        print_hours(seconds);
        if (seconds < OSC_NTP_BLOCKS * OSC_NTP_BLOCK_SECONDS)
        {
            printf(" (of 6 h)");
        }
        if (osc_ntp_mean_temperature(&blocks, &centic))
        {
            printf(", board ");
            print_celsius(centic);
            printf(" (");
            print_ppm(osc_ntp_at_ref(ppb, centic));
            printf(" at ");
            print_celsius(OSC_T_REF_CENTIC);
            printf(")");
        }
        printf("\r\n");
    }
    else
    {
        printf("not measured yet (%lu s counted, 10 min needed; osc -v: what is left out)\r\n",
               (unsigned long)state.counted);
    }
    if (state.blocks_closed != 0U)
    {
        const OscNtpSum *last =
            &state.blocks[(state.block_next + OSC_NTP_BLOCKS - 1U) % OSC_NTP_BLOCKS];

        printf("  Last 10 min: ");
        print_ppm(osc_ntp_ppb(last));
        if (osc_ntp_mean_temperature(last, &centic))
        {
            printf(", board ");
            print_celsius(centic);
        }
        printf(" (block %lu)\r\n", (unsigned long)state.blocks_closed);
    }
    {
        int32_t hold_q16;

        // What NTP holdover would hold now.
        if (osc_ntp_hold_q16(state.now_ms, &hold_q16))
        {
            printf("  Hold: ");
            print_ppm(osc_ntp_q16_ppb(hold_q16));
            if (osc_ntp_temperature_now(state.now_ms, &centic))
            {
                printf(" at ");
                print_celsius(centic);
            }
            printf(" now\r\n");
        }
    }
    if (state.have_esp)
    {
        print_esp();
    }
    printf("  Estimate: ");
    if (state.windows != 0U)
    {
        print_ppm(state.estimate_ppb);
        printf(" at ");
        print_celsius(OSC_T_REF_CENTIC);
        printf(" from %lu window%s of 6 h, last ", (unsigned long)state.windows,
               state.windows == 1U ? "" : "s");
        print_ppm(state.last_ppb);
        if (state.last_temperature_valid)
        {
            printf(" at ");
            print_celsius(state.last_temperature_centic);
        }
        printf("; next in ");
    }
    else
    {
        printf("none yet, the first in ");
    }
    print_hours(OSC_NTP_WINDOW_SECONDS - state.window.seconds);
    printf(" of counting\r\n");
    if (verbose)
    {
        printf("  Counted %lu s; left out: not NTP LOCKED %lu, correcting %lu, ESP starting %lu, "
               "after a reference change %lu, gaps %lu, out of range %lu, no temperature %lu\r\n",
               (unsigned long)state.counted, (unsigned long)state.not_ntp,
               (unsigned long)state.correcting, (unsigned long)state.settling,
               (unsigned long)state.after_change, (unsigned long)state.gaps,
               (unsigned long)state.out_of_range, (unsigned long)state.no_temperature);
        printf("  Referred to ");
        print_celsius(OSC_T_REF_CENTIC);
        printf(" at ");
        osc_k_print_x10(osc_k_x10());
        printf(" ppb/C\r\n");
    }
}

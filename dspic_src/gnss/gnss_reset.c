#include "gnss_reset.h"
#include "ubx_encode.h"
#include "../platform/time_ms.h"
#include "../platform/utc.h"
#include <stddef.h>
#include <stdio.h>
#include "../platform/format.h" // our printf (format.h: the library's is slow)
#include <string.h>

static const uint16_t bbr_masks[GNSS_RESET_KIND_COUNT] = {
    UBX_CFG_RST_MASK_HOT, UBX_CFG_RST_MASK_WARM, UBX_CFG_RST_MASK_COLD};


const char *gnss_reset_kind_name(GnssResetKind kind)
{
    static const char *const names[GNSS_RESET_KIND_COUNT] = {"hot", "warm", "cold"};
    return kind < GNSS_RESET_KIND_COUNT ? names[kind] : "?";
}


void gnss_reset_init(GnssReset *reset)
{
    memset(reset, 0, sizeof(*reset));
}


uint16_t gnss_reset_encode(GnssResetKind kind, uint8_t frame[GNSS_RESET_FRAME_LENGTH])
{
    // WIRE: navBbrMask (X2, little-endian), resetMode (U1), reserved0 (U1).
    uint16_t mask = bbr_masks[kind < GNSS_RESET_KIND_COUNT ? kind : GNSS_RESET_HOT];
    uint8_t payload[UBX_CFG_RST_LENGTH];

    payload[0] = (uint8_t)(mask & 0xFFU);
    payload[1] = (uint8_t)(mask >> 8);
    payload[2] = UBX_CFG_RST_MODE_GNSS_ONLY;
    payload[3] = 0U;
    return ubx_encode_frame(UBX_CLASS_CFG, UBX_ID_CFG_RST, payload, UBX_CFG_RST_LENGTH, frame,
                            GNSS_RESET_FRAME_LENGTH);
}


void gnss_reset_sent(GnssReset *reset, GnssResetKind kind, uint32_t now_ms)
{
    reset->phase = GNSS_RESET_AWAIT_LOSS;
    reset->kind = kind;
    reset->sent_ms = now_ms;
    reset->count++;
}


static GnssResetEvent end(GnssReset *reset, GnssResetEvent outcome, uint32_t now_ms)
{
    reset->phase = GNSS_RESET_IDLE;
    reset->has_outcome = true;
    reset->outcome_kind = reset->kind;
    reset->outcome = outcome;
    reset->outcome_ms = now_ms;
    reset->fix_after_ms = time_ms_elapsed(now_ms, reset->sent_ms);
    return outcome;
}


// STEPS: one pass per service. The receiver acts on the frame a few ms
// after it is queued; the fix seen in that time is still the old one, so
// the loss is looked for over a window, not at once.
GnssResetEvent gnss_reset_service(GnssReset *reset, bool fix_ok, uint32_t now_ms)
{
    switch (reset->phase)
    {
        case GNSS_RESET_AWAIT_LOSS:
            if (!fix_ok)
            {
                reset->phase = GNSS_RESET_AWAIT_FIX;
                reset->lost_ms = now_ms;
                return GNSS_RESET_EVENT_LOST;
            }
            if (time_ms_has_elapsed(now_ms, reset->sent_ms, GNSS_RESET_LOSS_WINDOW_MS))
            {
                return end(reset, GNSS_RESET_EVENT_KEPT, now_ms);
            }
            return GNSS_RESET_EVENT_NONE;
        case GNSS_RESET_AWAIT_FIX:
            if (fix_ok)
            {
                return end(reset, GNSS_RESET_EVENT_BACK, now_ms);
            }
            if (time_ms_has_elapsed(now_ms, reset->sent_ms, GNSS_RESET_FIX_TIMEOUT_MS))
            {
                return end(reset, GNSS_RESET_EVENT_NO_FIX, now_ms);
            }
            return GNSS_RESET_EVENT_NONE;
        default: return GNSS_RESET_EVENT_NONE;
    }
}


// Milliseconds to four significant figures, as every time the clock prints.
static void print_seconds(uint32_t ms)
{
    utc_print_ns((int64_t)ms * 1000000LL, false);
}


void gnss_reset_print_event(const GnssReset *reset, GnssResetEvent event, uint32_t now_ms)
{
    if (event == GNSS_RESET_EVENT_NONE)
    {
        return;
    }
    printf("GNSS reset %s: ", gnss_reset_kind_name(reset->kind));
    switch (event)
    {
        case GNSS_RESET_EVENT_LOST:
            printf("fix lost ");
            print_seconds(time_ms_elapsed(now_ms, reset->sent_ms));
            printf(" after the reset\r\n");
            break;
        case GNSS_RESET_EVENT_BACK:
            printf("fix back ");
            print_seconds(reset->fix_after_ms);
            printf(" after the reset\r\n");
            break;
        case GNSS_RESET_EVENT_KEPT:
            printf("fix not lost within ");
            print_seconds(GNSS_RESET_LOSS_WINDOW_MS);
            printf("\r\n");
            break;
        default:
            printf("no fix ");
            print_seconds(reset->fix_after_ms);
            printf(" after the reset, no longer watched\r\n");
            break;
    }
}


void gnss_reset_print(const GnssReset *reset, uint32_t now_ms)
{
    if (reset->phase != GNSS_RESET_IDLE)
    {
        printf("Reset: %s, ", gnss_reset_kind_name(reset->kind));
        utc_print_duration(time_ms_elapsed(now_ms, reset->sent_ms) / 1000UL);
        printf(" ago, %s\r\n",
               reset->phase == GNSS_RESET_AWAIT_LOSS ? "fix not lost yet" : "waiting for a fix");
        return;
    }
    if (!reset->has_outcome)
    {
        return;
    }
    printf("Reset: %s, ended ", gnss_reset_kind_name(reset->outcome_kind));
    utc_print_duration(time_ms_elapsed(now_ms, reset->outcome_ms) / 1000UL);
    printf(" ago: ");
    switch (reset->outcome)
    {
        case GNSS_RESET_EVENT_BACK:
            printf("fix back after ");
            print_seconds(reset->fix_after_ms);
            break;
        case GNSS_RESET_EVENT_KEPT: printf("fix not lost"); break;
        default:
            printf("no fix within ");
            print_seconds(reset->fix_after_ms);
            break;
    }
    printf("; %lu sent\r\n", (unsigned long)reset->count);
}

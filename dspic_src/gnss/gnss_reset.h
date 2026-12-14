/*
 * "gnss reset hot|warm|cold": restarts the receiver's GNSS (UBX-CFG-RST),
 * then watches its fix go and come back, and says when.
 *
 *   hot   navBbrMask 0x0000: keeps everything it knows
 *   warm  navBbrMask 0x0001: forgets the ephemeris
 *   cold  navBbrMask 0xFFFF: forgets everything (almanac, position, time,
 *         UTC parameters and leap seconds too)
 *
 * resetMode 0x02, a controlled software reset of GNSS only (user
 * 2026-12-14): it restarts the GNSS tasks without a processor reset, so the
 * RAM configuration layer is not rebuilt from BBR and flash (M9 SPG 4.04
 * interface description, 5.7: only 0x00, 0x01 and 0x04 do that), and an
 * unsaved "gnss setup" survives it. To check again on the F10s (V3).
 *
 * The receiver does not acknowledge CFG-RST. So the command is done once
 * the frame is queued, and the watch reports what follows, a line each:
 * the fix lost (or not, within GNSS_RESET_LOSS_WINDOW_MS: a hot start may
 * not drop it for a whole epoch), then the fix back, measured from the
 * reset: the time to first fix. Or no fix by GNSS_RESET_FIX_TIMEOUT_MS.
 * "gnss -v" shows the last outcome.
 *
 * The clock itself needs nothing from this: losing the fix is a GNSS outage
 * like any other, and holdover covers it.
 *
 * Pure logic, for the host tests: gnss.c sends the frame and hands in
 * whether the fix is good (a fresh epoch, fix OK and time valid).
 */
#ifndef GNSS_RESET_H
#define GNSS_RESET_H
#include <stdbool.h>
#include <stdint.h>
#include "ubx_proto.h"

#define GNSS_RESET_LOSS_WINDOW_MS 10000UL   // no loss by then: kept
#define GNSS_RESET_FIX_TIMEOUT_MS 1200000UL // 20 min: no fix, stop watching

// WIRE: CFG-RST's payload.
#define UBX_ID_CFG_RST             0x04U
#define UBX_CFG_RST_LENGTH         4U
#define UBX_CFG_RST_MASK_HOT       0x0000U
#define UBX_CFG_RST_MASK_WARM      0x0001U // ephemeris
#define UBX_CFG_RST_MASK_COLD      0xFFFFU
#define UBX_CFG_RST_MODE_GNSS_ONLY 0x02U
#define GNSS_RESET_FRAME_LENGTH    (UBX_CFG_RST_LENGTH + UBX_FRAME_OVERHEAD)

typedef enum
{
    GNSS_RESET_HOT,
    GNSS_RESET_WARM,
    GNSS_RESET_COLD,
    GNSS_RESET_KIND_COUNT
} GnssResetKind;

typedef enum
{
    GNSS_RESET_EVENT_NONE,
    GNSS_RESET_EVENT_LOST,  // the fix went
    GNSS_RESET_EVENT_BACK,  // and came back: the end
    GNSS_RESET_EVENT_KEPT,  // never went, within the window: the end
    GNSS_RESET_EVENT_NO_FIX // not back by the timeout: the end
} GnssResetEvent;

typedef enum
{
    GNSS_RESET_IDLE,
    GNSS_RESET_AWAIT_LOSS,
    GNSS_RESET_AWAIT_FIX
} GnssResetPhase;

typedef struct
{
    GnssResetPhase phase;
    GnssResetKind kind;
    uint32_t sent_ms;
    uint32_t lost_ms;
    uint32_t count; // resets sent

    // The last one to end, for "gnss -v".
    bool has_outcome;
    GnssResetKind outcome_kind;
    GnssResetEvent outcome; // BACK, KEPT or NO_FIX
    uint32_t outcome_ms;    // when it ended
    uint32_t fix_after_ms;  // BACK: from the reset to the fix
} GnssReset;

const char *gnss_reset_kind_name(GnssResetKind kind);
void gnss_reset_init(GnssReset *reset);
// The CFG-RST frame for kind; its length (GNSS_RESET_FRAME_LENGTH).
uint16_t gnss_reset_encode(GnssResetKind kind, uint8_t frame[GNSS_RESET_FRAME_LENGTH]);
// The frame is queued: start watching. A reset already being watched is
// dropped: the new one is watched instead.
void gnss_reset_sent(GnssReset *reset, GnssResetKind kind, uint32_t now_ms);
// Every service: fix_ok as above. What happened, if anything.
GnssResetEvent gnss_reset_service(GnssReset *reset, bool fix_ok, uint32_t now_ms);
// The line for an event that just happened.
void gnss_reset_print_event(const GnssReset *reset, GnssResetEvent event, uint32_t now_ms);
// "gnss -v": the one being watched, or the last outcome; nothing if none.
void gnss_reset_print(const GnssReset *reset, uint32_t now_ms);

#endif

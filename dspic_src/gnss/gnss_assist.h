/*
 * What assistance needs from the receiver, ahead of the ephemerides the ESP
 * will bring from smol_assist:
 *
 *   ACK-aiding  CFG-NAVSPG-ACKAIDING read from the receiver's RAM layer when
 *               it is identified, set there if off, and read back. RAM only:
 *               a power cycle undoes it and the next identification does it
 *               again. Without it the receiver answers no MGA message, the
 *               time and position aiding included. Only for families whose
 *               keys are verified (the M9).
 *
 *   NAV-ORB     what the receiver holds, polled (an empty NAV-ORB) and folded
 *               into counts and one bitmap per system: a bit for each
 *               satellite whose ephemeris has at least 30 min left.
 *
 * When NAV-ORB is polled: GNSS_ORB_AFTER_TIME_MS after a time aid is
 * accepted (before the receiver has time every usability reads unknown);
 * GNSS_ORB_AFTER_LOSS_MS after a fix is lost, then every
 * GNSS_ORB_PERIOD_MS while there is none; and on "gnss orb". Never
 * automatically while there is a fix.
 *
 * Pure logic, for the host tests: frames are built into the caller's buffer
 * and the receiver's answers handed in; gnss.c moves the bytes.
 */
#ifndef GNSS_ASSIST_H
#define GNSS_ASSIST_H
#include <stdint.h>
#include <stdbool.h>
#include "gnss_setup.h"
#include "ubx_encode.h"
#include "ubx_proto.h"

#define GNSS_ASSIST_ANSWER_MS  1000U  // for each CFG answer and for NAV-ORB
#define GNSS_ORB_AFTER_TIME_MS 1000U  // after a time aid is accepted
#define GNSS_ORB_AFTER_LOSS_MS 5000U  // after a fix is lost
#define GNSS_ORB_PERIOD_MS     60000U // again, while there is no fix
#define GNSS_ORB_TRIES         2U     // polls before giving up on one
#define GNSS_ORB_AFTER_SESSION_MS 2000U // after an assistance session closes

// WIRE: UBX-NAV-ORB (UBX-21022436 3.15.8): iTOW U4, version U1, numSv U1,
// reserved U1[2], then numSv blocks of gnssId U1, svId U1, svFlag X1, eph
// X1, alm X1, otherOrb X1.
#define UBX_ORB_VISIBILITY_SHIFT  2U // svFlag bits 3..2
#define UBX_ORB_VISIBILITY_MASK   0x0CU
#define UBX_ORB_ABOVE_HORIZON     2U    // 3: above the elevation mask too
#define UBX_ORB_USABILITY_MASK    0x1FU // eph bits 4..0: 15 min steps
#define UBX_ORB_USABILITY_UNKNOWN 31U
#define UBX_ORB_SOURCE_SHIFT      5U // eph bits 7..5
#define UBX_ORB_SOURCE_AIDING     2U
// otherOrb: bits 4..0 usability in days (0 none left, 31 unknown), bits
// 7..5 type (0 none, 1 AssistNow Offline, 2 AssistNow Autonomous). The M9
// runs AssistNow Autonomous by default (CFG-ANA-USE_ANA 1): a warm reset
// clears the ephemerides but not these, and the receiver navigates on them.
#define UBX_ORB_OTHER_USABILITY_MASK 0x1FU
#define UBX_ORB_OTHER_TYPE_SHIFT     5U
// Held: ephUsability 3..30, so at least (3 - 1) * 15 = 30 min left.
#define GNSS_ORB_HELD_MIN_USABILITY 3U

#define GNSS_ACKAID_FRAME_MAX 24U // VALGET 16, VALSET 17 bytes

// The systems aiding can serve, in the API's injection order.
typedef enum
{
    GNSS_ORB_GPS,
    GNSS_ORB_GALILEO,
    GNSS_ORB_BEIDOU,
    GNSS_ORB_QZSS,
    GNSS_ORB_GLONASS,
    GNSS_ORB_SYSTEMS
} GnssOrbSystem;

typedef struct
{
    uint8_t known;      // in the database (a block in NAV-ORB)
    uint8_t visible;    // above the horizon, as the receiver sees it
    uint8_t held;       // ephemeris with at least 30 min left
    uint8_t aided;      // of those, from aiding
    uint8_t unknown;    // usability unknown: normally the receiver has no time
    uint8_t predicted;  // other orbit data still usable (AssistNow Autonomous)
    uint64_t held_bits; // bit n - 1: svId n held (GLONASS: slot n)
} GnssOrbCounts;

typedef enum
{
    GNSS_ORB_WHY_TIME,    // after a time aid was accepted
    GNSS_ORB_WHY_LOSS,    // after the fix was lost
    GNSS_ORB_WHY_PERIOD,  // still no fix
    GNSS_ORB_WHY_COMMAND, // "gnss orb", or the ESP's quiet poll
    GNSS_ORB_WHY_SESSION, // after an assistance session closed
    GNSS_ORB_WHY_COUNT
} GnssOrbWhy;

typedef struct
{
    bool valid;
    uint32_t received_ms;
    GnssOrbWhy why;
    bool with_fix;    // the receiver had a fix when it answered
    uint8_t sv_count; // numSv
    uint8_t others;   // blocks of other systems (SBAS) or out of range
    GnssOrbCounts systems[GNSS_ORB_SYSTEMS];
} GnssOrbSummary;

typedef enum
{
    GNSS_ACKAID_NOT_CHECKED, // no receiver identified yet
    GNSS_ACKAID_READING,
    GNSS_ACKAID_SETTING,
    GNSS_ACKAID_CHECKING, // read back after setting
    GNSS_ACKAID_ON,
    GNSS_ACKAID_FAILED,
    GNSS_ACKAID_UNSUPPORTED, // family's key not verified: left alone
    GNSS_ACKAID_STATE_COUNT
} GnssAckAidState;

typedef struct
{
    // ACK-aiding.
    GnssAckAidState ackaid;
    bool ackaid_was_off; // found off, and set
    GnssSetupResult ackaid_failure;
    GnssFamily family;
    bool ackaid_frame_due;
    uint8_t ackaid_awaiting; // UBX_ID_CFG_VALGET or _VALSET, 0 if none
    uint32_t ackaid_sent_ms;
    bool ackaid_report; // an outcome to print (gnss_assist_report): set, or failed

    // NAV-ORB.
    bool orb_scheduled;
    uint32_t orb_due_ms;
    GnssOrbWhy orb_why;
    bool orb_awaiting;
    uint32_t orb_sent_ms;
    uint8_t orb_tries;
    bool orb_print_full; // "gnss orb": the full report when answered
    bool orb_quiet;      // the ESP's poll: nothing printed
    bool orb_report;     // a result, or a failure, to print (gnss_assist_report)
    bool orb_report_full;
    bool orb_failed; // the latest poll went unanswered GNSS_ORB_TRIES times
    uint32_t orb_polls;
    uint32_t orb_unanswered;
    GnssOrbSummary orb;
    GnssOrbSummary orb_before; // the previous result, to print changes only

    // What the service last saw.
    bool had_fix;
    uint32_t time_accepts_seen;
    bool time_aided;         // a time aid accepted since the receiver last started
    uint32_t no_fix_since_ms; // with no fix: since when (lost, or identified)
} GnssAssist;

void gnss_assist_init(GnssAssist *assist);
// The receiver was identified (MON-VER), afresh: ACK-aiding is checked.
void gnss_assist_identified(GnssAssist *assist, GnssFamily family, uint32_t now_ms);
// The receiver was lost or is being looked for again: everything forgotten
// but the counts and the last summary.
void gnss_assist_lost(GnssAssist *assist);
/* Every service. fix: a usable fix now. time_accepts: the aiding's count of
 * accepted time aids (GnssAid.time_accepts), to see a new one. */
void gnss_assist_service(GnssAssist *assist, bool identified, bool fix, uint32_t time_accepts,
                         uint32_t now_ms);
// "gnss orb": a poll now, the full report when answered. quiet: the ESP's,
// for GNSS-ORBITS, nothing printed.
void gnss_assist_orb_command(GnssAssist *assist, bool quiet, uint32_t now_ms);
// The receiver restarted ("gnss reset"): it needs the time again.
void gnss_assist_receiver_reset(GnssAssist *assist);
// An assistance session closed: what it left, polled GNSS_ORB_AFTER_SESSION_MS on.
void gnss_assist_session_closed(GnssAssist *assist, bool fix, uint32_t now_ms);
// Seconds without a fix (0 with one), saturating.
uint32_t gnss_assist_no_fix_s(const GnssAssist *assist, bool fix, uint32_t now_ms);
// An ACK-aiding check is under way: "gnss setup" and its kind wait (BUSY).
bool gnss_assist_busy(const GnssAssist *assist);

// The ACK-aiding frame due now, into frame: its length, 0 if none is due.
// The caller sends it, then calls gnss_assist_ackaid_sent().
uint16_t gnss_assist_ackaid_frame(const GnssAssist *assist, uint8_t frame[GNSS_ACKAID_FRAME_MAX]);
void gnss_assist_ackaid_sent(GnssAssist *assist, uint32_t now_ms);
// A NAV-ORB poll is due now. The caller sends it (gnss_assist_orb_frame),
// then calls gnss_assist_orb_sent().
bool gnss_assist_orb_due(const GnssAssist *assist, uint32_t now_ms);
void gnss_assist_orb_frame(uint8_t frame[UBX_POLL_FRAME_LENGTH]);
void gnss_assist_orb_sent(GnssAssist *assist, uint32_t now_ms);

// A message from the receiver: true if consumed (the CFG answer awaited, its
// ACK or NAK, or NAV-ORB). fix: the receiver has a fix now.
bool gnss_assist_handle(GnssAssist *assist, uint8_t class_id, uint8_t message_id,
                        const uint8_t *payload, uint16_t length, bool fix, uint32_t now_ms);

// TRUST: NAV-ORB from the receiver, folded into a summary. False if its
// length does not match numSv or its version is not 1.
bool gnss_orb_decode(const uint8_t *payload, uint16_t length, GnssOrbSummary *summary);
// All the systems' counts added up.
void gnss_orb_totals(const GnssOrbSummary *summary, GnssOrbCounts *totals);
const char *gnss_orb_system_name(GnssOrbSystem system);

// Prints what has happened since the last call, and forgets it: an
// ACK-aiding outcome, a NAV-ORB result (one line; "gnss orb": the full
// report; every GNSS_ORB_PERIOD_MS poll only if its counts changed), or a
// poll that went unanswered.
void gnss_assist_report(GnssAssist *assist, uint32_t now_ms);
// Two lines for "gnss -v": ACK-aiding, and the latest NAV-ORB.
void gnss_assist_print(const GnssAssist *assist, uint32_t now_ms);

#endif

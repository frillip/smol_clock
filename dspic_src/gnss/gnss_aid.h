/*
 * Aiding the receiver: its last good position and the clock's time, sent
 * when it has no fix, so it finds satellites sooner.
 *
 *   UBX-MGA-INI-POS_LLH  the position recorded (below), its accuracy the
 *                        recorded one plus GNSS_AID_MOVE_M: the record is
 *                        kept until the clock moves that far.
 *   UBX-MGA-INI-TIME_UTC the UTC of our epoch edge just passed, referred to
 *                        EXTINT0, the edge the receiver sees as ours
 *                        (GNSS_TIME_MARK_EPOCH_EDGE_FALLING: falling on V2),
 *                        with flag `last`: the edge before the message, so
 *                        it is sent 1 ms after the epoch and nothing else can
 *                        come between. Accuracy: the clock's bound plus
 *                        GNSS_AID_TIME_MARGIN_NS. leapSecs: GPS-UTC from the
 *                        ESP's TIME-LEAP (TAI-UTC - 19), else the receiver's
 *                        own NAV-TIMELS, else -128 (unknown).
 *
 * When: GNSS_AID_START_WAIT_MS after the receiver is identified at start if
 * it has no fix by then; after any "gnss reset"; on "assist local now". Automatic
 * aiding ("assist local on|off", on by default, kept in the record below)
 * covers the first two.
 * Never while the receiver has a fix, but on command. The position goes
 * only if one is recorded, the time only if the clock has a bound (time
 * known and within GNSS_AID_TIME_BOUND_MAX_NS). At start and after a reset,
 * a time not known yet (NTP not in) follows on its own once it is, within
 * GNSS_AID_TIME_WAIT_MS and while there is no fix: the position goes at
 * once. On command, a clock with neither sends nothing, and says so.
 *
 * Answers: MGA-ACK-DATA0, with CFG-NAVSPG-ACKAIDING on (gnss_assist.h
 * turns it on in RAM when the receiver is identified, gnss_setup.h too).
 * Without it the receiver says nothing: after GNSS_AID_ACK_WAIT_MS the
 * answer is "no answer". An accepted time counts in time_accepts, for
 * gnss_assist.h to read what the receiver holds once it has the time.
 *
 * The position record: the receiver's NAV-POSLLH from an epoch with a fix,
 * its horizontal accuracy within GNSS_AID_RECORD_HACC_MAX_MM. Recorded when
 * there is none, when the clock has moved more than GNSS_AID_MOVE_M from
 * it, or when the accuracy is under half the recorded one: so normally once
 * per site, not at every start. Kept in the settings store (settings.h)
 * with the on/off, through main.c, which hands the record over at start and
 * takes each change. "assist position forget" drops the position.
 *
 * Portable: no hardware, for the host tests.
 */
#ifndef GNSS_AID_H
#define GNSS_AID_H

#include <stdbool.h>
#include <stdint.h>

#include "gnss_epoch.h"

#define GNSS_AID_START_WAIT_MS      5000UL       // after identification, before aiding at start
#define GNSS_AID_RESET_WAIT_MS      2000UL       // after CFG-RST: its GNSS restarted first
#define GNSS_AID_ACK_WAIT_MS        3000UL       // for MGA-ACK, after which "no answer"
#define GNSS_AID_TIME_WAIT_MS       120000UL     // at start or after a reset: the time, once known
#define GNSS_AID_RECORD_HACC_MAX_MM 20000UL      // a fix this good is recorded
#define GNSS_AID_MOVE_M             100L         // recorded again beyond this
#define GNSS_AID_TIME_MARGIN_NS     1000UL       // added to the clock's bound
#define GNSS_AID_TIME_BOUND_MAX_NS  2000000000UL // a worse bound: no time sent
#define GNSS_AID_LEAP_UNKNOWN       (-128)
#define GNSS_AID_GPS_MINUS_TAI      (-19) // GPS - UTC = TAI - UTC - 19

#define UBX_MGA_INI_POS_LLH_LENGTH  20U
#define UBX_MGA_INI_TIME_UTC_LENGTH 24U
#define UBX_MGA_INI_TYPE_POS_LLH    0x01U
#define UBX_MGA_INI_TYPE_TIME_UTC   0x10U
#define GNSS_AID_POS_FRAME_LENGTH   (UBX_FRAME_OVERHEAD + UBX_MGA_INI_POS_LLH_LENGTH)
#define GNSS_AID_TIME_FRAME_LENGTH  (UBX_FRAME_OVERHEAD + UBX_MGA_INI_TIME_UTC_LENGTH)

// A position as recorded. valid false: none.
typedef struct
{
    bool valid;
    int32_t latitude_e7;
    int32_t longitude_e7;
    int32_t height_mm; // above the ellipsoid
    uint32_t horizontal_accuracy_mm;
    uint32_t utc_seconds; // when recorded, 0 if the time was unknown
} GnssPosition;

// What the store keeps for aiding: the position, and whether aiding is
// automatic ("assist local on|off", on by default).
typedef struct
{
    GnssPosition position;
    bool automatic;
} GnssAidRecord;

typedef enum
{
    GNSS_AID_WHY_START = 0,
    GNSS_AID_WHY_RESET,
    GNSS_AID_WHY_COMMAND,
    GNSS_AID_WHY_COUNT
} GnssAidWhy;

typedef enum
{
    GNSS_AID_ANSWER_NONE = 0, // not sent
    GNSS_AID_ANSWER_WAITING,
    GNSS_AID_ANSWER_ACCEPTED,
    GNSS_AID_ANSWER_REFUSED, // infoCode in the answer
    GNSS_AID_ANSWER_NO_ANSWER,
    GNSS_AID_ANSWER_COUNT
} GnssAidAnswer;

typedef struct
{
    GnssAidAnswer answer;
    uint8_t info_code; // MGA-ACK infoCode when refused
} GnssAidResult;

typedef struct
{
    bool automatic; // aiding at start and after a reset
    bool requested;
    GnssAidWhy why;
    uint32_t not_before_ms; // after a reset: GNSS_AID_RESET_WAIT_MS on
    bool start_considered;  // the start's chance taken (or passed: a fix in time)
    bool identified;
    uint32_t identified_ms;

    // The latest sending.
    bool sent_any;
    GnssAidWhy sent_why;
    uint32_t sent_ms;
    bool sent_with_fix; // on command, the receiver had a fix
    GnssAidResult position;
    GnssAidResult time;
    bool reported;     // the answers' line printed
    uint32_t time_utc; // the edge it named
    uint32_t time_accuracy_ns;
    int8_t leap_seconds; // GPS - UTC sent, GNSS_AID_LEAP_UNKNOWN if not known
    uint32_t sends;
    uint32_t nothing_to_send; // asked, but no position recorded and no bound
    uint32_t time_accepts;    // time aids the receiver accepted

    // At start or after a reset without the time: it follows once known.
    bool time_pending;
    uint32_t time_pending_ms; // since
    uint32_t time_waits_expired;

    // The record.
    GnssPosition stored;
    uint32_t position_records; // new records handed to main.c since start
    bool forget_hold; // forgotten during a fix: not recorded until it is lost
} GnssAid;

// Clears everything; automatic on.
void gnss_aid_init(GnssAid *aid);
// The record from the store, at start.
void gnss_aid_set_stored(GnssAid *aid, const GnssPosition *stored);
void gnss_aid_set_automatic(GnssAid *aid, bool automatic);
// Sends at the next epoch (gnss_aid_due()), whatever the fix for a command;
// after a reset, not before GNSS_AID_RESET_WAIT_MS.
void gnss_aid_request(GnssAid *aid, GnssAidWhy why, uint32_t now_ms);
// "assist position forget": the record dropped; true if there was one. Not
// recorded again until the fix is lost and found again: forgotten with a fix,
// it came straight back from the next epoch, so it could only be forgotten
// for a start without a fix (hardware, 2026-12-22).
bool gnss_aid_forget(GnssAid *aid);

/* Each pass. identified: the receiver identified (detection confirmed).
 * fix: a fresh epoch with a fix. Asks for aiding once at start if
 * automatic and no fix GNSS_AID_START_WAIT_MS after identification, and
 * turns answers not given in GNSS_AID_ACK_WAIT_MS into "no answer". True
 * once per sending, when every answer is in: time for its line. */
bool gnss_aid_service(GnssAid *aid, bool identified, bool fix, uint32_t now_ms);

// A request to carry out now: asked for, its wait over, and, unless on
// command, no fix (a fix after the wait withdraws it). Also true while a
// time is pending (gnss_aid_wait_for_time) and there is no fix, until
// GNSS_AID_TIME_WAIT_MS.
bool gnss_aid_due(GnssAid *aid, bool fix, uint32_t now_ms);

// Encoders, frames ready to send. TIME_UTC for utc_seconds, the edge just
// passed (flag last), on its falling or rising edge.
uint16_t gnss_aid_encode_position(const GnssPosition *position,
                                  uint8_t frame[GNSS_AID_POS_FRAME_LENGTH]);
uint16_t gnss_aid_encode_time(uint32_t utc_seconds, uint32_t accuracy_ns, int8_t leap_seconds,
                              bool falling, uint8_t frame[GNSS_AID_TIME_FRAME_LENGTH]);
// The accuracy to send, from the clock's bound; false if none to send.
bool gnss_aid_time_accuracy(bool bound_valid, uint32_t bound_ns, uint32_t *accuracy_ns);
// GPS - UTC to send: from TAI - UTC if known, else the receiver's own.
int8_t gnss_aid_leap_seconds(bool tai_known, int16_t tai_minus_utc_s, bool gps_known,
                             int8_t gps_minus_utc_s);

// What was sent (either may be false), for the answers.
void gnss_aid_sent(GnssAid *aid, bool position, bool time, uint32_t utc_seconds,
                   uint32_t accuracy_ns, int8_t leap_seconds, bool fix, uint32_t now_ms);
// Asked, but nothing to send.
void gnss_aid_nothing(GnssAid *aid);
// At start or after a reset, the time could not go: it follows once known.
void gnss_aid_wait_for_time(GnssAid *aid, uint32_t now_ms);
// The pending time alone was sent: its answer awaited, the position's kept.
void gnss_aid_time_sent(GnssAid *aid, uint32_t utc_seconds, uint32_t accuracy_ns,
                        int8_t leap_seconds, uint32_t now_ms);
// MGA-ACK-DATA0: true if it answers one of ours.
bool gnss_aid_ack(GnssAid *aid, const uint8_t *payload, uint16_t length);

/* An epoch's position: true, with *record filled, if it should be
 * recorded (see above); the aid's own copy is updated at once. */
bool gnss_aid_position_check(GnssAid *aid, const GnssEpoch *epoch, bool time_known,
                             uint32_t utc_seconds, GnssPosition *record);
// The horizontal distance between two positions, metres (to 1 %, up to
// about 20 km, beyond which it is only "far": INT32_MAX).
int32_t gnss_aid_distance_m(const GnssPosition *a, const GnssPosition *b);

const char *gnss_aid_why_name(GnssAidWhy why);
const char *gnss_aid_answer_name(GnssAidAnswer answer);
// "gnss -v": the record and the latest sending, two lines.
void gnss_aid_print(const GnssAid *aid, uint32_t now_ms);
// The answers, one line: "GNSS aiding after a reset: position accepted, ...".
void gnss_aid_print_answers(const GnssAid *aid);

// The clock at our epoch just passed (gnss_aid_epoch, gnss.h).
typedef struct
{
    bool time_known;
    bool leap_second; // the epoch is 23:59:60: no time sent
    uint32_t utc_seconds;
    bool bound_valid;
    uint32_t bound_ns;
    bool tai_known; // TAI - UTC from the ESP's TIME-LEAP
    int16_t tai_minus_utc_s;
} GnssAidClock;

#endif // GNSS_AID_H

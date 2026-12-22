#include "gnss_assist.h"
#include "ubx_decode.h"
#include "../platform/time_ms.h"
#include "../platform/utc.h"
#include <stddef.h>
#include <stdio.h>
#include "../platform/format.h" // our printf (format.h: the library's is slow)
#include <string.h>

// WIRE: gnssId in UBX (UBX-21022436 1.5.2).
#define GNSS_ID_GPS     0U
#define GNSS_ID_GALILEO 2U
#define GNSS_ID_BEIDOU  3U
#define GNSS_ID_QZSS    5U
#define GNSS_ID_GLONASS 6U

void gnss_assist_init(GnssAssist *assist)
{
    memset(assist, 0, sizeof(*assist));
}


void gnss_assist_identified(GnssAssist *assist, GnssFamily family, uint32_t now_ms)
{
    assist->family = family;
    assist->time_aided = false;
    assist->no_fix_since_ms = now_ms;
    assist->ackaid_was_off = false;
    assist->ackaid_failure = GNSS_SETUP_OK;
    assist->ackaid_awaiting = 0U;
    // Only where the key is verified, as for "gnss setup".
    if (family == GNSS_FAMILY_M9)
    {
        assist->ackaid = GNSS_ACKAID_READING;
        assist->ackaid_frame_due = true;
    }
    else
    {
        assist->ackaid = GNSS_ACKAID_UNSUPPORTED; // "gnss -v" says so
        assist->ackaid_frame_due = false;
    }
}


void gnss_assist_lost(GnssAssist *assist)
{
    assist->ackaid = GNSS_ACKAID_NOT_CHECKED;
    assist->ackaid_frame_due = false;
    assist->ackaid_awaiting = 0U;
    assist->orb_scheduled = false;
    assist->orb_awaiting = false;
    assist->orb_print_full = false;
    assist->orb_quiet = false;
    assist->had_fix = false;
    assist->time_aided = false;
}


void gnss_assist_receiver_reset(GnssAssist *assist)
{
    assist->time_aided = false;
}


uint32_t gnss_assist_no_fix_s(const GnssAssist *assist, bool fix, uint32_t now_ms)
{
    return fix ? 0U : time_ms_elapsed(now_ms, assist->no_fix_since_ms) / 1000UL;
}


static void schedule(GnssAssist *assist, GnssOrbWhy why, uint32_t due_ms)
{
    assist->orb_scheduled = true;
    assist->orb_why = why;
    assist->orb_due_ms = due_ms;
    assist->orb_tries = 0U;
}


void gnss_assist_service(GnssAssist *assist, bool identified, bool fix, uint32_t time_accepts,
                         uint32_t now_ms)
{
    // ACK-aiding: an answer overdue ends the check.
    if (assist->ackaid_awaiting != 0U &&
        time_ms_has_elapsed(now_ms, assist->ackaid_sent_ms, GNSS_ASSIST_ANSWER_MS))
    {
        assist->ackaid_awaiting = 0U;
        assist->ackaid = GNSS_ACKAID_FAILED;
        assist->ackaid_failure = GNSS_SETUP_NO_ANSWER;
        assist->ackaid_report = true;
    }
    // NAV-ORB: an answer overdue is tried again, then given up.
    if (assist->orb_awaiting &&
        time_ms_has_elapsed(now_ms, assist->orb_sent_ms, GNSS_ASSIST_ANSWER_MS))
    {
        assist->orb_awaiting = false;
        assist->orb_unanswered++;
        if (assist->orb_tries < GNSS_ORB_TRIES)
        {
            assist->orb_scheduled = true;
            assist->orb_due_ms = now_ms;
        }
        else
        {
            assist->orb_failed = true;
            assist->orb_report = !assist->orb_quiet;
            assist->orb_quiet = false;
            assist->orb_report_full = false;
            assist->orb_print_full = false;
            if (!fix) // a command's poll too: the minute polls carry on
            {
                schedule(assist, GNSS_ORB_WHY_PERIOD, now_ms + GNSS_ORB_PERIOD_MS);
            }
        }
    }
    if (!identified)
    {
        assist->time_accepts_seen = time_accepts;
        assist->had_fix = fix;
        return;
    }
    // When: a time aid accepted, a fix lost; never automatically with a fix.
    if (time_accepts != assist->time_accepts_seen)
    {
        assist->time_accepts_seen = time_accepts;
        assist->time_aided = true;
        if (!fix)
        {
            schedule(assist, GNSS_ORB_WHY_TIME, now_ms + GNSS_ORB_AFTER_TIME_MS);
        }
    }
    if (assist->had_fix && !fix)
    {
        schedule(assist, GNSS_ORB_WHY_LOSS, now_ms + GNSS_ORB_AFTER_LOSS_MS);
        assist->no_fix_since_ms = now_ms;
    }
    if (fix && assist->orb_scheduled && assist->orb_why != GNSS_ORB_WHY_COMMAND)
    {
        assist->orb_scheduled = false; // found its own way meanwhile
    }
    assist->had_fix = fix;
}


void gnss_assist_orb_command(GnssAssist *assist, bool quiet, uint32_t now_ms)
{
    schedule(assist, GNSS_ORB_WHY_COMMAND, now_ms);
    assist->orb_print_full = !quiet;
    assist->orb_quiet = quiet;
}


void gnss_assist_session_closed(GnssAssist *assist, bool fix, uint32_t now_ms)
{
    if (!fix)
    {
        schedule(assist, GNSS_ORB_WHY_SESSION, now_ms + GNSS_ORB_AFTER_SESSION_MS);
    }
}


bool gnss_assist_busy(const GnssAssist *assist)
{
    return assist->ackaid_frame_due || assist->ackaid_awaiting != 0U;
}


static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)(v >> 24);
}


uint16_t gnss_assist_ackaid_frame(const GnssAssist *assist, uint8_t frame[GNSS_ACKAID_FRAME_MAX])
{
    // WIRE: CFG-VALGET (version 0, layer 0 RAM, position 0, key) and
    // CFG-VALSET (version 0, layers 0x01 RAM, reserved, key, value U1: an L
    // key is one byte). UBX-21022436 3.10.
    uint8_t payload[UBX_CFG_VAL_HEADER_LENGTH + 5U];

    if (!assist->ackaid_frame_due)
    {
        return 0U;
    }
    memset(payload, 0, sizeof(payload));
    put_u32(payload + UBX_CFG_VAL_HEADER_LENGTH, UBX_CFG_NAVSPG_ACKAIDING);
    if (assist->ackaid == GNSS_ACKAID_SETTING)
    {
        payload[1] = UBX_CFG_LAYER_RAM;
        payload[UBX_CFG_VAL_HEADER_LENGTH + 4U] = 1U;
        return ubx_encode_frame(UBX_CLASS_CFG, UBX_ID_CFG_VALSET, payload, sizeof(payload), frame,
                                GNSS_ACKAID_FRAME_MAX);
    }
    payload[1] = UBX_CFG_GET_LAYER_RAM;
    return ubx_encode_frame(UBX_CLASS_CFG, UBX_ID_CFG_VALGET, payload,
                            UBX_CFG_VAL_HEADER_LENGTH + 4U, frame, GNSS_ACKAID_FRAME_MAX);
}


void gnss_assist_ackaid_sent(GnssAssist *assist, uint32_t now_ms)
{
    if (!assist->ackaid_frame_due)
    {
        return;
    }
    assist->ackaid_frame_due = false;
    assist->ackaid_sent_ms = now_ms;
    assist->ackaid_awaiting =
        assist->ackaid == GNSS_ACKAID_SETTING ? UBX_ID_CFG_VALSET : UBX_ID_CFG_VALGET;
}


bool gnss_assist_orb_due(const GnssAssist *assist, uint32_t now_ms)
{
    return assist->orb_scheduled && !assist->orb_awaiting &&
           (int32_t)(now_ms - assist->orb_due_ms) >= 0;
}


void gnss_assist_orb_frame(uint8_t frame[UBX_POLL_FRAME_LENGTH])
{
    // B5 62 01 34 00 00 35 A0
    ubx_encode_poll(UBX_CLASS_NAV, UBX_ID_NAV_ORB, frame);
}


void gnss_assist_orb_sent(GnssAssist *assist, uint32_t now_ms)
{
    assist->orb_scheduled = false;
    assist->orb_awaiting = true;
    assist->orb_sent_ms = now_ms;
    assist->orb_tries++;
    assist->orb_polls++;
}


static void ackaid_finish(GnssAssist *assist, GnssAckAidState state, GnssSetupResult failure)
{
    assist->ackaid = state;
    assist->ackaid_failure = failure;
    assist->ackaid_awaiting = 0U;
    assist->ackaid_frame_due = false;
    // Printed if it changed something or failed; found on, it is quiet.
    assist->ackaid_report = state == GNSS_ACKAID_FAILED || assist->ackaid_was_off;
}


// TRUST: the receiver's CFG-VALGET answer: our key's value, if it is there.
static void ackaid_read(GnssAssist *assist, const uint8_t *payload, uint16_t length)
{
    UbxCfgValueReader reader;
    UbxCfgValue item;
    UbxCfgReadResult step;
    bool found = false;
    uint32_t value = 0U;

    if (!ubx_decode_valget_open(payload, length, &reader))
    {
        ackaid_finish(assist, GNSS_ACKAID_FAILED, GNSS_SETUP_MALFORMED);
        return;
    }
    while ((step = ubx_decode_valget_next(&reader, &item)) == UBX_CFG_READ_ITEM)
    {
        if (item.key == UBX_CFG_NAVSPG_ACKAIDING)
        {
            found = true;
            value = item.value;
        }
    }
    if (step != UBX_CFG_READ_END || !found)
    {
        ackaid_finish(assist, GNSS_ACKAID_FAILED, GNSS_SETUP_MALFORMED);
        return;
    }
    assist->ackaid_awaiting = 0U;
    if (value == 1U)
    {
        ackaid_finish(assist, GNSS_ACKAID_ON, GNSS_SETUP_OK);
    }
    else if (assist->ackaid == GNSS_ACKAID_READING)
    {
        assist->ackaid = GNSS_ACKAID_SETTING;
        assist->ackaid_was_off = true;
        assist->ackaid_frame_due = true;
    }
    else
    {
        ackaid_finish(assist, GNSS_ACKAID_FAILED, GNSS_SETUP_NOT_AS_SET);
    }
}


static bool handle_ackaid(GnssAssist *assist, uint8_t class_id, uint8_t message_id,
                          const uint8_t *payload, uint16_t length)
{
    UbxAck ack;

    if (assist->ackaid_awaiting == 0U)
    {
        return false;
    }
    if (class_id == UBX_CLASS_CFG && message_id == UBX_ID_CFG_VALGET &&
        assist->ackaid_awaiting == UBX_ID_CFG_VALGET)
    {
        ackaid_read(assist, payload, length);
        return true;
    }
    if (class_id != UBX_CLASS_ACK || !ubx_decode_ack(payload, length, &ack) ||
        ack.class_id != UBX_CLASS_CFG || ack.message_id != assist->ackaid_awaiting)
    {
        return false;
    }
    if (message_id == UBX_ID_ACK_NAK)
    {
        ackaid_finish(assist, GNSS_ACKAID_FAILED, GNSS_SETUP_REFUSED);
    }
    else if (assist->ackaid_awaiting == UBX_ID_CFG_VALSET)
    {
        assist->ackaid_awaiting = 0U;
        assist->ackaid = GNSS_ACKAID_CHECKING;
        assist->ackaid_frame_due = true;
    }
    // An ACK of a VALGET: its answer, already in, is what counts.
    return true;
}


static int8_t system_of(uint8_t gnss_id)
{
    switch (gnss_id)
    {
        case GNSS_ID_GPS: return GNSS_ORB_GPS;
        case GNSS_ID_GALILEO: return GNSS_ORB_GALILEO;
        case GNSS_ID_BEIDOU: return GNSS_ORB_BEIDOU;
        case GNSS_ID_QZSS: return GNSS_ORB_QZSS;
        case GNSS_ID_GLONASS: return GNSS_ORB_GLONASS;
        default: return -1;
    }
}


bool gnss_orb_decode(const uint8_t *payload, uint16_t length, GnssOrbSummary *summary)
{
    uint8_t count;
    uint16_t index;

    if (length < UBX_NAV_ORB_HEADER_LENGTH || payload[4] != 1U)
    {
        return false;
    }
    count = payload[5];
    if (length != UBX_NAV_ORB_HEADER_LENGTH + (uint16_t)count * UBX_NAV_ORB_BLOCK_LENGTH)
    {
        return false;
    }
    memset(summary, 0, sizeof(*summary));
    summary->sv_count = count;
    for (index = 0; index < count; index++)
    {
        const uint8_t *block =
            payload + UBX_NAV_ORB_HEADER_LENGTH + index * UBX_NAV_ORB_BLOCK_LENGTH;
        int8_t system = system_of(block[0]);
        uint8_t sv = block[1];
        uint8_t visibility =
            (uint8_t)((block[2] & UBX_ORB_VISIBILITY_MASK) >> UBX_ORB_VISIBILITY_SHIFT);
        uint8_t usability = (uint8_t)(block[3] & UBX_ORB_USABILITY_MASK);
        uint8_t source = (uint8_t)(block[3] >> UBX_ORB_SOURCE_SHIFT);
        uint8_t other_usability = (uint8_t)(block[5] & UBX_ORB_OTHER_USABILITY_MASK);
        uint8_t other_type = (uint8_t)(block[5] >> UBX_ORB_OTHER_TYPE_SHIFT);
        GnssOrbCounts *counts;
        bool visible;

        if (system < 0 || sv == 0U || sv > 64U)
        {
            summary->others++;
            continue;
        }
        counts = &summary->systems[system];
        visible = visibility >= UBX_ORB_ABOVE_HORIZON;
        counts->known++;
        if (visible)
        {
            counts->visible++;
        }
        if (other_type != 0U && other_usability != 0U)
        {
            counts->predicted++;
        }
        if (usability == UBX_ORB_USABILITY_UNKNOWN)
        {
            counts->unknown++;
        }
        else if (usability >= GNSS_ORB_HELD_MIN_USABILITY)
        {
            counts->held++;
            counts->held_bits |= (uint64_t)1U << (sv - 1U);
            if (source == UBX_ORB_SOURCE_AIDING)
            {
                counts->aided++;
            }
        }
    }
    summary->valid = true;
    return true;
}


void gnss_orb_totals(const GnssOrbSummary *summary, GnssOrbCounts *totals)
{
    uint8_t system;

    memset(totals, 0, sizeof(*totals));
    for (system = 0; system < GNSS_ORB_SYSTEMS; system++)
    {
        const GnssOrbCounts *counts = &summary->systems[system];

        totals->known += counts->known;
        totals->visible += counts->visible;
        totals->held += counts->held;
        totals->aided += counts->aided;
        totals->unknown += counts->unknown;
        totals->predicted += counts->predicted;
    }
}


static bool counts_changed(const GnssOrbSummary *a, const GnssOrbSummary *b)
{
    GnssOrbCounts x;
    GnssOrbCounts y;

    if (!a->valid || !b->valid)
    {
        return true;
    }
    gnss_orb_totals(a, &x);
    gnss_orb_totals(b, &y);
    return x.visible != y.visible || x.held != y.held || x.aided != y.aided ||
           x.unknown != y.unknown || x.predicted != y.predicted;
}


bool gnss_assist_handle(GnssAssist *assist, uint8_t class_id, uint8_t message_id,
                        const uint8_t *payload, uint16_t length, bool fix, uint32_t now_ms)
{
    GnssOrbSummary summary;

    if (handle_ackaid(assist, class_id, message_id, payload, length))
    {
        return true;
    }
    if (class_id != UBX_CLASS_NAV || message_id != UBX_ID_NAV_ORB)
    {
        return false;
    }
    // Taken whether polled or not: anything the receiver says is current.
    if (!gnss_orb_decode(payload, length, &summary))
    {
        return true;
    }
    summary.received_ms = now_ms;
    summary.why = assist->orb_awaiting ? assist->orb_why : GNSS_ORB_WHY_COMMAND;
    summary.with_fix = fix;
    assist->orb_before = assist->orb;
    assist->orb = summary;
    assist->orb_failed = false;
    if (assist->orb_awaiting)
    {
        assist->orb_awaiting = false;
        assist->orb_report =
            !assist->orb_quiet && (summary.why != GNSS_ORB_WHY_PERIOD ||
                                   counts_changed(&assist->orb, &assist->orb_before));
        assist->orb_quiet = false;
        assist->orb_report_full = assist->orb_print_full;
        assist->orb_print_full = false;
        if (!fix) // a command's poll too: the minute polls carry on
        {
            schedule(assist, GNSS_ORB_WHY_PERIOD, now_ms + GNSS_ORB_PERIOD_MS);
        }
    }
    return true;
}


const char *gnss_orb_system_name(GnssOrbSystem system)
{
    static const char *const names[GNSS_ORB_SYSTEMS] = {"GPS", "Galileo", "BeiDou", "QZSS",
                                                        "GLONASS"};
    return system < GNSS_ORB_SYSTEMS ? names[system] : "?";
}


static const char *why_name(GnssOrbWhy why)
{
    static const char *const names[GNSS_ORB_WHY_COUNT] = {
        "after the time aid", "after the fix was lost", "still no fix", "on command",
        "after assistance"};
    return why < GNSS_ORB_WHY_COUNT ? names[why] : "?";
}


static const char *ackaid_name(const GnssAssist *assist)
{
    switch (assist->ackaid)
    {
        case GNSS_ACKAID_NOT_CHECKED: return "not checked (no receiver identified)";
        case GNSS_ACKAID_READING:
        case GNSS_ACKAID_SETTING:
        case GNSS_ACKAID_CHECKING: return "being checked";
        case GNSS_ACKAID_ON: return assist->ackaid_was_off ? "ON (was off: set in RAM)" : "ON";
        case GNSS_ACKAID_UNSUPPORTED: return "left alone (this receiver's key is not verified)";
        default: return "FAILED";
    }
}


static void print_ackaid(const GnssAssist *assist)
{
    printf("GNSS ACK-aiding: %s", ackaid_name(assist));
    if (assist->ackaid == GNSS_ACKAID_FAILED)
    {
        printf(" (%s)", gnss_setup_result_name(assist->ackaid_failure));
    }
    printf("\r\n");
}


// One line: the totals, then visible/held per system.
static void print_orb_line(const GnssOrbSummary *summary)
{
    GnssOrbCounts totals;
    uint8_t system;

    gnss_orb_totals(summary, &totals);
    printf("%u visible, %u held (%u aided), %u unknown, %u predicted, %u known:", totals.visible,
           totals.held, totals.aided, totals.unknown, totals.predicted, totals.known);
    for (system = 0; system < GNSS_ORB_SYSTEMS; system++)
    {
        const GnssOrbCounts *counts = &summary->systems[system];
        printf(" %s %u/%u", gnss_orb_system_name((GnssOrbSystem)system), counts->held,
               counts->visible);
    }
}


static void print_held(const GnssOrbCounts *counts)
{
    uint8_t sv;
    bool any = false;

    for (sv = 1U; sv <= 64U; sv++)
    {
        if ((counts->held_bits & ((uint64_t)1U << (sv - 1U))) != 0U)
        {
            printf(" %u", sv);
            any = true;
        }
    }
    if (!any)
    {
        printf(" none");
    }
}


static void print_orb_full(const GnssOrbSummary *summary)
{
    uint8_t system;

    printf("GNSS orbits (NAV-ORB, %u satellites, %u others): ", summary->sv_count, summary->others);
    print_orb_line(summary);
    printf("\r\n");
    for (system = 0; system < GNSS_ORB_SYSTEMS; system++)
    {
        const GnssOrbCounts *counts = &summary->systems[system];

        printf("  %-7s known %u, visible %u, held %u (aided %u), unknown %u, predicted %u; held:",
               gnss_orb_system_name((GnssOrbSystem)system), counts->known, counts->visible,
               counts->held, counts->aided, counts->unknown, counts->predicted);
        print_held(counts);
        printf("\r\n");
    }
    printf("  (held: ephemeris with at least 30 min left; predicted: AssistNow Autonomous "
           "orbits still usable; visible: above the horizon as the receiver sees it%s)\r\n",
           summary->with_fix ? "; the receiver had a fix" : "");
}


void gnss_assist_report(GnssAssist *assist, uint32_t now_ms)
{
    (void)now_ms;
    if (assist->ackaid_report)
    {
        assist->ackaid_report = false;
        print_ackaid(assist);
    }
    if (!assist->orb_report)
    {
        return;
    }
    assist->orb_report = false;
    if (assist->orb_failed)
    {
        printf("GNSS orbits %s: no answer to NAV-ORB (%u tries)\r\n", why_name(assist->orb_why),
               (unsigned)GNSS_ORB_TRIES);
        return;
    }
    if (assist->orb_report_full)
    {
        print_orb_full(&assist->orb);
        return;
    }
    printf("GNSS orbits %s: ", why_name(assist->orb.why));
    print_orb_line(&assist->orb);
    printf("\r\n");
}


void gnss_assist_print(const GnssAssist *assist, uint32_t now_ms)
{
    print_ackaid(assist);
    printf("GNSS orbits: ");
    if (!assist->orb.valid)
    {
        printf("none read%s", assist->orb_polls != 0U ? " (no answer)" : "");
    }
    else
    {
        print_orb_line(&assist->orb);
        printf(", ");
        utc_print_duration(time_ms_elapsed(now_ms, assist->orb.received_ms) / 1000UL);
        printf(" ago, %s", why_name(assist->orb.why));
    }
    printf("; %lu polls, %lu unanswered\r\n", (unsigned long)assist->orb_polls,
           (unsigned long)assist->orb_unanswered);
}

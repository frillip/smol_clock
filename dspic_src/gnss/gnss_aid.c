#include "gnss_aid.h"
#include "ubx_encode.h"
#include "../platform/time_ms.h"
#include "../platform/utc.h"
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include "../platform/format.h" // our printf (format.h: the library's is slow)
#include <string.h>

#define MGA_INI_REF_EXTINT0 0x01U // ref bits 3..0: source EXTINT0
#define MGA_INI_REF_FALL    0x10U // ref bit 4: its falling edge
#define MGA_INI_REF_LAST    0x20U // ref bit 5: the last pulse, not the next

#define MM_PER_E7_DEGREE_X1000 11132L   // 1e-7 degree of latitude: 11.132 mm
#define FAR_E7                 2000000L // 0.2 degree, ~22 km: beyond, "far"


void gnss_aid_init(GnssAid *aid)
{
    memset(aid, 0, sizeof(*aid));
    aid->automatic = true;
}


void gnss_aid_set_stored(GnssAid *aid, const GnssPosition *stored)
{
    aid->stored = *stored;
}


void gnss_aid_set_automatic(GnssAid *aid, bool automatic)
{
    aid->automatic = automatic;
}


void gnss_aid_request(GnssAid *aid, GnssAidWhy why, uint32_t now_ms)
{
    aid->requested = true;
    aid->why = why;
    aid->not_before_ms = now_ms + (why == GNSS_AID_WHY_RESET ? GNSS_AID_RESET_WAIT_MS : 0UL);
}


bool gnss_aid_forget(GnssAid *aid)
{
    bool had = aid->stored.valid;

    memset(&aid->stored, 0, sizeof(aid->stored));
    aid->forget_hold = true;
    return had;
}


static bool answered(const GnssAidResult *result)
{
    return result->answer != GNSS_AID_ANSWER_WAITING;
}


static void expire(GnssAidResult *result, uint32_t sent_ms, uint32_t now_ms)
{
    if (result->answer == GNSS_AID_ANSWER_WAITING &&
        time_ms_elapsed(now_ms, sent_ms) >= GNSS_AID_ACK_WAIT_MS)
    {
        result->answer = GNSS_AID_ANSWER_NO_ANSWER;
    }
}


bool gnss_aid_service(GnssAid *aid, bool identified, bool fix, uint32_t now_ms)
{
    if (identified && !aid->identified)
    {
        aid->identified = true;
        aid->identified_ms = now_ms;
    }
    // STEPS: at start, once: a fix within the wait, or aiding asked for.
    if (aid->identified && !aid->start_considered)
    {
        if (fix)
        {
            aid->start_considered = true;
        }
        else if (time_ms_elapsed(now_ms, aid->identified_ms) >= GNSS_AID_START_WAIT_MS)
        {
            aid->start_considered = true;
            // Not if aiding went, or is asked for, already (a session's
            // time aid, "assist local now"): the time once is enough.
            if (aid->automatic && !aid->requested &&
                !(aid->sent_any && (int32_t)(aid->sent_ms - aid->identified_ms) >= 0))
            {
                gnss_aid_request(aid, GNSS_AID_WHY_START, now_ms);
            }
        }
    }
    if (aid->sent_any && !aid->reported)
    {
        expire(&aid->position, aid->sent_ms, now_ms);
        expire(&aid->time, aid->sent_ms, now_ms);
        if (answered(&aid->position) && answered(&aid->time))
        {
            aid->reported = true;
            return true;
        }
    }
    return false;
}


bool gnss_aid_due(GnssAid *aid, bool fix, uint32_t now_ms)
{
    if (aid->time_pending && !aid->requested)
    {
        if (fix)
        {
            aid->time_pending = false; // found its own way meanwhile
            return false;
        }
        if (time_ms_elapsed(now_ms, aid->time_pending_ms) >= GNSS_AID_TIME_WAIT_MS)
        {
            aid->time_pending = false;
            aid->time_waits_expired++;
            return false;
        }
        return true;
    }
    if (!aid->requested || (int32_t)(now_ms - aid->not_before_ms) < 0)
    {
        return false;
    }
    if (fix && aid->why != GNSS_AID_WHY_COMMAND)
    {
        aid->requested = false; // found its own way meanwhile: not needed
        return false;
    }
    return true;
}


static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)(v >> 8);
}


static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)(v >> 24);
}


uint16_t gnss_aid_encode_position(const GnssPosition *position,
                                  uint8_t frame[GNSS_AID_POS_FRAME_LENGTH])
{
    // WIRE: MGA-INI-POS_LLH (UBX-21022436 3.13.4): type U1 0x01, version U1 0,
    // reserved U1[2], lat I4 1e-7 deg, lon I4 1e-7 deg, alt I4 cm (above
    // the ellipsoid), posAcc U4 cm. Little-endian.
    uint8_t payload[UBX_MGA_INI_POS_LLH_LENGTH];
    uint32_t accuracy_cm =
        (position->horizontal_accuracy_mm + 9UL) / 10UL + (uint32_t)GNSS_AID_MOVE_M * 100UL;

    memset(payload, 0, sizeof(payload));
    payload[0] = UBX_MGA_INI_TYPE_POS_LLH;
    put_u32(payload + 4, (uint32_t)position->latitude_e7);
    put_u32(payload + 8, (uint32_t)position->longitude_e7);
    put_u32(payload + 12, (uint32_t)(position->height_mm / 10L));
    put_u32(payload + 16, accuracy_cm);
    return ubx_encode_frame(UBX_CLASS_MGA, UBX_ID_MGA_INI, payload, sizeof(payload), frame,
                            GNSS_AID_POS_FRAME_LENGTH);
}


uint16_t gnss_aid_encode_time(uint32_t utc_seconds, uint32_t accuracy_ns, int8_t leap_seconds,
                              bool falling, uint8_t frame[GNSS_AID_TIME_FRAME_LENGTH])
{
    // WIRE: MGA-INI-TIME_UTC (UBX-21022436 3.13.4): type U1 0x10, version U1
    // 0, ref X1, leapSecs I1, year U2, month, day, hour, minute, second U1,
    // reserved U1, ns U4, tAccS U2, reserved U1[2], tAccNs U4.
    // EPOCH: utc_seconds is our epoch edge, exactly on the second: ns 0.
    uint8_t payload[UBX_MGA_INI_TIME_UTC_LENGTH];
    UtcCivil civil;

    utc_to_civil(utc_seconds, false, &civil);
    memset(payload, 0, sizeof(payload));
    payload[0] = UBX_MGA_INI_TYPE_TIME_UTC;
    payload[2] =
        (uint8_t)(MGA_INI_REF_EXTINT0 | MGA_INI_REF_LAST | (falling ? MGA_INI_REF_FALL : 0U));
    payload[3] = (uint8_t)leap_seconds;
    put_u16(payload + 4, civil.year);
    payload[6] = civil.month;
    payload[7] = civil.day;
    payload[8] = civil.hour;
    payload[9] = civil.minute;
    payload[10] = civil.second;
    put_u16(payload + 16, (uint16_t)(accuracy_ns / 1000000000UL));
    put_u32(payload + 20, accuracy_ns % 1000000000UL);
    return ubx_encode_frame(UBX_CLASS_MGA, UBX_ID_MGA_INI, payload, sizeof(payload), frame,
                            GNSS_AID_TIME_FRAME_LENGTH);
}


bool gnss_aid_time_accuracy(bool bound_valid, uint32_t bound_ns, uint32_t *accuracy_ns)
{
    if (!bound_valid || bound_ns > GNSS_AID_TIME_BOUND_MAX_NS)
    {
        return false;
    }
    *accuracy_ns = bound_ns + GNSS_AID_TIME_MARGIN_NS;
    return true;
}


int8_t gnss_aid_leap_seconds(bool tai_known, int16_t tai_minus_utc_s, bool gps_known,
                             int8_t gps_minus_utc_s)
{
    if (tai_known && tai_minus_utc_s + GNSS_AID_GPS_MINUS_TAI >= 0 &&
        tai_minus_utc_s + GNSS_AID_GPS_MINUS_TAI <= 127)
    {
        return (int8_t)(tai_minus_utc_s + GNSS_AID_GPS_MINUS_TAI);
    }
    if (gps_known && gps_minus_utc_s >= 0)
    {
        return gps_minus_utc_s;
    }
    return (int8_t)GNSS_AID_LEAP_UNKNOWN;
}


static void begin(GnssAidResult *result, bool sent)
{
    result->answer = sent ? GNSS_AID_ANSWER_WAITING : GNSS_AID_ANSWER_NONE;
    result->info_code = 0U;
}


void gnss_aid_sent(GnssAid *aid, bool position, bool time, uint32_t utc_seconds,
                   uint32_t accuracy_ns, int8_t leap_seconds, bool fix, uint32_t now_ms)
{
    aid->requested = false;
    aid->time_pending = false;
    aid->sent_any = true;
    aid->sent_why = aid->why;
    aid->sent_ms = now_ms;
    aid->sent_with_fix = fix;
    aid->reported = false;
    begin(&aid->position, position);
    begin(&aid->time, time);
    aid->time_utc = time ? utc_seconds : 0U;
    aid->time_accuracy_ns = time ? accuracy_ns : 0U;
    aid->leap_seconds = time ? leap_seconds : (int8_t)GNSS_AID_LEAP_UNKNOWN;
    aid->sends++;
}


void gnss_aid_nothing(GnssAid *aid)
{
    aid->requested = false;
    aid->nothing_to_send++;
}


void gnss_aid_wait_for_time(GnssAid *aid, uint32_t now_ms)
{
    aid->requested = false;
    aid->time_pending = true;
    aid->time_pending_ms = now_ms;
}


void gnss_aid_time_sent(GnssAid *aid, uint32_t utc_seconds, uint32_t accuracy_ns,
                        int8_t leap_seconds, uint32_t now_ms)
{
    aid->time_pending = false;
    if (!aid->sent_any || aid->sent_why != aid->why)
    {
        begin(&aid->position, false); // this sending had no position
    }
    aid->sent_any = true;
    aid->sent_why = aid->why;
    aid->sent_ms = now_ms;
    aid->reported = false;
    begin(&aid->time, true);
    aid->time_utc = utc_seconds;
    aid->time_accuracy_ns = accuracy_ns;
    aid->leap_seconds = leap_seconds;
    aid->sends++;
}


bool gnss_aid_ack(GnssAid *aid, const uint8_t *payload, uint16_t length)
{
    // WIRE: MGA-ACK-DATA0: type U1 (1 accepted, 0 not), version U1, infoCode
    // U1, msgId U1 (0x40 for INI), msgPayloadStart U1[4]: the first four
    // bytes of the message answered, whose first is its INI type.
    GnssAidResult *result;

    if (length != UBX_MGA_ACK_LENGTH || payload[3] != UBX_ID_MGA_INI)
    {
        return false;
    }
    if (payload[4] == UBX_MGA_INI_TYPE_POS_LLH)
    {
        result = &aid->position;
    }
    else if (payload[4] == UBX_MGA_INI_TYPE_TIME_UTC)
    {
        result = &aid->time;
    }
    else
    {
        return false;
    }
    if (result->answer != GNSS_AID_ANSWER_WAITING)
    {
        return false; // not ours, or too late
    }
    result->answer = payload[0] == 1U ? GNSS_AID_ANSWER_ACCEPTED : GNSS_AID_ANSWER_REFUSED;
    result->info_code = payload[2];
    if (result == &aid->time && result->answer == GNSS_AID_ANSWER_ACCEPTED)
    {
        aid->time_accepts++;
    }
    return true;
}


// cos(latitude) in Q15, from a 5-degree table, linearly between.
static int32_t cos_q15(int32_t latitude_e7)
{
    static const uint16_t table[19] = {32767, 32642, 32269, 31650, 30791, 29697, 28377,
                                       26841, 25101, 23170, 21062, 18794, 16384, 13848,
                                       11207, 8481,  5690,  2856,  0};
    int32_t degrees_e7 = latitude_e7 < 0 ? -latitude_e7 : latitude_e7;
    int32_t step = degrees_e7 / 50000000L; // 5 degrees
    int32_t within = degrees_e7 % 50000000L;

    if (step >= 18)
    {
        return 0;
    }
    return (int32_t)table[step] -
           (int32_t)(((int64_t)((int32_t)table[step] - (int32_t)table[step + 1]) * within) /
                     50000000L);
}


static uint32_t isqrt(uint64_t value)
{
    uint64_t root = 0U;
    uint64_t bit = (uint64_t)1U << 62;

    while (bit > value)
    {
        bit >>= 2;
    }
    while (bit != 0U)
    {
        if (value >= root + bit)
        {
            value -= root + bit;
            root = (root >> 1) + bit;
        }
        else
        {
            root >>= 1;
        }
        bit >>= 2;
    }
    return (uint32_t)root;
}


int32_t gnss_aid_distance_m(const GnssPosition *a, const GnssPosition *b)
{
    int64_t dlat = (int64_t)b->latitude_e7 - a->latitude_e7;
    int64_t dlon = (int64_t)b->longitude_e7 - a->longitude_e7;
    int64_t dy_mm;
    int64_t dx_mm;

    if (dlon > 1800000000LL)
    {
        dlon -= 3600000000LL;
    }
    else if (dlon < -1800000000LL)
    {
        dlon += 3600000000LL;
    }
    if (dlat > FAR_E7 || dlat < -FAR_E7 || dlon > FAR_E7 || dlon < -FAR_E7)
    {
        return INT32_MAX;
    }
    dy_mm = dlat * MM_PER_E7_DEGREE_X1000 / 1000;
    dx_mm = dlon * MM_PER_E7_DEGREE_X1000 / 1000 *
            cos_q15((int32_t)(((int64_t)a->latitude_e7 + b->latitude_e7) / 2)) / 32768;
    return (int32_t)(isqrt((uint64_t)(dx_mm * dx_mm + dy_mm * dy_mm)) / 1000U);
}


bool gnss_aid_position_check(GnssAid *aid, const GnssEpoch *epoch, bool time_known,
                             uint32_t utc_seconds, GnssPosition *record)
{
    GnssPosition now;
    bool take;

    if (!epoch->fix_ok)
    {
        aid->forget_hold = false; // the fix lost: the next one is recorded
        return false;
    }
    if (aid->forget_hold || !epoch->has_position || epoch->position.horizontal_accuracy_mm == 0U ||
        epoch->position.horizontal_accuracy_mm > GNSS_AID_RECORD_HACC_MAX_MM)
    {
        return false;
    }
    now.valid = true;
    now.latitude_e7 = epoch->position.latitude_e7;
    now.longitude_e7 = epoch->position.longitude_e7;
    now.height_mm = epoch->position.height_ellipsoid_mm;
    now.horizontal_accuracy_mm = epoch->position.horizontal_accuracy_mm;
    now.utc_seconds = time_known ? utc_seconds : 0U;
    // FLASH: normally once per site: none, moved, or twice as accurate.
    take = !aid->stored.valid || gnss_aid_distance_m(&aid->stored, &now) > GNSS_AID_MOVE_M ||
           now.horizontal_accuracy_mm < aid->stored.horizontal_accuracy_mm / 2U;
    if (!take)
    {
        return false;
    }
    aid->stored = now;
    aid->position_records++;
    *record = now;
    return true;
}


const char *gnss_aid_why_name(GnssAidWhy why)
{
    static const char *const names[GNSS_AID_WHY_COUNT] = {"at start", "after a reset",
                                                          "on command"};
    return why < GNSS_AID_WHY_COUNT ? names[why] : "?";
}


const char *gnss_aid_answer_name(GnssAidAnswer answer)
{
    static const char *const names[GNSS_AID_ANSWER_COUNT] = {"not sent", "waiting", "accepted",
                                                             "REFUSED", "no answer"};
    return answer < GNSS_AID_ANSWER_COUNT ? names[answer] : "?";
}


static void print_degrees_e7(int32_t value_e7)
{
    uint32_t magnitude = value_e7 < 0 ? (uint32_t)(-(int64_t)value_e7) : (uint32_t)value_e7;

    printf("%s%lu.%07lu", value_e7 < 0 ? "-" : "", (unsigned long)(magnitude / 10000000UL),
           (unsigned long)(magnitude % 10000000UL));
}


static void print_answer(const char *what, const GnssAidResult *result)
{
    printf("%s %s", what, gnss_aid_answer_name(result->answer));
    if (result->answer == GNSS_AID_ANSWER_REFUSED)
    {
        printf(" (infoCode %u)", (unsigned)result->info_code);
    }
}


void gnss_aid_print_answers(const GnssAid *aid)
{
    printf("GNSS aiding %s: ", gnss_aid_why_name(aid->sent_why));
    print_answer("position", &aid->position);
    printf(", ");
    print_answer("time", &aid->time);
    if (aid->position.answer == GNSS_AID_ANSWER_NO_ANSWER ||
        aid->time.answer == GNSS_AID_ANSWER_NO_ANSWER)
    {
        printf(" (answers need CFG-NAVSPG-ACKAIDING: see \"gnss -v\")");
    }
    printf("\r\n");
}


void gnss_aid_print(const GnssAid *aid, uint32_t now_ms)
{
    printf("Recorded: ");
    if (!aid->stored.valid)
    {
        printf("no position\r\n");
    }
    else
    {
        print_degrees_e7(aid->stored.latitude_e7);
        printf(", ");
        print_degrees_e7(aid->stored.longitude_e7);
        printf(", %ld m ellipsoid, hAcc %lu m", (long)(aid->stored.height_mm / 1000L),
               (unsigned long)((aid->stored.horizontal_accuracy_mm + 500UL) / 1000UL));
        if (aid->stored.utc_seconds != 0U)
        {
            printf(", recorded ");
            utc_print(aid->stored.utc_seconds);
        }
        printf("\r\n");
    }
    printf("Aiding:   %s", aid->automatic ? "ON" : "OFF");
    if (!aid->sent_any)
    {
        printf(", none sent");
    }
    else
    {
        printf(", last %s, ", gnss_aid_why_name(aid->sent_why));
        utc_print_duration(time_ms_elapsed(now_ms, aid->sent_ms) / 1000UL);
        printf(" ago: ");
        print_answer("position", &aid->position);
        printf(", ");
        print_answer("time", &aid->time);
        if (aid->time.answer != GNSS_AID_ANSWER_NONE)
        {
            printf(" (+/-");
            utc_print_ns((int64_t)aid->time_accuracy_ns, false);
            if (aid->leap_seconds == GNSS_AID_LEAP_UNKNOWN)
            {
                printf(", GPS-UTC unknown");
            }
            else
            {
                printf(", GPS-UTC %d s", aid->leap_seconds);
            }
            printf(")");
        }
        printf("; %lu sent", (unsigned long)aid->sends);
    }
    if (aid->nothing_to_send != 0U)
    {
        printf(", %lu with nothing to send", (unsigned long)aid->nothing_to_send);
    }
    if (aid->time_pending)
    {
        printf("; the time to follow once known");
    }
    if (aid->time_waits_expired != 0U)
    {
        printf("; %lu times the time never came", (unsigned long)aid->time_waits_expired);
    }
    printf("\r\n");
}

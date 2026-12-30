#include "tzinfo_response.h"

#include <string.h>

// TzinfoResponse.seen: what a response must have.
#define SEEN_GENERATED (1U << 0)
#define SEEN_REFRESH   (1U << 1)
#define SEEN_SOURCE    (1U << 2)
#define SEEN_ZONE      (1U << 3)
#define SEEN_AMBIGUOUS (1U << 4)
#define SEEN_MISMATCH  (1U << 5)
#define SEEN_HORIZON   (1U << 6)
#define SEEN_POSIX     (1U << 7)
#define SEEN_CURRENT   (1U << 8)
#define SEEN_NEXT      (1U << 9)
#define SEEN_ALL       ((1U << 10) - 1U)

// TzinfoResponse.pending_seen: an entry's fields, and the objects' below.
#define ENTRY_UTC    (1U << 0)
#define ENTRY_OFFSET (1U << 1)
#define ENTRY_AMOUNT (1U << 2)
#define ENTRY_DST    (1U << 3)
#define ENTRY_ALL    (ENTRY_UTC | ENTRY_OFFSET | ENTRY_AMOUNT | ENTRY_DST)

#define LEAP_FILE      (1U << 0)
#define LEAP_HASH      (1U << 1)
#define LEAP_DTAI      (1U << 2)
#define LEAP_SINCE     (1U << 3)
#define LEAP_EXPIRES   (1U << 4)
#define LEAP_NEXT_UTC  (1U << 5)
#define LEAP_NEXT_DTAI (1U << 6)
#define LEAP_NEXT      (1U << 7) // null, or an object with both

#define PLACE_LAT (1U << 0)
#define PLACE_LON (1U << 1)

static void problem(TzinfoResponse *response, TzinfoParseResult result)
{
    if (response->problem == TZINFO_PARSE_OK)
    {
        response->problem = result;
    }
}


// A whole number, a sign allowed; false for anything else, or past 10 digits.
static bool parse_whole(const char *text, int64_t *value)
{
    bool negative = *text == '-';
    int64_t total = 0;
    uint8_t digits = 0;

    for (text += negative ? 1 : 0; *text != '\0'; text++)
    {
        if (*text < '0' || *text > '9' || ++digits > 10U)
        {
            return false;
        }
        total = total * 10 + (*text - '0');
    }
    *value = negative ? -total : total;
    return digits != 0U;
}


static bool parse_u32(const char *text, uint32_t *value)
{
    int64_t whole;

    if (!parse_whole(text, &whole) || whole < 0 || whole > (int64_t)UINT32_MAX)
    {
        return false;
    }
    *value = (uint32_t)whole;
    return true;
}


static bool parse_i16(const char *text, int16_t *value)
{
    int64_t whole;

    if (!parse_whole(text, &whole) || whole < INT16_MIN || whole > INT16_MAX)
    {
        return false;
    }
    *value = (int16_t)whole;
    return true;
}


/*
 * Decimal degrees ("51.18", "-1.83", "1e-05") to 1e-7 degrees, rounded to
 * the nearest, without floating point: the digits as one whole number, and
 * how many places its point is from the seventh decimal.
 */
static bool parse_degrees_e7(const char *text, int32_t limit, int32_t *value)
{
    bool negative = *text == '-';
    bool point = false;
    int64_t digits = 0;
    int places = 7;
    int64_t exponent = 0;
    bool any = false;

    for (text += negative ? 1 : 0; (*text >= '0' && *text <= '9') || *text == '.'; text++)
    {
        if (*text == '.')
        {
            if (point)
            {
                return false;
            }
            point = true;
            continue;
        }
        any = true;
        if (digits < INT64_C(1000000000000000)) // more would add nothing at 1e-7
        {
            digits = digits * 10 + (*text - '0');
            places -= point ? 1 : 0;
        }
        else if (!point)
        {
            return false;
        }
    }
    if (*text == 'e' || *text == 'E')
    {
        text += text[1] == '+' ? 2 : 1;
        if (!parse_whole(text, &exponent) || exponent > 9 || exponent < -99)
        {
            return false;
        }
        text += strlen(text);
        places += (int)exponent;
    }
    if (!any || *text != '\0')
    {
        return false;
    }
    for (; places > 0; places--)
    {
        digits *= 10;
        if (digits > (int64_t)limit * 10000000)
        {
            return false;
        }
    }
    for (; places < -1; places++)
    {
        digits /= 10;
    }
    if (places == -1)
    {
        digits = (digits + 5) / 10;
    }
    if (digits > (int64_t)limit * 10000000)
    {
        return false;
    }
    *value = (int32_t)(negative ? -digits : digits);
    return true;
}


// A string into a fixed buffer. False, and "", if it is not one or too long.
static bool keep_text(char *out, size_t size, TzinfoJsonEvent event, const char *text,
                      size_t length, bool truncated)
{
    out[0] = '\0';
    if (event != TZINFO_JSON_STRING || truncated || length >= size)
    {
        return false;
    }
    memcpy(out, text, length);
    out[length] = '\0';
    return true;
}


static bool is_flag(TzinfoJsonEvent event)
{
    return event == TZINFO_JSON_TRUE || event == TZINFO_JSON_FALSE;
}


static uint8_t source_from(const char *text)
{
    return strcmp(text, "gnss") == 0     ? TZINFO_SOURCE_GNSS
           : strcmp(text, "geoip") == 0  ? TZINFO_SOURCE_GEOIP
           : strcmp(text, "pinned") == 0 ? TZINFO_SOURCE_PINNED
                                         : TZINFO_SOURCE_NONE;
}


// A field at the top.
static void top_field(TzinfoResponse *response, const char *key, TzinfoJsonEvent event,
                      const char *text)
{
    bool number = event == TZINFO_JSON_NUMBER;

    if (strcmp(key, "version") == 0 && number)
    {
        (void)parse_u32(text, &response->version);
    }
    else if (strcmp(key, "generated") == 0 && number &&
             parse_u32(text, &response->schedule.generated_utc))
    {
        response->seen |= SEEN_GENERATED;
    }
    else if (strcmp(key, "refresh_after") == 0 && number &&
             parse_u32(text, &response->schedule.refresh_utc))
    {
        response->seen |= SEEN_REFRESH;
    }
    else if (strcmp(key, "source") == 0 && event == TZINFO_JSON_STRING)
    {
        response->schedule.source = source_from(text);
        if (response->schedule.source != TZINFO_SOURCE_NONE)
        {
            response->seen |= SEEN_SOURCE;
        }
    }
    else if (strcmp(key, "leap") == 0 && event != TZINFO_JSON_NULL &&
             event != TZINFO_JSON_OBJECT_END)
    {
        problem(response, TZINFO_PARSE_LEAP); // neither an object nor null
    }
}


// A field of tz, its entries apart.
static void tz_field(TzinfoResponse *response, const char *key, TzinfoJsonEvent event,
                     const char *text, size_t length, bool truncated)
{
    TzinfoSchedule *schedule = &response->schedule;

    if (strcmp(key, "zone") == 0)
    {
        if (keep_text(schedule->zone, sizeof(schedule->zone), event, text, length, truncated) &&
            length != 0U)
        {
            response->seen |= SEEN_ZONE;
        }
    }
    else if (strcmp(key, "posix") == 0 && event == TZINFO_JSON_STRING)
    {
        // Too long to keep: dropped, as it is only a fallback.
        (void)keep_text(schedule->posix, sizeof(schedule->posix), event, text, length, truncated);
        response->seen |= SEEN_POSIX;
    }
    else if (strcmp(key, "ambiguous") == 0 && is_flag(event))
    {
        schedule->ambiguous = event == TZINFO_JSON_TRUE;
        response->seen |= SEEN_AMBIGUOUS;
    }
    else if (strcmp(key, "geoip_mismatch") == 0 && is_flag(event))
    {
        response->details.geoip_mismatch = event == TZINFO_JSON_TRUE;
        response->seen |= SEEN_MISMATCH;
    }
    else if (strcmp(key, "geoip_zone") == 0)
    {
        (void)keep_text(response->details.geoip_zone, sizeof(response->details.geoip_zone), event,
                        text, length, truncated);
    }
    else if (strcmp(key, "horizon_end") == 0 && event == TZINFO_JSON_NUMBER &&
             parse_u32(text, &schedule->horizon_end_utc))
    {
        response->seen |= SEEN_HORIZON;
    }
    else if (strcmp(key, "next") == 0 && event == TZINFO_JSON_ARRAY_END &&
             (response->seen & SEEN_NEXT) == 0U)
    {
        response->seen |= SEEN_NEXT; // empty or not: missing would hide the changes
    }
    else if (strcmp(key, "next") == 0 ||
             (strcmp(key, "current") == 0 && event != TZINFO_JSON_ARRAY_END))
    {
        problem(response, TZINFO_PARSE_MISSING); // not an array, or there twice
    }
}


// A field of a state in tz.current or tz.next.
static void entry_field(TzinfoResponse *response, const char *key, TzinfoJsonEvent event,
                        const char *text)
{
    TzinfoEntry *entry = &response->pending;
    int64_t whole;

    if (strcmp(key, "dst") == 0 && is_flag(event))
    {
        entry->dst_active = event == TZINFO_JSON_TRUE;
        response->pending_seen |= ENTRY_DST;
    }
    if (event != TZINFO_JSON_NUMBER)
    {
        return;
    }
    if (strcmp(key, "transition_utc") == 0 && parse_u32(text, &entry->utc_seconds))
    {
        response->pending_seen |= ENTRY_UTC;
    }
    else if (strcmp(key, "offset") == 0 && parse_whole(text, &whole))
    {
        response->pending_seen |= ENTRY_OFFSET;
        if (whole < -TZINFO_OFFSET_MAX || whole > TZINFO_OFFSET_MAX)
        {
            problem(response, TZINFO_PARSE_RANGE);
            return;
        }
        entry->base_offset_s = (int32_t)whole;
    }
    else if (strcmp(key, "dst_offset") == 0 && parse_whole(text, &whole))
    {
        response->pending_seen |= ENTRY_AMOUNT;
        if (whole < INT16_MIN || whole > INT16_MAX)
        {
            problem(response, TZINFO_PARSE_RANGE);
            return;
        }
        entry->dst_offset_s = (int16_t)whole;
    }
}


// The state that just closed: the one in tz.current, or the next in tz.next.
static void commit_entry(TzinfoResponse *response, bool current)
{
    TzinfoSchedule *schedule = &response->schedule;
    const TzinfoEntry *entry = &response->pending;

    if ((response->pending_seen & ENTRY_ALL) != ENTRY_ALL)
    {
        problem(response, TZINFO_PARSE_MISSING);
        return;
    }
    // Each part is in range by itself; so must the offset be that they make.
    if (tzinfo_entry_offset(entry) < -TZINFO_OFFSET_MAX ||
        tzinfo_entry_offset(entry) > TZINFO_OFFSET_MAX)
    {
        problem(response, TZINFO_PARSE_RANGE);
        return;
    }
    if (current)
    {
        if ((response->seen & SEEN_CURRENT) != 0U)
        {
            problem(response, TZINFO_PARSE_MISSING); // two states in force: which one?
            return;
        }
        schedule->entries[0] = *entry;
        response->seen |= SEEN_CURRENT;
        return;
    }
    if (response->have_changes && entry->utc_seconds <= response->last_change_utc)
    {
        problem(response, TZINFO_PARSE_ORDER);
        return;
    }
    response->have_changes = true;
    response->last_change_utc = entry->utc_seconds;
    // count is of the changes alone until finish(): current may come later.
    if (schedule->count < TZINFO_SCHEDULE_CHANGES)
    {
        schedule->entries[1U + schedule->count++] = *entry;
    }
    else if (response->dropped_utc == 0U)
    {
        response->dropped_utc = entry->utc_seconds;
    }
}


// A field of leap.
static void leap_field(TzinfoResponse *response, const char *key, TzinfoJsonEvent event,
                       const char *text)
{
    TzinfoLeap *leap = &response->leap;
    bool number = event == TZINFO_JSON_NUMBER;

    if (strcmp(key, "file_valid") == 0 && is_flag(event))
    {
        leap->file_valid = event == TZINFO_JSON_TRUE;
        response->pending_seen |= LEAP_FILE;
    }
    else if (strcmp(key, "hash_valid") == 0 && is_flag(event))
    {
        leap->hash_valid = event == TZINFO_JSON_TRUE;
        response->pending_seen |= LEAP_HASH;
    }
    else if (strcmp(key, "dtai") == 0 && number && parse_i16(text, &leap->dtai))
    {
        response->pending_seen |= LEAP_DTAI;
    }
    else if (strcmp(key, "since") == 0 && number && parse_u32(text, &leap->since_utc))
    {
        response->pending_seen |= LEAP_SINCE;
    }
    else if (strcmp(key, "expires") == 0 && number && parse_u32(text, &leap->expires_utc))
    {
        response->pending_seen |= LEAP_EXPIRES;
    }
    else if (strcmp(key, "issued") == 0 && number)
    {
        (void)parse_u32(text, &leap->issued_utc);
    }
    else if (strcmp(key, "next") == 0 && event == TZINFO_JSON_NULL)
    {
        response->pending_seen |= LEAP_NEXT;
    }
    else if (strcmp(key, "next") == 0)
    {
        problem(response, TZINFO_PARSE_LEAP); // an array, say: neither null nor a change
    }
}


static void leap_next_field(TzinfoResponse *response, const char *key, TzinfoJsonEvent event,
                            const char *text)
{
    TzinfoLeap *leap = &response->leap;

    if (event != TZINFO_JSON_NUMBER)
    {
        return;
    }
    if (strcmp(key, "utc") == 0 && parse_u32(text, &leap->next_utc))
    {
        response->pending_seen |= LEAP_NEXT_UTC;
    }
    else if (strcmp(key, "dtai") == 0 && parse_i16(text, &leap->next_dtai))
    {
        response->pending_seen |= LEAP_NEXT_DTAI;
    }
}


static void commit_leap(TzinfoResponse *response)
{
    TzinfoLeap *leap = &response->leap;
    uint8_t seen = response->pending_seen;

    if ((seen & (LEAP_FILE | LEAP_HASH | LEAP_NEXT)) != (LEAP_FILE | LEAP_HASH | LEAP_NEXT))
    {
        problem(response, TZINFO_PARSE_LEAP);
        return;
    }
    // An invalid file may lack any of the rest: unusable then, no error.
    leap->have_dtai = (seen & (LEAP_DTAI | LEAP_SINCE)) == (LEAP_DTAI | LEAP_SINCE);
    if ((seen & LEAP_EXPIRES) == 0U)
    {
        leap->file_valid = false; // nothing to judge it by
    }
    leap->present = true;
}


static void details_field(TzinfoResponse *response, const char *object, const char *key,
                          TzinfoJsonEvent event, const char *text, size_t length, bool truncated)
{
    TzinfoDetails *details = &response->details;

    if (strcmp(object, "data") == 0)
    {
        if (strcmp(key, "tzdata") == 0)
        {
            (void)keep_text(details->tzdata, sizeof(details->tzdata), event, text, length,
                            truncated);
        }
        else if (strcmp(key, "boundary") == 0)
        {
            (void)keep_text(details->boundary, sizeof(details->boundary), event, text, length,
                            truncated);
        }
        return;
    }
    if (event != TZINFO_JSON_NUMBER || truncated)
    {
        return;
    }
    if (strcmp(key, "lat") == 0 && parse_degrees_e7(text, 90, &details->lat_e7))
    {
        response->pending_seen |= PLACE_LAT;
    }
    else if (strcmp(key, "lon") == 0 && parse_degrees_e7(text, 180, &details->lon_e7))
    {
        response->pending_seen |= PLACE_LON;
    }
    else if (strcmp(key, "radius_m") == 0)
    {
        (void)parse_u32(text, &details->radius_m);
    }
}


static void on_json(void *context, const TzinfoJsonPath *path, TzinfoJsonEvent event,
                    const char *text, size_t length, bool truncated)
{
    TzinfoResponse *response = (TzinfoResponse *)context;
    const TzinfoJsonLevel *l = path->level;
    const char *top = l[0].key;
    bool end = event == TZINFO_JSON_OBJECT_END;

    if (path->depth == 0 || l[0].is_array)
    {
        return;
    }
    if (path->depth == 1)
    {
        if (end && strcmp(top, "leap") == 0)
        {
            commit_leap(response);
        }
        else if (end && strcmp(top, "location") == 0)
        {
            response->details.have_location = response->pending_seen == (PLACE_LAT | PLACE_LON);
        }
        if (end)
        {
            response->pending_seen = 0; // for the next object
        }
        top_field(response, top, event, text);
        return;
    }
    if (path->depth == 2 && !l[1].is_array)
    {
        if (strcmp(top, "tz") == 0)
        {
            tz_field(response, l[1].key, event, text, length, truncated);
        }
        else if (strcmp(top, "leap") == 0 && end && strcmp(l[1].key, "next") == 0)
        {
            const uint8_t both = LEAP_NEXT_UTC | LEAP_NEXT_DTAI;

            response->leap.have_next = (response->pending_seen & both) == both;
            response->pending_seen |= LEAP_NEXT;
            if (!response->leap.have_next)
            {
                problem(response, TZINFO_PARSE_LEAP);
            }
        }
        else if (strcmp(top, "leap") == 0)
        {
            leap_field(response, l[1].key, event, text);
        }
        else if (strcmp(top, "error") == 0 && strcmp(l[1].key, "code") == 0 &&
                 event == TZINFO_JSON_STRING)
        {
            size_t keep = length < sizeof(response->error_code) - 1U
                              ? length
                              : sizeof(response->error_code) - 1U;
            memcpy(response->error_code, text, keep);
            response->error_code[keep] = '\0';
        }
        else if (strcmp(top, "data") == 0 || strcmp(top, "location") == 0)
        {
            details_field(response, top, l[1].key, event, text, length, truncated);
        }
        return;
    }
    if (path->depth == 3 && strcmp(top, "leap") == 0 && strcmp(l[1].key, "next") == 0 &&
        !l[2].is_array)
    {
        leap_next_field(response, l[2].key, event, text);
        return;
    }
    // ["tz", "current" or "next", n, field], closing at depth 3.
    if (path->depth < 3 || strcmp(top, "tz") != 0 || !l[2].is_array)
    {
        return;
    }
    {
        bool current = strcmp(l[1].key, "current") == 0;

        if (!current && strcmp(l[1].key, "next") != 0)
        {
            return;
        }
        if (path->depth == 3)
        {
            // Anything but an object here has read no fields: MISSING.
            commit_entry(response, current);
            memset(&response->pending, 0, sizeof(response->pending));
            response->pending_seen = 0;
        }
        else if (path->depth == 4 && !l[3].is_array)
        {
            entry_field(response, l[3].key, event, text);
        }
    }
}


void tzinfo_response_start(TzinfoResponse *response)
{
    memset(response, 0, sizeof(*response));
    tzinfo_json_start(&response->json, on_json, response);
}


bool tzinfo_response_feed(TzinfoResponse *response, const char *data, size_t length)
{
    return tzinfo_json_feed(&response->json, data, length);
}


// The response judged as a whole, now that all of it is here.
static TzinfoParseResult judge(TzinfoResponse *response)
{
    TzinfoSchedule *schedule = &response->schedule;
    uint32_t last;

    if (tzinfo_json_finish(&response->json) != TZINFO_JSON_OK)
    {
        return TZINFO_PARSE_JSON;
    }
    if (response->error_code[0] != '\0')
    {
        return TZINFO_PARSE_ERROR;
    }
    if (response->version != 1U)
    {
        return TZINFO_PARSE_VERSION;
    }
    if (response->problem != TZINFO_PARSE_OK)
    {
        return response->problem;
    }
    if (response->seen != SEEN_ALL)
    {
        return TZINFO_PARSE_MISSING;
    }
    last = schedule->entries[0].utc_seconds;
    if (response->have_changes)
    {
        if (schedule->entries[1].utc_seconds <= last)
        {
            return TZINFO_PARSE_ORDER;
        }
        last = response->last_change_utc;
    }
    if (schedule->horizon_end_utc <= last)
    {
        return TZINFO_PARSE_ORDER;
    }
    // The answer was made while its first state was in force, and before it was stale.
    if (schedule->entries[0].utc_seconds > schedule->generated_utc ||
        schedule->generated_utc >= schedule->horizon_end_utc ||
        schedule->generated_utc >= schedule->refresh_utc ||
        (response->have_changes && schedule->generated_utc >= schedule->entries[1].utc_seconds))
    {
        return TZINFO_PARSE_ORDER;
    }
    if (response->dropped_utc != 0U)
    {
        schedule->horizon_end_utc = response->dropped_utc;
    }
    schedule->count++; // the state in force
    schedule->valid = true;
    return TZINFO_PARSE_OK;
}


TzinfoParseResult tzinfo_response_finish(TzinfoResponse *response)
{
    TzinfoParseResult result = judge(response);

    if (result != TZINFO_PARSE_OK)
    {
        memset(&response->schedule, 0, sizeof(response->schedule));
        memset(&response->leap, 0, sizeof(response->leap));
        memset(&response->details, 0, sizeof(response->details));
    }
    return result;
}


const char *tzinfo_parse_result_name(TzinfoParseResult result)
{
    switch (result)
    {
        case TZINFO_PARSE_OK: return "OK";
        case TZINFO_PARSE_JSON: return "not JSON, or cut short";
        case TZINFO_PARSE_ERROR: return "the server's error";
        case TZINFO_PARSE_VERSION: return "not version 1";
        case TZINFO_PARSE_MISSING: return "a field missing, or not of its type";
        case TZINFO_PARSE_RANGE: return "an offset out of range";
        case TZINFO_PARSE_ORDER: return "times out of order";
        case TZINFO_PARSE_LEAP: return "leap object malformed";
        default: return "?";
    }
}

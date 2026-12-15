/*
 * A time zone schedule as the ESP holds it, from a tzinfo v1 response, and
 * the SML-TZ-STATE built from it. Portable (ArduinoJson only), so the host
 * tests can run it.
 *
 * tzinfo v1 (GET /smol_clock/api/v1/tzinfo, tzinfo_service/API.md) answers
 * with the zone in `tz`: the state in force, up to TZINFO_MAX_TRANSITIONS
 * (8 by default) future states, and horizon_end, the first transition not
 * sent. The ESP keeps SML_TZ_TRANSITION_MAX (8) of them, so its horizon is:
 *   - next[8], if the server sent more than 8;
 *   - the server's horizon_end otherwise (0xFFFFFFFF: no more transitions).
 * The response's `leap` object is parsed alongside (tz_leap.h).
 *
 * Building TZ-STATE at a known UTC time moves entries already in force into
 * `current`, so the PIC always gets the most future entries that fit.
 */
#ifndef TZ_SCHEDULE_H
#define TZ_SCHEDULE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern "C"
{
#include "../pic/sml/sml_proto.h"
}

#include "tz_leap.h"

#define TZ_SCHEDULE_ENTRIES     (1 + SML_TZ_TRANSITION_MAX)
#define TZ_SCHEDULE_ZONE_BYTES  48
#define TZ_SCHEDULE_POSIX_BYTES 64 // the longest in tzdata 2026f is 44
#define TZ_SCHEDULE_DATA_BYTES  32
#define TZ_SCHEDULE_OFFSET_MAX  86399

typedef struct
{
    uint32_t utc_seconds; // in force from; 0 = since before the data
    int32_t base_offset_s;
    int16_t dst_offset_s; // the DST amount, even when not active
    bool dst_active;
} TzEntry;

typedef struct
{
    bool valid;
    bool ambiguous;      // the zone may be wrong for the true position
    bool geoip_mismatch; // gnss: MaxMind puts the address in geoip_zone
    bool have_location;  // gnss, geoip: the position the answer is for
    uint8_t source;      // SML_TZ_SOURCE_*
    char zone[TZ_SCHEDULE_ZONE_BYTES];
    char geoip_zone[TZ_SCHEDULE_ZONE_BYTES];
    char posix[TZ_SCHEDULE_POSIX_BYTES]; // the ongoing rule; "" none, or too long
    char tzdata[TZ_SCHEDULE_DATA_BYTES]; // the server's tzdata release
    char boundary[TZ_SCHEDULE_DATA_BYTES];
    float lat; // have_location: degrees, a diagnostic
    float lon;
    uint32_t radius_m;        // 0 if the server gave none
    uint32_t generated_utc;   // server time of the answer
    uint32_t refresh_utc;     // ask again by then (refresh_after)
    uint32_t horizon_end_utc; // first transition not covered; 0xFFFFFFFF none
    int32_t subsecond_offset_ns;
    uint8_t count; // entries used, current included
    TzEntry entries[TZ_SCHEDULE_ENTRIES];
} TzSchedule;

typedef enum
{
    TZ_PARSE_OK = 0,
    TZ_PARSE_JSON,         // not JSON
    TZ_PARSE_SERVER_ERROR, // an error object; its message is in error
    TZ_PARSE_VERSION,      // not protocol version 1, or the layout before tz
    TZ_PARSE_FIELD,        // a field missing or of the wrong type
    TZ_PARSE_RANGE,        // an offset out of range
    TZ_PARSE_ORDER,        // transitions not strictly ascending, or the horizon before them
    TZ_PARSE_LEAP,         // the leap object malformed
    TZ_PARSE_COUNT
} TzParseResult;

// The schedule, and the leap object into *leap (present false if null).
TzParseResult tz_schedule_parse_v1(const char *json, size_t length, TzSchedule *schedule,
                                   TzLeap *leap, char *error, size_t error_size);
const char *tz_parse_name(TzParseResult result);

// The entry in force at utc_seconds.
const TzEntry *tz_schedule_entry_at(const TzSchedule *schedule, uint32_t utc_seconds);
int32_t tz_entry_offset(const TzEntry *entry);

// TZ-STATE for the schedule; have_now: utc_now is known, so entries already in
// force are folded into current.
void tz_schedule_state(const TzSchedule *schedule, bool have_now, uint32_t utc_now,
                       SML_TZ_STATE_PAYLOAD *state);

// Same contents (zone, source, flags, horizon, rule, entries), ignoring the
// times issued and the diagnostics (location, GeoIP, data).
bool tz_schedule_same(const TzSchedule *a, const TzSchedule *b);

#endif // TZ_SCHEDULE_H

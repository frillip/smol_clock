#ifndef TZINFO_RESPONSE_H
#define TZINFO_RESPONSE_H

/*
 * smol_tzinfo's /tzinfo response, version 1, read as it arrives into a
 * schedule, its leap seconds and its diagnostics (portable C, host-tested;
 * smol_tzinfo client_c). The body is never held whole, and may come in
 * pieces of any size, its keys in any order. No allocation, and no floating
 * point.
 *
 * TRUST: a response is taken whole or not at all. It must be version 1, with
 * every field the schedule needs, offsets under a day, changes strictly
 * ascending after the state in force, and the horizon after the last. A leap
 * object may be null, but not malformed. Anything else, and finish() says why
 * and leaves schedule, leap and details zeroed. So keep the schedule in use
 * somewhere else, and copy this one over it only on TZINFO_PARSE_OK. An error
 * object ({"error": {"code": ...}}) keeps its code.
 *
 * Dropped, not refused: a POSIX rule or a diagnostic too long to keep, and
 * changes beyond TZINFO_SCHEDULE_CHANGES (the first of them becomes the
 * horizon). An absent `next` cannot be told from an empty one: both mean no
 * changes before horizon_end.
 *
 * Nothing in it is to be read while it is being fed: only after finish(). It
 * is needed only while a response is read, so it can be shared or freed.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tzinfo_json.h"
#include "tzinfo_leap.h"
#include "tzinfo_schedule.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define TZINFO_DATA_BYTES 32

    // What the response says of itself: for a console or a log. Nothing here is
    // needed to tell local time.
    typedef struct
    {
        bool have_location;  // gnss, geoip: the position the zone was found for
        bool geoip_mismatch; // gnss: MaxMind puts the address in geoip_zone
        int32_t lat_e7;
        int32_t lon_e7;
        uint32_t radius_m; // how far the true position may be; 0 if not given
        char geoip_zone[TZINFO_ZONE_BYTES];
        char tzdata[TZINFO_DATA_BYTES]; // the service's tzdata release
        char boundary[TZINFO_DATA_BYTES];
    } TzinfoDetails;

    typedef enum
    {
        TZINFO_PARSE_OK,
        TZINFO_PARSE_JSON,    // not JSON, or cut short (json.result)
        TZINFO_PARSE_ERROR,   // the server's error object (error_code)
        TZINFO_PARSE_VERSION, // not version 1
        TZINFO_PARSE_MISSING, // a field missing, or not of its type
        TZINFO_PARSE_RANGE,   // an offset out of range
        TZINFO_PARSE_ORDER,   // changes not ascending, or not around generated and the horizon
        TZINFO_PARSE_LEAP,    // the leap object malformed
    } TzinfoParseResult;

    typedef struct
    {
        TzinfoSchedule schedule;
        TzinfoLeap leap;
        TzinfoDetails details;
        uint32_t version;
        char error_code[32];
        // Reading.
        TzinfoJson json;
        TzinfoParseResult problem; // the first found
        uint16_t seen;             // the fields read, a bit each
        uint8_t pending_seen;      // ... of the object being read
        bool have_changes;
        TzinfoEntry pending;
        uint32_t last_change_utc;
        uint32_t dropped_utc; // the first change there was no room for; 0: none
    } TzinfoResponse;

    void tzinfo_response_start(TzinfoResponse *response);
    // Body bytes as they come, an error's body too. False on a JSON error.
    bool tzinfo_response_feed(TzinfoResponse *response, const char *data, size_t length);
    TzinfoParseResult tzinfo_response_finish(TzinfoResponse *response);
    const char *tzinfo_parse_result_name(TzinfoParseResult result);

#ifdef __cplusplus
}
#endif

#endif // TZINFO_RESPONSE_H

#ifndef TZINFO_SCHEDULE_H
#define TZINFO_SCHEDULE_H

/*
 * A time zone's schedule, and local time by it (portable C, host-tested;
 * smol_tzinfo client_c): the state in force, the changes to come, and the
 * horizon, where what is known ends.
 *
 * Times are Unix seconds, UTC, in a uint32_t (to February 2106). Offsets are
 * seconds added to UTC, east positive. The caller brings UTC: nothing here
 * asks the time.
 *
 * TzinfoSchedule holds no pointers, so it can be stored as it is and read
 * back by the same build. Its layout may change between versions: store
 * TZINFO_SCHEDULE_LAYOUT and sizeof(TzinfoSchedule) with it, and refuse any
 * other.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define TZINFO_CLIENT_C_VERSION "1.0.0-dev"

// Changes kept after the state in force, 12 bytes each; the service sends 8.
// With fewer, the horizon is the first one left out: shorter, never wrong.
#ifndef TZINFO_SCHEDULE_CHANGES
#define TZINFO_SCHEDULE_CHANGES 8
#endif

#define TZINFO_SCHEDULE_LAYOUT  1 // changes whenever the structs below do
#define TZINFO_SCHEDULE_ENTRIES (1 + TZINFO_SCHEDULE_CHANGES)
#define TZINFO_ZONE_BYTES       48 // the longest name in tzdata 2026f is 32
#define TZINFO_POSIX_BYTES      64 // the longest rule in tzdata 2026f is 44
#define TZINFO_OFFSET_MAX       86399
#define TZINFO_FOREVER          UINT32_MAX // horizon_end_utc: no change is known to be due

// Where the zone came from (the values a Smol Clock's SML uses).
#define TZINFO_SOURCE_NONE   0U
#define TZINFO_SOURCE_CACHE  1U // never sent: for a client to mark a stored schedule
#define TZINFO_SOURCE_GEOIP  2U // the caller's address
#define TZINFO_SOURCE_GNSS   3U // the position sent
#define TZINFO_SOURCE_PINNED 5U // the zone named

    typedef struct
    {
        uint32_t utc_seconds; // in force from; 0 = since before the data
        int32_t base_offset_s;
        int16_t dst_offset_s; // the DST amount, even when not active
        bool dst_active;
    } TzinfoEntry;

    typedef struct
    {
        bool valid;     // false: nothing held, and nothing below means anything
        bool ambiguous; // the zone may be wrong for the true position
        uint8_t source; // TZINFO_SOURCE_*
        uint8_t count;  // entries used, the state in force included
        char zone[TZINFO_ZONE_BYTES];
        char
            posix[TZINFO_POSIX_BYTES]; // the ongoing rule, not evaluated here; "" none, or too long
        uint32_t generated_utc;        // the service's time when it answered
        uint32_t refresh_utc;          // ask again by then (refresh_after)
        uint32_t horizon_end_utc;      // the first change not in entries, or TZINFO_FOREVER
        TzinfoEntry entries[TZINFO_SCHEDULE_ENTRIES]; // ascending
    } TzinfoSchedule;

    const char *tzinfo_source_name(uint8_t source); // "GNSS", "GeoIP", "pinned", ...

    // The entry in force at utc_now: before the first, the first; past the
    // horizon, the last, which may no longer be right (tzinfo_schedule_covers).
    // NULL if the schedule is not valid.
    const TzinfoEntry *tzinfo_schedule_entry_at(const TzinfoSchedule *schedule, uint32_t utc_now);
    // The first change after utc_now, or NULL: none held.
    const TzinfoEntry *tzinfo_schedule_next(const TzinfoSchedule *schedule, uint32_t utc_now);
    // The whole offset, DST included when it is active.
    int32_t tzinfo_entry_offset(const TzinfoEntry *entry);

    // utc_now is inside the schedule: the offset there is known, not assumed.
    bool tzinfo_schedule_covers(const TzinfoSchedule *schedule, uint32_t utc_now);
    // Time to ask again: not valid, refresh_utc reached, or utc_now not covered.
    bool tzinfo_schedule_due(const TzinfoSchedule *schedule, uint32_t utc_now);

    // The same contents (zone, source, ambiguous, horizon, rule, entries),
    // ignoring the times of the answer.
    bool tzinfo_schedule_same(const TzinfoSchedule *a, const TzinfoSchedule *b);

#ifdef __cplusplus
}
#endif

#endif // TZINFO_SCHEDULE_H

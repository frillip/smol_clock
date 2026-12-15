/*
 * Leap seconds from the tzinfo server (the `leap` object of a v1 /tzinfo
 * response), and the choice between them and the PIC's GNSS receiver.
 * Portable (no Arduino), so the host tests can run it.
 *
 * The object, from the server's leap-seconds.list (IERS/NIST):
 *   dtai        TAI-UTC in force when the server answered (37), or null
 *   since       when dtai took effect
 *   next        {"utc", "dtai"} for the next announced change, or null
 *   issued, expires  the file's own dates
 *   file_valid, hash_valid  the file is complete and consistent, and its
 *               SHA-1 matches
 * `leap` itself is null when the server cannot read the file.
 *
 * TRUST: the server's data is used only with both flags true and expires
 * still ahead by the ESP's clock, and only when the GNSS receiver has given
 * nothing: GNSS is the clock's own reference, the server a fallback.
 */
#ifndef TZ_LEAP_H
#define TZ_LEAP_H

#include <stdbool.h>
#include <stdint.h>

extern "C"
{
#include "../pic/sml/sml_proto.h"
}

typedef struct
{
    bool present; // the response carried a leap object (not null)
    bool file_valid;
    bool hash_valid;
    bool have_dtai; // dtai and since (null before 1972)
    int16_t dtai;
    uint32_t since_utc;
    uint32_t issued_utc;
    uint32_t expires_utc;
    bool have_next;
    uint32_t next_utc; // first UTC second of the new value: a midnight
    int16_t next_dtai;
} TzLeap;

// Why server data is not used, or TZ_LEAP_USABLE.
typedef enum
{
    TZ_LEAP_USABLE = 0,
    TZ_LEAP_ABSENT,     // no lookup yet, or leap null
    TZ_LEAP_INVALID,    // file_valid or hash_valid false
    TZ_LEAP_NO_VALUE,   // no dtai
    TZ_LEAP_EXPIRED,    // expires reached
    TZ_LEAP_NO_CLOCK,   // the ESP does not know the time
    TZ_LEAP_BAD_CHANGE, // next is not a step of 1
} TzLeapUse;

// The server's data as TIME-LEAP at utc_now (have_now: utc_now is known).
// A change already passed is rolled on: its value in force, nothing pending.
TzLeapUse tz_leap_payload(const TzLeap *leap, bool have_now, uint32_t utc_now,
                          SML_TIME_LEAP_PAYLOAD *payload);
const char *tz_leap_use_name(TzLeapUse use);

// GNSS (may be NULL: none held) or else the server (NULL: not usable).
// *disagree: both given and they differ in TAI-UTC, or both announce a
// change and the changes differ. A change only one announces is not a
// disagreement: the receiver announces one months later than the file.
void tz_leap_choose(const SML_TIME_LEAP_PAYLOAD *gnss, const SML_TIME_LEAP_PAYLOAD *server,
                    SML_TIME_LEAP_PAYLOAD *chosen, bool *disagree);

#endif // TZ_LEAP_H

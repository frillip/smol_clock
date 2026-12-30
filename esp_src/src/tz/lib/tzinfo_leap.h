#ifndef TZINFO_LEAP_H
#define TZINFO_LEAP_H

/*
 * Leap seconds from smol_tzinfo's answer (portable C, host-tested;
 * smol_tzinfo client_c): the `leap` object as sent, and TAI-UTC by it.
 *
 * TRUST: the object is what a file on the service's host says. It is used
 * only with both of the service's checks passed (file_valid, hash_valid) and
 * expires still ahead by our own UTC. A GNSS receiver's own leap seconds,
 * where there is one, are the better source.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    typedef struct
    {
        bool present;    // the answer carried a leap object (not null)
        bool file_valid; // the file is complete and consistent
        bool hash_valid; // ... and its SHA-1 matches
        bool have_dtai;  // dtai and since_utc were given
        bool have_next;  // next_* hold an announced change
        int16_t dtai;    // TAI-UTC when the service answered
        int16_t next_dtai;
        uint32_t next_utc;  // the first UTC second of the new value: a midnight
        uint32_t since_utc; // dtai holds from here
        uint32_t issued_utc;
        uint32_t expires_utc;
    } TzinfoLeap;

    // Why it is not used, or TZINFO_LEAP_USABLE.
    typedef enum
    {
        TZINFO_LEAP_USABLE,
        TZINFO_LEAP_ABSENT,     // no leap object
        TZINFO_LEAP_INVALID,    // file_valid or hash_valid false
        TZINFO_LEAP_NO_VALUE,   // no dtai
        TZINFO_LEAP_EXPIRED,    // expires reached
        TZINFO_LEAP_BAD_CHANGE, // next is not a step of 1 at a later midnight
        TZINFO_LEAP_NOT_YET,    // utc_now is before since_utc: an earlier value's time
    } TzinfoLeapUse;

    typedef struct
    {
        int16_t tai_utc_s;    // in force: TAI = UTC + tai_utc_s
        int8_t change;        // +1 or -1 at event_utc; 0: none announced
        uint32_t event_utc;   // the first UTC second of the new value
        uint32_t expires_utc; // not to be used from here on
    } TzinfoLeapState;

    // TAI-UTC at utc_now. A change already passed is rolled on: its value in
    // force, nothing pending. Anything but USABLE leaves *state zeroed.
    TzinfoLeapUse tzinfo_leap_at(const TzinfoLeap *leap, uint32_t utc_now, TzinfoLeapState *state);
    const char *tzinfo_leap_use_name(TzinfoLeapUse use);

#ifdef __cplusplus
}
#endif

#endif // TZINFO_LEAP_H

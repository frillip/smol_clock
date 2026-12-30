#include "tzinfo_leap.h"

#include <string.h>

TzinfoLeapUse tzinfo_leap_at(const TzinfoLeap *leap, uint32_t utc_now, TzinfoLeapState *state)
{
    int32_t change;

    memset(state, 0, sizeof(*state));
    if (!leap->present)
    {
        return TZINFO_LEAP_ABSENT;
    }
    if (!leap->file_valid || !leap->hash_valid)
    {
        return TZINFO_LEAP_INVALID;
    }
    if (!leap->have_dtai)
    {
        return TZINFO_LEAP_NO_VALUE;
    }
    if (utc_now >= leap->expires_utc)
    {
        return TZINFO_LEAP_EXPIRED;
    }
    if (utc_now < leap->since_utc)
    {
        return TZINFO_LEAP_NOT_YET; // a clock not set yet, or a time long past
    }
    change = leap->have_next ? (int32_t)leap->next_dtai - leap->dtai : 0;
    // The service checks this too (file_valid). Judged here and not as the
    // response is read: leap seconds never cost a client its time zone.
    if (leap->have_next && ((change != 1 && change != -1) || leap->next_utc <= leap->since_utc ||
                            leap->next_utc % 86400U != 0U))
    {
        return TZINFO_LEAP_BAD_CHANGE;
    }
    state->tai_utc_s = leap->dtai;
    state->expires_utc = leap->expires_utc;
    // EPOCH: next_utc is the first second of the new value.
    if (leap->have_next && utc_now >= leap->next_utc)
    {
        state->tai_utc_s = leap->next_dtai;
    }
    else if (leap->have_next)
    {
        state->change = (int8_t)change;
        state->event_utc = leap->next_utc;
    }
    return TZINFO_LEAP_USABLE;
}


const char *tzinfo_leap_use_name(TzinfoLeapUse use)
{
    switch (use)
    {
        case TZINFO_LEAP_USABLE: return "usable";
        case TZINFO_LEAP_ABSENT: return "none from the server";
        case TZINFO_LEAP_INVALID: return "file invalid";
        case TZINFO_LEAP_NO_VALUE: return "no value";
        case TZINFO_LEAP_EXPIRED: return "expired";
        case TZINFO_LEAP_BAD_CHANGE: return "announced change malformed";
        case TZINFO_LEAP_NOT_YET: return "not in force yet";
        default: return "?";
    }
}

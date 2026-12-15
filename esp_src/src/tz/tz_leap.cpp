#include "tz_leap.h"

#include <string.h>

TzLeapUse tz_leap_payload(const TzLeap *leap, bool have_now, uint32_t utc_now,
                          SML_TIME_LEAP_PAYLOAD *payload)
{
    memset(payload, 0, sizeof(*payload));
    if (!leap->present)
    {
        return TZ_LEAP_ABSENT;
    }
    if (!leap->file_valid || !leap->hash_valid)
    {
        return TZ_LEAP_INVALID;
    }
    if (!leap->have_dtai)
    {
        return TZ_LEAP_NO_VALUE;
    }
    if (!have_now)
    {
        return TZ_LEAP_NO_CLOCK;
    }
    if (utc_now >= leap->expires_utc)
    {
        return TZ_LEAP_EXPIRED;
    }
    if (leap->have_next && leap->next_dtai - leap->dtai != 1 && leap->next_dtai - leap->dtai != -1)
    {
        return TZ_LEAP_BAD_CHANGE; // the server checks this too (file_valid)
    }
    payload->flags = SML_LEAP_VALID;
    payload->source = SML_LEAP_SOURCE_SERVER;
    payload->tai_utc_s = leap->dtai;
    payload->expires_utc = leap->expires_utc;
    if (leap->have_next)
    {
        // EPOCH: next_utc is the first second of the new value, as event_utc.
        if (utc_now >= leap->next_utc)
        {
            payload->tai_utc_s = leap->next_dtai;
        }
        else
        {
            payload->flags |= SML_LEAP_EVENT_PENDING;
            payload->change = (int8_t)(leap->next_dtai - leap->dtai);
            payload->event_utc = leap->next_utc;
        }
    }
    return TZ_LEAP_USABLE;
}


const char *tz_leap_use_name(TzLeapUse use)
{
    static const char *const names[] = {
        "usable",  "none from the server", "file invalid",  "no value",
        "expired", "time unknown",         "change not 1 s"};

    return (unsigned)use < sizeof(names) / sizeof(names[0]) ? names[use] : "?";
}


static bool pending(const SML_TIME_LEAP_PAYLOAD *leap)
{
    return (leap->flags & SML_LEAP_EVENT_PENDING) != 0;
}


void tz_leap_choose(const SML_TIME_LEAP_PAYLOAD *gnss, const SML_TIME_LEAP_PAYLOAD *server,
                    SML_TIME_LEAP_PAYLOAD *chosen, bool *disagree)
{
    *disagree = false;
    if (gnss != NULL && server != NULL)
    {
        *disagree = gnss->tai_utc_s != server->tai_utc_s ||
                    (pending(gnss) && pending(server) &&
                     (gnss->change != server->change || gnss->event_utc != server->event_utc));
    }
    if (gnss != NULL)
    {
        *chosen = *gnss;
    }
    else if (server != NULL)
    {
        *chosen = *server;
    }
    else
    {
        memset(chosen, 0, sizeof(*chosen));
    }
}

#include "tz_leap.h"

#include <string.h>

TzinfoLeapUse tz_leap_payload(const TzinfoLeap *leap, uint32_t utc_now,
                              SML_TIME_LEAP_PAYLOAD *payload)
{
    TzinfoLeapState state;
    TzinfoLeapUse use = tzinfo_leap_at(leap, utc_now, &state);

    memset(payload, 0, sizeof(*payload));
    if (use != TZINFO_LEAP_USABLE)
    {
        return use;
    }
    payload->flags = SML_LEAP_VALID | (state.change != 0 ? SML_LEAP_EVENT_PENDING : 0);
    payload->source = SML_LEAP_SOURCE_SERVER;
    payload->tai_utc_s = state.tai_utc_s;
    payload->change = state.change;
    payload->event_utc = state.event_utc;
    payload->expires_utc = state.expires_utc;
    return use;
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

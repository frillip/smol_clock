#include "leap.h"

#include <string.h>

#include "../console/console.h"
#include "../pic/pic_link.h"
#include "../timing/esp_time.h"
#include "../util/time_text.h"
#include "tz_leap.h"
#include "tzinfo.h"

#define RESEND_MS 600000U

static SML_TIME_LEAP_PAYLOAD gnss_held;                   // flags 0: none seen since start
static SML_TIME_LEAP_PAYLOAD held;                        // what the PIC is sent
static const char *server_state = "none from the server"; // why it is not used, or "usable"
static bool disagree;
static uint32_t disagreements;
static bool changed;
static uint32_t last_sent_ms;
static uint32_t sent;

// An event that has passed becomes the count in force.
static bool roll_on(SML_TIME_LEAP_PAYLOAD *leap)
{
    uint32_t utc;

    if ((leap->flags & SML_LEAP_EVENT_PENDING) == 0 || !esp_time_utc_now(&utc) ||
        utc < leap->event_utc)
    {
        return false;
    }
    leap->tai_utc_s = (int16_t)(leap->tai_utc_s + leap->change);
    leap->flags &= (uint16_t)~SML_LEAP_EVENT_PENDING;
    leap->change = 0;
    leap->event_utc = 0;
    return true;
}

static void take_gnss(void)
{
    SML_TIME_GNSS_PAYLOAD gnss;
    SML_TIME_LEAP_PAYLOAD leap;

    if (!pic_link_get(SML_CLASS_TIME, SML_TIME_GNSS, &gnss, PIC_LINK_STATE_TIMEOUT_MS) ||
        (gnss.flags & SML_GNSS_LEAP_VALID) == 0)
    {
        return;
    }
    memset(&leap, 0, sizeof(leap));
    leap.flags = SML_LEAP_VALID;
    leap.source = SML_LEAP_SOURCE_GNSS;
    leap.tai_utc_s = (int16_t)(gnss.gps_utc_s + 19);
    if ((gnss.flags & SML_GNSS_LEAP_EVENT_VALID) && gnss.leap_change != 0)
    {
        leap.flags |= SML_LEAP_EVENT_PENDING;
        leap.change = gnss.leap_change;
        leap.event_utc = gnss.leap_event_utc;
    }
    roll_on(&leap); // the receiver may still announce an event just past
    gnss_held = leap;
}

// The source in use, and a line when GNSS and the server first differ.
static void choose(void)
{
    SML_TIME_LEAP_PAYLOAD server;
    SML_TIME_LEAP_PAYLOAD chosen;
    uint32_t utc = 0;
    bool usable = false;
    bool differ;

    (void)roll_on(&gnss_held);
    if (esp_time_utc_now(&utc) || !tzinfo_leap()->present)
    {
        TzinfoLeapUse use = tz_leap_payload(tzinfo_leap(), utc, &server);

        usable = use == TZINFO_LEAP_USABLE;
        server_state = tzinfo_leap_use_name(use);
    }
    else
    {
        memset(&server, 0, sizeof(server));
        server_state = "time unknown"; // nothing to hold its expiry against
    }
    tz_leap_choose((gnss_held.flags & SML_LEAP_VALID) ? &gnss_held : NULL, usable ? &server : NULL,
                   &chosen, &differ);
    if (differ && !disagree)
    {
        console_stream()->printf(
            "Leap: GNSS says TAI-UTC %d s, the server %d s%s: using GNSS\n", gnss_held.tai_utc_s,
            server.tai_utc_s,
            gnss_held.tai_utc_s == server.tai_utc_s ? " (the announced changes differ)" : "");
        disagreements++;
    }
    disagree = differ;
    if (memcmp(&chosen, &held, sizeof(chosen)) != 0)
    {
        held = chosen;
        changed = true;
    }
}

void leap_service(void)
{
    take_gnss();
    choose();
    if ((held.flags & SML_LEAP_VALID) == 0 || !pic_link_is_sml())
    {
        return;
    }
    if (changed || millis() - last_sent_ms > RESEND_MS)
    {
        pic_link_send(SML_CLASS_TIME, SML_TIME_LEAP, &held);
        changed = false;
        last_sent_ms = millis();
        sent++;
    }
}

void leap_print(Stream *output, bool verbose)
{
    output->printf("Leap:     ");
    if ((held.flags & SML_LEAP_VALID) == 0)
    {
        output->printf("unknown (no GNSS leap data yet, server: %s)\n", server_state);
        return;
    }
    output->printf("TAI-UTC %d s (%s)", held.tai_utc_s,
                   held.source == SML_LEAP_SOURCE_GNSS ? "GNSS" : "server");
    if (held.flags & SML_LEAP_EVENT_PENDING)
    {
        output->printf(", %+d at ", held.change);
        time_print_utc(output, held.event_utc);
    }
    if (disagree)
    {
        output->printf(", DISAGREES with the server");
    }
    if (verbose)
    {
        output->printf(", server %s", server_state);
        if (held.source == SML_LEAP_SOURCE_SERVER)
        {
            output->printf(" until ");
            time_print_utc(output, held.expires_utc);
        }
        output->printf(", %lu sent, %lu disagreements", (unsigned long)sent,
                       (unsigned long)disagreements);
    }
    output->printf("\n");
}

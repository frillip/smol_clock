#include "assist.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern "C"
{
#include "assist_orbits.h"
#include "assist_session.h"
#include "lib/assist_plan.h"
#include "lib/assist_store.h"
}

#include "../console/console.h"
#include "../net/net_task.h"
#include "../net/root_ca.h"
#include "../pic/pic_link.h"
#include "../pic/pic_report.h"
#include "../settings/user_prefs.h"
#include "../tz/tzinfo.h"
#include "../util/time_text.h"

#define HTTP_TIMEOUT_MS     8000U
#define RECEIVER_MAX_AGE_MS 130000U // GNSS-RECEIVER every 60 epochs, and on change
#define ORBITS_MAX_AGE_MS   30000U  // GNSS-ORBITS every 10 epochs while identified
#define QUIET_POLL_GAP_MS   30000U
#define SESSION_RETRY_MS    30000U // after a session the link or the PIC cut short
#define NO_MEMORY_WAIT_S    300U
#define ASK_GAP_MS          10000U // REQUEST_MESSAGE for what the ESP does not know
#define ORB_ANSWER_WAIT_MS  15000U // GNSS-ORBITS goes on change, else every 10 epochs
#define POSITION_PRECISION  1      // decimal places of the position sent (~11 km)

typedef enum
{
    POSITION_NONE,
    POSITION_RECORD, // the PIC's aiding record (GNSS-RECEIVER)
    POSITION_TZINFO, // tzinfo's location (GeoIP, or an earlier GNSS position)
} PositionSource;

typedef struct
{
    // The set: one fetch's frames.
    AssistStore store; // filled by the network task while fetching; its items malloc'd
    bool have_set;
    bool set_used; // a session has sent from it (or found nothing to send)
    PositionSource set_position;
    uint32_t set_fetched_ms;
    // Fetching.
    bool fetching;
    uint32_t job;
    PositionSource fetching_position;
    bool fetched_without_position; // step 4's fetch
    uint32_t fetches;
    uint32_t failures;
    bool have_fetch;
    bool last_fetch_ok;
    uint32_t last_fetch_ms;
    uint32_t next_fetch_ms; // the earliest automatic fetch
    char last_fetch[96];    // how it went, for "assist"
    char url[NET_TASK_URL_BYTES];
    NetTiming timing;
    uint32_t body_bytes;
    uint32_t heap_before; // free heap before the store was taken
    uint32_t heap_after;  // ... once the fetch was done
    bool no_memory;       // the store could keep none of the records
    // Sessions.
    AssistSession session;
    uint16_t next_token;
    uint32_t sessions;
    bool have_closed;
    uint32_t closed_ms;
    PositionSource session_position;
    uint32_t next_session_ms;
    // Per receiver start (until a fix).
    bool started;
    bool refetch_done;
    bool hint_sent;
    uint16_t hint_token;
    uint32_t hint_sent_ms;
    SML_CMD_POSITION_HINT_PAYLOAD hint;
    uint32_t last_quiet_ms;
    // assist orb, waiting for the receiver's NAV-ORB.
    bool orb_waiting;
    uint32_t orb_asked_ms;
    // The fetch under way was asked for (assist remote now).
    bool fetch_manual;
    uint32_t asked_ms; // the last REQUEST_MESSAGE for GNSS-RECEIVER or -ORBITS
    const char *state; // why nothing is happening, for "assist"
} Assist;

static Assist a;

static void orb_answer(uint32_t now_ms);

// The PIC sends GNSS-RECEIVER on change and every 60 epochs, GNSS-ORBITS on
// change and every 10 while identified, unaware of an ESP restart: after
// one, the ESP could know neither for a minute. What it lacks it asks for,
// one REQUEST_MESSAGE every ASK_GAP_MS at most. GNSS-ORBITS only with remote
// on and a receiver identified (an NTP-only clock asks for nothing more).
static void ask_if_unknown(uint32_t now_ms)
{
    SML_GNSS_RECEIVER_PAYLOAD receiver;
    uint16_t want = 0;

    if (pic_link_in_spl() || (a.asked_ms != 0U && now_ms - a.asked_ms < ASK_GAP_MS))
    {
        return;
    }
    if (!pic_link_get(SML_CLASS_GNSS, SML_GNSS_RECEIVER, &receiver, RECEIVER_MAX_AGE_MS))
    {
        want = SML_GNSS_RECEIVER;
    }
    else if (user_prefs_assist.remote && (receiver.flags & SML_RECEIVER_IDENTIFIED) != 0U &&
             !pic_link_get(SML_CLASS_GNSS, SML_GNSS_ORBITS, NULL, ORBITS_MAX_AGE_MS))
    {
        want = SML_GNSS_ORBITS;
    }
    if (want != 0U)
    {
        a.asked_ms = now_ms == 0U ? 1U : now_ms;
        (void)pic_link_request(SML_USER_REQUEST_MESSAGE, (uint32_t)SML_CLASS_GNSS << 8 | want,
                               NULL);
    }
}

void assist_init(Stream *output)
{
    (void)output;
    assist_store_free(&a.store); // nothing at start: only a test starts it twice
    memset(&a, 0, sizeof(a));
    a.next_token = (uint16_t)(esp_random() | 1U); // a restarted ESP's tokens differ from the last
    a.state = "starting";
}

static const char *family_name(uint8_t family)
{
    switch (family)
    {
        case SML_GNSS_FAMILY_M9: return "M9";
        case SML_GNSS_FAMILY_F10: return "F10";
        case SML_GNSS_FAMILY_F9: return "F9";
        default: return "UNKNOWN";
    }
}

static const char *position_name(PositionSource source)
{
    switch (source)
    {
        case POSITION_RECORD: return "the PIC's record";
        case POSITION_TZINFO: return "tzinfo";
        default: return "NONE";
    }
}

// UTC by the PIC (the authority for windows), else the ESP's clock.
static bool utc_now(uint32_t *utc)
{
    time_t now;

    if (pic_link_utc_now(utc))
    {
        return true;
    }
    now = time(NULL);
    if (now < 1700000000)
    {
        return false;
    }
    *utc = (uint32_t)now;
    return true;
}

static void free_set(void)
{
    assist_store_free(&a.store);
    a.have_set = false;
    a.set_used = false;
}

// +52.5 from 525000000 at 1 decimal place.
static void format_e7(char *text, size_t size, int32_t e7)
{
    double degrees = (double)e7 / 1e7;

    snprintf(text, size, "%.*f", POSITION_PRECISION, degrees);
}

// ---- Fetching ----------------------------------------------------------------

// Runs in the network task: the body into the store. TRUST: the store
// checks every frame; nothing else in loop() reads it meanwhile.
//
// Memory: TLS holds its buffers (~40 KB) while the body arrives, and on
// hardware (2026-12-22) neither a 17 KB store taken before connecting (the
// certificate check then failed, TLS -0x2700) nor one taken at the first
// body bytes (no block that large left) worked. The store takes each record
// as it closes, 20 to 108 bytes apiece.
static bool sink(void *context, const uint8_t *data, size_t length)
{
    return assist_store_feed((AssistStore *)context, (const char *)data, length);
}

static bool build_url(const SML_GNSS_RECEIVER_PAYLOAD *receiver, bool without_position,
                      PositionSource *source)
{
    const TzSchedule *zone = tzinfo_schedule();
    int32_t lat_e7 = 0;
    int32_t lon_e7 = 0;
    char lat[16];
    char lon[16];
    int written;

    *source = POSITION_NONE;
    if (!without_position && (receiver->flags & SML_RECEIVER_POSITION_RECORDED) != 0U)
    {
        *source = POSITION_RECORD;
        lat_e7 = receiver->latitude_e7;
        lon_e7 = receiver->longitude_e7;
    }
    else if (!without_position && zone->valid && zone->have_location)
    {
        *source = POSITION_TZINFO;
        lat_e7 = (int32_t)lround((double)zone->lat * 1e7);
        lon_e7 = (int32_t)lround((double)zone->lon * 1e7);
    }
    // WIRE: content=ubx (the frames alone); the family's systems: an F10
    // has no MGA-GLO. An IPv6 literal server goes in brackets, as tz's.
    written = snprintf(a.url, sizeof(a.url), "https://%s%s?content=ubx&gnss=%s",
                       net_url_host(user_prefs_assist.server).c_str(), user_prefs_assist.path,
                       receiver->family == SML_GNSS_FAMILY_F10 ? "gps,gal,bds,qzss"
                                                               : "gps,gal,bds,qzss,glo");
    if (written < 0 || (size_t)written >= sizeof(a.url))
    {
        return false;
    }
    if (*source != POSITION_NONE)
    {
        format_e7(lat, sizeof(lat), lat_e7);
        format_e7(lon, sizeof(lon), lon_e7);
        written += snprintf(a.url + written, sizeof(a.url) - (size_t)written,
                            "&lat=%s&lon=%s&prec=%d", lat, lon, POSITION_PRECISION);
        if ((size_t)written >= sizeof(a.url))
        {
            return false;
        }
    }
    return true;
}

// False if it could not start (why printed to output, if given).
static bool start_fetch(const SML_GNSS_RECEIVER_PAYLOAD *receiver, bool without_position,
                        Stream *output)
{
    NetJob job;
    PositionSource source;

    if (receiver->family != SML_GNSS_FAMILY_M9 && receiver->family != SML_GNSS_FAMILY_F10)
    {
        a.state = "no frames for this receiver family";
        if (output != NULL)
        {
            output->printf("assist: no frames for a %s receiver\n", family_name(receiver->family));
        }
        return false;
    }
    if (!build_url(receiver, without_position, &source))
    {
        a.state = "the URL is too long";
        if (output != NULL)
        {
            output->printf("assist: the URL is too long (server or path)\n");
        }
        return false;
    }
    // The old set goes first: only one is ever held (~7 KB for 63 frames).
    free_set();
    a.heap_before = ESP.getFreeHeap();
    assist_store_start(&a.store, ASSIST_STORE_CAPACITY, receiver->family);
    memset(&job, 0, sizeof(job));
    snprintf(job.url, sizeof(job.url), "%s", a.url);
    job.ca = root_ca_pem;
    job.timeout_ms = HTTP_TIMEOUT_MS;
    job.max_body = 0; // a stream job: never held whole
    job.sink = sink;
    job.context = &a.store;
    if (!net_task_start(&job, &a.job))
    {
        free_set();
        a.state = "the network task is busy";
        if (output != NULL)
        {
            output->printf("assist: the network task is busy, try again shortly\n");
        }
        return false;
    }
    a.fetching = true;
    a.fetch_manual = output != NULL; // only assist remote now passes one
    a.fetching_position = source;
    a.fetched_without_position = without_position;
    a.fetches++;
    a.state = "fetching";
    return true;
}

static void finish_fetch(uint32_t now_ms)
{
    NetResult done;
    AssistParseResult parsed;
    uint32_t utc = 0;
    uint16_t ephemerides = 0;

    if (!a.fetching || !net_task_take(a.job, &done))
    {
        return;
    }
    a.fetching = false;
    a.timing = done.timing;
    a.body_bytes = (uint32_t)done.get.body_bytes;
    net_task_release(&done);
    if (done.get.result == NET_GET_CLOCK)
    {
        // Not tried: the clock is not set yet for certificates. Again once
        // it is, neither a failure nor a back-off.
        free_set();
        a.fetches--;
        return;
    }
    a.have_fetch = true;
    a.last_fetch_ms = now_ms;
    (void)utc_now(&utc);
    parsed = assist_store_finish(&a.store, utc);
    a.heap_after = ESP.getFreeHeap();
    a.no_memory = a.store.count == 0U && a.store.no_memory != 0U;
    if (a.no_memory)
    {
        snprintf(a.last_fetch, sizeof(a.last_fetch), "failed: no memory for the frames");
    }
    else if (done.get.result != NET_GET_OK && done.get.result != NET_GET_SINK)
    {
        char why[64];

        net_get_describe(&done.get, why, sizeof(why));
        snprintf(a.last_fetch, sizeof(a.last_fetch), "failed: %s", why);
    }
    else if (done.get.status != 200)
    {
        snprintf(a.last_fetch, sizeof(a.last_fetch), "failed: HTTP %d %s", done.get.status,
                 parsed == ASSIST_PARSE_ERROR ? a.store.error_code : "");
    }
    else if (parsed != ASSIST_PARSE_OK)
    {
        snprintf(a.last_fetch, sizeof(a.last_fetch), "failed: %s%s%s",
                 assist_parse_result_name(parsed), parsed == ASSIST_PARSE_ERROR ? " " : "",
                 parsed == ASSIST_PARSE_ERROR ? a.store.error_code : "");
    }
    else
    {
        for (uint16_t index = 0; index < a.store.count; index++)
        {
            ephemerides += a.store.items[index]->kind == ASSIST_KIND_EPHEMERIS;
        }
        a.have_set = true;
        a.set_used = false;
        a.set_position = a.fetching_position;
        a.set_fetched_ms = now_ms;
        a.last_fetch_ok = true;
        // A thin set (no system with four usable satellites now) is sent
        // once; fetching every gap would only bring the same again.
        a.next_fetch_ms = now_ms + (a.store.expires <= a.store.generated ? ASSIST_THIN_WAIT_S
                                                                         : ASSIST_FETCH_GAP_S) *
                                       1000U;
        snprintf(a.last_fetch, sizeof(a.last_fetch), "%u frames, %u ephemerides, position %s%s",
                 a.store.count, ephemerides, position_name(a.set_position),
                 a.store.no_memory != 0U ? " (some not kept: no memory)" : "");
        if (a.store.expires <= a.store.generated)
        {
            console_printf("GNSS assistance: fetched %s, thin: no system with four satellites\n",
                           a.last_fetch);
            return;
        }
        console_printf(
            "GNSS assistance: fetched %s, expires in %lu min\n", a.last_fetch,
            (unsigned long)(a.store.expires > utc ? (a.store.expires - utc + 59U) / 60U : 0U));
        return;
    }
    a.last_fetch_ok = false;
    a.failures++;
    free_set();
    if (a.fetch_manual)
    {
        // Asked for by hand: the automatic fetches keep their own timing.
        console_printf("GNSS assistance: fetch %s\n", a.last_fetch);
        return;
    }
    a.next_fetch_ms = now_ms + (a.no_memory ? NO_MEMORY_WAIT_S : ASSIST_FAILURE_WAIT_S) * 1000U;
    console_printf("GNSS assistance: fetch %s; next in %s\n", a.last_fetch,
                   a.no_memory ? "5 min" : "1 h");
}

// ---- Sessions ----------------------------------------------------------------

// From the set: the difference against GNSS-ORBITS. False if nothing to send.
static bool start_session(const SML_GNSS_ORBITS_PAYLOAD *orbits, uint32_t utc, uint32_t now_ms,
                          Stream *output)
{
    static uint16_t order[ASSIST_STORE_CAPACITY];
    AssistPlanCounts counts;
    AssistHeld held;
    uint16_t count;

    assist_held_from_orbits(orbits, &held);
    count = assist_plan(&a.store, (orbits->flags & SML_ORBITS_FALLBACK) != 0U ? NULL : &held, utc,
                        order, ASSIST_STORE_CAPACITY, &counts);
    if (count == 0U)
    {
        a.set_used = true; // nothing missing that it holds
        a.state = "nothing missing that the set holds";
        if (output != NULL)
        {
            output->printf("assist: nothing to send: the receiver holds every ephemeris the set "
                           "has\n");
        }
        return false;
    }
    a.next_token = a.next_token == 0xFFFFU ? 1U : (uint16_t)(a.next_token + 1U);
    assist_session_start(&a.session, &a.store, order, count, a.next_token, now_ms);
    a.session_position = a.set_position;
    a.sessions++;
    a.state = "sending";
    return true;
}

static void session_ended(uint32_t now_ms)
{
    const AssistSession *s = &a.session;
    uint16_t detail = s->end_detail;
    SML_GNSS_ORBITS_PAYLOAD orbits;

    // Cut short by the link or a busy PIC: the same set again shortly.
    // Otherwise the set is used: a new one after expires, or step 4 (timed
    // from here: only a session that ran counts for it).
    if (s->end == ASSIST_END_LINK || s->end == ASSIST_END_CANCELLED ||
        (s->end == ASSIST_END_REFUSED && detail == SML_ERROR_BUSY))
    {
        a.next_session_ms = now_ms + SESSION_RETRY_MS;
    }
    else
    {
        a.set_used = true;
        a.have_closed = true;
        a.closed_ms = now_ms;
    }
    if (s->end == ASSIST_END_REFUSED && detail == SML_ERROR_STATE &&
        pic_link_get(SML_CLASS_GNSS, SML_GNSS_ORBITS, &orbits, ORBITS_MAX_AGE_MS) &&
        (orbits.flags & SML_ORBITS_FIX) != 0U)
    {
        // The normal end of a session that worked: the receiver is left to
        // gather the rest from the sky.
        console_printf("GNSS assistance: ended, the receiver has a fix");
    }
    else
    {
        console_printf("GNSS assistance: %s", assist_session_end_name(s->end));
        if (s->end == ASSIST_END_REFUSED)
        {
            console_printf(" (%s)", pic_report_error_name(detail));
        }
    }
    if (s->have_last)
    {
        console_printf(", %u accepted, %u refused, %u unanswered, %u skipped", s->last.accepted,
                       s->last.refused, s->last.unanswered, s->last.skipped);
    }
    if (s->skipped_here != 0U)
    {
        console_printf(", %u expired here", s->skipped_here);
    }
    console_printf(", %lu ms\n", (unsigned long)(s->ended_ms - s->started_ms));
}

static void run_session(uint32_t now_ms)
{
    SML_CMD_ASSIST_RESPONSE_PAYLOAD answer;
    const uint8_t *payload;
    uint16_t length = 0;
    uint32_t utc;
    bool was_running = assist_session_running(&a.session);

    if (pic_link_take(SML_CLASS_CMD, SML_CMD_ASSIST_RESPONSE, &answer))
    {
        (void)assist_session_answer(&a.session, &answer, now_ms);
    }
    if (assist_session_running(&a.session))
    {
        if (!user_prefs_assist.remote || pic_link_in_spl())
        {
            assist_session_cancel(&a.session, 0, now_ms);
        }
        else if (utc_now(&utc) &&
                 (payload = assist_session_due(&a.session, utc, now_ms, &length)) != NULL &&
                 !pic_link_send_assist(payload, length))
        {
            assist_session_cancel(&a.session, 0, now_ms);
        }
    }
    if (was_running && !assist_session_running(&a.session))
    {
        session_ended(now_ms);
    }
}

// ---- The hint ----------------------------------------------------------------

// Once per receiver start, for a receiver with no record and no fix.
static void maybe_hint(const SML_GNSS_RECEIVER_PAYLOAD *receiver, uint32_t now_ms)
{
    const TzSchedule *zone = tzinfo_schedule();
    uint64_t accuracy;

    if (a.hint_sent || (receiver->flags & SML_RECEIVER_POSITION_RECORDED) != 0U || !zone->valid ||
        !zone->have_location || zone->radius_m == 0U || zone->source == SML_TZ_SOURCE_PINNED)
    {
        return;
    }
    memset(&a.hint, 0, sizeof(a.hint));
    a.hint.latitude_e7 = (int32_t)lround((double)zone->lat * 1e7);
    a.hint.longitude_e7 = (int32_t)lround((double)zone->lon * 1e7);
    accuracy = 2ULL * zone->radius_m + ASSIST_HINT_MARGIN_M;
    a.hint.accuracy_m = accuracy > UINT32_MAX ? UINT32_MAX : (uint32_t)accuracy;
    // A cached schedule keeps the location, not how it was had: GeoIP is
    // the coarser of the two.
    a.hint.source = zone->source == SML_TZ_SOURCE_GNSS ? SML_HINT_GNSS : SML_HINT_GEOIP;
    a.hint_token = pic_link_position_hint(&a.hint, console_stream());
    if (a.hint_token != 0U)
    {
        a.hint_sent = true;
        a.hint_sent_ms = now_ms;
    }
}

// ---- loop() ------------------------------------------------------------------

// An ephemeris in the set still worth sending: valid now and for
// ASSIST_MARGIN_S more. The service's expires is when the set alone stops
// giving a fix (four usable satellites of one system), so a thin set comes
// back with expires at its generated time: its frames are still worth
// sending once, and the set is kept until it has been, or none is left.
static bool set_useful(uint32_t utc)
{
    for (uint16_t index = 0; index < a.store.count; index++)
    {
        const AssistItem *item = a.store.items[index];

        if (item->kind == ASSIST_KIND_EPHEMERIS && item->valid_from <= utc &&
            item->valid_until >= utc + ASSIST_MARGIN_S)
        {
            return true;
        }
    }
    return false;
}

void assist_service(bool network_up)
{
    uint32_t now = millis();
    SML_GNSS_RECEIVER_PAYLOAD receiver;
    SML_GNSS_ORBITS_PAYLOAD orbits;
    uint32_t utc;

    finish_fetch(now);
    run_session(now);
    orb_answer(now);
    ask_if_unknown(now);
    if (a.have_set && !assist_session_running(&a.session) && utc_now(&utc) &&
        utc >= a.store.expires &&
        (a.set_used || !set_useful(utc) || now - a.set_fetched_ms >= ASSIST_SET_MAX_AGE_S * 1000U))
    {
        // The RAM back: past its expires, and sent, of no more use, or
        // fetched for a sky an hour gone.
        free_set();
    }
    if (!user_prefs_assist.remote)
    {
        a.state = "remote OFF";
        return;
    }
    if (!pic_link_get(SML_CLASS_GNSS, SML_GNSS_RECEIVER, &receiver, RECEIVER_MAX_AGE_MS) ||
        !pic_link_get(SML_CLASS_GNSS, SML_GNSS_ORBITS, &orbits, ORBITS_MAX_AGE_MS) ||
        (receiver.flags & SML_RECEIVER_IDENTIFIED) == 0U)
    {
        a.state = "no receiver reported by the PIC";
        a.started = false;
        return;
    }
    if ((orbits.flags & SML_ORBITS_FIX) != 0U)
    {
        a.state = "the receiver has a fix";
        a.started = false; // a later loss of the fix starts afresh
        return;
    }
    if (!a.started)
    {
        a.started = true;
        a.refetch_done = false;
        a.hint_sent = false;
        a.have_closed = false;
    }
    maybe_hint(&receiver, now);
    if (a.fetching || assist_session_running(&a.session))
    {
        return;
    }
    if ((receiver.flags & SML_RECEIVER_AID_LOCAL) == 0U)
    {
        a.state = "local OFF: the receiver needs the PIC's time first";
        return;
    }
    if ((orbits.flags & SML_ORBITS_CURRENT) == 0U || (orbits.flags & SML_ORBITS_BUSY) != 0U ||
        (orbits.flags & SML_ORBITS_TIME_TRUSTED) == 0U)
    {
        a.state = (orbits.flags & SML_ORBITS_BUSY) != 0U ? "the PIC is busy with the receiver"
                  : (orbits.flags & SML_ORBITS_TIME_TRUSTED) == 0U
                      ? "waiting for the PIC's time to be trusted"
                      : "waiting for the PIC's NAV-ORB after its time aid";
        return;
    }
    if (orbits.age_s > ASSIST_ORBITS_OLD_S)
    {
        a.state = "polling NAV-ORB";
        if (now - a.last_quiet_ms >= QUIET_POLL_GAP_MS || a.last_quiet_ms == 0U)
        {
            a.last_quiet_ms = now;
            (void)pic_link_request(SML_USER_GNSS, SML_GNSS_ORB_QUIET, NULL);
        }
        return;
    }
    if (!utc_now(&utc))
    {
        a.state = "waiting for UTC";
        return;
    }
    if ((int32_t)(now - a.next_session_ms) < 0)
    {
        return;
    }
    // Step 4: still no fix 30 s after a session from tzinfo's position.
    if (a.have_closed && a.session_position == POSITION_TZINFO && !a.refetch_done &&
        now - a.closed_ms >= ASSIST_REFETCH_AFTER_S * 1000U)
    {
        if (network_up && net_task_clock_ready() && start_fetch(&receiver, true, NULL))
        {
            a.refetch_done = true;
        }
        return;
    }
    if (a.have_set && !a.set_used)
    {
        // Not sent yet: its items are checked against our UTC as it is planned.
        (void)start_session(&orbits, utc, now, NULL);
        return;
    }
    if (a.have_set && utc < a.store.expires)
    {
        a.state = "sent: waiting for a fix, or the set's expires";
        return;
    }
    if (!network_up || !net_task_clock_ready())
    {
        a.state = "waiting for the network";
        return;
    }
    if (a.fetches != 0U && (int32_t)(now - a.next_fetch_ms) < 0)
    {
        a.state =
            a.last_fetch_ok ? "waiting before the next fetch" : "waiting after a failed fetch";
        return;
    }
    (void)start_fetch(&receiver, false, NULL);
}

// ---- Commands ----------------------------------------------------------------

void assist_set_remote(bool on)
{
    // Off: a session under way is cancelled on the next pass; a fetch under
    // way runs on, its set kept for when remote is on again.
    user_prefs_assist.remote = on ? 1 : 0;
}

void assist_remote_forget(Stream *output)
{
    uint32_t now = millis();

    if (a.fetching)
    {
        output->printf("assist remote: a fetch is under way, try again shortly\n");
        return;
    }
    if (assist_session_running(&a.session))
    {
        assist_session_cancel(&a.session, 0, now);
        session_ended(now);
    }
    // The set and every wait: the next chance fetches afresh, as at a start.
    free_set();
    a.next_fetch_ms = now;
    a.next_session_ms = now;
    a.fetches = 0;
    a.failures = 0;
    a.have_fetch = false;
    a.have_closed = false;
    a.refetch_done = false;
    a.hint_sent = false;
    a.started = false;
    output->printf("assist remote: the set and the waits forgotten\n");
}

void assist_set_server(const char *server)
{
    user_prefs_set_string(user_prefs_assist.server, server);
}

void assist_set_path(const char *path)
{
    user_prefs_set_string(user_prefs_assist.path, path);
}

bool assist_remote_now(Stream *output)
{
    SML_GNSS_RECEIVER_PAYLOAD receiver;
    SML_GNSS_ORBITS_PAYLOAD orbits;
    uint32_t utc;
    uint32_t now = millis();

    if (a.fetching || assist_session_running(&a.session))
    {
        output->printf("assist: a fetch or a session is under way\n");
        return false;
    }
    if (!pic_link_get(SML_CLASS_GNSS, SML_GNSS_RECEIVER, &receiver, RECEIVER_MAX_AGE_MS) ||
        !pic_link_get(SML_CLASS_GNSS, SML_GNSS_ORBITS, &orbits, ORBITS_MAX_AGE_MS) ||
        (receiver.flags & SML_RECEIVER_IDENTIFIED) == 0U)
    {
        output->printf("assist: the PIC reports no receiver\n");
        return false;
    }
    if (!utc_now(&utc))
    {
        output->printf("assist: UTC is not known yet\n");
        return false;
    }
    if (a.have_set && (utc < a.store.expires || set_useful(utc)))
    {
        // The set held: sent again, its difference against what the
        // receiver holds now. The PIC refuses while there is a fix.
        if (start_session(&orbits, utc, now, output))
        {
            output->printf("assist: sending %u frames\n", a.session.count);
        }
        return true;
    }
    if (!net_task_clock_ready())
    {
        output->printf("assist: the clock is not set yet for certificates\n");
        return false;
    }
    if (!start_fetch(&receiver, false, output))
    {
        return false;
    }
    output->printf("assist: fetching %s\n", a.url);
    return true;
}

// ---- Showing -----------------------------------------------------------------

static void print_ago(Stream *output, uint32_t then_ms)
{
    time_print_duration(output, (millis() - then_ms) / 1000U);
    output->printf(" ago");
}

static void print_orbits(Stream *output, const SML_GNSS_ORBITS_PAYLOAD *orbits)
{
    output->printf("Receiver holds: %u held of %u visible, %u aided, %u predicted (", orbits->held,
                   orbits->visible, orbits->aided, orbits->predicted);
    time_print_duration(output, orbits->age_s);
    output->printf(" ago)");
    if ((orbits->flags & SML_ORBITS_FIX) != 0U)
    {
        output->printf(", FIX");
    }
    else
    {
        output->printf(", no fix for ");
        time_print_duration(output, orbits->no_fix_s);
    }
    output->printf("%s%s%s%s\n", (orbits->flags & SML_ORBITS_CURRENT) != 0U ? ", CURRENT" : "",
                   (orbits->flags & SML_ORBITS_FALLBACK) != 0U ? ", FALLBACK" : "",
                   (orbits->flags & SML_ORBITS_TIME_TRUSTED) != 0U ? ", TIME_TRUSTED" : "",
                   (orbits->flags & SML_ORBITS_BUSY) != 0U ? ", BUSY" : "");
}

void assist_print(Stream *output, bool verbose)
{
    SML_GNSS_RECEIVER_PAYLOAD receiver;
    SML_GNSS_ORBITS_PAYLOAD orbits;
    bool have_receiver =
        pic_link_get(SML_CLASS_GNSS, SML_GNSS_RECEIVER, &receiver, RECEIVER_MAX_AGE_MS);
    bool have_orbits = pic_link_get(SML_CLASS_GNSS, SML_GNSS_ORBITS, &orbits, ORBITS_MAX_AGE_MS);
    uint32_t utc = 0;

    (void)utc_now(&utc);
    output->printf("Assistance: local %s, remote %s",
                   !have_receiver                                    ? "?"
                   : (receiver.flags & SML_RECEIVER_AID_LOCAL) != 0U ? "ON"
                                                                     : "OFF",
                   user_prefs_assist.remote ? "ON" : "OFF");
    // Why nothing is happening; with remote off, that says it already.
    if (user_prefs_assist.remote)
    {
        output->printf(": %s", a.state);
    }
    output->printf("\n");
    if (have_receiver && (receiver.flags & SML_RECEIVER_IDENTIFIED) != 0U)
    {
        output->printf("Receiver: %s %.16s %.16s, ACK-aiding %s, position %s",
                       family_name(receiver.family), receiver.model, receiver.firmware,
                       (receiver.flags & SML_RECEIVER_ACK_AIDING) != 0U ? "ON" : "OFF",
                       (receiver.flags & SML_RECEIVER_POSITION_RECORDED) != 0U ? "recorded"
                                                                               : "NONE");
        if (verbose && (receiver.flags & SML_RECEIVER_POSITION_RECORDED) != 0U)
        {
            output->printf(" (%.4f, %.4f, +/- %u m)", receiver.latitude_e7 / 1e7,
                           receiver.longitude_e7 / 1e7, receiver.position_accuracy_m);
        }
        if (verbose)
        {
            output->printf(", hardware %.10s, PROTVER %u.%02u", receiver.hardware,
                           receiver.protver_major, receiver.protver_minor);
        }
        output->printf("\n");
    }
    else
    {
        output->printf("Receiver: none reported\n");
    }
    if (have_orbits && (orbits.flags & SML_ORBITS_VALID) != 0U)
    {
        print_orbits(output, &orbits);
    }
    if (a.fetching)
    {
        output->printf("Set: fetching\n");
    }
    else if (a.have_set)
    {
        output->printf("Set: %u frames, position %s, fetched ", a.store.count,
                       position_name(a.set_position));
        print_ago(output, a.set_fetched_ms);
        if (a.store.expires <= a.store.generated)
        {
            output->printf(", thin (no system with four satellites)");
        }
        else
        {
            output->printf(", expires in ");
            time_print_duration(output, a.store.expires > utc ? a.store.expires - utc : 0U);
        }
        output->printf("%s\n", a.set_used ? ", sent" : "");
    }
    else
    {
        output->printf("Set: none held\n");
    }
    if (a.have_fetch)
    {
        output->printf("Last fetch: %s, ", a.last_fetch);
        print_ago(output, a.last_fetch_ms);
        output->printf(" (%lu fetches, %lu failed)\n", (unsigned long)a.fetches,
                       (unsigned long)a.failures);
    }
    if (a.session.state == ASSIST_SESSION_ENDED || assist_session_running(&a.session))
    {
        const AssistSession *s = &a.session;

        output->printf("Last session: %s",
                       assist_session_running(s) ? "RUNNING" : assist_session_end_name(s->end));
        if (s->end == ASSIST_END_REFUSED)
        {
            output->printf(" (%s)", pic_report_error_name(s->end_detail));
        }
        output->printf(", %u of %u frames sent", s->next, s->count);
        if (s->have_last)
        {
            output->printf(", %u accepted, %u refused, %u unanswered, %u skipped", s->last.accepted,
                           s->last.refused, s->last.unanswered, s->last.skipped);
        }
        output->printf(", time aid %s, position aid %s",
                       s->time_aid == SML_AID_ACCEPTED    ? "ACCEPTED"
                       : s->time_aid == SML_AID_REFUSED   ? "REFUSED"
                       : s->time_aid == SML_AID_NO_ANSWER ? "NO_ANSWER"
                                                          : "NOT_SENT",
                       s->position_aid == SML_AID_ACCEPTED    ? "ACCEPTED"
                       : s->position_aid == SML_AID_REFUSED   ? "REFUSED"
                       : s->position_aid == SML_AID_NO_ANSWER ? "NO_ANSWER"
                                                              : "NOT_SENT");
        if (!assist_session_running(s))
        {
            output->printf(", ");
            print_ago(output, s->ended_ms);
        }
        output->printf(" (%lu sessions)\n", (unsigned long)a.sessions);
    }
    if (a.hint_sent)
    {
        uint16_t status;
        uint16_t detail;

        output->printf("Position hint: %.2f, %.2f, +/- %lu km (%s), ", a.hint.latitude_e7 / 1e7,
                       a.hint.longitude_e7 / 1e7, (unsigned long)(a.hint.accuracy_m / 1000U),
                       a.hint.source == SML_HINT_GNSS ? "GNSS" : "GEOIP");
        if (pic_link_answer(a.hint_token, &status, &detail))
        {
            output->printf("%s", pic_report_result_name(status));
            if (status == SML_RESULT_NACK)
            {
                output->printf(" (%s)", pic_report_error_name(detail));
            }
        }
        else
        {
            output->printf("sent");
        }
        output->printf("\n");
    }
    if (verbose)
    {
        output->printf("Server: https://%s%s\n", user_prefs_assist.server, user_prefs_assist.path);
        if (a.have_fetch)
        {
            output->printf("Request: %s\n", a.url);
            output->printf("  %lu bytes, free heap %lu before, %lu after; ",
                           (unsigned long)a.body_bytes, (unsigned long)a.heap_before,
                           (unsigned long)a.heap_after);
            net_timing_print(output, &a.timing);
        }
        if (a.have_set)
        {
            output->printf("  kept %u; not kept: %u bad, %u not for this family, %u duplicates, %u "
                           "no room, %u no memory\n",
                           a.store.count, a.store.bad, a.store.not_taken, a.store.duplicates,
                           a.store.full, a.store.no_memory);
        }
        output->printf("Link: %lu CMD-ASSIST sent, %lu answers\n",
                       (unsigned long)pic_link_stats()->assist_sent,
                       (unsigned long)pic_link_stats()->assist_answers);
    }
}

// The table, from what is known: orbits NULL when the receiver's holdings
// are not.
static void print_orb_table(Stream *output, const SML_GNSS_ORBITS_PAYLOAD *orbits)
{
    AssistPlanCounts counts;
    AssistHeld held;
    static uint16_t order[ASSIST_STORE_CAPACITY];
    uint32_t utc = 0;
    uint16_t count;

    if (orbits != NULL)
    {
        print_orbits(output, orbits);
    }
    else
    {
        output->printf("Receiver holds: not known\n");
    }
    if (a.fetching || !a.have_set)
    {
        output->printf("Set: %s\n", a.fetching ? "fetching" : "none held");
        return;
    }
    (void)utc_now(&utc);
    if (orbits != NULL)
    {
        assist_held_from_orbits(orbits, &held);
    }
    count = assist_plan(&a.store, orbits != NULL ? &held : NULL, utc, order, ASSIST_STORE_CAPACITY,
                        &counts);
    output->printf("%-8s %5s %5s %5s\n", "", "held", "have", "send");
    for (uint8_t system = 0; system < ASSIST_SYSTEMS; system++)
    {
        output->printf("%-8s %5u %5u %5u\n", assist_system_name(system), counts.held[system],
                       counts.have[system], counts.send[system]);
    }
    output->printf("%u frames to send (%u parameter sets); %u in the set no longer usable\n", count,
                   count != 0U ? counts.parameters : 0U, counts.expired);
}

// GNSS-ORBITS from a NAV-ORB poll in the last ASSIST_ORBITS_OLD_S.
static bool orbits_recent(SML_GNSS_ORBITS_PAYLOAD *orbits)
{
    return pic_link_get(SML_CLASS_GNSS, SML_GNSS_ORBITS, orbits, ORBITS_MAX_AGE_MS) &&
           (orbits->flags & SML_ORBITS_VALID) != 0U && orbits->age_s <= ASSIST_ORBITS_OLD_S;
}

// assist orb's answer: GNSS-ORBITS received since the poll was asked for,
// from a poll made since. Printed on every console (the asker may be gone).
static void orb_answer(uint32_t now_ms)
{
    SML_GNSS_ORBITS_PAYLOAD orbits;
    uint32_t since;

    if (!a.orb_waiting)
    {
        return;
    }
    since = now_ms - a.orb_asked_ms;
    if (pic_link_get(SML_CLASS_GNSS, SML_GNSS_ORBITS, &orbits, since) &&
        (orbits.flags & SML_ORBITS_VALID) != 0U && (uint32_t)orbits.age_s * 1000U <= since + 1000U)
    {
        a.orb_waiting = false;
        print_orb_table(console_stream(), &orbits);
    }
    else if (since >= ORB_ANSWER_WAIT_MS)
    {
        a.orb_waiting = false;
        console_printf("assist orb: no NAV-ORB from the receiver\n");
        print_orb_table(console_stream(), NULL);
    }
}

void assist_print_orb(Stream *output)
{
    SML_GNSS_ORBITS_PAYLOAD orbits;

    if (orbits_recent(&orbits))
    {
        print_orb_table(output, &orbits);
        return;
    }
    if (a.orb_waiting)
    {
        output->printf("assist orb: waiting for the receiver's NAV-ORB\n");
        return;
    }
    // Not known lately (the PIC polls by itself only without a fix): asked
    // now, quietly; the table follows when the answer comes.
    if (pic_link_request(SML_USER_GNSS, SML_GNSS_ORB_QUIET, NULL) == 0U)
    {
        output->printf("assist orb: the PIC cannot be asked now\n");
        print_orb_table(output, NULL);
        return;
    }
    a.orb_waiting = true;
    a.orb_asked_ms = millis();
    output->printf("assist orb: asking the receiver (NAV-ORB)\n");
}

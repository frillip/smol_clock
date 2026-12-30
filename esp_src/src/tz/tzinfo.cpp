#include "tzinfo.h"

#include <Preferences.h>

#include "../console/console.h"
#include "../net/net_connect.h"
#include "../net/net_task.h"
#include "../net/root_ca.h"
#include "../net/update_time.h"
#include "../net/wifi_link.h"
#include "../pic/pic_link.h"
#include "../pic/pic_report.h"
#include "../settings/nvs_cache.h"
#include "../settings/user_prefs.h"
#include "../timing/esp_time.h"
#include "../util/time_text.h"
#include "../version.h"
#include "lib/tzinfo_request.h"
#include "tz_state.h"

#define FIRST_FIX_WAIT_MS 60000U
#define RETRY_FIRST_S     300U
#define RETRY_MAX_S       3600U
#define RETRY_EMPTY_S     30U  // first retry while no schedule is held at all
#define RETRY_EMPTY_MAX_S 300U // ... doubling to this
#define MOVE_RECHECK_MS   60000U
#define RESEND_MS         600000U
#define HELD_RESEND_MS    5000U
#define REFRESH_MIN_S     900U
#define HTTP_TIMEOUT_MS   8000U
#define BODY_MAX_BYTES    8192U     // a v1 answer is under 1 KB
#define NVS_NAMESPACE     "TZINFO"  // in the cache partition (nvs_cache.h)
#define NVS_KEY_ZONE      "ZONE_V3" // CachedZone: the latest answer by position or GeoIP
#define NVS_KEY_PIN       "PIN_V3"  // CachedZone: the latest answer for a pinned zone
#define NVS_KEY_LEAP      "LEAP_V2" // TzinfoLeap
// The layouts before, no longer read: removed at start.
#define NVS_KEY_OLD_1 "SCHED_V1" // in the default partition
#define NVS_KEY_OLD_2 "SCHED_V2" // in the cache partition, this and the next
#define NVS_KEY_OLD_3 "LEAP_V1"
#define QUERY_BYTES   160 // a pinned zone of TZINFO_ZONE_BYTES, every byte escaped

typedef struct
{
    bool have;          // a position to send
    TzinfoPlace place;  // as sent: rounded
    int32_t raw_lat_e7; // as the receiver gave it
    int32_t raw_lon_e7;
} Position;

// FLASH: the schedule as cached, stored as these bytes. If a size below
// changes, or a struct's fields do (TZINFO_SCHEDULE_LAYOUT), a stored record
// would be read wrong: give the key a new name, and the old one to load().
typedef struct
{
    TzinfoSchedule schedule;
    TzinfoDetails details;
} CachedZone;
static_assert(TZINFO_SCHEDULE_LAYOUT == 1 && sizeof(TzinfoSchedule) == 236 &&
                  sizeof(TzinfoDetails) == 128,
              "NVS_KEY_ZONE and NVS_KEY_PIN need new names");
static_assert(sizeof(TzinfoLeap) == 28, "NVS_KEY_LEAP needs a new name");

typedef struct
{
    TzinfoSchedule schedule; // held: cached or looked up
    TzinfoDetails details;   // ... and what its answer said of itself
    TzinfoLeap leap;         // the server's leap seconds, from the latest good lookup
    bool looked_up;          // since start
    bool last_ok;
    char last_error[96];
    char last_address[48]; // the server's address the latest lookup connected to
    uint32_t updated_utc;
    uint32_t lookups;
    uint32_t failures;
    uint32_t network_since_ms;
    uint32_t next_lookup_ms;
    uint32_t refresh_s; // after the latest success
    uint32_t retry_s;
    uint32_t empty_retry_s; // ... while no schedule is held
    bool force;             // look up as soon as the network is up: no wait for a fix
    bool force_asked;       // ... for someone at the console: its result always shown
    bool kept;              // tz.schedule is a kept answer brought back, not said yet
    uint32_t last_move_check_ms;
    Position used; // the position of the latest lookup
    bool send_now;
    uint32_t last_sent_ms;
    uint32_t sent;
    // A lookup in the network task (net_task.h): its job, the position it
    // asked for, whether it only checks (tz lookup check: printed, not
    // applied), and whether someone asked for it (the result always shown).
    bool pending;
    uint32_t job;
    Position pending_position;
    char pending_zone[TZ_ZONE_SIZE]; // the pin it asked for, "" for none
    bool pending_check;
    bool pending_asked;
    // Due, but the clock not set for certificates yet (net_task_clock_ready):
    // started the pass it is, not failed and backed off.
    bool waiting_clock;
} TzInfo;

static TzInfo tz;
// The latest lookup's parts, timed (net_connect.h), from the network task's
// result: outside tz, which is cleared with memset (IPAddress has a vtable).
static NetTiming lookup_timing;

// The PIC reports no GNSS receiver at all: no point waiting for a fix.
static bool receiver_absent(void)
{
    SML_TIME_GNSS_PAYLOAD gnss;

    return pic_link_get(SML_CLASS_TIME, SML_TIME_GNSS, &gnss, PIC_LINK_STATE_TIMEOUT_MS) &&
           (gnss.flags & SML_GNSS_DETECTED) == 0;
}

// A zone pinned by name: asked for by name, no position involved.
static bool pinned(void)
{
    return user_prefs_tz_zone[0] != '\0';
}

static Position current_position(void)
{
    Position position;
    SML_TIME_GNSS_PAYLOAD gnss;
    int32_t precision = user_prefs.fields.rtzinfo.gnss_accuracy;

    memset(&position, 0, sizeof(position));
    if (precision < 0 || pinned() ||
        !pic_link_get(SML_CLASS_TIME, SML_TIME_GNSS, &gnss, PIC_LINK_STATE_TIMEOUT_MS) ||
        (gnss.flags & (SML_GNSS_POSITION_VALID | SML_GNSS_FIX_OK)) !=
            (SML_GNSS_POSITION_VALID | SML_GNSS_FIX_OK))
    {
        return position;
    }
    position.have =
        tzinfo_place_from(&position.place, gnss.latitude_e7, gnss.longitude_e7, (uint8_t)precision);
    position.raw_lat_e7 = gnss.latitude_e7;
    position.raw_lon_e7 = gnss.longitude_e7;
    return position;
}

// Moved since the position used: a whole rounding step away from it (half a
// step of hysteresis, so a clock on a rounding boundary does not flap), or a
// fix now where the last lookup had none.
static bool has_moved(const Position *now, const Position *used)
{
    if (!now->have)
    {
        return false;
    }
    if (!used->have || used->place.decimals != now->place.decimals)
    {
        return true;
    }
    return tzinfo_place_left(&used->place, now->raw_lat_e7, now->raw_lon_e7);
}

static String lookup_url(const Position *position)
{
    char query[QUERY_BYTES] = "";

    if (pinned())
    {
        // A name that cannot be asked for: the server's "unknown_zone", never
        // a lookup by GeoIP in its place.
        if (tzinfo_query_zone(query, sizeof(query), user_prefs_tz_zone) == 0)
        {
            strcpy(query, "?zone=");
        }
    }
    else if (position->have)
    {
        (void)tzinfo_query_place(query, sizeof(query), &position->place);
    }
    return String("https://") + net_url_host(user_prefs.fields.rtzinfo.server) +
           user_prefs.fields.rtzinfo.path + query;
}

/*
 * A lookup started in the network task (net_task.h): the console, SML and
 * Telnet carry on while it connects (a handshake takes the ESP32 about
 * 2.4 s) and waits for the server. False, with *why, if it cannot start:
 * the task busy (with the updater's work; an automatic lookup is tried
 * again on a later pass), or a check running.
 */
static bool start_lookup(const Position *position, bool check, bool asked, const char **why)
{
    NetJob job;
    String url = lookup_url(position);

    *why = "busy, try again shortly";
    if (tz.pending)
    {
        if (!check && !tz.pending_check)
        {
            tz.pending_asked |= asked; // one already running: its result will do
            return true;
        }
        *why = "another lookup is running, try again shortly";
        return false;
    }
    memset(&job, 0, sizeof(job));
    if (url.length() >= sizeof(job.url))
    {
        *why = "URL too long";
        return false;
    }
    snprintf(job.url, sizeof(job.url), "%s", url.c_str());
    job.ca = root_ca_pem;
    job.timeout_ms = HTTP_TIMEOUT_MS;
    job.max_body = BODY_MAX_BYTES;
    if (!net_task_start(&job, &tz.job))
    {
        return false;
    }
    tz.pending = true;
    tz.pending_position = *position;
    memcpy(tz.pending_zone, user_prefs_tz_zone, sizeof(tz.pending_zone));
    tz.pending_check = check;
    tz.pending_asked = asked;
    tz.lookups++;
    return true;
}

// A finished lookup's result, parsed. True with *response filled; else
// tz.last_error says why.
static bool parse_result(const NetResult *done, TzinfoResponse *response)
{
    TzinfoParseResult parsed;
    char why[48];

    lookup_timing = done->timing;
    if (done->get.have_address)
    {
        snprintf(tz.last_address, sizeof(tz.last_address), "%s",
                 done->get.address.toString().c_str());
    }
    if (done->get.result == NET_GET_NO_CONNECTION)
    {
        snprintf(tz.last_error, sizeof(tz.last_error), "no connection to %.70s",
                 user_prefs.fields.rtzinfo.server);
        return false;
    }
    if (done->get.result != NET_GET_OK)
    {
        net_get_describe(&done->get, why, sizeof(why));
        snprintf(tz.last_error, sizeof(tz.last_error), "HTTP: %s", why);
        return false;
    }
    if (done->body == NULL)
    {
        snprintf(tz.last_error, sizeof(tz.last_error), "out of memory");
        return false;
    }
    tzinfo_response_start(response);
    (void)tzinfo_response_feed(response, done->body, done->body_length);
    parsed = tzinfo_response_finish(response);
    if (done->get.status != 200 || parsed != TZINFO_PARSE_OK)
    {
        snprintf(tz.last_error, sizeof(tz.last_error), "HTTP %d, %s%s%s", done->get.status,
                 tzinfo_parse_result_name(parsed), response->error_code[0] != '\0' ? ": " : "",
                 response->error_code);
        return false;
    }
    return true;
}

// FLASH: the schedule and the leap object are cached in the cache
// partition: lost without harm, fetched again. Without it (an image on the
// older partition table) nothing is cached.
static void save(const char *key, const void *data, size_t size)
{
    Preferences store;

    if (!nvs_cache_ready() || !store.begin(NVS_NAMESPACE, false, NVS_CACHE_PARTITION))
    {
        return;
    }
    store.putBytes(key, data, size);
    store.end();
}

static bool load_one(Preferences *store, const char *key, void *data, size_t size)
{
    return store->getBytesLength(key) == size && store->getBytes(key, data, size) == size;
}

// A record in a layout no longer read, removed: once, as it is then gone.
static void forget(const char *key, const char *partition)
{
    Preferences store;
    bool old;

    if (!store.begin(NVS_NAMESPACE, true, partition))
    {
        return;
    }
    old = store.isKey(key);
    store.end();
    if (old && store.begin(NVS_NAMESPACE, false, partition))
    {
        store.remove(key);
        store.end();
    }
}

// The answer kept for the zone setting as it is now, to tz.schedule: the
// pinned zone's, or the latest by position or GeoIP. False, and nothing
// changed, if there is none, or it is what is held (issued later, then: the
// record is written only when an answer differs).
static bool load_zone(void)
{
    Preferences store;
    CachedZone cached;
    bool have;

    if (!nvs_cache_ready() || !store.begin(NVS_NAMESPACE, true, NVS_CACHE_PARTITION))
    {
        return false;
    }
    have = load_one(&store, pinned() ? NVS_KEY_PIN : NVS_KEY_ZONE, &cached, sizeof(cached));
    store.end();
    // TRUST: a cached record is checked as far as it can be; zone strings
    // are terminated before use.
    if (!have || !cached.schedule.valid || cached.schedule.count < 1 ||
        cached.schedule.count > TZINFO_SCHEDULE_ENTRIES)
    {
        return false;
    }
    cached.schedule.zone[sizeof(cached.schedule.zone) - 1] = '\0';
    cached.schedule.posix[sizeof(cached.schedule.posix) - 1] = '\0';
    cached.details.geoip_zone[sizeof(cached.details.geoip_zone) - 1] = '\0';
    cached.details.tzdata[sizeof(cached.details.tzdata) - 1] = '\0';
    cached.details.boundary[sizeof(cached.details.boundary) - 1] = '\0';
    // Another pin's; or a pin's under NVS_KEY_ZONE, where the first firmware
    // with that key put both.
    if (pinned() ? strcmp(cached.schedule.zone, user_prefs_tz_zone) != 0
                 : cached.schedule.source == TZINFO_SOURCE_PINNED)
    {
        return false;
    }
    if (tzinfo_schedule_same(&cached.schedule, &tz.schedule))
    {
        return false;
    }
    tz.schedule = cached.schedule;
    tz.details = cached.details;
    return true;
}

static void load(Stream *output)
{
    Preferences store;
    TzinfoLeap leap;
    bool have_leap;

    forget(NVS_KEY_OLD_1, NULL);
    if (nvs_cache_ready())
    {
        forget(NVS_KEY_OLD_2, NVS_CACHE_PARTITION);
        forget(NVS_KEY_OLD_3, NVS_CACHE_PARTITION);
    }
    if (load_zone())
    {
        tz.schedule.source = TZINFO_SOURCE_CACHE;
        output->printf("Time zone: %s (cached)\n", tz.schedule.zone);
    }
    if (!nvs_cache_ready() || !store.begin(NVS_NAMESPACE, true, NVS_CACHE_PARTITION))
    {
        return;
    }
    have_leap = load_one(&store, NVS_KEY_LEAP, &leap, sizeof(leap));
    store.end();
    if (have_leap)
    {
        tz.leap = leap; // used only if still valid and unexpired (lib/tzinfo_leap.h)
    }
}

static void schedule_next(bool ok)
{
    uint32_t delay_s;

    if (ok)
    {
        delay_s = tz.refresh_s;
        tz.retry_s = RETRY_FIRST_S;
        tz.empty_retry_s = RETRY_EMPTY_S;
    }
    else if (!tz.schedule.valid)
    {
        // Nothing to give the PIC, which shows UTC meanwhile: retry soon.
        delay_s = tz.empty_retry_s;
        tz.empty_retry_s =
            tz.empty_retry_s * 2 > RETRY_EMPTY_MAX_S ? RETRY_EMPTY_MAX_S : tz.empty_retry_s * 2;
    }
    else
    {
        delay_s = tz.retry_s;
        tz.retry_s = tz.retry_s * 2 > RETRY_MAX_S ? RETRY_MAX_S : tz.retry_s * 2;
    }
    tz.next_lookup_ms = millis() + delay_s * 1000;
}

// Applies a lookup's result: keeps it, and saves and sends it if it differs.
// The leap object is kept whatever it says: leap.cpp judges it.
static void apply(const TzinfoResponse *response, Stream *output)
{
    const TzinfoSchedule *result = &response->schedule;
    uint32_t interval = user_prefs.fields.rtzinfo.interval;
    uint32_t validity = result->refresh_utc > result->generated_utc
                            ? result->refresh_utc - result->generated_utc
                            : REFRESH_MIN_S;
    bool changed = !tzinfo_schedule_same(result, &tz.schedule);

    tz.refresh_s = validity < interval ? validity : interval;
    if (tz.refresh_s < REFRESH_MIN_S)
    {
        tz.refresh_s = REFRESH_MIN_S;
    }
    tz.schedule = *result;
    tz.details = response->details;
    tz.updated_utc = result->generated_utc;
    if (changed)
    {
        CachedZone cached;

        output->printf("Time zone: %s (%s)\n", result->zone,
                       pic_report_tz_source_name(result->source));
        cached.schedule = tz.schedule;
        cached.details = tz.details;
        save(result->source == TZINFO_SOURCE_PINNED ? NVS_KEY_PIN : NVS_KEY_ZONE, &cached,
             sizeof(cached));
        tz.send_now = true;
    }
    if (memcmp(&response->leap, &tz.leap, sizeof(tz.leap)) != 0)
    {
        tz.leap = response->leap;
        save(NVS_KEY_LEAP, &tz.leap, sizeof(tz.leap));
    }
}

static void print_schedule(Stream *output, const TzinfoSchedule *schedule,
                           const TzinfoDetails *details);
static void print_leap(Stream *output, const TzinfoLeap *leap);

// A lookup's result taken from the network task, applied (or, for a
// check, printed).
static void finish_lookup(void)
{
    NetResult done;
    TzinfoResponse response; // about 700 bytes, on loop()'s stack
    Stream *output = console_stream();
    bool ok;

    if (!tz.pending || !net_task_take(tz.job, &done))
    {
        return;
    }
    tz.pending = false;
    if (done.get.result == NET_GET_CLOCK && !tz.pending_check)
    {
        // Not tried: the clock lost a race with the start. Again once it is
        // set, neither a failure nor a back-off.
        net_task_release(&done);
        tz.lookups--;
        tz.waiting_clock = true;
        tz.next_lookup_ms = millis();
        return;
    }
    if (!tz.pending_check && strcmp(tz.pending_zone, user_prefs_tz_zone) != 0)
    {
        // The zone setting changed while it ran: an answer to the old
        // question, dropped, and the new one asked at once.
        net_task_release(&done);
        tz.looked_up = false;
        tz.force = true;
        tz.force_asked |= tz.pending_asked;
        return;
    }
    ok = parse_result(&done, &response);
    net_task_release(&done);
    if (tz.pending_check)
    {
        if (!ok)
        {
            output->printf("tz lookup check failed: %s\n", tz.last_error);
            return;
        }
        print_schedule(output, &response.schedule, &response.details);
        print_leap(output, &response.leap);
        output->printf("(not applied: use \"tz lookup\")\n");
        return;
    }
    tz.looked_up = true;
    tz.force = false;
    tz.force_asked = false;
    tz.last_ok = ok;
    tz.used = tz.pending_position;
    if (ok)
    {
        bool changed = !tzinfo_schedule_same(&response.schedule, &tz.schedule);

        tz.last_error[0] = '\0';
        apply(&response, output);
        if (!changed && tz.pending_asked)
        {
            output->printf("Time zone: %s (%s), unchanged\n", response.schedule.zone,
                           pic_report_tz_source_name(response.schedule.source));
        }
    }
    else
    {
        tz.failures++;
    }
    schedule_next(ok);
    if (!ok)
    {
        output->printf("Time zone lookup failed: %s, again in %lu s\n", tz.last_error,
                       (unsigned long)((tz.next_lookup_ms - millis()) / 1000));
    }
}

bool tzinfo_update(Stream *output)
{
    Position position = current_position();
    const char *why;

    if (!start_lookup(&position, false, true, &why))
    {
        output->printf("Time zone lookup: %s\n", why);
        return false;
    }
    return true; // the result printed when it arrives (finish_lookup)
}

static void print_schedule(Stream *output, const TzinfoSchedule *schedule,
                           const TzinfoDetails *details)
{
    uint8_t index;

    output->printf("Zone:     %s (%s%s)\n", schedule->zone,
                   pic_report_tz_source_name(schedule->source),
                   schedule->ambiguous ? ", AMBIGUOUS" : "");
    output->printf("Issued:   ");
    time_print_utc(output, schedule->generated_utc);
    output->printf(", refresh by ");
    time_print_utc(output, schedule->refresh_utc);
    output->printf("\n");
    for (index = 0; index < schedule->count; index++)
    {
        const TzinfoEntry *entry = &schedule->entries[index];

        output->printf("%s ", index == 0 ? "From:    " : "         ");
        if (entry->utc_seconds == 0)
        {
            output->printf("%-20s", "(before the data)");
        }
        else
        {
            time_print_utc(output, entry->utc_seconds);
        }
        output->printf("  UTC");
        time_print_offset(output, tzinfo_entry_offset(entry));
        output->printf(" (base ");
        time_print_offset(output, entry->base_offset_s);
        output->printf(", DST ");
        time_print_offset(output, entry->dst_offset_s);
        output->printf(" %s)\n", entry->dst_active ? "on" : "off");
    }
    output->printf("Horizon:  ");
    if (schedule->horizon_end_utc == TZINFO_FOREVER)
    {
        output->printf("open\n");
    }
    else
    {
        time_print_utc(output, schedule->horizon_end_utc);
        output->printf("\n");
    }
    output->printf("Rule:     %s\n", schedule->posix[0] != '\0' ? schedule->posix : "none");
    if (details->have_location)
    {
        output->printf("For:      %.4f, %.4f, within %lu m\n", details->lat_e7 / 1e7,
                       details->lon_e7 / 1e7, (unsigned long)details->radius_m);
    }
    if (details->geoip_mismatch)
    {
        output->printf("GeoIP:    %s (the network's address is placed elsewhere)\n",
                       details->geoip_zone[0] != '\0' ? details->geoip_zone : "another zone");
    }
    if (details->tzdata[0] != '\0')
    {
        output->printf("Data:     tzdata %s, %s\n", details->tzdata,
                       details->boundary[0] != '\0' ? details->boundary : "?");
    }
}

// The server's leap object as received.
static void print_leap(Stream *output, const TzinfoLeap *leap)
{
    output->printf("Leap:     ");
    if (!leap->present)
    {
        output->printf("none from the server\n");
        return;
    }
    if (leap->have_dtai)
    {
        output->printf("TAI-UTC %d s since ", leap->dtai);
        time_print_utc(output, leap->since_utc);
    }
    else
    {
        output->printf("no value");
    }
    if (leap->have_next)
    {
        output->printf(", %d s from ", leap->next_dtai);
        time_print_utc(output, leap->next_utc);
    }
    output->printf(", file %s, hash %s, expires ", leap->file_valid ? "valid" : "INVALID",
                   leap->hash_valid ? "valid" : "INVALID");
    time_print_utc(output, leap->expires_utc);
    output->printf("\n");
}

bool tzinfo_check(Stream *output)
{
    Position position = current_position();

    const char *why;

    if (tz.pending)
    {
        output->printf("tz lookup check: a lookup is running, try again shortly\n");
        return false;
    }
    output->printf("GET %s\n", lookup_url(&position).c_str());
    if (!start_lookup(&position, true, true, &why))
    {
        output->printf("tz lookup check: %s\n", why);
        return false;
    }
    return true; // printed when it arrives (finish_lookup)
}

void tzinfo_set_enabled(bool enabled)
{
    user_prefs.fields.rtzinfo.flags.enabled = enabled;
    if (enabled)
    {
        tz.looked_up = false;
        tz.force = true; // at once: whoever enabled it wants to see it work
        tz.send_now = true;
    }
}

void tzinfo_set_server(const char *server)
{
    user_prefs_set_string(user_prefs.fields.rtzinfo.server, server);
}

void tzinfo_set_path(const char *path)
{
    String value = path;

    if (!value.startsWith("/"))
    {
        value = "/" + value;
    }
    user_prefs_set_string(user_prefs.fields.rtzinfo.path, value.c_str());
}

bool tzinfo_set_zone(const char *name)
{
    if (name != NULL && name[0] != '\0' && !user_prefs_tz_zone_valid(name))
    {
        return false;
    }
    memset(user_prefs_tz_zone, 0, sizeof(user_prefs_tz_zone));
    if (name != NULL)
    {
        strlcpy(user_prefs_tz_zone, name, sizeof(user_prefs_tz_zone));
    }
    // The answer held is for the other setting. The one kept for this, if
    // any, serves until the server answers. WIRE: with its own source, not
    // CACHE: the PIC takes a schedule older than its own only from another
    // source, and a pin's and an automatic one always differ.
    if (load_zone())
    {
        tz.kept = true;
        tz.send_now = true;
    }
    // Asked for at once, by name or by position.
    tz.looked_up = false;
    tz.force = true;
    tz.force_asked = true;
    tz.retry_s = RETRY_FIRST_S; // a new question: no old back-off
    tz.empty_retry_s = RETRY_EMPTY_S;
    tz.used.have = false;
    return true;
}

void tzinfo_lookup_state(char *text, size_t size)
{
    text[0] = '\0';
    if (!user_prefs.fields.rtzinfo.flags.enabled)
    {
        snprintf(text, size, "lookups off");
    }
    else if (tz.network_since_ms == 0)
    {
        snprintf(text, size, "offline: lookups wait for the network");
    }
    else if (tz.waiting_clock)
    {
        snprintf(text, size, "waiting for the time (certificates)");
    }
    else if (tz.pending || tz.force)
    {
        snprintf(text, size, "looking up");
    }
    else if (tz.lookups != 0 && !tz.last_ok)
    {
        int32_t due = (int32_t)(tz.next_lookup_ms - millis()) / 1000;

        snprintf(text, size, "last lookup failed (%s), again in %ld s", tz.last_error,
                 (long)(due < 0 ? 0 : due));
    }
}

void tzinfo_init(Stream *output)
{
    memset(&tz, 0, sizeof(tz));
    tz.retry_s = RETRY_FIRST_S;
    tz.empty_retry_s = RETRY_EMPTY_S;
    tz.refresh_s = user_prefs.fields.rtzinfo.interval;
    tz.send_now = true;
    load(output);
    // With nothing cached, the PIC has nothing to show but UTC: GeoIP at
    // once, and GNSS refines it when a fix arrives (has_moved()).
    tz.force = !tz.schedule.valid;
}

// How long to leave the network to this clock's daily update yet, s.
static uint32_t update_quiet_s(void)
{
    uint32_t local;

    if (!user_prefs.fields.updater.flags.auto_enabled || !tzinfo_local_now(&local))
    {
        return 0U;
    }
    return update_time_quiet_s(local,
                               update_time_start_s(user_prefs.fields.updater.flags.auto_time,
                                                   wifi_link_clock_id()));
}

static bool lookup_due(void)
{
    uint32_t now = millis();
    Position position;

    if (tz.network_since_ms == 0)
    {
        tz.network_since_ms = now == 0 ? 1 : now;
    }
    position = current_position();
    if (!tz.looked_up)
    {
        // Wait a little for a GNSS fix before falling back to GeoIP, unless
        // there is no receiver, no position is ever sent, or it is wanted now.
        return tz.force || position.have || user_prefs.fields.rtzinfo.gnss_accuracy < 0 ||
               pinned() || receiver_absent() || now - tz.network_since_ms > FIRST_FIX_WAIT_MS;
    }
    if ((int32_t)(now - tz.next_lookup_ms) >= 0)
    {
        uint32_t wait_s = tz.schedule.valid ? update_quiet_s() : 0U;

        // Not across the daily update. The day after one, the lookup would
        // otherwise fall due just then: a day after the restart it ended in.
        if (wait_s != 0U)
        {
            tz.next_lookup_ms = now + wait_s * 1000U;
            return false;
        }
        return true;
    }
    // Moved (or a fix arrived after a GeoIP lookup): only after a good lookup,
    // and at most once a minute.
    if (tz.last_ok && has_moved(&position, &tz.used) &&
        now - tz.last_move_check_ms > MOVE_RECHECK_MS)
    {
        tz.last_move_check_ms = now;
        return true;
    }
    return false;
}

static void send_state(void)
{
    SML_STAT_UI_PAYLOAD ui;
    SML_TZ_STATE_PAYLOAD state;
    uint32_t now = millis();
    uint32_t utc;
    bool held_clear;
    bool have_now;

    if (!tz.schedule.valid || !pic_link_is_sml())
    {
        return;
    }
    held_clear = pic_link_get(SML_CLASS_STAT, SML_STAT_UI, &ui, PIC_LINK_STATE_TIMEOUT_MS) &&
                 (ui.flags & SML_UI_TZ_HELD) == 0;
    if (!tz.send_now && !(held_clear && now - tz.last_sent_ms > HELD_RESEND_MS) &&
        now - tz.last_sent_ms < RESEND_MS)
    {
        return;
    }
    have_now = esp_time_utc_now(&utc);
    tz_state_from_schedule(&tz.schedule, have_now, utc, &state);
    pic_link_send(SML_CLASS_TZ, SML_TZ_STATE, &state);
    tz.send_now = false;
    tz.last_sent_ms = now;
    tz.sent++;
}

void tzinfo_service(bool network_up)
{
    finish_lookup(); // even disabled meanwhile: the task's result is ours to take
    if (!user_prefs.fields.rtzinfo.flags.enabled)
    {
        return;
    }
    if (tz.kept)
    {
        console_stream()->printf("Time zone: %s (%s), kept from an earlier lookup\n",
                                 tz.schedule.zone, pic_report_tz_source_name(tz.schedule.source));
        tz.kept = false;
    }
    if (!network_up)
    {
        tz.network_since_ms = 0;
    }
    else if (!tz.pending && lookup_due())
    {
        Position position = current_position();

        const char *why;

        // Not before the clock is set for certificates: at once after
        // (the PIC's time, after an ESP restart alone, or NTP).
        tz.waiting_clock = !net_task_clock_ready();
        if (!tz.waiting_clock)
        {
            // Busy (the updater's work): due still, so tried on a later pass.
            (void)start_lookup(&position, false, tz.force_asked, &why);
        }
    }
    send_state();
}

const TzinfoSchedule *tzinfo_schedule(void)
{
    return &tz.schedule;
}

const TzinfoDetails *tzinfo_details(void)
{
    return &tz.details;
}

const TzinfoLeap *tzinfo_leap(void)
{
    return &tz.leap;
}

bool tzinfo_last_ok(void)
{
    return tz.last_ok;
}

uint32_t tzinfo_updated_utc(void)
{
    return tz.last_ok ? tz.updated_utc : 0;
}

uint32_t tzinfo_refresh_utc(void)
{
    uint32_t utc;

    if (!esp_time_utc_now(&utc) || !tz.looked_up)
    {
        return 0;
    }
    return utc + (uint32_t)((int32_t)(tz.next_lookup_ms - millis()) / 1000);
}

bool tzinfo_local_now(uint32_t *local_seconds)
{
    SML_STAT_UI_PAYLOAD ui;
    uint32_t utc;
    int32_t offset = 0;

    if (!esp_time_utc_now(&utc))
    {
        return false;
    }
    if (pic_link_get(SML_CLASS_STAT, SML_STAT_UI, &ui, PIC_LINK_STATE_TIMEOUT_MS) &&
        (ui.flags & SML_UI_LOCAL_VALID))
    {
        offset = ui.base_offset_s + ((ui.flags & SML_UI_DST_ACTIVE) ? ui.dst_offset_s : 0);
    }
    else if (tz.schedule.valid)
    {
        offset = tzinfo_entry_offset(tzinfo_schedule_entry_at(&tz.schedule, utc));
    }
    *local_seconds = (uint32_t)((int64_t)utc + offset);
    return true;
}

// One line: the zone, its offset now and its next change.
static void print_brief(Stream *output)
{
    const TzinfoEntry *next;
    uint32_t utc;

    output->printf("Zone:     ");
    if (!tz.schedule.valid)
    {
        output->printf("NONE (lookups %s)", user_prefs.fields.rtzinfo.flags.enabled ? "ON" : "OFF");
    }
    else
    {
        output->printf("%s (%s%s)", tz.schedule.zone, pic_report_tz_source_name(tz.schedule.source),
                       tz.schedule.ambiguous ? ", AMBIGUOUS" : "");
        if (esp_time_utc_now(&utc))
        {
            output->printf(", UTC");
            time_print_offset(output,
                              tzinfo_entry_offset(tzinfo_schedule_entry_at(&tz.schedule, utc)));
            next = tzinfo_schedule_next(&tz.schedule, utc);
            if (next != NULL)
            {
                output->printf(", changes ");
                time_print_utc(output, next->utc_seconds);
            }
        }
    }
    if (tz.last_error[0] != '\0')
    {
        output->printf(", last lookup failed: %s", tz.last_error);
    }
    output->printf("\n");
}

void tzinfo_print(Stream *output, bool verbose)
{
    uint32_t now = millis();

    if (!verbose)
    {
        print_brief(output);
        return;
    }

    output->printf("Enabled:  %s, server %s%s",
                   user_prefs.fields.rtzinfo.flags.enabled ? "ON" : "OFF",
                   user_prefs.fields.rtzinfo.server, user_prefs.fields.rtzinfo.path);
    if (tz.last_address[0] != '\0')
    {
        output->printf(" (%s)", tz.last_address);
    }
    output->printf("\n");
    output->printf("Location: ");
    if (pinned())
    {
        output->printf("none sent: zone %s pinned\n", user_prefs_tz_zone);
    }
    else if (user_prefs.fields.rtzinfo.gnss_accuracy < 0)
    {
        output->printf("never sent (GeoIP only)\n");
    }
    else
    {
        output->printf("GNSS to %ld decimal place%s, else GeoIP\n",
                       (long)user_prefs.fields.rtzinfo.gnss_accuracy,
                       user_prefs.fields.rtzinfo.gnss_accuracy == 1 ? "" : "s");
    }
    if (tz.schedule.valid)
    {
        print_schedule(output, &tz.schedule, &tz.details);
    }
    else
    {
        output->printf("No schedule held\n");
    }
    print_leap(output, &tz.leap);
    output->printf("Lookups:  %lu, %lu failed", (unsigned long)tz.lookups,
                   (unsigned long)tz.failures);
    if (tz.looked_up)
    {
        int32_t due = (int32_t)(tz.next_lookup_ms - now) / 1000;

        output->printf(", next in %ld s", (long)(due < 0 ? 0 : due));
    }
    if (tz.waiting_clock)
    {
        output->printf(", waiting for the time (certificates)");
    }
    if (user_prefs.fields.rtzinfo.flags.enabled && tz.network_since_ms == 0)
    {
        output->printf(", OFFLINE: waiting for the network");
    }
    output->printf("\n");
    if (lookup_timing.have)
    {
        output->printf("Took:     ");
        net_timing_print(output, &lookup_timing);
    }
    if (tz.last_error[0] != '\0')
    {
        output->printf("Last error: %s\n", tz.last_error);
    }
    output->printf("TZ-STATE: %lu sent\n", (unsigned long)tz.sent);
}

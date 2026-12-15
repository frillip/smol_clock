#include "tzinfo.h"

#include <Preferences.h>
#include <stdlib.h>

#include "../console/console.h"
#include "../net/net_connect.h"
#include "../net/net_task.h"
#include "../net/root_ca.h"
#include "../pic/pic_link.h"
#include "../pic/pic_report.h"
#include "../settings/nvs_cache.h"
#include "../settings/user_prefs.h"
#include "../timing/esp_time.h"
#include "../util/time_text.h"
#include "../version.h"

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
#define BODY_MAX_BYTES    8192U      // a v1 answer is under 1 KB
#define NVS_NAMESPACE     "TZINFO"   // in the cache partition (nvs_cache.h)
#define NVS_KEY_SCHEDULE  "SCHED_V2" // TzSchedule, as of the tz-object layout
#define NVS_KEY_LEAP      "LEAP_V1"  // TzLeap
#define NVS_KEY_OLD       "SCHED_V1" // the layout before, in the default partition

typedef struct
{
    bool have;      // a position to send
    int32_t lat_e7; // rounded to the precision
    int32_t lon_e7;
    int32_t raw_lat_e7; // as the receiver gave it
    int32_t raw_lon_e7;
    int8_t precision;
} Position;

typedef struct
{
    TzSchedule schedule; // held: cached or looked up
    TzLeap leap;         // the server's leap seconds, from the latest good lookup
    bool looked_up;      // since start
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

static int32_t power10(int8_t exponent)
{
    int32_t value = 1;

    while (exponent-- > 0)
    {
        value *= 10;
    }
    return value;
}

// Rounds 1e-7 degrees to precision decimal places, still in 1e-7 degrees.
static int32_t round_e7(int32_t value, int8_t precision)
{
    int32_t step = power10((int8_t)(7 - precision));
    int64_t magnitude = value < 0 ? -(int64_t)value : value;
    int64_t rounded = (magnitude + step / 2) / step * step;

    return (int32_t)(value < 0 ? -rounded : rounded);
}

// A rounded value as "51.5", "-0.1": no floating point, so the digits are
// exactly the rounding.
static void format_e7(char *text, size_t size, int32_t value, int8_t precision)
{
    int64_t magnitude = (value < 0 ? -(int64_t)value : value) / power10((int8_t)(7 - precision));
    char fraction[8];
    int8_t digit;

    for (digit = (int8_t)(precision - 1); digit >= 0; digit--)
    {
        fraction[digit] = (char)('0' + magnitude % 10);
        magnitude /= 10;
    }
    fraction[precision] = '\0';
    snprintf(text, size, "%s%lld%s%s", value < 0 ? "-" : "", (long long)magnitude,
             precision > 0 ? "." : "", fraction);
}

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
    Position position = {false, 0, 0, 0, 0, 0};
    SML_TIME_GNSS_PAYLOAD gnss;
    int32_t precision = user_prefs.fields.rtzinfo.gnss_accuracy;

    if (precision < 0 || pinned() ||
        !pic_link_get(SML_CLASS_TIME, SML_TIME_GNSS, &gnss, PIC_LINK_STATE_TIMEOUT_MS) ||
        (gnss.flags & (SML_GNSS_POSITION_VALID | SML_GNSS_FIX_OK)) !=
            (SML_GNSS_POSITION_VALID | SML_GNSS_FIX_OK))
    {
        return position;
    }
    position.have = true;
    position.precision = (int8_t)precision;
    position.raw_lat_e7 = gnss.latitude_e7;
    position.raw_lon_e7 = gnss.longitude_e7;
    position.lat_e7 = round_e7(gnss.latitude_e7, position.precision);
    position.lon_e7 = round_e7(gnss.longitude_e7, position.precision);
    return position;
}

// Moved since the position used: a whole rounding step away from it (half a
// step of hysteresis, so a clock on a rounding boundary does not flap), or a
// fix now where the last lookup had none.
static bool has_moved(const Position *now, const Position *used)
{
    int64_t step = power10((int8_t)(7 - now->precision));

    if (!now->have)
    {
        return false;
    }
    if (!used->have || used->precision != now->precision)
    {
        return true;
    }
    return llabs((int64_t)now->raw_lat_e7 - used->lat_e7) > step ||
           llabs((int64_t)now->raw_lon_e7 - used->lon_e7) > step;
}

static String lookup_url(const Position *position)
{
    String url = String("https://") + net_url_host(user_prefs.fields.rtzinfo.server) +
                 user_prefs.fields.rtzinfo.path;

    if (pinned())
    {
        // WIRE: zone names are A-Z a-z 0-9 / _ + - (user_prefs_tz_zone_valid());
        // only '+' needs encoding (Etc/GMT+12).
        url += "?zone=";
        for (const char *c = user_prefs_tz_zone; *c != '\0'; c++)
        {
            char one[2] = {*c, '\0'};

            url += *c == '+' ? "%2B" : one;
        }
    }
    else if (position->have)
    {
        char lat[24];
        char lon[24];

        format_e7(lat, sizeof(lat), position->lat_e7, position->precision);
        format_e7(lon, sizeof(lon), position->lon_e7, position->precision);
        // WIRE: prec, so the server knows the rounding cell exactly.
        url += String("?lat=") + lat + "&lon=" + lon + "&prec=" + String(position->precision);
    }
    return url;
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
    tz.pending_check = check;
    tz.pending_asked = asked;
    tz.lookups++;
    return true;
}


// A finished lookup's result, parsed. True with *result filled; else
// tz.last_error says why.
static bool parse_result(const NetResult *done, TzSchedule *result, TzLeap *leap)
{
    TzParseResult parsed;
    char message[64];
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
    parsed =
        tz_schedule_parse_v1(done->body, done->body_length, result, leap, message, sizeof(message));
    if (done->get.status != 200 || parsed != TZ_PARSE_OK)
    {
        snprintf(tz.last_error, sizeof(tz.last_error), "HTTP %d, %s%s%s", done->get.status,
                 tz_parse_name(parsed), message[0] != '\0' ? ": " : "", message);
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

static void load(Stream *output)
{
    Preferences store;
    TzSchedule cached;
    TzLeap leap;
    bool have_schedule;
    bool have_leap;

    // The schedule before the tz-object layout lived in the default
    // partition, in a form no longer read: removed once.
    if (store.begin(NVS_NAMESPACE, true))
    {
        bool old = store.isKey(NVS_KEY_OLD);

        store.end();
        if (old && store.begin(NVS_NAMESPACE, false))
        {
            store.remove(NVS_KEY_OLD);
            store.end();
        }
    }
    if (!nvs_cache_ready() || !store.begin(NVS_NAMESPACE, true, NVS_CACHE_PARTITION))
    {
        return;
    }
    have_schedule = load_one(&store, NVS_KEY_SCHEDULE, &cached, sizeof(cached));
    have_leap = load_one(&store, NVS_KEY_LEAP, &leap, sizeof(leap));
    store.end();
    // TRUST: a cached record is checked as far as it can be; zone strings
    // are terminated before use.
    if (have_schedule && cached.valid && cached.count >= 1 && cached.count <= TZ_SCHEDULE_ENTRIES)
    {
        cached.zone[sizeof(cached.zone) - 1] = '\0';
        cached.geoip_zone[sizeof(cached.geoip_zone) - 1] = '\0';
        cached.posix[sizeof(cached.posix) - 1] = '\0';
        cached.tzdata[sizeof(cached.tzdata) - 1] = '\0';
        cached.boundary[sizeof(cached.boundary) - 1] = '\0';
        tz.schedule = cached;
        tz.schedule.source = SML_TZ_SOURCE_CACHE;
        output->printf("Time zone: %s (cached)\n", tz.schedule.zone);
    }
    if (have_leap)
    {
        tz.leap = leap; // used only if still valid and unexpired (tz_leap.h)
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
static void apply(const TzSchedule *result, const TzLeap *leap, Stream *output)
{
    uint32_t interval = user_prefs.fields.rtzinfo.interval;
    uint32_t validity = result->refresh_utc > result->generated_utc
                            ? result->refresh_utc - result->generated_utc
                            : REFRESH_MIN_S;
    bool changed = !tz_schedule_same(result, &tz.schedule);

    tz.refresh_s = validity < interval ? validity : interval;
    if (tz.refresh_s < REFRESH_MIN_S)
    {
        tz.refresh_s = REFRESH_MIN_S;
    }
    tz.schedule = *result;
    tz.updated_utc = result->generated_utc;
    if (changed)
    {
        output->printf("Time zone: %s (%s)\n", result->zone,
                       pic_report_tz_source_name(result->source));
        save(NVS_KEY_SCHEDULE, &tz.schedule, sizeof(tz.schedule));
        tz.send_now = true;
    }
    if (memcmp(leap, &tz.leap, sizeof(*leap)) != 0)
    {
        tz.leap = *leap;
        save(NVS_KEY_LEAP, &tz.leap, sizeof(tz.leap));
    }
}

static void print_schedule(Stream *output, const TzSchedule *schedule);
static void print_leap(Stream *output, const TzLeap *leap);


// A lookup's result taken from the network task, applied (or, for a
// check, printed).
static void finish_lookup(void)
{
    NetResult done;
    TzSchedule result;
    TzLeap leap;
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
    ok = parse_result(&done, &result, &leap);
    net_task_release(&done);
    if (tz.pending_check)
    {
        if (!ok)
        {
            output->printf("tz lookup check failed: %s\n", tz.last_error);
            return;
        }
        print_schedule(output, &result);
        print_leap(output, &leap);
        output->printf("(not applied: use \"tz lookup\")\n");
        return;
    }
    tz.looked_up = true;
    tz.force = false;
    tz.last_ok = ok;
    tz.used = tz.pending_position;
    if (ok)
    {
        bool changed = !tz_schedule_same(&result, &tz.schedule);

        tz.last_error[0] = '\0';
        apply(&result, &leap, output);
        if (!changed && tz.pending_asked)
        {
            output->printf("Time zone: %s (%s), unchanged\n", result.zone,
                           pic_report_tz_source_name(result.source));
        }
    }
    else
    {
        tz.failures++;
        output->printf("Time zone lookup failed: %s\n", tz.last_error);
    }
    schedule_next(ok);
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

static void print_schedule(Stream *output, const TzSchedule *schedule)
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
        const TzEntry *entry = &schedule->entries[index];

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
        time_print_offset(output, tz_entry_offset(entry));
        output->printf(" (base ");
        time_print_offset(output, entry->base_offset_s);
        output->printf(", DST ");
        time_print_offset(output, entry->dst_offset_s);
        output->printf(" %s)\n", entry->dst_active ? "on" : "off");
    }
    output->printf("Horizon:  ");
    if (schedule->horizon_end_utc == 0xFFFFFFFFUL)
    {
        output->printf("open\n");
    }
    else
    {
        time_print_utc(output, schedule->horizon_end_utc);
        output->printf("\n");
    }
    output->printf("Rule:     %s\n", schedule->posix[0] != '\0' ? schedule->posix : "none");
    if (schedule->have_location)
    {
        output->printf("For:      %.4f, %.4f, within %lu m\n", (double)schedule->lat,
                       (double)schedule->lon, (unsigned long)schedule->radius_m);
    }
    if (schedule->geoip_mismatch)
    {
        output->printf("GeoIP:    %s (the network's address is placed elsewhere)\n",
                       schedule->geoip_zone[0] != '\0' ? schedule->geoip_zone : "another zone");
    }
    if (schedule->tzdata[0] != '\0')
    {
        output->printf("Data:     tzdata %s, %s\n", schedule->tzdata,
                       schedule->boundary[0] != '\0' ? schedule->boundary : "?");
    }
}

// The server's leap object as received.
static void print_leap(Stream *output, const TzLeap *leap)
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
    // At once, by name or by position: the old answer is for the other.
    tz.looked_up = false;
    tz.force = true;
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
    tz_schedule_state(&tz.schedule, have_now, utc, &state);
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
            (void)start_lookup(&position, false, false, &why);
        }
    }
    send_state();
}

const TzSchedule *tzinfo_schedule(void)
{
    return &tz.schedule;
}

const TzLeap *tzinfo_leap(void)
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
        offset = tz_entry_offset(tz_schedule_entry_at(&tz.schedule, utc));
    }
    *local_seconds = (uint32_t)((int64_t)utc + offset);
    return true;
}

// One line: the zone, its offset now and its next change.
static void print_brief(Stream *output)
{
    uint32_t utc;
    uint8_t index;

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
            time_print_offset(output, tz_entry_offset(tz_schedule_entry_at(&tz.schedule, utc)));
            for (index = 0; index < tz.schedule.count; index++)
            {
                if (tz.schedule.entries[index].utc_seconds > utc)
                {
                    output->printf(", changes ");
                    time_print_utc(output, tz.schedule.entries[index].utc_seconds);
                    break;
                }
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
        print_schedule(output, &tz.schedule);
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

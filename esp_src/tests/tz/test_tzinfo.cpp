/*
 * src/tz/tzinfo.cpp and leap.cpp on the host: what is asked for, what an
 * answer changes, what is cached and read back, and what the PIC is sent.
 * The network task, the PIC link, the settings and NVS are stand-ins; the
 * client core (src/tz/lib) is the real one.
 */
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include <Preferences.h>

#include "../../src/console/console.h"
#include "../../src/net/net_task.h"
#include "../../src/net/update_time.h"
#include "../../src/net/wifi_link.h"
#include "../../src/pic/pic_link.h"
#include "../../src/pic/pic_report.h"
#include "../../src/settings/nvs_cache.h"
#include "../../src/settings/user_prefs.h"
#include "../../src/timing/esp_time.h"
#include "../../src/tz/leap.h"
#include "../../src/tz/tzinfo.h"

static int checks;
static int failures;

#define CHECK(condition)                                        \
    do                                                          \
    {                                                           \
        checks++;                                               \
        if (!(condition))                                       \
        {                                                       \
            failures++;                                         \
            printf("FAIL line %d: %s\n", __LINE__, #condition); \
        }                                                       \
    } while (0)

// ---- The stand-ins ----------------------------------------------------------

uint32_t fake_millis = 1000;
std::map<std::string, std::vector<unsigned char>> fake_nvs;
int nvs_writes;
extern const char root_ca_pem[] = "CA";
UserPrefs user_prefs;
char user_prefs_tz_zone[TZ_ZONE_SIZE];

static Stream console;
static bool cache_ready = true;
static uint32_t fake_utc; // 0: not known

Stream *console_stream(void)
{
    return &console;
}
bool nvs_cache_ready(void)
{
    return cache_ready;
}
bool esp_time_utc_now(uint32_t *utc_seconds)
{
    if (fake_utc == 0)
    {
        return false; // *utc_seconds left alone, as the real one may
    }
    *utc_seconds = fake_utc;
    return true;
}
void user_prefs_set_string(char *field, const char *value)
{
    snprintf(field, USER_PREFS_STORED_STRING_SIZE, "%s", value);
}
bool user_prefs_tz_zone_valid(const char *name)
{
    return strchr(name, ' ') == NULL;
}
const char *pic_report_tz_source_name(uint8_t source)
{
    static const char *const names[] = {"NONE",   "CACHE",  "GEOIP",  "GNSS",
                                        "MANUAL", "PINNED", "SPECIAL"};

    return source < 7 ? names[source] : "?";
}

// The network task: the job as started, answered by answer().
static NetJob job;
static bool job_running;
static bool job_done;
static uint32_t job_id;
static NetResult job_result;

bool net_task_start(const NetJob *start, uint32_t *id)
{
    if (job_running)
    {
        return false;
    }
    job = *start;
    *id = ++job_id;
    job_running = true;
    job_done = false;
    return true;
}
bool net_task_take(uint32_t id, NetResult *result)
{
    if (!job_done || id != job_id)
    {
        return false;
    }
    *result = job_result;
    job_done = false;
    job_running = false;
    return true;
}
void net_task_release(NetResult *result)
{
    free(result->body);
    result->body = NULL;
}
uint32_t wifi_link_clock_id(void)
{
    return 0x06D4D0;
}
bool net_task_clock_ready(void)
{
    return true;
}
String net_url_host(const char *host)
{
    return String(host);
}
void net_get_describe(const NetGet *get, char *text, size_t size)
{
    snprintf(text, size, "result %d", (int)get->result);
}
void net_timing_print(Stream *output, const NetTiming *timing)
{
    (void)timing;
    output->printf("timing\n");
}

// The PIC: TIME-GNSS as set, STAT-UI absent, and what it was sent.
static SML_TIME_GNSS_PAYLOAD gnss;
static bool have_gnss;
static std::vector<SML_TZ_STATE_PAYLOAD> states;
static std::vector<SML_TIME_LEAP_PAYLOAD> leaps;

bool pic_link_get(uint8_t class_id, uint8_t message_id, void *native, uint32_t max_age_ms)
{
    (void)max_age_ms;
    if (!have_gnss || class_id != SML_CLASS_TIME || message_id != SML_TIME_GNSS)
    {
        return false;
    }
    memcpy(native, &gnss, sizeof(gnss));
    return true;
}
bool pic_link_is_sml(void)
{
    return true;
}
void pic_link_send(uint8_t class_id, uint8_t message_id, const void *native)
{
    if (class_id == SML_CLASS_TZ && message_id == SML_TZ_STATE)
    {
        states.push_back(*(const SML_TZ_STATE_PAYLOAD *)native);
    }
    else if (class_id == SML_CLASS_TIME && message_id == SML_TIME_LEAP)
    {
        leaps.push_back(*(const SML_TIME_LEAP_PAYLOAD *)native);
    }
}

// ---- Helpers ----------------------------------------------------------------

#define GENERATED 1797280184UL // 2026-12-14, the London fixture's

static std::string london; // GeoIP
static std::string troll;  // GNSS

static std::string fixture(const char *name)
{
    std::string text;
    FILE *file = fopen((std::string("fixtures/") + name).c_str(), "rb");
    int c;

    if (file == NULL)
    {
        printf("no fixture %s\n", name);
        exit(1);
    }
    while ((c = fgetc(file)) != EOF)
    {
        text += (char)c;
    }
    fclose(file);
    return text;
}

static std::string replaced(std::string text, const char *from, const char *to)
{
    size_t at = text.find(from);

    if (at == std::string::npos)
    {
        printf("  FIXTURE: \"%s\" not found\n", from);
        failures++;
        return text;
    }
    return text.replace(at, strlen(from), to);
}

// The running job ends with this answer, and tzinfo takes it.
static void answer(int status, const std::string &body)
{
    memset((void *)&job_result, 0, sizeof(job_result));
    job_result.id = job_id;
    job_result.get.result = NET_GET_OK;
    job_result.get.status = status;
    job_result.body = (char *)malloc(body.size() + 1);
    memcpy(job_result.body, body.c_str(), body.size() + 1);
    job_result.body_length = body.size();
    job_done = true;
    tzinfo_service(true);
}

static bool printed(const char *text)
{
    return console.out.find(text) != std::string::npos;
}

static std::string url(void)
{
    return job.url;
}

static void fix(int32_t lat_e7, int32_t lon_e7)
{
    have_gnss = true;
    memset(&gnss, 0, sizeof(gnss));
    gnss.flags = SML_GNSS_DETECTED | SML_GNSS_POSITION_VALID | SML_GNSS_FIX_OK;
    gnss.latitude_e7 = lat_e7;
    gnss.longitude_e7 = lon_e7;
}

// The ESP starts again: its settings and NVS stay.
static void boot(void)
{
    job_running = false;
    job_done = false;
    console.out.clear();
    states.clear();
    leaps.clear();
    tzinfo_init(&console);
}

static void fresh(void)
{
    fake_nvs.clear();
    nvs_writes = 0;
    cache_ready = true;
    have_gnss = false;
    fake_utc = GENERATED;
    memset(&user_prefs, 0, sizeof(user_prefs));
    memset(user_prefs_tz_zone, 0, sizeof(user_prefs_tz_zone));
    user_prefs.fields.rtzinfo.flags.enabled = true;
    user_prefs.fields.rtzinfo.interval = TZINFO_INTERVAL_DEFAULT;
    user_prefs.fields.rtzinfo.gnss_accuracy = 1;
    strcpy(user_prefs.fields.rtzinfo.server, "tz.example");
    strcpy(user_prefs.fields.rtzinfo.path, "/smol/tzinfo/api/v1/tzinfo");
    boot();
}

#define BASE "https://tz.example/smol/tzinfo/api/v1/tzinfo"

// ---- Tests ------------------------------------------------------------------

static void test_first_lookup(void)
{
    fresh();
    CHECK(!tzinfo_schedule()->valid && states.empty());
    tzinfo_service(true); // nothing cached: at once, by GeoIP
    CHECK(job_running && url() == BASE);
    answer(200, london);
    CHECK(tzinfo_last_ok() && tzinfo_schedule()->valid);
    CHECK(strcmp(tzinfo_schedule()->zone, "Europe/London") == 0);
    CHECK(tzinfo_schedule()->source == SML_TZ_SOURCE_GEOIP);
    CHECK(tzinfo_updated_utc() == GENERATED);
    CHECK(printed("Time zone: Europe/London (GEOIP)\n"));
    CHECK(states.size() == 1 && states[0].flags == SML_TZ_VALID && states[0].count == 8 &&
          states[0].source == SML_TZ_SOURCE_GEOIP && states[0].issued_utc == GENERATED);
    CHECK(tzinfo_refresh_utc() == GENERATED + TZINFO_INTERVAL_DEFAULT);
    // What assist.cpp takes the position from.
    CHECK(tzinfo_details()->have_location && tzinfo_details()->lat_e7 == 511789000 &&
          tzinfo_details()->lon_e7 == -18262000 && tzinfo_details()->radius_m == 50000);
}

static void test_queries(void)
{
    // To each precision, rounded half away from zero; the raw fix never sent.
    static const struct
    {
        int32_t decimals;
        const char *query;
    } cases[] = {
        {0, "?lat=51&lon=-2&prec=0"},
        {1, "?lat=51.2&lon=-1.8&prec=1"},
        {4, "?lat=51.1789&lon=-1.8262&prec=4"},
        {6, "?lat=51.178860&lon=-1.826176&prec=6"},
        {-1, ""},
    };

    for (const auto &c : cases)
    {
        fresh();
        user_prefs.fields.rtzinfo.gnss_accuracy = c.decimals;
        fix(511788600, -18261760);
        tzinfo_service(true);
        CHECK(url() == std::string(BASE) + c.query);
    }
    // Pinned: by name, no position with it.
    fresh();
    fix(511788600, -18261760);
    CHECK(tzinfo_set_zone("Etc/GMT+5"));
    tzinfo_service(true);
    CHECK(url() == BASE "?zone=Etc/GMT%2B5");
    // A name the core will not ask for: still a zone's lookup, never GeoIP's.
    fresh();
    CHECK(tzinfo_set_zone("Odd.Zone"));
    tzinfo_service(true);
    CHECK(url() == BASE "?zone=");
}

static void test_moved(void)
{
    fresh();
    fix(511788600, -18261760);
    tzinfo_service(true);
    answer(200, replaced(london, "geoip\"", "gnss\""));
    CHECK(!job_running);
    // Within a step of the place sent (51.2, -1.8): not moved.
    fake_millis += 61000;
    fix(511100000, -18900000);
    tzinfo_service(true);
    CHECK(!job_running);
    // Over a step from it.
    fix(510900000, -18261760);
    tzinfo_service(true);
    CHECK(job_running && url() == BASE "?lat=51.1&lon=-1.8&prec=1");
}

static void test_cache(void)
{
    fresh();
    fake_nvs["nvs/SCHED_V1"].assign(8, 1);
    fake_nvs["cache/SCHED_V2"].assign(8, 1);
    fake_nvs["cache/LEAP_V1"].assign(8, 1);
    boot();
    CHECK(fake_nvs.empty()); // the layouts before, removed

    tzinfo_service(true);
    answer(200, troll);
    CHECK(fake_nvs.size() == 2 && nvs_writes == 2);

    // The same again: nothing written, nothing announced.
    CHECK(tzinfo_update(&console));
    console.out.clear();
    answer(200, replaced(troll, "\"generated\":1797280245", "\"generated\":1797281245"));
    CHECK(nvs_writes == 2 && printed("Antarctica/Troll (GNSS), unchanged\n"));

    boot();
    CHECK(console.out == "Time zone: Antarctica/Troll (cached)\n");
    CHECK(tzinfo_schedule()->valid && tzinfo_schedule()->source == SML_TZ_SOURCE_CACHE);
    CHECK(tzinfo_schedule()->count == 9);
    CHECK(strcmp(tzinfo_schedule()->posix, "<+00>0<+02>-2,M3.5.0/1,M10.5.0/3") == 0);
    CHECK(tzinfo_details()->have_location && tzinfo_details()->lat_e7 == -720117000);
    CHECK(strcmp(tzinfo_details()->geoip_zone, "Europe/London") == 0);
    CHECK(tzinfo_leap()->present && tzinfo_leap()->dtai == 37);
    tzinfo_service(false); // the PIC has it before the network is up
    CHECK(states.size() == 1 && states[0].source == SML_TZ_SOURCE_CACHE);

    // A record cut short, or saying nonsense, is not used.
    for (auto &entry : fake_nvs)
    {
        entry.second.pop_back();
    }
    boot();
    CHECK(!tzinfo_schedule()->valid && !tzinfo_details()->have_location);
    CHECK(!tzinfo_leap()->present && console.out.empty());

    // An image without the cache partition does without.
    fresh();
    cache_ready = false;
    tzinfo_service(true);
    answer(200, london);
    CHECK(tzinfo_schedule()->valid && fake_nvs.empty());
}

static void test_failures(void)
{
    char state[160];

    fresh();
    tzinfo_service(true);
    answer(200, london);
    // Each leaves what is held as it was.
    static const struct
    {
        int status;
        const char *body;
        const char *said;
    } cases[] = {
        {400, "{\"error\":{\"code\":\"unknown_zone\",\"message\":\"zone is not known\"}}",
         ": unknown_zone, again in 300 s\n"},
        {502, "<html>Bad gateway</html>", "HTTP 502, "},
        {200, "", "HTTP 200, "},
        {200, "{\"version\":2}", "HTTP 200, "},
    };
    for (const auto &c : cases)
    {
        CHECK(tzinfo_update(&console));
        console.out.clear();
        answer(c.status, c.body);
        CHECK(!tzinfo_last_ok() && printed("Time zone lookup failed: ") && printed(c.said));
        CHECK(tzinfo_schedule()->valid && tzinfo_details()->have_location &&
              tzinfo_leap()->present);
    }
    // A good body with an error's status.
    CHECK(tzinfo_update(&console));
    answer(500, troll);
    CHECK(!tzinfo_last_ok() && strcmp(tzinfo_schedule()->zone, "Europe/London") == 0);
    // One without its changes to come: not a zone that has none.
    CHECK(tzinfo_update(&console));
    answer(200, replaced(london, "\"next\": [", "\"was\": ["));
    CHECK(!tzinfo_last_ok() && tzinfo_schedule()->count == 9);
    // A good answer cut short.
    CHECK(tzinfo_update(&console));
    answer(200, london.substr(0, london.size() - 3));
    CHECK(!tzinfo_last_ok() && strcmp(tzinfo_schedule()->zone, "Europe/London") == 0);
    tzinfo_lookup_state(state, sizeof(state));
    CHECK(strstr(state, "last lookup failed (HTTP 200, ") != NULL);
    CHECK(nvs_writes == 2);
}

#define LIMITED "{\"error\":{\"code\":\"rate_limited\",\"message\":\"too many requests\"}}"

static std::string pinned_answer(const char *zone)
{
    return replaced(replaced(london, "geoip\"", "pinned\""), "Europe/London", zone);
}

// As seen on a clock, 2026-12-27: pinned, then auto, and the server refuses.
static void test_unpinned_refused(void)
{
    fresh();
    fix(511788600, -18261760);
    tzinfo_service(true);
    answer(200, replaced(london, "geoip\"", "gnss\""));
    CHECK(tzinfo_set_zone("Asia/Kathmandu"));
    tzinfo_service(true);
    CHECK(url() == BASE "?zone=Asia/Kathmandu" && states.size() == 1); // none kept for it yet
    answer(200, replaced(pinned_answer("Asia/Kathmandu"), "1797280184", "1797280999"));
    CHECK(states.size() == 2 && states[1].source == SML_TZ_SOURCE_PINNED);

    // Back to automatic: the answer before the pin, at once.
    console.out.clear();
    CHECK(tzinfo_set_zone(NULL));
    tzinfo_service(true);
    CHECK(console.out == "Time zone: Europe/London (GNSS), kept from an earlier lookup\n");
    CHECK(strcmp(tzinfo_schedule()->zone, "Europe/London") == 0 && tzinfo_details()->have_location);
    // Older than the pin's, so the PIC takes it only as from another source.
    CHECK(states.size() == 3 && states[2].source == SML_TZ_SOURCE_GNSS &&
          states[2].issued_utc < states[1].issued_utc);
    CHECK(job_running && url() == BASE "?lat=51.2&lon=-1.8&prec=1");
    answer(429, LIMITED);
    CHECK(printed("rate_limited, again in 300 s\n"));
    CHECK(strcmp(tzinfo_schedule()->zone, "Europe/London") == 0);
    // Asked again by itself, by position.
    fake_millis += 299000;
    tzinfo_service(true);
    CHECK(!job_running);
    fake_millis += 1000;
    tzinfo_service(true);
    CHECK(job_running && url() == BASE "?lat=51.2&lon=-1.8&prec=1");

    // Each setting starts from its own answer, whatever was held last.
    boot();
    CHECK(console.out == "Time zone: Europe/London (cached)\n");
    strcpy(user_prefs_tz_zone, "Asia/Kathmandu");
    boot();
    CHECK(console.out == "Time zone: Asia/Kathmandu (cached)\n");
    strcpy(user_prefs_tz_zone, "Asia/Tokyo"); // never answered
    boot();
    CHECK(console.out.empty() && !tzinfo_schedule()->valid);
}

// A pin the server does not know leaves the automatic answer held, and going
// back to automatic does not swap it for its own, older record.
static void test_unpinned_after_unknown(void)
{
    fresh();
    tzinfo_service(true);
    answer(200, london);
    CHECK(tzinfo_update(&console));
    answer(200, replaced(london, "1797280184", "1797290184"));
    CHECK(tzinfo_schedule()->generated_utc == 1797290184UL);
    CHECK(tzinfo_set_zone("Mars/Base"));
    tzinfo_service(true);
    answer(404, "{\"error\":{\"code\":\"unknown_zone\",\"message\":\"zone is not known\"}}");
    console.out.clear();
    CHECK(tzinfo_set_zone(NULL));
    tzinfo_service(true);
    CHECK(tzinfo_schedule()->generated_utc == 1797290184UL && console.out.empty());
    CHECK(job_running && url() == BASE);
}

// A pin's answer kept where the automatic one goes (the first firmware with
// that key) is not taken for it.
static void test_pin_under_old_key(void)
{
    fresh();
    tzinfo_set_zone("Asia/Kathmandu");
    tzinfo_service(true);
    answer(200, pinned_answer("Asia/Kathmandu"));
    fake_nvs["cache/ZONE_V3"] = fake_nvs["cache/PIN_V3"];
    memset(user_prefs_tz_zone, 0, sizeof(user_prefs_tz_zone));
    boot();
    CHECK(!tzinfo_schedule()->valid && console.out.empty());
    tzinfo_service(true);
    CHECK(job_running && url() == BASE); // at once
}

// The setting changed while a lookup ran: its answer is not the new one's.
static void test_changed_while_running(void)
{
    fresh();
    tzinfo_service(true);
    answer(200, london);
    CHECK(tzinfo_set_zone("Asia/Kathmandu"));
    tzinfo_service(true);
    CHECK(tzinfo_set_zone(NULL));
    console.out.clear();
    answer(200, pinned_answer("Asia/Kathmandu"));
    CHECK(strcmp(tzinfo_schedule()->zone, "Europe/London") == 0);
    CHECK(fake_nvs.count("cache/PIN_V3") == 0);
    CHECK(job_running && url() == BASE); // asked on the same pass
    answer(200, london);
    CHECK(printed("Time zone: Europe/London (GEOIP), unchanged\n"));
    CHECK(!job_running && tzinfo_last_ok());

    // Changed and changed back: the answer is the one wanted.
    CHECK(tzinfo_set_zone("Asia/Kathmandu"));
    tzinfo_service(true);
    CHECK(tzinfo_set_zone(NULL) && tzinfo_set_zone("Asia/Kathmandu"));
    answer(200, pinned_answer("Asia/Kathmandu"));
    CHECK(strcmp(tzinfo_schedule()->zone, "Asia/Kathmandu") == 0 && !job_running);
}

static void test_check(void)
{
    fresh();
    CHECK(tzinfo_check(&console));
    answer(200, troll);
    CHECK(printed("GET " BASE "\n") && printed("Zone:     Antarctica/Troll (GNSS)\n"));
    CHECK(printed("For:      -72.0117, 2.5350, within 6 m\n"));
    CHECK(printed("GeoIP:    Europe/London (the network's address is placed elsewhere)\n"));
    CHECK(printed("Data:     tzdata 2026f, timezonefinder 8.2.0\n"));
    CHECK(printed("Leap:     TAI-UTC 37 s since 2017-01-01T00:00:00Z, file valid, hash valid, "
                  "expires 2027-06-28T00:00:00Z\n"));
    CHECK(printed("(not applied: use \"tz lookup\")\n"));
    CHECK(!tzinfo_schedule()->valid && fake_nvs.empty());
}

static void test_local_time(void)
{
    uint32_t local = 0;

    fresh();
    CHECK(tzinfo_local_now(&local) && local == GENERATED); // no zone: UTC
    tzinfo_service(true);
    answer(200, london);
    fake_utc = 1806195599UL;
    CHECK(tzinfo_local_now(&local) && local == 1806195599UL);
    console.out.clear();
    tzinfo_print(&console, false);
    CHECK(console.out ==
          "Zone:     Europe/London (GEOIP), UTC+00:00, changes 2027-03-28T01:00:00Z\n");
    fake_utc = 1806195600UL;
    CHECK(tzinfo_local_now(&local) && local == 1806199200UL);
    fake_utc = 0;
    CHECK(!tzinfo_local_now(&local));
}

static void test_leap(void)
{
    fresh();
    leap_service();
    CHECK(leaps.empty());
    leap_print(&console, false);
    CHECK(printed("server: none from the server)\n"));
    tzinfo_service(true);
    answer(200, london);
    fake_utc = 0; // nothing to hold its expiry against
    leap_service();
    CHECK(leaps.empty());
    leap_print(&console, false);
    CHECK(printed("server: time unknown)\n"));
    fake_utc = GENERATED;
    leap_service();
    CHECK(leaps.size() == 1 && leaps[0].source == SML_LEAP_SOURCE_SERVER &&
          leaps[0].tai_utc_s == 37);
    fake_utc = 1814140800UL; // expired
    leap_service();
    leap_print(&console, false);
    CHECK(printed("server: expired)\n"));
    // The receiver's own: an expired server's is not held against it.
    fix(511788600, -18261760);
    gnss.flags |= SML_GNSS_LEAP_VALID;
    gnss.gps_utc_s = 18;
    console.out.clear();
    leap_service();
    leap_print(&console, false);
    CHECK(console.out == "Leap:     TAI-UTC 37 s (GNSS)\n");
}

// The daily lookup keeps out of the way of the daily update.
static void test_update_quiet(void)
{
    const uint32_t start = update_time_start_s(4, wifi_link_clock_id());
    uint32_t looked_up_at = 0;

    // The clock restarts as an update ends, 45 s after its time, and looks up:
    // a day later that is during the next update.
    fresh();
    user_prefs.fields.updater.flags.auto_enabled = 1;
    user_prefs.fields.updater.flags.auto_time = 4;
    fake_utc = GENERATED / 86400 * 86400 + start + 45; // no offset from the PIC: local is UTC
    boot();
    tzinfo_service(true);
    CHECK(job_running); // at the start, though
    answer(200, london);
    CHECK(tzinfo_last_ok());
    for (int day = 1; day <= 3; day++)
    {
        for (uint32_t s = 0; s < 86400 + 600 && !job_running; s++)
        {
            fake_millis += 1000;
            fake_utc++;
            tzinfo_service(true);
        }
        CHECK(job_running);
        looked_up_at = fake_utc % 86400;
        CHECK(looked_up_at >= start + UPDATE_QUIET_S && looked_up_at < start + UPDATE_QUIET_S + 60);
        answer(200, london);
    }

    // Automatic updates off: when it is due.
    fresh(); // with no answer kept, so it asks at once
    fake_utc = GENERATED / 86400 * 86400 + start + 45;
    tzinfo_service(true);
    CHECK(job_running);
    answer(200, london);
    for (uint32_t s = 0; s < 86400 + 10 && !job_running; s++)
    {
        fake_millis += 1000;
        fake_utc++;
        tzinfo_service(true);
    }
    CHECK(job_running && fake_utc % 86400 < start + UPDATE_QUIET_S);
}

int main(void)
{
    london = fixture("tzinfo_pretty.json");
    troll = fixture("tzinfo_compact.json");
    test_first_lookup();
    test_queries();
    test_moved();
    test_cache();
    test_failures();
    test_unpinned_refused();
    test_unpinned_after_unknown();
    test_pin_under_old_key();
    test_changed_while_running();
    test_check();
    test_local_time();
    test_leap();
    test_update_quiet();
    printf("tzinfo: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}

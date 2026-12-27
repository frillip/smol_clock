/*
 * src/assist/assist.cpp on the host: when it fetches, what it asks for,
 * the sessions it runs against a PIC played here, the step-4 fetch, the
 * hint, the back-offs, and what it shows. The network task, the PIC link
 * and tzinfo are stand-ins; the store, plan and session are the real ones.
 */
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include "../../src/assist/assist.h"
#include "../../src/assist/lib/assist_store.h"
#include "../../src/console/console.h"
#include "../../src/net/net_task.h"
#include "../../src/pic/pic_link.h"
#include "../../src/pic/pic_report.h"
#include "../../src/settings/user_prefs.h"
#include "../../src/tz/tzinfo.h"
#include "../../src/util/time_text.h"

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

uint32_t fake_millis = 1000;
EspClass ESP;
extern const char root_ca_pem[] = "CA";

// ---- The console, settings and text -----------------------------------------

static Stream console;
void console_printf(const char *format, ...)
{
    char text[512];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    console.out += text;
}
Stream *console_stream(void)
{
    return &console;
}
UserPrefsAssist user_prefs_assist;
void user_prefs_set_string(char *field, const char *value)
{
    snprintf(field, USER_PREFS_STORED_STRING_SIZE, "%s", value);
}
void time_print_duration(Stream *output, uint32_t seconds)
{
    output->printf("%lu s", (unsigned long)seconds);
}
const char *pic_report_result_name(uint16_t result)
{
    return result == SML_RESULT_ACK ? "ACK" : "NACK";
}
const char *pic_report_error_name(uint16_t error)
{
    return error == SML_ERROR_STATE ? "state" : error == SML_ERROR_BUSY ? "busy" : "other";
}

// ---- tzinfo -----------------------------------------------------------------

static TzinfoSchedule zone;
static TzinfoDetails details;
const TzinfoSchedule *tzinfo_schedule(void)
{
    return &zone;
}
const TzinfoDetails *tzinfo_details(void)
{
    return &details;
}

// ---- The network task -------------------------------------------------------

static bool clock_ready = true;
static bool task_busy;
static bool job_running;
static bool job_done;
static NetJob job;
static uint32_t job_id;
static NetResult job_result;
static int job_starts;

bool net_task_start(const NetJob *start, uint32_t *id)
{
    if (task_busy || job_running)
    {
        return false;
    }
    job = *start;
    *id = ++job_id;
    job_running = true;
    job_done = false;
    job_starts++;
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
    (void)result;
}
bool net_task_clock_ready(void)
{
    return clock_ready;
}
void net_get_describe(const NetGet *get, char *text, size_t size)
{
    snprintf(text, size, "result %d", (int)get->result);
}
String net_url_host(const char *host)
{
    if (strchr(host, ':') != NULL && host[0] != '[')
    {
        return String((std::string("[") + host + "]").c_str());
    }
    return String(host);
}
void net_timing_print(Stream *output, const NetTiming *timing)
{
    (void)timing;
    output->printf("timing\n");
}

// The server answers the running job: the body through its sink, in pieces.
static void serve(int status, const std::string &body, size_t piece = 1460)
{
    size_t at = 0;
    bool refused = false;

    memset(&job_result, 0, sizeof(job_result));
    job_result.id = job_id;
    while (at < body.size() && !refused)
    {
        size_t take = body.size() - at < piece ? body.size() - at : piece;

        refused = !job.sink(job.context, (const uint8_t *)body.data() + at, take);
        at += take;
    }
    job_result.get.result = refused ? NET_GET_SINK : NET_GET_OK;
    job_result.get.status = status;
    job_result.get.body_bytes = at;
    job_done = true;
}

static void fail_job(NetGetResult result)
{
    memset(&job_result, 0, sizeof(job_result));
    job_result.id = job_id;
    job_result.get.result = result;
    job_done = true;
}

// ---- The PIC ----------------------------------------------------------------

static SML_GNSS_RECEIVER_PAYLOAD receiver;
static SML_GNSS_ORBITS_PAYLOAD orbits;
static uint32_t orbits_received_ms = UINT32_MAX; // UINT32_MAX: always fresh
static bool have_pic = true;
static bool in_spl;
static uint32_t fake_utc;
static bool response_fresh;
static SML_CMD_ASSIST_RESPONSE_PAYLOAD response;
static std::vector<std::vector<uint8_t>> assist_sent;
static std::vector<uint32_t> gnss_requests;        // CMD-USER GNSS arguments
static std::vector<uint32_t> message_requests;     // REQUEST_MESSAGE arguments
static uint32_t receiver_received_ms = UINT32_MAX; // UINT32_MAX: always fresh
static SML_CMD_POSITION_HINT_PAYLOAD hint;
static int hints;
static bool hint_answered;
static PicLinkStats link_stats;

bool pic_link_get(uint8_t class_id, uint8_t message_id, void *native, uint32_t max_age_ms)
{
    (void)max_age_ms;
    if (!have_pic || class_id != SML_CLASS_GNSS)
    {
        return false;
    }
    if (message_id == SML_GNSS_RECEIVER)
    {
        if (receiver_received_ms != UINT32_MAX && fake_millis - receiver_received_ms > max_age_ms)
        {
            return false;
        }
        memcpy(native, &receiver, sizeof(receiver));
        return true;
    }
    if (message_id == SML_GNSS_ORBITS)
    {
        if (orbits_received_ms != UINT32_MAX && fake_millis - orbits_received_ms > max_age_ms)
        {
            return false;
        }
        if (native != NULL)
        {
            memcpy(native, &orbits, sizeof(orbits));
        }
        return true;
    }
    return false;
}
bool pic_link_take(uint8_t class_id, uint8_t message_id, void *native)
{
    if (class_id != SML_CLASS_CMD || message_id != SML_CMD_ASSIST_RESPONSE || !response_fresh)
    {
        return false;
    }
    response_fresh = false;
    memcpy(native, &response, sizeof(response));
    return true;
}
bool pic_link_send_assist(const uint8_t *payload, uint16_t length)
{
    if (in_spl)
    {
        return false;
    }
    assist_sent.emplace_back(payload, payload + length);
    return true;
}
uint16_t pic_link_request(uint16_t command, uint32_t argument, Stream *reply_to, bool verbose)
{
    (void)reply_to;
    (void)verbose;
    if (command == SML_USER_GNSS)
    {
        gnss_requests.push_back(argument);
    }
    if (command == SML_USER_REQUEST_MESSAGE)
    {
        message_requests.push_back(argument);
    }
    return 5;
}
uint16_t pic_link_position_hint(const SML_CMD_POSITION_HINT_PAYLOAD *sent, Stream *reply_to)
{
    (void)reply_to;
    hint = *sent;
    hints++;
    return 77;
}
bool pic_link_answer(uint16_t token, uint16_t *status, uint16_t *detail)
{
    if (token != 77 || !hint_answered)
    {
        return false;
    }
    *status = SML_RESULT_ACK;
    *detail = SML_ERROR_NONE;
    return true;
}
bool pic_link_utc_now(uint32_t *utc_seconds)
{
    *utc_seconds = fake_utc;
    return fake_utc != 0;
}
bool pic_link_in_spl(void)
{
    return in_spl;
}
const PicLinkStats *pic_link_stats(void)
{
    return &link_stats;
}

static uint16_t get16(const uint8_t *at)
{
    return (uint16_t)(at[0] << 8 | at[1]);
}

// The PIC answers the last CMD-ASSIST: ACK unless told otherwise, with
// running totals as the real one keeps them.
static uint16_t pic_accepted;
static void pic_answers(uint16_t status = SML_RESULT_ACK, uint16_t detail = SML_ERROR_NONE)
{
    const std::vector<uint8_t> &last = assist_sent.back();

    memset(&response, 0, sizeof(response));
    response.status = status;
    response.detail = detail;
    response.token = get16(&last[2]);
    response.sequence = get16(&last[4]);
    if (get16(&last[0]) & SML_ASSIST_BEGIN)
    {
        pic_accepted = 0;
        response.time_aid = SML_AID_ACCEPTED;
    }
    if (status == SML_RESULT_ACK)
    {
        pic_accepted++;
    }
    response.accepted = pic_accepted;
    response_fresh = true;
}

// Runs the service until nothing more goes to the PIC, the PIC ACKing all.
static int run_session_acking(void)
{
    size_t before = assist_sent.size();

    for (int pass = 0; pass < 400; pass++)
    {
        size_t seen = assist_sent.size();

        assist_service(true);
        if (assist_sent.size() != seen)
        {
            pic_answers();
        }
        fake_millis += 10;
    }
    return (int)(assist_sent.size() - before);
}

static std::string read_file(const char *name)
{
    FILE *file = fopen(name, "rb");
    std::string text;
    char buffer[4096];
    size_t got;

    if (file == NULL)
    {
        printf("cannot open %s\n", name);
        exit(1);
    }
    while ((got = fread(buffer, 1, sizeof(buffer), file)) != 0)
    {
        text.append(buffer, got);
    }
    fclose(file);
    return text;
}

#define GENERATED 1797954079UL

// A cold receiver: identified M9, local on, no record, no fix, its time aid
// accepted and NAV-ORB polled (CURRENT), nothing held.
static void cold_receiver(void)
{
    memset(&receiver, 0, sizeof(receiver));
    receiver.flags = SML_RECEIVER_IDENTIFIED | SML_RECEIVER_NAMED | SML_RECEIVER_ACK_AIDING |
                     SML_RECEIVER_AID_LOCAL;
    receiver.family = SML_GNSS_FAMILY_M9;
    strcpy(receiver.model, "NEO-M9N");
    strcpy(receiver.firmware, "SPG 4.04");
    memset(&orbits, 0, sizeof(orbits));
    orbits.flags = SML_ORBITS_CURRENT | SML_ORBITS_VALID | SML_ORBITS_TIME_TRUSTED;
    orbits.visible = 30;
    orbits.age_s = 5;
    orbits.no_fix_s = 40;
}

static void geoip_zone(void)
{
    memset(&zone, 0, sizeof(zone));
    memset(&details, 0, sizeof(details));
    zone.valid = true;
    details.have_location = true;
    zone.source = SML_TZ_SOURCE_GEOIP;
    details.lat_e7 = 525000000;
    details.lon_e7 = -12000000;
    details.radius_m = 6509;
}

static void reset_world(void)
{
    assist_init(&console);
    memset(&user_prefs_assist, 0, sizeof(user_prefs_assist));
    user_prefs_assist.remote = 1;
    strcpy(user_prefs_assist.server, "rubidium.darksky.io");
    strcpy(user_prefs_assist.path, "/smol_assist/api/v1/assist");
    cold_receiver();
    geoip_zone();
    have_pic = true;
    in_spl = false;
    clock_ready = true;
    task_busy = false;
    job_running = false;
    job_done = false;
    job_starts = 0;
    assist_sent.clear();
    gnss_requests.clear();
    hints = 0;
    hint_answered = false;
    response_fresh = false;
    fake_utc = GENERATED + 30;
    orbits_received_ms = UINT32_MAX;
    receiver_received_ms = UINT32_MAX;
    message_requests.clear();
    console.out.clear();
}

static void test_cold_start(const std::string &body)
{
    int frames;
    Stream out;

    printf("a cold start, GeoIP position\n");
    reset_world();
    user_prefs_assist.remote = 0;
    assist_service(true);
    CHECK(job_starts == 0 && hints == 0);
    out.out.clear();
    assist_print(&out, false);
    CHECK(out.out.find("Assistance: local ON, remote OFF\n") != std::string::npos); // said once
    out.out.clear();
    user_prefs_assist.remote = 1;
    assist_service(true);
    // The hint (no record, tzinfo's location), and the fetch.
    CHECK(hints == 1 && hint.latitude_e7 == 525000000 && hint.longitude_e7 == -12000000 &&
          hint.accuracy_m == 2U * 6509U + 25000U && hint.source == SML_HINT_GEOIP);
    CHECK(job_starts == 1 && job.max_body == 0 && job.sink != NULL);
    // Nothing taken before connecting: mbedTLS needs the heap to verify the
    // certificate (TLS -0x2700 on hardware with a 17 KB store taken first).
    // The store takes each record as it closes (no large block either).
    CHECK(((const AssistStore *)job.context)->count == 0);
    CHECK(strcmp(job.url, "https://rubidium.darksky.io/smol_assist/api/v1/assist?content=ubx"
                          "&gnss=gps,gal,bds,qzss,glo&lat=52.5&lon=-1.2&prec=1") == 0);
    assist_service(true);
    CHECK(job_starts == 1 && hints == 1); // once each
    serve(200, body, 700);
    assist_service(true);
    CHECK(console.out.find("fetched 63 frames, 57 ephemerides, position tzinfo") !=
          std::string::npos);
    // The session: every frame, the PIC ACKing.
    frames = run_session_acking();
    CHECK(frames == 63 && console.out.find("COMPLETE, 63 accepted") != std::string::npos);
    CHECK((get16(&assist_sent.front()[0]) & SML_ASSIST_BEGIN) != 0 &&
          (get16(&assist_sent.back()[0]) & SML_ASSIST_END) != 0);
    // The set is used: nothing more, though the receiver still has no fix.
    fake_millis += 10000;
    CHECK(run_session_acking() == 0 && job_starts == 1);
    // The PIC's poll after the session: what took.
    orbits.gps = 0xFFFFFFFFUL;
    orbits.galileo_low = 0xFFFFFFFFUL;
    orbits.held = 40;
    // Step 4: still no fix 30 s after the session: a fetch without a position.
    fake_millis += ASSIST_REFETCH_AFTER_S * 1000U;
    assist_service(true);
    CHECK(job_starts == 2 && strstr(job.url, "lat=") == NULL);
    serve(200, body);
    frames = run_session_acking();
    // Its difference: GPS and Galileo 1-32 now held (Galileo 33 is not).
    CHECK(frames == 63 - 14 - 14 && console.out.find("position NONE") != std::string::npos);
    // Once only.
    fake_millis += 120000;
    CHECK(run_session_acking() == 0 && job_starts == 2);
    // What it shows.
    assist_print(&out, true);
    CHECK(out.out.find("Assistance: local ON, remote ON") != std::string::npos &&
          out.out.find("Receiver: M9 NEO-M9N SPG 4.04") != std::string::npos &&
          out.out.find("Last session: COMPLETE") != std::string::npos &&
          out.out.find("Position hint: 52.50, -1.20, +/- 38 km (GEOIP), sent") !=
              std::string::npos &&
          out.out.find("Request: https://rubidium") != std::string::npos);
    hint_answered = true;
    out.out.clear();
    assist_print(&out, false);
    CHECK(out.out.find("+/- 38 km (GEOIP), ACK") != std::string::npos);
    out.out.clear();
    assist_print_orb(&out);
    CHECK(out.out.find("GPS") != std::string::npos &&
          out.out.find("frames to send") != std::string::npos);
    // After expires and the gap: a new set, if still no fix.
    fake_utc = 1797957679UL + 1U;
    fake_millis += ASSIST_FETCH_GAP_S * 1000U;
    assist_service(true);
    CHECK(job_starts == 3);
    fail_job(NET_GET_TIMEOUT);
    assist_service(true);
    CHECK(console.out.find("fetch failed: result 4; next in 1 h") != std::string::npos);
    fake_millis += ASSIST_FAILURE_WAIT_S * 1000U - 1000U;
    assist_service(true);
    CHECK(job_starts == 3);
    fake_millis += 1000U;
    assist_service(true);
    CHECK(job_starts == 4);
}

static std::string thin_body(const std::string &body)
{
    std::string thin = body;
    std::string::size_type at = thin.find("\"expires\"");
    std::string::size_type end;

    // The service's expires is generated when no system has four usable
    // satellites now.
    CHECK(at != std::string::npos);
    at = thin.find_first_of("0123456789", at);
    end = thin.find_first_not_of("0123456789", at);
    thin.replace(at, end - at, std::to_string(GENERATED)); // = generated
    return thin;
}

static void recorded_receiver(void)
{
    receiver.flags |= SML_RECEIVER_POSITION_RECORDED;
    receiver.latitude_e7 = 516612345;
    receiver.longitude_e7 = -12345678;
    receiver.position_accuracy_m = 150;
}

static void test_thin_set(const std::string &body)
{
    std::string thin = thin_body(body);
    size_t sent;
    int frames;
    Stream out;

    printf("a thin set: expires at its generated time\n");
    // GeoIP position: sent once, then step 4 refetches without a position.
    reset_world();
    fake_utc = GENERATED + 60U;
    assist_service(true);
    CHECK(job_starts == 1);
    serve(200, thin);
    frames = run_session_acking();
    CHECK(console.out.find("thin: no system with four satellites") != std::string::npos);
    CHECK(frames == 63 && console.out.find("COMPLETE, 63 accepted") != std::string::npos);
    fake_millis += 10000;
    CHECK(run_session_acking() == 0 && job_starts == 1);
    fake_millis += ASSIST_REFETCH_AFTER_S * 1000U;
    assist_service(true);
    CHECK(job_starts == 2 && strstr(job.url, "lat=") == NULL);

    // The PIC's record: no step 4. The next fetch waits ASSIST_THIN_WAIT_S,
    // not the usual gap: the service would only send the same thin set.
    reset_world();
    recorded_receiver();
    fake_utc = GENERATED + 60U;
    assist_service(true);
    CHECK(job_starts == 1);
    serve(200, thin);
    CHECK(run_session_acking() == 63);
    out.out.clear();
    assist_print(&out, false);
    CHECK(out.out.find("Set: none held") != std::string::npos); // freed once sent
    fake_millis += ASSIST_FETCH_GAP_S * 1000U;
    CHECK(run_session_acking() == 0 && job_starts == 1);
    fake_millis += (ASSIST_THIN_WAIT_S - ASSIST_FETCH_GAP_S) * 1000U;
    assist_service(true);
    CHECK(job_starts == 2);

    // Held unsent (the PIC busy): kept while useful, but not past an hour
    // from its fetch, the service's visibility horizon.
    reset_world();
    recorded_receiver();
    fake_utc = GENERATED + 60U;
    assist_service(true);
    serve(200, thin);
    orbits.flags |= SML_ORBITS_BUSY;
    sent = assist_sent.size();
    for (int minute = 0; minute < 59; minute++)
    {
        fake_millis += 60000;
        assist_service(true);
    }
    orbits.flags &= (uint16_t)~SML_ORBITS_BUSY;
    CHECK(job_starts == 1);
    CHECK(run_session_acking() == 63); // still held at 59 min: sent
    reset_world();
    recorded_receiver();
    fake_utc = GENERATED + 60U;
    assist_service(true);
    serve(200, thin);
    orbits.flags |= SML_ORBITS_BUSY;
    sent = assist_sent.size();
    for (int minute = 0; minute < 61; minute++)
    {
        fake_millis += 60000;
        assist_service(true);
    }
    orbits.flags &= (uint16_t)~SML_ORBITS_BUSY;
    assist_service(true);
    CHECK(assist_sent.size() == sent && job_starts == 2); // freed at 1 h: fetched afresh
}

static void test_record_and_family(const std::string &body)
{
    printf("the PIC's record, an F10, local off, a fix\n");
    reset_world();
    receiver.flags |= SML_RECEIVER_POSITION_RECORDED;
    receiver.latitude_e7 = 516612345;
    receiver.longitude_e7 = -8412345;
    assist_service(true);
    // The record's position (rounded to 0.1 degree); no hint.
    CHECK(hints == 0 && job_starts == 1 && strstr(job.url, "&lat=51.7&lon=-0.8&prec=1") != NULL);
    serve(200, body);
    CHECK(run_session_acking() == 63);
    // No step 4 with the record's position.
    fake_millis += 60000;
    CHECK(run_session_acking() == 0 && job_starts == 1);

    reset_world();
    receiver.family = SML_GNSS_FAMILY_F10;
    assist_service(true);
    CHECK(strstr(job.url, "gnss=gps,gal,bds,qzss&") != NULL);
    serve(200, body);
    CHECK(run_session_acking() == 50); // no GLONASS

    // An IPv6 literal server: bracketed in the URL.
    reset_world();
    strcpy(user_prefs_assist.server, "2001:db8::31");
    assist_service(true);
    CHECK(strstr(job.url, "https://[2001:db8::31]/smol_assist/api/v1/assist?") == job.url);

    reset_world();
    receiver.family = SML_GNSS_FAMILY_UNKNOWN;
    assist_service(true);
    CHECK(job_starts == 0);

    // Local off: nothing (the receiver needs the PIC's time first).
    reset_world();
    receiver.flags &= (uint16_t)~SML_RECEIVER_AID_LOCAL;
    assist_service(true);
    CHECK(job_starts == 0);
    {
        Stream out;
        assist_print(&out, false);
        CHECK(out.out.find("local OFF") != std::string::npos);
    }
    // Not CURRENT, busy, time not trusted, a fix, no receiver: nothing.
    reset_world();
    orbits.flags &= (uint16_t)~SML_ORBITS_CURRENT;
    assist_service(true);
    orbits.flags |= SML_ORBITS_CURRENT | SML_ORBITS_BUSY;
    assist_service(true);
    orbits.flags &= (uint16_t) ~(SML_ORBITS_BUSY | SML_ORBITS_TIME_TRUSTED);
    assist_service(true);
    orbits.flags |= SML_ORBITS_TIME_TRUSTED | SML_ORBITS_FIX;
    assist_service(true);
    have_pic = false;
    assist_service(true);
    CHECK(job_starts == 0);
    // No network, or the clock not set for certificates: waits.
    reset_world();
    assist_service(false);
    clock_ready = false;
    assist_service(true);
    CHECK(job_starts == 0);
    clock_ready = true;
    task_busy = true; // the updater's download
    assist_service(true);
    CHECK(job_starts == 0);
    task_busy = false;
    assist_service(true);
    CHECK(job_starts == 1);
}

static void test_polls_and_failures(const std::string &body)
{
    printf("old GNSS-ORBITS, failed fetches, the PIC stopping a session\n");
    reset_world();
    orbits.age_s = ASSIST_ORBITS_OLD_S + 1U;
    assist_service(true);
    CHECK(job_starts == 0 && gnss_requests.size() == 1 && gnss_requests[0] == SML_GNSS_ORB_QUIET);
    fake_millis += 10000;
    assist_service(true);
    CHECK(gnss_requests.size() == 1); // 30 s apart
    fake_millis += 20000;
    assist_service(true);
    CHECK(gnss_requests.size() == 2);
    orbits.age_s = 2;
    assist_service(true);
    CHECK(job_starts == 1);
    // The server's error, then a stale response: neither used.
    serve(429, "{\"error\": {\"code\": \"rate_limited\", \"message\": \"slow\"}}");
    assist_service(true);
    CHECK(console.out.find("fetch failed: HTTP 429 rate_limited") != std::string::npos);
    fake_millis += ASSIST_FAILURE_WAIT_S * 1000U;
    fake_utc = GENERATED + 3600;
    assist_service(true);
    CHECK(job_starts == 2);
    serve(200, body);
    assist_service(true);
    CHECK(console.out.find("generated more than 10 min") != std::string::npos &&
          assist_sent.empty());
    // A fix during a session: the PIC answers STATE, and it stops there.
    reset_world();
    assist_service(true);
    serve(200, body);
    assist_service(true);
    assist_service(true);
    CHECK(assist_sent.size() == 1);
    pic_answers();
    assist_service(true);
    CHECK(assist_sent.size() == 2);
    pic_answers(SML_RESULT_NACK, SML_ERROR_STATE);
    orbits.flags |= SML_ORBITS_FIX;
    for (int pass = 0; pass < 20; pass++)
    {
        assist_service(true);
        fake_millis += 100;
    }
    CHECK(assist_sent.size() == 2 &&
          console.out.find("ended, the receiver has a fix, ") != std::string::npos &&
          console.out.find("REFUSED") == std::string::npos);
    // STATE without a fix (the receiver lost, say): said as it is.
    reset_world();
    assist_service(true);
    serve(200, body);
    assist_service(true);
    assist_service(true);
    pic_answers(SML_RESULT_NACK, SML_ERROR_STATE);
    for (int pass = 0; pass < 20; pass++)
    {
        assist_service(true);
        fake_millis += 100;
    }
    CHECK(console.out.find("REFUSED (state)") != std::string::npos);
    // BUSY: the same set again 30 s later.
    reset_world();
    assist_service(true);
    serve(200, body);
    assist_service(true);
    assist_service(true);
    pic_answers(SML_RESULT_NACK, SML_ERROR_BUSY);
    assist_service(true);
    CHECK(assist_sent.size() == 1 && job_starts == 1);
    fake_millis += 29000;
    assist_service(true);
    CHECK(assist_sent.size() == 1);
    fake_millis += 1000;
    {
        int again = run_session_acking();
        CHECK(again == 63 && job_starts == 1);
    }
    // The PIC into its SPL mid-session: cancelled.
    reset_world();
    assist_service(true);
    serve(200, body);
    assist_service(true);
    assist_service(true);
    pic_answers();
    in_spl = true;
    assist_service(true);
    CHECK(assist_sent.size() == 1 && console.out.find("CANCELLED") != std::string::npos);
    // Remote off mid-session: cancelled too.
    reset_world();
    assist_service(true);
    serve(200, body);
    assist_service(true);
    assist_service(true);
    assist_set_remote(false);
    assist_service(true);
    CHECK(console.out.find("CANCELLED") != std::string::npos);
    // A pinned zone: no location, so no hint, and no position sent.
    reset_world();
    details.have_location = false;
    zone.source = SML_TZ_SOURCE_PINNED;
    assist_service(true);
    CHECK(hints == 0 && strstr(job.url, "lat=") == NULL);
}

static void test_now(const std::string &body)
{
    Stream out;

    printf("assist remote now\n");
    reset_world();
    user_prefs_assist.remote = 0; // works with remote off: for testing
    CHECK(assist_remote_now(&out) && job_starts == 1 &&
          out.out.find("assist: fetching https://") != std::string::npos);
    out.out.clear();
    CHECK(!assist_remote_now(&out) && out.out.find("under way") != std::string::npos);
    serve(200, body);
    assist_service(true); // the fetch taken; remote off, so no session by itself
    CHECK(assist_sent.empty());
    out.out.clear();
    CHECK(assist_remote_now(&out) && out.out.find("sending 63 frames") != std::string::npos);
    // Everything held: nothing to send.
    reset_world();
    assist_service(true);
    serve(200, body);
    memset(&orbits.gps, 0xFF, sizeof(orbits) - offsetof(SML_GNSS_ORBITS_PAYLOAD, gps));
    assist_service(true);
    CHECK(assist_sent.empty());
    out.out.clear();
    CHECK(assist_remote_now(&out) && out.out.find("nothing to send") != std::string::npos);
    have_pic = false;
    out.out.clear();
    CHECK(!assist_remote_now(&out) && out.out.find("no receiver") != std::string::npos);
}

static void test_orb_and_manual(void)
{
    Stream out;

    printf("assist orb asks when it does not know; a manual failure holds nothing back\n");
    // Polled 9 min ago, with a fix (the PIC does not poll then): asked now.
    reset_world();
    user_prefs_assist.remote = 0;
    orbits.flags = SML_ORBITS_VALID | SML_ORBITS_FIX | SML_ORBITS_TIME_TRUSTED;
    orbits.age_s = 555;
    orbits_received_ms = fake_millis;
    assist_print_orb(&out);
    CHECK(out.out.find("asking the receiver") != std::string::npos && gnss_requests.size() == 1 &&
          gnss_requests[0] == SML_GNSS_ORB_QUIET);
    out.out.clear();
    assist_print_orb(&out);
    CHECK(out.out.find("waiting for the receiver") != std::string::npos &&
          gnss_requests.size() == 1);
    // The periodic GNSS-ORBITS, still the old poll: not the answer.
    fake_millis += 500;
    orbits.age_s = 556;
    orbits_received_ms = fake_millis;
    assist_service(true);
    CHECK(console.out.empty());
    // The new poll's: the table, on the console.
    fake_millis += 1000;
    orbits.age_s = 0;
    orbits.held = 56;
    orbits_received_ms = fake_millis;
    assist_service(true);
    CHECK(console.out.find("Receiver holds: 56 held") != std::string::npos &&
          console.out.find("Set: none held") != std::string::npos);
    // Known lately: printed at once, nothing asked.
    out.out.clear();
    assist_print_orb(&out);
    CHECK(out.out.find("Receiver holds: 56 held") != std::string::npos &&
          gnss_requests.size() == 1);
    // No answer in 15 s: said, with what is known.
    fake_millis += 120000;
    out.out.clear();
    console.out.clear();
    assist_print_orb(&out);
    CHECK(gnss_requests.size() == 2);
    fake_millis += 14999;
    assist_service(true);
    CHECK(console.out.empty());
    fake_millis += 1;
    assist_service(true);
    CHECK(console.out.find("no NAV-ORB from the receiver") != std::string::npos &&
          console.out.find("Receiver holds: not known") != std::string::npos);

    // A manual fetch that fails: no back-off for the automatic ones.
    reset_world();
    user_prefs_assist.remote = 0;
    CHECK(assist_remote_now(&out) && job_starts == 1);
    fail_job(NET_GET_TIMEOUT);
    assist_service(true);
    CHECK(console.out.find("fetch failed: result 4\n") != std::string::npos &&
          console.out.find("next in") == std::string::npos);
    user_prefs_assist.remote = 1;
    assist_service(true);
    CHECK(job_starts == 2);
    // ... while an automatic failure still waits the hour.
    fail_job(NET_GET_TIMEOUT);
    assist_service(true);
    CHECK(console.out.find("next in 1 h") != std::string::npos);
    fake_millis += 60000;
    assist_service(true);
    CHECK(job_starts == 2);
}

static void test_ask_and_forget(const std::string &body)
{
    Stream out;
    const uint32_t want_receiver = (uint32_t)SML_CLASS_GNSS << 8 | SML_GNSS_RECEIVER;
    const uint32_t want_orbits = (uint32_t)SML_CLASS_GNSS << 8 | SML_GNSS_ORBITS;

    printf("asking for what the ESP does not know; assist remote forget\n");
    // After an ESP restart: no GNSS-RECEIVER held. Asked, 10 s apart.
    reset_world();
    receiver_received_ms = fake_millis - 200000U;
    orbits_received_ms = fake_millis - 200000U;
    assist_service(true);
    CHECK(message_requests.size() == 1 && message_requests[0] == want_receiver && job_starts == 0);
    fake_millis += 5000;
    assist_service(true);
    CHECK(message_requests.size() == 1);
    fake_millis += 5000;
    assist_service(true);
    CHECK(message_requests.size() == 2 && message_requests[1] == want_receiver);
    // It came: GNSS-ORBITS next (remote on, identified).
    receiver_received_ms = fake_millis;
    fake_millis += 10000;
    assist_service(true);
    CHECK(message_requests.size() == 3 && message_requests[2] == want_orbits);
    // Both known: nothing asked, and assistance goes on.
    orbits_received_ms = fake_millis;
    fake_millis += 10000;
    assist_service(true);
    CHECK(message_requests.size() == 3 && job_starts == 1);
    // Remote off, or no receiver identified: GNSS-ORBITS is not asked for.
    reset_world();
    user_prefs_assist.remote = 0;
    orbits_received_ms = fake_millis - 200000U;
    assist_service(true);
    CHECK(message_requests.empty());
    user_prefs_assist.remote = 1;
    receiver.flags = 0;
    assist_service(true);
    CHECK(message_requests.empty());
    // In the SPL: nothing.
    reset_world();
    receiver_received_ms = fake_millis - 200000U;
    in_spl = true;
    assist_service(true);
    CHECK(message_requests.empty());

    // Forget: the used set, the hour's wait, the refetch and the hint gone.
    reset_world();
    assist_service(true);
    serve(200, body);
    CHECK(run_session_acking() == 63 && hints == 1);
    fake_millis += 1000;
    out.out.clear();
    assist_remote_forget(&out);
    CHECK(out.out.find("forgotten") != std::string::npos);
    assist_service(true);
    CHECK(job_starts == 2 && hints == 2); // at once, as at a start
    out.out.clear();
    assist_remote_forget(&out);
    CHECK(out.out.find("a fetch is under way") != std::string::npos);
    serve(200, body);
    assist_service(true);
    assist_service(true);
    CHECK(!assist_sent.empty());
    // Mid-session: cancelled, said so.
    assist_remote_forget(&out);
    CHECK(console.out.find("CANCELLED") != std::string::npos);
}

int main(void)
{
    std::string body = read_file("fixtures/assist_pretty.json");

    test_cold_start(body);
    test_record_and_family(body);
    test_polls_and_failures(body);
    test_now(body);
    test_thin_set(body);
    test_orb_and_manual();
    test_ask_and_forget(body);
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

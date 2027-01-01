/*
 * The console commands (src/console/commands.cpp) and the PIC link
 * (src/pic/pic_link.cpp) on the host, against a PIC played by the test: what
 * each line sends the PIC, and how its answers are handled. The value
 * parsers (src/util/parse.cpp) too. The ESP's other modules are stand-ins
 * that record what they were asked.
 */
#include <Arduino.h>
#include <esp_system.h>

#include "../../src/util/loop_timing.h"
#include "../../src/timing/temp_comp.h"
#include "../../src/console/commands.h"
#include "../../src/net/telnet.h"
#include "../../src/net/telnet_auth.h"
#include "../../src/net/updater.h"
#include "../../src/net/wifi_link.h"
#include "../../src/pic/pic_boot.h"
#include "../../src/pic/pic_link.h"
#include "../../src/pic/pic_report.h"
#include "../../src/settings/ntp_settings.h"
#include "../../src/settings/user_prefs.h"
#include "../../src/console/ntp_print.h"
#include "../../src/pic/ntp_report.h"
#include <smol_time_client.h>
#include "../../src/timing/pps_capture.h"
#include "../../src/tz/leap.h"
#include "../../src/tz/tzinfo.h"
#include "../../src/util/parse.h"
#include "../../src/util/time_text.h"

static int failures, checks;
#define CHECK(cond)                                          \
    do                                                       \
    {                                                        \
        checks++;                                            \
        if (!(cond))                                         \
        {                                                    \
            failures++;                                      \
            printf("  FAIL line %d: %s\n", __LINE__, #cond); \
        }                                                    \
    } while (0)

// ---- The Arduino core and the ESP ------------------------------------------------

HardwareSerial Serial(0);
uint32_t fake_millis = 1000;
EspClass ESP;
int64_t esp_timer_get_time(void)
{
    return (int64_t)fake_millis * 1000;
}
static esp_reset_reason_t reset_reason = ESP_RST_POWERON;
esp_reset_reason_t esp_reset_reason(void)
{
    return reset_reason;
}

// ---- Stand-ins for the ESP's modules, recording what they were asked ---------------

static std::string calls;
static void called(const char *name)
{
    calls += name;
    calls += ' ';
}

UserPrefs user_prefs;
UserPrefsNtp user_prefs_ntp;
UserPrefsTcomp user_prefs_esp_tcomp = {1, TEMP_COMP_NOT_SET, 0, 0};
static int prefs_saves;
static int learnt_saves;
void user_prefs_save_tcomp_learnt(void)
{
    learnt_saves++;
}
char *user_prefs_ntp_server(int index)
{
    return index == 0 ? user_prefs.fields.ntp.server : user_prefs_ntp.server[index - 1];
}
void user_prefs_reset(void)
{
    called("prefs-reset");
    memset(&user_prefs, 0, sizeof user_prefs);
    memset(&user_prefs_ntp, 0, sizeof user_prefs_ntp);
    user_prefs.fields.ntp.interval = NTP_INTERVAL_DEFAULT;
    user_prefs.fields.telnet.port = TELNET_PORT_DEFAULT;
    user_prefs_esp_tcomp.enabled = 1;
    user_prefs_esp_tcomp.set_ppb_per_c = TEMP_COMP_NOT_SET;
}
void user_prefs_save(void)
{
    prefs_saves++;
}
void user_prefs_print(Stream *output)
{
    output->printf("(prefs)\n");
}
void nvs_print_usage(Stream *output)
{
    output->printf("(nvs)\n");
}
void user_prefs_set_string(char *field, const char *value)
{
    memset(field, 0, USER_PREFS_STORED_STRING_SIZE);
    strncpy(field, value, USER_PREFS_MAX_STRING_SIZE);
}

void telnet_start(Stream *)
{
    called("telnet-start");
}
void telnet_stop(Stream *)
{
    called("telnet-stop");
}
void telnet_enable(Stream *)
{
    called("telnet-enable");
}
void telnet_disable(Stream *)
{
    called("telnet-disable");
}
void telnet_set_port(Stream *, uint16_t port)
{
    user_prefs.fields.telnet.port = port;
}
bool telnet_is_running(void)
{
    return false;
}
void ntp_gnss_print(Stream *output, bool verbose)
{
    output->printf(verbose ? "(ntp gnss -v)\n" : "(ntp gnss)\n");
}
void ntp_gnss_reset(void)
{
    called("ntp-gnss-reset");
}
// A telnet connection: its stream, and whether it has logged in.
static Stream telnet_stream;
static bool telnet_connected;
static bool telnet_logged_in;
Stream *telnet_client(void)
{
    return telnet_connected ? &telnet_stream : NULL;
}
bool telnet_authorised(void)
{
    return telnet_logged_in;
}
void telnet_set_authorised(bool on)
{
    telnet_logged_in = on;
}
// telnet_auth's platform: a fake NVS record, and a counter for salts.
static TelnetAuthRecord stored_auth;
static bool auth_stored;
bool telnet_auth_load(TelnetAuthRecord *record)
{
    *record = stored_auth;
    return auth_stored;
}
void telnet_auth_save(const TelnetAuthRecord *record)
{
    stored_auth = *record;
    auth_stored = true;
}
void telnet_auth_random(uint8_t *data, uint32_t length)
{
    static uint8_t next = 1;
    for (uint32_t index = 0; index < length; index++)
        data[index] = next++;
}
void telnet_print(Stream *output, bool)
{
    output->printf("(telnet)\n");
}
void telnet_new_password(Stream *output)
{
    char made[TELNET_MADE_TEXT];

    telnet_auth_make(made);
    output->printf("Telnet password: %s (made by the clock)\n", made);
}

void app_image_print(Stream *output)
{
    output->printf("Image:    app0, valid; rollback possible\n");
}
static int confirmations;
void app_image_confirm_by_hand(void)
{
    confirmations++;
}
static int rollbacks;
static bool rollback_forced;
void app_image_rollback(Stream *output, bool force)
{
    rollbacks++;
    rollback_forced = force;
    output->printf("ESP rollback: (test)\n");
}
void updater_set_server(const char *server)
{
    user_prefs_set_string(user_prefs.fields.updater.server, server);
}
void updater_set_path(const char *path)
{
    user_prefs_set_string(user_prefs.fields.updater.path, path);
}
void updater_set_config(const char *config)
{
    user_prefs_set_string(user_prefs.fields.updater.config, config);
}
static bool updater_busy; // an operation under way: checks refused
bool updater_check(Stream *)
{
    called("update-check");
    return !updater_busy;
}
bool updater_check_auto(Stream *)
{
    called("update-check-auto");
    return !updater_busy;
}
void updater_pull(Stream *)
{
    called("update-pull");
}
void updater_esp(Stream *, bool force)
{
    called(force ? "update-esp-force" : "update-esp");
}
void updater_spl(Stream *, bool force)
{
    called(force ? "update-spl-force" : "update-spl");
}
void pic_boot_print_staged(Stream *, bool verbose)
{
    called(verbose ? "staged-verbose" : "staged");
}
void pic_boot_erase(Stream *, bool application, bool spl)
{
    called(application && spl ? "erase-all" : application ? "erase-pic" : spl ? "erase-spl" : "erase-none");
}
void updater_pic(Stream *, bool force)
{
    called(force ? "update-pic-force" : "update-pic");
}
void updater_print_downloads(Stream *, bool verbose)
{
    called(verbose ? "downloads-verbose" : "downloads");
}
bool updater_is_available(void)
{
    return false;
}
bool updater_pic_is_available(void)
{
    return false;
}
void pic_boot_print(Stream *, bool verbose)
{
    called(verbose ? "boot-print-verbose" : "boot-print");
}
void pic_boot_command(Stream *, uint8_t command)
{
    called(command == SML_BOOT_CMD_RUN ? "boot-run" : command == SML_BOOT_CMD_HOLD ? "boot-hold" : "boot-other");
}
bool updater_is_running(void)
{
    return updater_busy;
}

void wifi_link_forget(void)
{
    called("wifi-forget");
}
void wifi_link_clear(Stream *)
{
    called("wifi-clear");
}
void wifi_link_setup(Stream *)
{
    called("wifi-setup");
}
void wifi_link_reconnect(void)
{
    called("wifi-connect");
}
void wifi_link_set_ipv6(Stream *output, bool on)
{
    user_prefs_wifi_ipv6 = on ? 1 : 0;
    called(on ? "ipv6-on" : "ipv6-off");
    output->printf("wifi ipv6: %s\n", on ? "ON" : "OFF");
}
int32_t user_prefs_wifi_enabled = 1;
void wifi_link_set_enabled(Stream *output, bool on)
{
    user_prefs_wifi_enabled = on ? 1 : 0;
    called(on ? "wifi-on" : "wifi-off");
    output->printf("wifi: %s\n", on ? "ON" : "OFF");
}
void wifi_link_disconnect(void)
{
    called("wifi-disconnect");
}
void wifi_link_scan(Stream *)
{
    called("wifi-scan");
}
void wifi_link_print(Stream *output, bool)
{
    output->printf("(wifi)\n");
}
const char *wifi_link_hostname(void)
{
    return "smol";
}
uint32_t wifi_link_clock_id(void)
{
    return 0x06D4D0;
}

int32_t user_prefs_ntp_asymmetry_us;
int32_t user_prefs_ntp_dhcp = SMOL_TIME_DHCP_ENABLED;
int32_t user_prefs_wifi_ipv6 = 1;
const char *user_prefs_ntp_dhcp_name(int32_t mode)
{
    return mode == SMOL_TIME_DHCP_DISABLED    ? "disable"
           : mode == SMOL_TIME_DHCP_PREFERRED ? "prefer"
                                              : "enable";
}
int32_t user_prefs_ntp_offset_us[SMOL_TIME_SERVERS + 1];
bool ntp_settings_apply(void)
{
    called("ntp-settings");
    return true;
}

static bool ntp_known = true;
void smol_time_client_resync(SmolTimeClient *)
{
    called("ntp-sync");
}
struct SmolTimeClient
{
};
SmolTimeClient clock_ntp;
bool smol_time_client_utc_now(const SmolTimeClient *, uint32_t *utc_seconds)
{
    *utc_seconds = 1800000000UL;
    return ntp_known;
}
bool smol_time_client_utc_at(const SmolTimeClient *, int64_t, int64_t *)
{
    return false;
}
void ntp_print(Stream *output, bool verbose)
{
    output->printf(verbose ? "(ntp -v)\n" : "(ntp)\n");
}
void ntp_print_sources(Stream *output, bool)
{
    output->printf("(ntp sources)\n");
}
void ntp_print_tracking(Stream *output)
{
    output->printf("(ntp tracking)\n");
}
static bool ntp_to_pic = true;
void ntp_set_pic_report(bool send)
{
    ntp_to_pic = send;
}
bool ntp_pic_report(void)
{
    return ntp_to_pic;
}

bool net_task_busy(void)
{
    return false;
}
uint32_t net_task_stack_free(void)
{
    return 4096;
}
static const char *watchdog_text = "task watchdog";
const char *watchdog_reset_text(void)
{
    return watchdog_text;
}
bool watchdog_running(void)
{
    return true;
}
bool tzinfo_update(Stream *)
{
    called("tz-lookup");
    return true;
}
bool tzinfo_check(Stream *)
{
    called("tz-check");
    return true;
}
void tzinfo_set_enabled(bool enabled)
{
    user_prefs.fields.rtzinfo.flags.enabled = enabled;
}
void tzinfo_set_server(const char *server)
{
    user_prefs_set_string(user_prefs.fields.rtzinfo.server, server);
}
void tzinfo_set_path(const char *path)
{
    user_prefs_set_string(user_prefs.fields.rtzinfo.path, path);
}
char user_prefs_tz_zone[TZ_ZONE_SIZE];
// GNSS assistance (assist.h): settings here, actions noted.
UserPrefsAssist user_prefs_assist;
void assist_set_remote(bool on)
{
    user_prefs_assist.remote = on ? 1 : 0;
}
void assist_set_server(const char *server)
{
    user_prefs_set_string(user_prefs_assist.server, server);
}
void assist_set_path(const char *path)
{
    user_prefs_set_string(user_prefs_assist.path, path);
}
void assist_remote_forget(Stream *output)
{
    called("assist-forget");
    output->printf("assist remote: forgotten\n");
}
bool assist_remote_now(Stream *output)
{
    called("assist-now");
    output->printf("assist: fetching\n");
    return true;
}
void assist_print(Stream *output, bool verbose)
{
    called(verbose ? "assist-v" : "assist");
    output->printf("Assistance: shown\n");
}
void assist_print_orb(Stream *output)
{
    called("assist-orb");
    output->printf("held have send\n");
}
static int zone_lookups;
static TzinfoSchedule held_schedule;
static const char *lookup_state = "";
const TzinfoSchedule *tzinfo_schedule(void)
{
    return &held_schedule;
}
void tzinfo_lookup_state(char *text, size_t size)
{
    snprintf(text, size, "%s", lookup_state);
}
static void hold(const char *zone, uint8_t source)
{
    memset(&held_schedule, 0, sizeof(held_schedule));
    held_schedule.valid = true;
    held_schedule.source = source;
    strcpy(held_schedule.zone, zone);
}
bool tzinfo_set_zone(const char *name)
{
    // As tzinfo.cpp, with the name check reduced to what the test needs.
    if (name != NULL && (strchr(name, ' ') != NULL || strchr(name, '?') != NULL))
    {
        return false;
    }
    memset(user_prefs_tz_zone, 0, sizeof(user_prefs_tz_zone));
    if (name != NULL)
    {
        strncpy(user_prefs_tz_zone, name, sizeof(user_prefs_tz_zone) - 1);
    }
    zone_lookups++;
    return true;
}
void tzinfo_print(Stream *output, bool)
{
    output->printf("(tzinfo)\n");
}
void leap_print(Stream *output, bool)
{
    output->printf("(leap)\n");
}

bool pps_pic_latest(SmolTimePpsEdge *)
{
    return false;
}
bool pps_gnss_latest(SmolTimePpsEdge *)
{
    return false;
}
static std::string pic_text; // the PIC's console text, as printed
void console_write_text(const uint8_t *text, size_t length)
{
    pic_text.append((const char *)text, length);
}
void console_printf(const char *, ...)
{
}

// ---- The PIC, played by the test -----------------------------------------------------

typedef struct
{
    uint8_t class_id, message_id;
    uint8_t payload[SML_MAX_PAYLOAD_BYTES];
} Frame;

static std::vector<Frame> sent;

// Everything the ESP has sent since the last call, decoded into sent.
static HardwareSerial *link_uart;
static void collect(void)
{
    static SmlParser parser;
    static bool started;
    SmlFrame frame;

    if (!started)
    {
        sml_parser_init(&parser);
        started = true;
    }
    sent.clear();
    for (uint8_t byte : link_uart->tx)
    {
        if (sml_parser_push(&parser, byte, &frame))
        {
            do
            {
                Frame decoded;
                decoded.class_id = frame.class_id;
                decoded.message_id = frame.message_id;
                sml_decode(sml_message(frame.class_id, frame.message_id)->layout, frame.payload,
                           decoded.payload);
                sent.push_back(decoded);
            } while (sml_parser_next(&parser, &frame));
        }
    }
    link_uart->tx.clear();
}

static void from_pic(uint8_t class_id, uint8_t message_id, const void *native)
{
    uint8_t frame[SML_MAX_FRAME_BYTES];
    uint16_t length = sml_frame_message(class_id, message_id, native, frame);
    link_uart->rx.insert(link_uart->rx.end(), frame, frame + length);
    pic_link_service();
}

static SML_STAT_SETTINGS_PAYLOAD pic_settings;

static void send_stat_settings(void)
{
    from_pic(SML_CLASS_STAT, SML_STAT_SETTINGS, &pic_settings);
}

static void answer(uint16_t token, uint16_t command, uint16_t status, uint16_t detail)
{
    SML_CMD_RESPONSE_PAYLOAD response = {status, detail, token, command, pic_settings.revision};
    from_pic(SML_CLASS_CMD, SML_CMD_RESPONSE, &response);
}

// Runs a line; what it printed, and what it sent, decoded.
static Stream console;
static std::string run(const char *text)
{
    char line[128];

    snprintf(line, sizeof line, "%s", text);
    console.out.clear();
    calls.clear();
    commands_execute(&console, line);
    collect();
    return console.out;
}

// The same, typed at the telnet connection.
static std::string run_telnet(const char *text)
{
    char line[128];

    snprintf(line, sizeof line, "%s", text);
    telnet_stream.out.clear();
    calls.clear();
    commands_execute(&telnet_stream, line);
    collect();
    return telnet_stream.out;
}
static std::string run_telnet(const std::string &text)
{
    return run_telnet(text.c_str());
}

static const SML_CMD_USER_PAYLOAD *user(size_t index)
{
    if (index >= sent.size() || sent[index].class_id != SML_CLASS_CMD ||
        sent[index].message_id != SML_CMD_USER)
        return NULL;
    return (const SML_CMD_USER_PAYLOAD *)sent[index].payload;
}

static const SML_CMD_SETTINGS_PAYLOAD *settings_write(size_t index)
{
    if (index >= sent.size() || sent[index].class_id != SML_CLASS_CMD ||
        sent[index].message_id != SML_CMD_SETTINGS)
        return NULL;
    return (const SML_CMD_SETTINGS_PAYLOAD *)sent[index].payload;
}

// The PIC applying a write as it would: ACK, the revision up.
static void apply(const SML_CMD_SETTINGS_PAYLOAD *write)
{
    pic_settings.settings = write->settings;
    pic_settings.revision++;
    answer(write->token, SML_OPERATION_SETTINGS_WRITE, SML_RESULT_ACK, SML_ERROR_NONE);
}

static bool contains(const std::string &text, const char *part)
{
    return text.find(part) != std::string::npos;
}

// ---- Tests ---------------------------------------------------------------------------

static void test_parsers(void)
{
    int32_t offset;
    uint32_t value;

    printf("Parsers\n");
    CHECK(parse_offset("+5:30", 86399, &offset) && offset == 19800);
    CHECK(parse_offset("-5", 86399, &offset) && offset == -18000);
    CHECK(parse_offset("1", 86399, &offset) && offset == 3600);
    CHECK(parse_offset("+05:45", 86399, &offset) && offset == 20700);
    CHECK(parse_offset("-0:25:21", 86399, &offset) && offset == -1521);
    CHECK(parse_offset("0", 86399, &offset) && offset == 0);
    CHECK(parse_offset("-18000s", 86399, &offset) && offset == -18000);
    CHECK(!parse_offset("+24", 86399, &offset) && !parse_offset("+5:3", 86399, &offset) &&
          !parse_offset("+5:60", 86399, &offset) && !parse_offset("", 86399, &offset) &&
          !parse_offset("+1h", 86399, &offset) && !parse_offset("90000s", 86399, &offset));

    CHECK(parse_time_of_day("07:30", &value) && value == 27000);
    CHECK(parse_time_of_day("7:30:15", &value) && value == 27015);
    CHECK(parse_time_of_day("27000", &value) && value == 27000);
    CHECK(parse_time_of_day("27015s", &value) && value == 27015);
    CHECK(parse_time_of_day("0", &value) && value == 0);
    CHECK(!parse_time_of_day("24:00", &value) && !parse_time_of_day("86400", &value) &&
          !parse_time_of_day("07:30pm", &value) && !parse_time_of_day("-5", &value) &&
          !parse_time_of_day("s", &value) && !parse_time_of_day("7:5", &value));

    CHECK(parse_moment("2026-10-18T12:34:56Z", &value) && value == 1792326896UL);
    {
        bool local = true;
        CHECK(parse_moment("2026-10-18T12:34:56Z", &value, &local) && !local);
        CHECK(parse_moment("2026-10-18 13:34:56+01:00", &value, &local) && !local);
        CHECK(parse_moment("1792326896", &value, &local) && !local);
        CHECK(parse_moment("2026-10-18 12:34:56", &value, &local) && local &&
              value == 1792326896UL);
        CHECK(parse_moment("2026-10-18", &value, &local) && local);
    }
    CHECK(parse_moment("2026-10-18 13:34:56+01:00", &value) && value == 1792326896UL);
    CHECK(parse_moment("2026-10-18t12:34:56", &value) && value == 1792326896UL);
    CHECK(parse_moment("1792326896", &value) && value == 1792326896UL);
    CHECK(parse_moment("2026-10-18", &value) && value == 1792281600UL);
    CHECK(parse_moment("1970-01-01T00:00Z", &value) && value == 0);
    CHECK(parse_moment("2024-02-29", &value) && !parse_moment("2025-02-29", &value));
    // Loosely: spaces, basic forms, fractions, compact and short offsets.
    CHECK(parse_moment("2026-10-18 12:34:56 Z", &value) && value == 1792326896UL);
    CHECK(parse_moment("2026-10-18  13:34:56 +01:00", &value) && value == 1792326896UL);
    CHECK(parse_moment("20261018T123456Z", &value) && value == 1792326896UL);
    CHECK(parse_moment("20261018T1334+0100", &value) && value == 1792326840UL);
    CHECK(parse_moment("2026-10-18T12:34:56.789Z", &value) && value == 1792326896UL);
    CHECK(parse_moment("2026-10-18T07:34:56-5", &value) && value == 1792326896UL);
    CHECK(parse_moment("2026-10-18T18:04:56+5:30", &value) && value == 1792326896UL);
    CHECK(!parse_moment("2026-10-18_12:34", &value) && !parse_moment("20261018T12345Z", &value) &&
          !parse_moment("2026-10-18T12:34+123", &value) &&
          !parse_moment("2026-10-18T12:34+24:00", &value) &&
          !parse_moment("2026-10-18T12:34:56.", &value));
    CHECK(!parse_moment("2026-13-01", &value) && !parse_moment("2026-10-18T25:00", &value) &&
          !parse_moment("1969-12-31T23:59:59Z", &value) && !parse_moment("-5", &value) &&
          !parse_moment("2026-1-18", &value) && !parse_moment("2026-10-18T12:34Zx", &value));

    CHECK(parse_duration("1024", 128, 86400, &value) && value == 1024);
    CHECK(parse_duration("17m", 128, 86400, &value) && value == 1020);
    CHECK(parse_duration("1h", 128, 86400, &value) && value == 3600);
    CHECK(parse_duration("1d", 128, 86400, &value) && value == 86400);
    CHECK(!parse_duration("2d", 128, 86400, &value) && !parse_duration("1m", 128, 86400, &value) &&
          !parse_duration("m", 0, 10, &value) && !parse_duration("1w", 0, 1000000, &value));
}


// Times to four significant figures, in the largest unit with a whole part.
static void test_time_text(void)
{
    static const struct
    {
        int64_t ns;
        bool plus;
        const char *text;
    } cases[] = {
        {106, false, "106 ns"},         {999, false, "999 ns"},         {1000, false, "1.000 us"},
        {5184800, false, "5.185 ms"},   {-2460800, true, "-2.461 ms"},  {474000, false, "474.0 us"},
        {75933000, true, "+75.93 ms"},  {-151419000, true, "-151.4 ms"}, {9999600, false, "10.00 ms"},
        {999960, false, "1.000 ms"},    {11428000, false, "11.43 ms"},  {1234567890123LL, false, "1235 s"},
        {999999999, false, "1.000 s"},  {13000000000LL, true, "+13.00 s"}, {0, false, "0 ns"},
    };
    char text[TIME_NS_TEXT];

    printf("Times as text\n");
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
    {
        time_format_ns(text, cases[i].ns, cases[i].plus);
        CHECK(strcmp(text, cases[i].text) == 0);
    }
}


static void test_settings(void)
{
    std::string out;
    const SML_CMD_SETTINGS_PAYLOAD *write;
    SML_CMD_SETTINGS_PAYLOAD first;

    printf("PIC settings, written whole\n");
    // Before the PIC has sent its settings: nothing is sent, they are asked for.
    out = run("brightness 1200");
    CHECK(contains(out, "not known yet") && sent.size() == 1 && user(0) != NULL &&
          user(0)->command == SML_USER_REQUEST_MESSAGE &&
          user(0)->argument == ((uint32_t)SML_CLASS_STAT << 8 | SML_STAT_SETTINGS));

    send_stat_settings();
    out = run("tz offset +5:30");
    write = settings_write(0);
    CHECK(sent.size() == 1 && write != NULL && write->expected_revision == 5 &&
          write->settings.base_offset_s == 19800 &&
          (write->settings.flags & SML_SETTING_TZ_AUTO) == 0 && write->flags == 0);
    first = *write;
    // A second change before the first is answered waits, then goes with both.
    out = run("brightness 1200");
    CHECK(sent.empty() && out.empty());
    out = run("tz dst on");
    CHECK(sent.empty());
    apply(&first);
    collect();
    write = settings_write(0);
    CHECK(sent.size() == 1 && write != NULL && write->expected_revision == 6 &&
          write->settings.base_offset_s == 19800 && write->settings.brightness == 1200 &&
          (write->settings.flags & SML_SETTING_BRI_AUTO) == 0 &&
          (write->settings.flags & SML_SETTING_DST_AUTO) == 0 &&
          (write->settings.flags & SML_SETTING_DST_ACTIVE) != 0);
    first = *write;
    console.out.clear();
    apply(&first);
    CHECK(contains(console.out, "PIC settings: ACK"));
    // A STAT-SETTINGS afterwards changes nothing that matters.
    send_stat_settings();

    // Showing a value: from what is known, nothing sent.
    out = run("tz offset");
    CHECK(sent.empty() && contains(out, "tz offset: MANUAL (+05:30)"));
    out = run("brightness");
    CHECK(sent.empty() && contains(out, "brightness: MANUAL") && contains(out, "manual 1200"));
    out = run("tz dst");
    CHECK(contains(out, "tz dst: ON"));

    // Each setting, as it lands in the body.
    struct
    {
        const char *line;
        uint16_t set, clear;
    } flags[] = {
        {"tz offset auto", SML_SETTING_TZ_AUTO, 0},
        {"tz dst auto", SML_SETTING_DST_AUTO, 0},
        {"tz dst off", 0, SML_SETTING_DST_AUTO | SML_SETTING_DST_ACTIVE},
        {"brightness auto", SML_SETTING_BRI_AUTO, 0},
        {"beeps on", SML_SETTING_BEEP_ENABLED, 0},
        {"beeps off", 0, SML_SETTING_BEEP_ENABLED},
        {"alarm 07:30", SML_SETTING_ALARM_ENABLED, 0},
        {"alarm off", 0, SML_SETTING_ALARM_ENABLED},
        {"alarm on", SML_SETTING_ALARM_ENABLED, 0},
        {"display hours 12", SML_SETTING_FORMAT_12H, 0},
        {"display hours 24", 0, SML_SETTING_FORMAT_12H},
    };
    for (auto &flag : flags)
    {
        run(flag.line);
        write = settings_write(0);
        CHECK(write != NULL && (write->settings.flags & flag.set) == flag.set &&
              (write->settings.flags & flag.clear) == 0);
        if (write == NULL)
        {
            printf("  %s\n", flag.line);
            continue;
        }
        first = *write;
        apply(&first);
    }
    CHECK(pic_settings.settings.alarm_offset_s == 27000 &&
          pic_settings.settings.brightness == 1200);
    run("tz dst-offset +0:30");
    CHECK(settings_write(0) != NULL && settings_write(0)->settings.dst_offset_s == 1800);
    first = *settings_write(0);
    apply(&first);
    run("display mmdd");
    CHECK(settings_write(0) != NULL &&
          settings_write(0)->settings.selected_display == SML_DISPLAY_MMDD);
    first = *settings_write(0);
    // Refused: printed, the settings asked for again, a change waiting dropped.
    out = run("osc baseline 40000123");
    CHECK(sent.empty());
    console.out.clear();
    answer(first.token, SML_OPERATION_SETTINGS_WRITE, SML_RESULT_NACK, SML_ERROR_UNSUPPORTED);
    collect();
    CHECK(contains(console.out, "PIC settings: NACK (") &&
          contains(console.out, "not sent, the change before was refused"));
    CHECK(sent.size() == 1 && user(0) != NULL && user(0)->command == SML_USER_REQUEST_MESSAGE);
    out = run("beeps on");
    CHECK(contains(out, "not known yet"));
    send_stat_settings();
    run("display epoch 2026-10-18T12:34:56Z");
    CHECK(settings_write(0) != NULL &&
          settings_write(0)->settings.delta_epoch_utc == 1792326896UL &&
          settings_write(0)->settings.selected_display == pic_settings.settings.selected_display &&
          (settings_write(0)->settings.flags & SML_SETTING_DELTA_LOCAL) == 0);
    first = *settings_write(0);
    apply(&first);
    CHECK(contains(run("display epoch"), "display epoch: 2026-10-18T12:34:56Z\n"));
    // Without a zone: local wall-clock time, flagged; Unix seconds are UTC.
    run("display epoch 2027-01-01 00:00");
    CHECK(settings_write(0) != NULL && settings_write(0)->settings.delta_epoch_utc == 1798761600UL &&
          (settings_write(0)->settings.flags & SML_SETTING_DELTA_LOCAL) != 0);
    first = *settings_write(0);
    apply(&first);
    CHECK(contains(run("display epoch"), "display epoch: 2027-01-01T00:00:00 local\n"));
    run("display epoch 1798761600");
    CHECK(settings_write(0) != NULL &&
          (settings_write(0)->settings.flags & SML_SETTING_DELTA_LOCAL) == 0);
    first = *settings_write(0);
    apply(&first);
    run("display uncertainty");
    CHECK(settings_write(0) != NULL &&
          settings_write(0)->settings.selected_display == SML_DISPLAY_UNCERTAINTY);
    first = *settings_write(0);
    apply(&first);
    run("display ssmm");
    CHECK(settings_write(0) != NULL &&
          settings_write(0)->settings.selected_display == SML_DISPLAY_SSMM);
    first = *settings_write(0);
    apply(&first);
    run("osc baseline 40000123");
    CHECK(settings_write(0) != NULL &&
          settings_write(0)->settings.calibration_fosc_hz == 40000123UL);
    first = *settings_write(0);
    // No answer: the same as a refusal, once it times out.
    fake_millis += 6000;
    console.out.clear();
    pic_link_service();
    collect();
    CHECK(contains(console.out, "PIC settings: no response") && sent.size() == 1 &&
          user(0)->command == SML_USER_REQUEST_MESSAGE);
    send_stat_settings();

    // Bad values: nothing sent.
    out = run("brightness 5000");
    CHECK(sent.empty() && contains(out, "bad value '5000'") && contains(out, "0..4000"));
    out = run("tz offset +25");
    CHECK(sent.empty() && contains(out, "bad value"));
    out = run("display hhmmss");
    CHECK(sent.empty() && contains(out, "expected hhmm|mmss"));
    out = run("alarm 86400");
    CHECK(sent.empty() && contains(out, "bad value"));
}


static void test_pic_actions(void)
{
    std::string out;

    printf("PIC actions\n");
    struct
    {
        const char *line;
        uint16_t command;
        uint32_t argument;
    } actions[] = {
        {"pic", SML_USER_SHOW, SML_SHOW_ALL},
        {"pic stored", SML_USER_SHOW, SML_SHOW_STORED},
        {"tz", SML_USER_SHOW, SML_SHOW_TZ},
        {"display", SML_USER_SHOW, SML_SHOW_DISPLAY},
        {"rtc", SML_USER_SHOW, SML_SHOW_RTC},
        {"osc", SML_USER_SHOW, SML_SHOW_OSC},
        {"gnss", SML_USER_SHOW, SML_SHOW_GNSS},
        {"gnss setup", SML_USER_GNSS, SML_GNSS_SETUP},
        {"gnss setup save", SML_USER_GNSS, SML_GNSS_SAVE},
        {"gnss config", SML_USER_GNSS, SML_GNSS_CONFIG},
        {"gnss reset hot", SML_USER_GNSS, SML_GNSS_RESET_HOT},
        {"gnss reset warm", SML_USER_GNSS, SML_GNSS_RESET_WARM},
        {"gnss reset cold", SML_USER_GNSS, SML_GNSS_RESET_COLD},
        // 2.17: the PIC's aiding moved under assist, the same arguments.
        {"assist local now", SML_USER_GNSS, SML_GNSS_AID},
        {"assist local on", SML_USER_GNSS, SML_GNSS_AID_ON},
        {"assist local off", SML_USER_GNSS, SML_GNSS_AID_OFF},
        {"assist position forget", SML_USER_GNSS, SML_GNSS_POSITION_FORGET},
        {"gnss orb", SML_USER_GNSS, SML_GNSS_ORB},
        {"sensors", SML_USER_SHOW, SML_SHOW_SENSORS},
        {"sources", SML_USER_REQUEST_MESSAGE, (uint32_t)SML_CLASS_STAT << 8 | SML_STAT_SOURCES},
        {"pic save", SML_USER_SAVE, 0},
        {"pic defaults", SML_USER_DEFAULTS, 0},
        {"pic reset", SML_USER_RESET, 0},
        {"pic resync", SML_USER_RESYNC, 0},
        {"pic bootloader", SML_USER_ENTER_BOOTLOADER, 0},
        {"rtc set 1792326896", SML_USER_SET_RTC, 1792326896UL},
        {"rtc set now", SML_USER_SET_RTC, 1800000000UL},
        {"debug", SML_USER_SET_DEBUG, 0},
        {"debug gnss sync", SML_USER_SET_DEBUG, 0xFFFF0000UL | SML_DEBUG_GNSS | SML_DEBUG_SYNC},
        {"debug +ntp -sync", SML_USER_SET_DEBUG, (uint32_t)SML_DEBUG_SYNC << 16 | SML_DEBUG_NTP},
        {"debug -all", SML_USER_SET_DEBUG, (uint32_t)SML_DEBUG_ALL << 16},
        {"debug none", SML_USER_SET_DEBUG, 0xFFFF0000UL},
        {"debug 0x21", SML_USER_SET_DEBUG, 0xFFFF0021UL},
        {"debug rtc events", SML_USER_SET_DEBUG, 0xFFFF0000UL | SML_DEBUG_RTC | SML_DEBUG_EVENTS},
        {"debug +events", SML_USER_SET_DEBUG, SML_DEBUG_EVENTS},
    };
    for (auto &action : actions)
    {
        run(action.line);
        bool found = false;
        for (size_t index = 0; index < sent.size(); index++)
        {
            const SML_CMD_USER_PAYLOAD *command = user(index);
            if (command != NULL && command->command == action.command &&
                command->argument == action.argument)
            {
                found = true;
            }
        }
        CHECK(found);
        if (!found)
        {
            printf("  %s\n", action.line);
        }
    }
    out = run("gnss setup flash");
    CHECK(sent.empty());
    out = run("gnss config now");
    CHECK(sent.empty());
    // No default: a bare reset is never a cold start (or any other).
    out = run("gnss reset");
    CHECK(sent.empty() && contains(out, "gnss reset hot|warm|cold"));
    out = run("gnss reset frozen");
    CHECK(sent.empty());
    // The old forms are gone, without aliases.
    out = run("gnss aid");
    CHECK(sent.empty() && contains(out, "nothing called"));
    out = run("gnss position forget");
    CHECK(sent.empty() && contains(out, "nothing called"));
    out = run("assist local sometimes");
    CHECK(sent.empty());
    out = run("assist position");
    CHECK(sent.empty() && contains(out, "assist position forget"));
    out = run("assist position remember");
    CHECK(sent.empty());
    // Remote, the server and the path: the ESP's settings, nothing to the PIC.
    calls.clear();
    user_prefs_assist.remote = 0;
    out = run("assist remote on");
    CHECK(sent.empty() && user_prefs_assist.remote == 1 && contains(out, "assist remote: ON"));
    out = run("assist remote off");
    CHECK(user_prefs_assist.remote == 0 && contains(out, "assist remote: OFF"));
    out = run("assist remote now");
    CHECK(sent.empty() && calls == "assist-now " && user_prefs_assist.remote == 0);
    out = run("assist remote forget");
    CHECK(sent.empty() && calls == "assist-forget " && user_prefs_assist.remote == 0);
    out = run("assist server assist.example");
    CHECK(strcmp(user_prefs_assist.server, "assist.example") == 0 &&
          contains(out, "assist server: assist.example"));
    out = run("assist path relative");
    CHECK(contains(out, "starts with /") && strcmp(user_prefs_assist.path, "relative") != 0);
    out = run("assist path /a/b");
    CHECK(strcmp(user_prefs_assist.path, "/a/b") == 0);
    run("assist");
    CHECK(calls == "assist " && sent.empty());
    run("assist -v");
    CHECK(calls == "assist-v ");
    run("assist orb");
    CHECK(calls == "assist-orb ");
    run("assist local");
    CHECK(calls == "assist " && sent.empty());
    out = run("gnss orb now");
    CHECK(sent.empty());
    out = run("debug gnss +ntp");
    CHECK(sent.empty() && contains(out, "debug: bad"));
    out = run("rtc set");
    CHECK(sent.empty() && contains(out, "rtc set: when?"));
    // Unix seconds or now, never a date; nothing before 2000.
    out = run("rtc set 2026-10-18T12:34:56Z");
    CHECK(sent.empty() && contains(out, "bad value"));
    out = run("rtc set 946684799");
    CHECK(sent.empty() && contains(out, "bad value"));
    ntp_known = false;
    out = run("rtc set now");
    CHECK(sent.empty() && contains(out, "no time yet"));
    ntp_known = true;

    // SHOW: what was asked for is the answer, never the ACK; -v anywhere
    // asks the PIC for everything.
    run("pic stored");
    console.out.clear();
    answer(user(0)->token, SML_USER_SHOW, SML_RESULT_ACK, SML_ERROR_NONE);
    CHECK(console.out.empty());
    run("pic stored -v");
    CHECK(user(0) != NULL && user(0)->argument == (SML_SHOW_STORED | SML_SHOW_VERBOSE));
    run("pic -v");
    CHECK(user(0) != NULL && user(0)->argument == (SML_SHOW_ALL | SML_SHOW_VERBOSE));
    console.out.clear();
    answer(user(0)->token, SML_USER_SHOW, SML_RESULT_ACK, SML_ERROR_NONE);
    CHECK(console.out.empty());
    run("rtc   -v");
    CHECK(user(0) != NULL && user(0)->argument == (SML_SHOW_RTC | SML_SHOW_VERBOSE));
    run("tz -v");
    CHECK(user(0) != NULL && user(0)->argument == (SML_SHOW_TZ | SML_SHOW_VERBOSE));
    out = run("wifi scan -v");
    CHECK(calls == "wifi-scan ");
    run("pic save");
    console.out.clear();
    answer(user(0)->token, SML_USER_SAVE, SML_RESULT_ACCEPTED, SML_ERROR_NONE);
    answer(user(0)->token, SML_USER_SAVE, SML_RESULT_ACK, SML_ERROR_NONE);
    CHECK(contains(console.out, "PIC SAVE: ACCEPTED") && contains(console.out, "PIC SAVE: ACK"));
}


static void test_esp(void)
{
    std::string out;

    printf("ESP settings and actions\n");
    user_prefs_reset();
    out = run("ntp asymmetry -120");
    CHECK(user_prefs_ntp_asymmetry_us == -120 && contains(out, "ntp asymmetry: -120 us"));
    out = run("ntp asymmetry 20000");
    CHECK(user_prefs_ntp_asymmetry_us == -120 && contains(out, "bad value"));
    out = run("ntp asymmetry");
    CHECK(contains(out, "ntp asymmetry: -120 us"));
    out = run("ntp server 2 offset 150");
    CHECK(user_prefs_ntp_offset_us[2] == 150 && contains(out, "ntp server 2 offset: +150 us"));
    out = run("ntp server dhcp offset -50");
    CHECK(user_prefs_ntp_offset_us[0] == -50 && contains(out, "ntp server 0 offset: -50 us"));
    out = run("ntp server 0 offset");
    CHECK(contains(out, "ntp server 0 offset: -50 us"));

    printf("ESP crystal temperature compensation\n");
    temp_comp_init();
    out = run("esp tcomp");
    CHECK(contains(out, "esp tcomp: ON, -180 ppb/C (default); OFF")); // not configured yet
    CHECK(contains(out, "esp tcomp learning: 0 estimates, window 0 samples over 0.00 C, moved 0.00 C in 0 min\n"));
    out = run("esp tcomp -120");
    CHECK(user_prefs_esp_tcomp.set_ppb_per_c == -120 &&
          contains(out, "esp tcomp: ON, -120 ppb/C (set); NO TEMPERATURE"));
    temp_comp_temperature(esp_timer_get_time(), 3000);
    temp_comp_temperature(esp_timer_get_time(), 3250);
    out = run("esp tcomp");
    CHECK(contains(out, "ACTIVE, board 32.50 C, reference 30.00 C, crystal -300 ppb, correction"));
    out = run("esp tcomp off");
    CHECK(user_prefs_esp_tcomp.enabled == 0 &&
          contains(out, "esp tcomp: OFF, -120 ppb/C (set); OFF"));
    out = run("esp tcomp 2500");
    CHECK(user_prefs_esp_tcomp.set_ppb_per_c == -120 && contains(out, "bad value"));
    out = run("esp tcomp +40");
    CHECK(user_prefs_esp_tcomp.set_ppb_per_c == 40 &&
          contains(out, "esp tcomp: OFF, +40 ppb/C (set)"));
    out = run("esp tcomp learn");
    CHECK(user_prefs_esp_tcomp.set_ppb_per_c == TEMP_COMP_NOT_SET &&
          contains(out, "esp tcomp: OFF, -180 ppb/C (default)"));
    temp_comp_restore(-175, 3);
    user_prefs_esp_tcomp.learnt_ppb_per_c = -175;
    user_prefs_esp_tcomp.learnt_estimates = 3;
    out = run("esp tcomp on");
    CHECK(contains(out, "esp tcomp: ON, -175 ppb/C (learnt); ACTIVE") &&
          contains(out, "esp tcomp learning: 3 estimates, learnt -175.0 ppb/C, window"));
    learnt_saves = 0;
    out = run("esp tcomp reset");
    CHECK(user_prefs_esp_tcomp.enabled == 1 &&
          user_prefs_esp_tcomp.set_ppb_per_c == TEMP_COMP_NOT_SET &&
          user_prefs_esp_tcomp.learnt_estimates == 0 && learnt_saves == 1 &&
          contains(out, "esp tcomp: ON, -180 ppb/C (default); ACTIVE") &&
          contains(out, "esp tcomp learning: 0 estimates, window 0 samples over 0.00 C, moved 0.00 C in 0 min, short polls (start, 128 s)\n"));
    out = run("ntp server 2 offset 20000");
    CHECK(user_prefs_ntp_offset_us[2] == 150 && contains(out, "-10000 to 10000"));
    out = run("ntp server 2 offset 1x");
    CHECK(user_prefs_ntp_offset_us[2] == 150 && contains(out, "-10000 to 10000"));
    out = run("ntp server");
    CHECK(contains(out, "dhcp, enable (the server DHCP offers), offset -50 us") &&
          contains(out, ", offset +150 us\n"));
    out = run("ntp server 2 other.example");
    CHECK(user_prefs_ntp_offset_us[2] == 0 && contains(out, "ntp server 2 offset: +150 us cleared"));
    run("ntp server 2 none");
    out = run("ntp server dhcp offset 0");
    CHECK(user_prefs_ntp_offset_us[0] == 0);
    out = run("ntp server dhcp prefer");
    CHECK(user_prefs_ntp_dhcp == SMOL_TIME_DHCP_PREFERRED &&
          contains(out, "ntp server 0: dhcp, prefer"));
    out = run("ntp server 0 disable");
    CHECK(user_prefs_ntp_dhcp == SMOL_TIME_DHCP_DISABLED && contains(out, "dhcp, disable"));
    out = run("ntp server dhcp sometimes");
    CHECK(user_prefs_ntp_dhcp == SMOL_TIME_DHCP_DISABLED &&
          contains(out, "disable, enable, prefer or offset <us>"));
    out = run("ntp server 2 dhcp");
    CHECK(contains(out, "server 0: ntp server dhcp enable"));
    out = run("ntp server");
    CHECK(contains(out, "ntp server 0: dhcp, disable") && contains(out, "ntp server 1:"));
    user_prefs_ntp_dhcp = SMOL_TIME_DHCP_ENABLED;
    out = run("ntp interval 17m");
    CHECK(user_prefs.fields.ntp.interval == 1020 && contains(out, "ntp interval: 1020 s"));
    out = run("ntp interval 10");
    CHECK(user_prefs.fields.ntp.interval == 1020 && contains(out, "(128..86400)"));
    user_prefs_set_string(user_prefs.fields.ntp.server, "rubidium.example");
    out = run("ntp server pool.ntp.org");
    CHECK(contains(out, "which one, 1..4") && strcmp(user_prefs.fields.ntp.server, "rubidium.example") == 0);
    out = run("ntp server 1 pool.ntp.org");
    CHECK(strcmp(user_prefs.fields.ntp.server, "pool.ntp.org") == 0 &&
          contains(out, "ntp server 1: pool.ntp.org, polling"));
    out = run("ntp server 3   0.pool.ntp.org");
    CHECK(strcmp(user_prefs_ntp.server[1], "0.pool.ntp.org") == 0);
    out = run("ntp server");
    CHECK(contains(out, "ntp server 1: pool.ntp.org\nntp server 2: NONE\n"
                        "ntp server 3: 0.pool.ntp.org\nntp server 4: NONE\n"));
    out = run("ntp server 3");
    CHECK(out == "ntp server 3: 0.pool.ntp.org\n");
    out = run("ntp server 3 NONE");
    CHECK(user_prefs_ntp.server[1][0] == '\0' && contains(out, "ntp server 3: NONE"));
    out = run("ntp server 1 none");
    CHECK(contains(out, "server 1 is needed") && strcmp(user_prefs.fields.ntp.server, "pool.ntp.org") == 0);
    out = run("ntp server 5 x.example");
    CHECK(contains(out, "which one"));
    out = run("ntp server 2 a.example b.example");
    CHECK(contains(out, "bad host") && user_prefs_ntp.server[0][0] == '\0');
    out = run("ntp");
    CHECK(out == "(ntp)\n(ntp sources)\n");
    out = run("ntp -v");
    CHECK(out == "(ntp -v)\n(ntp gnss)\n");
    out = run("ntp tracking");
    CHECK(out == "(ntp tracking)\n(ntp gnss)\n");
    run("ntp sync");
    CHECK(calls == "ntp-sync ");
    run("tz remote on");
    CHECK(user_prefs.fields.rtzinfo.flags.enabled);
    run("tz precision none");
    CHECK(user_prefs.fields.rtzinfo.gnss_accuracy == -1);
    run("tz precision 3");
    CHECK(user_prefs.fields.rtzinfo.gnss_accuracy == 3);
    out = run("tz precision 7");
    CHECK(user_prefs.fields.rtzinfo.gnss_accuracy == 3 && contains(out, "bad value"));
    // Nothing held yet, then each source.
    out = run("tz zone");
    CHECK(out == "tz zone: AUTO (auto, none held yet)\n" && zone_lookups == 0);
    hold("Europe/London", SML_TZ_SOURCE_CACHE);
    CHECK(run("tz zone") == "tz zone: Europe/London (auto, cached)\n");
    hold("Europe/London", SML_TZ_SOURCE_GNSS);
    CHECK(run("tz zone") == "tz zone: Europe/London (auto, from GNSS)\n");
    hold("Europe/London", SML_TZ_SOURCE_GEOIP);
    lookup_state = "looking up";
    CHECK(run("tz zone") == "tz zone: Europe/London (auto, from GEOIP), looking up\n");
    lookup_state = "offline: lookups wait for the network";
    CHECK(run("tz zone") ==
          "tz zone: Europe/London (auto, from GEOIP), offline: lookups wait for the network\n");
    lookup_state = "";

    // Pinning answers at once; the zone comes with the lookup.
    out = run("tz zone Etc/GMT+12");
    CHECK(out == "tz zone: Etc/GMT+12 (pinned), looking up\n" &&
          strcmp(user_prefs_tz_zone, "Etc/GMT+12") == 0 && zone_lookups == 1);
    CHECK(run("tz zone") ==
          "tz zone: Europe/London (pinned), Etc/GMT+12 pinned: no lookup has answered for it yet\n");
    hold("Etc/GMT+12", SML_TZ_SOURCE_PINNED);
    CHECK(run("tz zone") == "tz zone: Etc/GMT+12 (pinned)\n");
    hold("Etc/GMT+12", SML_TZ_SOURCE_CACHE);
    CHECK(run("tz zone") == "tz zone: Etc/GMT+12 (pinned, cached)\n");
    hold("Etc/GMT+12", SML_TZ_SOURCE_PINNED);
    out = run("tz zone a?b");
    CHECK(contains(out, "is not a zone name") && strcmp(user_prefs_tz_zone, "Etc/GMT+12") == 0 &&
          zone_lookups == 1);
    out = run("tz zone AUTO");
    CHECK(out == "tz zone: AUTO (from the position, or GeoIP), looking up\n" &&
          user_prefs_tz_zone[0] == '\0' && zone_lookups == 2);
    CHECK(run("tz zone") == "tz zone: Etc/GMT+12 (auto), from the pin: no lookup has answered since\n");
    memset(&held_schedule, 0, sizeof(held_schedule));
    run("tz interval 1d");
    CHECK(user_prefs.fields.rtzinfo.interval == 86400);
    run("tz lookup");
    CHECK(calls == "tz-lookup ");
    run("tz lookup check");
    CHECK(calls == "tz-check ");
    run("telnet on");
    CHECK(calls == "telnet-enable ");
    run("telnet off");
    CHECK(calls == "telnet-disable ");
    run("telnet start");
    CHECK(calls == "telnet-start ");
    run("telnet port 2323");
    CHECK(user_prefs.fields.telnet.port == 2323);
    out = run("update auto 3");
    CHECK(contains(out, "update auto: 03:00, this clock's at 03:20:37"));
    CHECK(user_prefs.fields.updater.flags.auto_enabled &&
          user_prefs.fields.updater.flags.auto_time == 3);
    run("update auto off");
    CHECK(!user_prefs.fields.updater.flags.auto_enabled &&
          user_prefs.fields.updater.flags.auto_time == 3);
    run("update install");
    CHECK(calls == "update-pull ");
    out = run("update install force");
    CHECK(calls.empty() && contains(out, "expected nothing"));
    run("update esp");
    CHECK(calls == "update-esp ");
    run("update esp force");
    CHECK(calls == "update-esp-force ");
    run("update spl");
    CHECK(calls == "update-spl ");
    run("update erase pic");
    CHECK(calls == "erase-pic ");
    run("update erase spl");
    CHECK(calls == "erase-spl ");
    run("update erase all");
    CHECK(calls == "erase-all ");
    out = run("update erase");
    CHECK(calls.empty() && contains(out, "pic, spl or all"));
    run("update");
    CHECK(calls == "staged downloads ");
    run("update -v");
    CHECK(calls == "staged-verbose downloads-verbose ");
    run("update pic");
    CHECK(calls == "update-pic ");
    run("update pic force");
    CHECK(calls == "update-pic-force ");
    run("pic boot");
    CHECK(calls == "boot-print ");
    run("pic boot run");
    CHECK(calls == "boot-run ");
    run("pic boot hold");
    CHECK(calls == "boot-hold ");
    run("update config development");
    CHECK(strcmp(user_prefs.fields.updater.config, "development") == 0);
    run("wifi forget");
    CHECK(calls == "wifi-clear ");
    out = run("wifi scan now");
    CHECK(calls.empty() && contains(out, "expected nothing"));
    // IPv6: on by default, off and on again by command.
    // NTP withheld from the PIC, for a holdover test; not a setting.
    out = run("ntp pic");
    CHECK(contains(out, "ntp pic: ON") && ntp_to_pic);
    out = run("ntp pic off");
    CHECK(contains(out, "ntp pic: OFF (TIME-NTP withheld") && !ntp_to_pic);
    out = run("ntp pic on");
    CHECK(contains(out, "ntp pic: ON\n") && ntp_to_pic);
    out = run("wifi ipv6");
    CHECK(calls.empty() && contains(out, "wifi ipv6: ON"));
    out = run("wifi ipv6 off");
    CHECK(calls == "ipv6-off " && user_prefs_wifi_ipv6 == 0 && contains(out, "wifi ipv6: OFF"));
    out = run("wifi ipv6");
    CHECK(calls.empty() && contains(out, "wifi ipv6: OFF"));
    out = run("wifi ipv6 maybe");
    CHECK(calls.empty() && user_prefs_wifi_ipv6 == 0);
    run("wifi ipv6 on");
    CHECK(calls == "ipv6-on " && user_prefs_wifi_ipv6 == 1);
    // wifi on|off: the radio, nothing else changed.
    out = run("wifi off");
    CHECK(calls == "wifi-off " && user_prefs_wifi_enabled == 0 && contains(out, "wifi: OFF") &&
          user_prefs_wifi_ipv6 == 1);
    out = run("wifi");
    CHECK(calls.empty() && contains(out, "(wifi)"));
    out = run("wifi on");
    CHECK(calls == "wifi-on " && user_prefs_wifi_enabled == 1);

    // save, defaults, reset: both chips; esp ... the ESP only.
    prefs_saves = 0;
    run("save");
    CHECK(prefs_saves == 1 && user(0) != NULL && user(0)->command == SML_USER_SAVE);
    printf("esp: the longest loop pass, and each service's\n");
    loop_timing_start(0);
    loop_timing_note("pic_link", 1000);
    loop_timing_note("tzinfo", 2301000);
    loop_timing_end(2302000, true, 1763000000U);
    // A command run by a console: the console is timed, the command noted.
    loop_timing_start(5000000);
    run("  update check");
    loop_timing_note("telnet", 5500000);
    loop_timing_end(5500000, true, 1763000005U);
    loop_timing_start(3000000);
    loop_timing_note("pic_link", 3000500);
    loop_timing_end(3000500, false, 0);
    out = run("esp");
    CHECK(contains(out, "Loop:     longest pass 2.302 s (tzinfo 2.300 s) at 2025-11-13T02:13:20Z; "
                        "1 of 3 passes over 1 s\n") &&
          !contains(out, "longest:"));
    out = run("esp -v");
    CHECK(contains(out, "  longest: pic_link 1.000 ms, tzinfo 2.300 s (1 over 1 s), loop 1.000 ms, "
                        "telnet 500.0 ms \"update check\"\n"));
    CHECK(contains(out, "  watchdog: 10 s on loop() and core 0's idle task\n"));
    // NVS use with -v only.
    CHECK(contains(out, "(nvs)\n") && !contains(run("esp"), "(nvs)"));

    printf("The watchdog's record of what loop() was doing\n");
    {
        LoopBreadcrumb crumb;
        char service[LOOP_TIMING_SERVICE_NAME];
        char detail[LOOP_TIMING_DETAIL];

        memset(&crumb, 0xA5, sizeof(crumb)); // as RTC memory after a power cut
        CHECK(!loop_timing_breadcrumb_read(&crumb, service, detail));
        loop_timing_keep(&crumb);
        CHECK(!loop_timing_breadcrumb_read(&crumb, service, detail)); // cleared: nothing yet
        loop_timing_start(0);
        loop_timing_enter("pic_link");
        CHECK(loop_timing_breadcrumb_read(&crumb, service, detail) &&
              strcmp(service, "pic_link") == 0 && detail[0] == '\0');
        loop_timing_note("pic_link", 10);
        loop_timing_enter("telnet");
        loop_timing_detail("update erase all and a much longer line than fits");
        CHECK(loop_timing_breadcrumb_read(&crumb, service, detail) &&
              strcmp(service, "telnet") == 0 &&
              strncmp(detail, "update erase all", 16) == 0 &&
              strlen(detail) == LOOP_TIMING_DETAIL - 1);
        // The next service clears the detail.
        loop_timing_note("telnet", 20);
        loop_timing_enter("a_service_with_a_long_name");
        CHECK(loop_timing_breadcrumb_read(&crumb, service, detail) &&
              strcmp(service, "a_service_with_") == 0 && detail[0] == '\0');
        // A record changed outside it (half written) reads as none.
        crumb.service[0] = 'X';
        CHECK(!loop_timing_breadcrumb_read(&crumb, service, detail));
        loop_timing_keep(NULL);
        loop_timing_enter("led"); // kept nowhere: no effect
        CHECK(!loop_timing_breadcrumb_read(&crumb, service, detail));
        loop_timing_end(30, false, 0);
        // The reset reason says where loop() was.
        watchdog_text = "task watchdog (in telnet: update erase all)";
        reset_reason = ESP_RST_TASK_WDT;
        out = run("esp");
        CHECK(contains(out, "last reset: task watchdog (in telnet: update erase all)"));
        reset_reason = ESP_RST_POWERON;
    }
    run("esp save");
    CHECK(prefs_saves == 2 && sent.empty());
    run("defaults");
    CHECK(calls == "prefs-reset " && prefs_saves == 2 && user(0) != NULL &&
          user(0)->command == SML_USER_DEFAULTS);
    run("esp defaults");
    CHECK(calls == "prefs-reset " && prefs_saves == 2 && sent.empty());
    run("esp factory");
    CHECK(calls == "prefs-reset wifi-clear " && prefs_saves == 3);
    ESP.restarts = 0;
    confirmations = 0;
    run("reset");
    CHECK(ESP.restarts == 1 && user(0) != NULL && user(0)->command == SML_USER_RESET);
    run("esp reset");
    CHECK(ESP.restarts == 2 && sent.empty());
    // Both confirm a pending ESP image before the restart (app_image.h).
    CHECK(confirmations == 2);
    // esp rollback: to app_image, not during an update; nothing to the PIC.
    rollbacks = 0;
    updater_busy = true;
    {
        std::string o = run("esp rollback");
        CHECK(rollbacks == 0 && contains(o, "not while an update"));
    }
    updater_busy = false;
    run("esp rollback");
    CHECK(rollbacks == 1 && !rollback_forced && sent.empty());
    run("esp rollback force");
    CHECK(rollbacks == 2 && rollback_forced && sent.empty());

    // The PIC's commands for the ESP.
    {
        uint16_t detail;
        bool restart = false;
        prefs_saves = 0;
        calls.clear();
        CHECK(commands_from_pic(SML_USER_ESP_DEFAULTS, 0, &detail, &restart) == SML_RESULT_ACK &&
              calls == "prefs-reset " && prefs_saves == 0);
        CHECK(commands_from_pic(SML_USER_ESP_SAVE, 0, &detail, &restart) == SML_RESULT_ACK &&
              prefs_saves == 1);
        CHECK(commands_from_pic(SML_USER_ESP_TZ_REMOTE, 0, &detail, &restart) == SML_RESULT_ACK &&
              !user_prefs.fields.rtzinfo.flags.enabled && prefs_saves == 1);
        CHECK(commands_from_pic(SML_USER_ESP_TZ_REMOTE, 2, &detail, &restart) == SML_RESULT_NACK &&
              detail == SML_ERROR_ARGUMENT);
        CHECK(commands_from_pic(SML_USER_ESP_WIFI_FORGET, 0, &detail, &restart) == SML_RESULT_ACK &&
              restart);
        // 2.17: remote assistance from the tubes (AId), saved with ESP_SAVE.
        user_prefs_assist.remote = 0;
        CHECK(commands_from_pic(SML_USER_ESP_ASSIST_REMOTE, 1, &detail, &restart) ==
                  SML_RESULT_ACK &&
              user_prefs_assist.remote == 1 && prefs_saves == 1);
        CHECK(commands_from_pic(SML_USER_ESP_ASSIST_REMOTE, 2, &detail, &restart) ==
                  SML_RESULT_NACK &&
              detail == SML_ERROR_ARGUMENT && user_prefs_assist.remote == 1);
        CHECK(commands_from_pic(SML_USER_ESP_ASSIST_REMOTE, 0, &detail, &restart) ==
                  SML_RESULT_ACK &&
              user_prefs_assist.remote == 0);
        CHECK(commands_from_pic(SML_USER_SAVE, 0, &detail, &restart) == SML_RESULT_NACK &&
              detail == SML_ERROR_UNSUPPORTED);
        // 2.14: Wi-Fi, automatic updates, the check as the automatic one, install.
        calls.clear();
        CHECK(commands_from_pic(SML_USER_ESP_WIFI_ENABLE, 0, &detail, &restart) == SML_RESULT_ACK &&
              calls == "wifi-off " && user_prefs_wifi_enabled == 0 && prefs_saves == 1);
        CHECK(commands_from_pic(SML_USER_ESP_WIFI_ENABLE, 2, &detail, &restart) == SML_RESULT_NACK &&
              detail == SML_ERROR_ARGUMENT && user_prefs_wifi_enabled == 0);
        CHECK(commands_from_pic(SML_USER_ESP_WIFI_ENABLE, 1, &detail, &restart) == SML_RESULT_ACK &&
              user_prefs_wifi_enabled == 1);
        user_prefs.fields.updater.flags.auto_time = 3;
        CHECK(commands_from_pic(SML_USER_ESP_UPDATE_AUTO, 0, &detail, &restart) == SML_RESULT_ACK &&
              !user_prefs.fields.updater.flags.auto_enabled &&
              user_prefs.fields.updater.flags.auto_time == 3);
        CHECK(commands_from_pic(SML_USER_ESP_UPDATE_AUTO, 1, &detail, &restart) == SML_RESULT_ACK &&
              user_prefs.fields.updater.flags.auto_enabled &&
              user_prefs.fields.updater.flags.auto_time == 3 && prefs_saves == 1);
        CHECK(commands_from_pic(SML_USER_ESP_UPDATE_AUTO, 2, &detail, &restart) == SML_RESULT_NACK &&
              detail == SML_ERROR_ARGUMENT);
        calls.clear();
        CHECK(commands_from_pic(SML_USER_ESP_UPDATE_CHECK, SML_UPDATE_CHECK_ONLY, &detail,
                                &restart) == SML_RESULT_ACK);
        CHECK(commands_from_pic(SML_USER_ESP_UPDATE_CHECK, SML_UPDATE_CHECK_AUTO, &detail,
                                &restart) == SML_RESULT_ACK);
        CHECK(calls == "update-check update-check-auto ");
        CHECK(commands_from_pic(SML_USER_ESP_UPDATE_CHECK, 2, &detail, &restart) == SML_RESULT_NACK &&
              detail == SML_ERROR_ARGUMENT);
        calls.clear();
        CHECK(commands_from_pic(SML_USER_ESP_UPDATE_INSTALL, 0, &detail, &restart) == SML_RESULT_ACK &&
              calls == "update-pull ");
        updater_busy = true;
        CHECK(commands_from_pic(SML_USER_ESP_UPDATE_INSTALL, 0, &detail, &restart) == SML_RESULT_NACK &&
              detail == SML_ERROR_BUSY);
        CHECK(commands_from_pic(SML_USER_ESP_UPDATE_CHECK, SML_UPDATE_CHECK_AUTO, &detail,
                                &restart) == SML_RESULT_NACK &&
              detail == SML_ERROR_BUSY);
        updater_busy = false;
    }
}


static void test_grammar(void)
{
    std::string out;

    printf("Grammar and help\n");
    CHECK(run("clear") == "\033c\033[3J");
    out = run("frobnicate");
    CHECK(contains(out, "Unknown command 'frobnicate'"));
    out = run("tz frobnicate");
    CHECK(contains(out, "tz: nothing called 'frobnicate'"));
    out = run("BRIGHTNESS Auto");
    CHECK(settings_write(0) != NULL);
    if (settings_write(0) != NULL)
    {
        SML_CMD_SETTINGS_PAYLOAD first = *settings_write(0);
        apply(&first);
    }
    // Brightness as it is: the tubes now and the light, from STAT-UI and STAT-ENV.
    {
        SML_STAT_UI_PAYLOAD ui;
        SML_STAT_ENV_PAYLOAD env;

        memset(&ui, 0, sizeof ui);
        memset(&env, 0, sizeof env);
        ui.brightness = 1520;
        ui.brightness_target = 1600;
        env.flags = SML_ENV_LUX_PRESENT | SML_ENV_LUX_VALID;
        env.lux = 506;
        from_pic(SML_CLASS_STAT, SML_STAT_UI, &ui);
        from_pic(SML_CLASS_STAT, SML_STAT_ENV, &env);
        out = run("brightness");
        CHECK(contains(out, "brightness: AUTO 1520 -> 1600, 506 lux; manual 1200"));
        ui.brightness = ui.brightness_target = 100;
        from_pic(SML_CLASS_STAT, SML_STAT_UI, &ui);
        out = run("brightness");
        CHECK(contains(out, "brightness: AUTO OFF, 506 lux"));
    }
    out = run("verbose on");
    CHECK(contains(out, "verbose: ON"));
    out = run("verbose");
    CHECK(contains(out, "verbose: ON"));
    run("verbose off");
    out = run("help");
    CHECK(contains(out, "  tz ") && contains(out, "  esp ") && contains(out, "Times:"));
    out = run("help tz");
    CHECK(contains(out, "tz offset auto|+/-hh:mm") && contains(out, "tz lookup [check]"));
    // Marked as needing a login: bare, it applies.
    CHECK(contains(out, "* tz lookup [check]"));
    out = run("help debug");
    CHECK(contains(out, "names: timing gnss"));
    out = run("help nothing");
    CHECK(contains(out, "no command 'nothing'"));
    out = run("");
    CHECK(contains(out, "ESP:"));
    // Every line of help is under 100 characters.
    out = run("help");
    for (const char *noun : {"tz", "display", "brightness", "beeps", "alarm", "rtc", "osc", "debug",
                             "pic", "ntp", "wifi", "telnet", "update", "esp"})
    {
        char line[32];
        snprintf(line, sizeof line, "help %s", noun);
        out += run(line);
    }
    size_t start = 0;
    size_t longest = 0;
    while (start < out.size())
    {
        size_t end = out.find('\n', start);
        if (end == std::string::npos)
            end = out.size();
        if (end - start > longest)
            longest = end - start;
        if (end - start > 100)
            printf("  too long: %s\n", out.substr(start, end - start).c_str());
        start = end + 1;
    }
    CHECK(longest <= 100);
}


// The alarm as the PIC has it: armed by the switch, sounding.
static void test_alarm(void)
{
    SML_STAT_UI_PAYLOAD ui;
    std::string out;

    printf("alarm\n");
    pic_settings.settings.flags |= SML_SETTING_ALARM_ENABLED;
    pic_settings.settings.alarm_offset_s = 27000;
    send_stat_settings();
    memset(&ui, 0, sizeof ui);
    out = run("alarm"); // no STAT-UI yet: the setting alone
    CHECK(contains(out, "alarm: ON, 07:30:00\n"));
    ui.flags = SML_UI_SWITCH | SML_UI_ALARM_ENABLED;
    from_pic(SML_CLASS_STAT, SML_STAT_UI, &ui);
    out = run("alarm");
    CHECK(contains(out, "alarm: ON, 07:30:00, ARMED\n"));
    ui.flags |= SML_UI_ALARM_ACTIVE;
    from_pic(SML_CLASS_STAT, SML_STAT_UI, &ui);
    CHECK(contains(run("alarm"), ", SOUNDING\n"));
    ui.flags = SML_UI_ALARM_ENABLED;
    from_pic(SML_CLASS_STAT, SML_STAT_UI, &ui);
    CHECK(contains(run("alarm"), ", DISARMED (switch OFF)\n"));
    // Seconds past midnight as well as a time.
    run("alarm 27900");
    CHECK(settings_write(0) != NULL && settings_write(0)->settings.alarm_offset_s == 27900 &&
          (settings_write(0)->settings.flags & SML_SETTING_ALARM_ENABLED) != 0);
    {
        SML_CMD_SETTINGS_PAYLOAD write = *settings_write(0);
        apply(&write);
    }
    CHECK(contains(run("alarm"), "alarm: ON, 07:45:00, DISARMED"));
    pic_settings.settings.flags &= (uint16_t)~SML_SETTING_ALARM_ENABLED;
    send_stat_settings();
    out = run("alarm");
    CHECK(contains(out, "alarm: OFF, 07:45:00\n"));
}


// Raw text, and a command from the PIC handled.
static uint16_t handled;
static uint16_t esp_command(uint16_t, uint32_t, uint16_t *, bool *)
{
    handled++;
    return SML_RESULT_ACK;
}

static void test_text_and_poll(void)
{
    static const char raw[] = "\x1b[2J\x1b[1;1HPIC 0.3.2, up 00:00:00\r\n\x1b[0mready\x01\x80\r\n";
    SML_CMD_USER_PAYLOAD command;
    const SML_CMD_RESPONSE_PAYLOAD *response;

    printf("Raw text, and commands from the PIC\n");
    pic_text.clear();
    // Split in the middle of a control sequence, as the UART may deliver it.
    link_uart->rx.insert(link_uart->rx.end(), raw, raw + 6);
    pic_link_service();
    link_uart->rx.insert(link_uart->rx.end(), raw + 6, raw + sizeof(raw) - 1);
    pic_link_service();
    // The line with binary bytes in it is dropped whole.
    CHECK(pic_text == "PIC 0.3.2, up 00:00:00\r\n");

    // A frame with bytes lost from its middle, then a line of text: only the
    // line. Then an unfinished line, dropped once the link is quiet.
    {
        SML_STAT_SETTINGS_PAYLOAD body = pic_settings;
        uint8_t frame[SML_MAX_FRAME_BYTES];
        uint16_t length = sml_frame_message(SML_CLASS_STAT, SML_STAT_SETTINGS, &body, frame);
        static const char line[] = "ok\r\n";

        pic_text.clear();
        link_uart->rx.insert(link_uart->rx.end(), frame, frame + 9);
        link_uart->rx.insert(link_uart->rx.end(), frame + 20, frame + length);
        link_uart->rx.insert(link_uart->rx.end(), line, line + 4);
        pic_link_service();
        fake_millis += 1000;
        pic_link_service();
        CHECK(pic_text.empty()); // the debris and the line it ran into
        link_uart->rx.insert(link_uart->rx.end(), line, line + 4);
        pic_link_service();
        CHECK(pic_text.find("ok\r\n") != std::string::npos);
        // A line that pauses part-way, as the PIC's start-up banner does:
        // printed whole when it ends.
        pic_text.clear();
        link_uart->rx.insert(link_uart->rx.end(), raw, raw + 16);
        pic_link_service();
        fake_millis += 1000;
        pic_link_service();
        CHECK(pic_text.empty());
        link_uart->rx.insert(link_uart->rx.end(), raw + 16, raw + 38);
        pic_link_service();
        CHECK(pic_text == "PIC 0.3.2, up 00:00:00\r\n");
        // One left unfinished by a whole frame: debris, dropped.
        pic_text.clear();
        link_uart->rx.insert(link_uart->rx.end(), line, line + 2);
        pic_link_service();
        send_stat_settings();
        link_uart->rx.insert(link_uart->rx.end(), line, line + 4);
        pic_link_service();
        CHECK(pic_text == "ok\r\n");
    }

    pic_link_set_command_handler(esp_command);
    memset(&command, 0, sizeof(command));
    command.command = SML_USER_ESP_FIRST;
    command.token = 0x1234;
    collect();
    from_pic(SML_CLASS_CMD, SML_CMD_USER, &command);
    collect();
    response = sent.size() == 1 ? (const SML_CMD_RESPONSE_PAYLOAD *)sent[0].payload : NULL;
    CHECK(response != NULL && response->status == SML_RESULT_ACK && handled == 1);
    pic_link_set_command_handler(NULL);

    // The SPL's boot window after a reset: the link keeps going (the SPL
    // hands over by itself). Held: quiet, until STAT-SYS.
    {
        SML_BOOT_STATUS_PAYLOAD status;
        SML_STAT_SYS_PAYLOAD sys;

        memset(&status, 0, sizeof(status));
        status.mode = SML_BOOT_MODE_WINDOW;
        from_pic(SML_CLASS_BOOT, SML_BOOT_STATUS, &status);
        CHECK(!pic_link_in_spl());
        status.mode = SML_BOOT_MODE_HELD;
        from_pic(SML_CLASS_BOOT, SML_BOOT_STATUS, &status);
        CHECK(pic_link_in_spl());
        memset(&sys, 0, sizeof(sys));
        sys.uptime_s = 1;
        from_pic(SML_CLASS_STAT, SML_STAT_SYS, &sys);
        CHECK(!pic_link_in_spl());
    }

    // A fault the PIC recorded, in place of the reset cause (SML 2.6).
    {
        SML_STAT_SYS_PAYLOAD sys;
        std::string out;

        memset(&sys, 0, sizeof(sys));
        sys.reset_cause = SML_RESET_SWR;
        sys.uptime_s = 5;
        sys.pic_version = 0x000308;
        sys.flags = SML_SYS_FAULT;
        sys.fault = SML_FAULT_TRAP << 8 | SML_TRAP_ADDRESS;
        from_pic(SML_CLASS_STAT, SML_STAT_SYS, &sys);
        out = run("status");
        CHECK(contains(out, "last reset: ADDRESS trap"));
        sys.reset_cause = SML_RESET_WDTO;
        sys.fault = SML_FAULT_WATCHDOG << 8;
        from_pic(SML_CLASS_STAT, SML_STAT_SYS, &sys);
        out = run("status");
        CHECK(contains(out, "last reset: watchdog"));
        sys.flags = 0;
        sys.fault = 0;
        sys.reset_cause = SML_RESET_SWR;
        from_pic(SML_CLASS_STAT, SML_STAT_SYS, &sys);
        out = run("status");
        CHECK(contains(out, "last reset: software"));
    }
    printf("Status: the oscillator, Kalman alone and with the loop's integral\n");
    {
        SML_TIME_CTRL_PAYLOAD ctrl;
        std::string out;

        memset(&ctrl, 0, sizeof(ctrl));
        ctrl.flags = SML_CTRL_ESTIMATE_VALID;
        ctrl.nominal_period_ticks = 40000000;
        ctrl.frequency_offset_q16 = 40 * 65536;  // +1 ppm
        ctrl.pi_integral_q16 = -20 * 65536;      // the loop says 0.5 ppm more
        ctrl.controller_state = SML_CONTROL_TRACK;
        from_pic(SML_CLASS_TIME, SML_TIME_CTRL, &ctrl);
        out = run("status");
        CHECK(contains(out, "Freq:     +1.0000 ppm (TRACK), loop +1.5000 ppm\n"));
        ctrl.controller_state = SML_CONTROL_ACQUIRE;
        from_pic(SML_CLASS_TIME, SML_TIME_CTRL, &ctrl);
        out = run("status");
        CHECK(contains(out, "Freq:     +1.0000 ppm (ACQUIRE)\n"));
    }
    printf("Status: the PIC's oscillator against NTP (STAT-OSC)\n");
    {
        SML_STAT_OSC_PAYLOAD osc;
        std::string out;

        out = run("status");
        CHECK(!contains(out, "Osc:")); // none heard
        memset(&osc, 0, sizeof(osc));
        osc.ntp_counted_s = 420;
        from_pic(SML_CLASS_STAT, SML_STAT_OSC, &osc);
        out = run("status");
        CHECK(contains(out, "Osc:      NTP not measured yet (420 s counted)\n"));
        osc.flags = SML_OSC_NTP_MEAN_VALID | SML_OSC_NTP_ESTIMATE_VALID | SML_OSC_STORED_VALID;
        osc.ntp_mean_ppt = -2349400;
        osc.ntp_mean_s = 21600;
        osc.ntp_estimate_ppt = -2350000;
        osc.ntp_windows = 3;
        osc.stored_ppt = -1891234;
        osc.stored_source = SML_SOURCE_GNSS;
        from_pic(SML_CLASS_STAT, SML_STAT_OSC, &osc);
        out = run("status");
        CHECK(contains(out, "Osc:      NTP -2.349 ppm over 6.0 h, estimate -2.350 ppm at T_ref "
                            "(3 windows); stored -1.891 ppm (GNSS)\n"));
        // In NTP holdover, holding the mean; stored from NTP.
        osc.flags |= SML_OSC_NTP_HOLDING;
        osc.stored_source = SML_SOURCE_NTP;
        from_pic(SML_CLASS_STAT, SML_STAT_OSC, &osc);
        out = run("status");
        CHECK(contains(out, "(3 windows), HOLDING; stored -1.891 ppm (NTP)\n"));
    }
    printf("Status: the BME280, while it has readings\n");
    {
        SML_STAT_ENV_PAYLOAD env;
        std::string out;

        memset(&env, 0, sizeof(env));
        env.flags = SML_ENV_BME_PRESENT;
        from_pic(SML_CLASS_STAT, SML_STAT_ENV, &env);
        out = run("status");
        CHECK(!contains(out, "Env:"));
        env.flags = SML_ENV_BME_PRESENT | SML_ENV_BOARD_TEMP_VALID | SML_ENV_TEMP_VALID |
                    SML_ENV_PRESSURE_VALID | SML_ENV_HUMIDITY_VALID;
        env.board_temperature_centic = 3441;
        env.ambient_temperature_centic = 2161;
        env.pressure_deca_pa = 10128;
        env.humidity_centipercent = 4821;
        from_pic(SML_CLASS_STAT, SML_STAT_ENV, &env);
        out = run("status");
        CHECK(contains(out, "Env:      board 34.41 C (ambient ~21.61 C), 1012.8 hPa, 48.21 %RH\n"));
        env.flags = SML_ENV_BME_PRESENT | SML_ENV_BOARD_TEMP_VALID;
        env.board_temperature_centic = -125;
        from_pic(SML_CLASS_STAT, SML_STAT_ENV, &env);
        out = run("status");
        CHECK(contains(out, "Env:      board -1.25 C\n"));
    }
}

static char current_made[TELNET_MADE_TEXT];

static void test_telnet_login(void)
{
    std::string out;

    printf("Telnet login\n");
    auth_stored = false;
    telnet_auth_init();
    // No password at all until telnet starts: no login possible.
    CHECK(telnet_auth_password() == TELNET_PASSWORD_NONE);
    telnet_connected = true;
    telnet_logged_in = false;
    out = run_telnet("telnet login smolclock");
    CHECK(contains(out, "no password yet") && !telnet_logged_in && telnet_auth_failures() == 0);
    CHECK(contains(run_telnet("clear"), "\033c\033[3J"));
    {
        // Telnet starting makes one, once: Crockford base32, shown grouped.
        char made[TELNET_MADE_TEXT];
        char again[TELNET_MADE_TEXT];
        char typed[TELNET_MADE_TEXT];

        CHECK(telnet_auth_ensure(made) && auth_stored);
        CHECK(!telnet_auth_ensure(again));
        CHECK(telnet_auth_password() == TELNET_PASSWORD_MADE && telnet_auth_made_text(again) &&
              strcmp(made, again) == 0);
        printf("  made %s\n", made);
        CHECK(strlen(made) == 14U && made[4] == '-' && made[9] == '-');
        for (unsigned index = 0; index < 14U; index++)
        {
            if (index == 4U || index == 9U)
                continue;
            CHECK(strchr("0123456789ABCDEFGHJKMNPQRSTVWXYZ", made[index]) != NULL);
        }
        // Kept over a restart, its text too.
        telnet_auth_init();
        CHECK(telnet_auth_password() == TELNET_PASSWORD_MADE && telnet_auth_made_text(again) &&
              strcmp(made, again) == 0);
        // Any case, with or without the dashes; 0 typed as O, 1 as I or L.
        out = run_telnet("telnet login smolclock");
        CHECK(contains(out, "wrong password (4 tries") && !telnet_logged_in);
        out = run_telnet(std::string("telnet login ") + made);
        CHECK(contains(out, "telnet: logged in") && telnet_logged_in && telnet_auth_failures() == 0);
        telnet_logged_in = false;
        unsigned out_index = 0;
        for (unsigned index = 0; index < 14U; index++)
        {
            char c = made[index];
            if (c == '-')
                continue;
            c = c == '0' ? 'o' : (c == '1' ? 'l' : (char)tolower(c));
            typed[out_index++] = c;
        }
        typed[out_index] = '\0';
        out = run_telnet(std::string("telnet login ") + typed);
        CHECK(contains(out, "telnet: logged in") && telnet_logged_in);
        telnet_logged_in = false;
        // Not over telnet without being asked: the USB console shows it.
        out = run_telnet(std::string("telnet login ") + made + "X");
        CHECK(contains(out, "wrong password") && !telnet_logged_in);
        // A new one, by command: the old one no longer works.
        out = run("telnet passwd new");
        CHECK(contains(out, "Telnet password: ") && contains(out, "(made by the clock)"));
        CHECK(telnet_auth_made_text(again) && strcmp(made, again) != 0 && contains(out, again));
        out = run_telnet(std::string("telnet login ") + made);
        CHECK(contains(out, "wrong password") && !telnet_logged_in);
        out = run_telnet(std::string("telnet login ") + again);
        CHECK(contains(out, "telnet: logged in") && telnet_logged_in);
        telnet_logged_in = false;
        // A record from the earlier firmware (format 1, set by hand) is a
        // set password; one not ours is none.
        CHECK(telnet_auth_set("hunter22"));
        stored_auth.format = 1U;
        memset(&stored_auth.kind, 0, sizeof(stored_auth) - TELNET_AUTH_V1_BYTES);
        telnet_auth_init();
        CHECK(telnet_auth_password() == TELNET_PASSWORD_SET && !telnet_auth_made_text(again));
        out = run_telnet("telnet login hunter22");
        CHECK(contains(out, "telnet: logged in") && telnet_logged_in);
        telnet_logged_in = false;
        stored_auth.format = 7U;
        telnet_auth_init();
        CHECK(telnet_auth_password() == TELNET_PASSWORD_NONE);
        stored_auth.format = TELNET_AUTH_FORMAT;
        stored_auth.kind = TELNET_AUTH_KIND_MADE;
        memset(stored_auth.made, 'A', sizeof(stored_auth.made)); // no NUL: not ours
        telnet_auth_init();
        CHECK(telnet_auth_password() == TELNET_PASSWORD_NONE);
        // Back to one made, for what follows.
        CHECK(telnet_auth_ensure(made));
        strcpy(current_made, made);
    }
    telnet_connected = true;
    telnet_logged_in = false;
    // Looking is open; changing is not.
    out = run_telnet("tz");
    CHECK(!contains(out, "log in first"));
    out = run_telnet("ntp tracking");
    CHECK(!contains(out, "log in first"));
    out = run_telnet("update check");
    CHECK(!contains(out, "log in first") && calls == "update-check ");
    out = run_telnet("debug +sync");
    CHECK(!contains(out, "log in first"));
    out = run_telnet("pic boot");
    CHECK(!contains(out, "log in first"));
    out = run_telnet("ntp gnss");
    CHECK(contains(out, "(ntp gnss)"));
    out = run_telnet("ntp gnss -v");
    CHECK(contains(out, "(ntp gnss -v)"));
    out = run_telnet("ntp gnss reset");
    CHECK(contains(out, "log in first") && calls.empty());
    // assist and assist orb look; the rest change things.
    out = run_telnet("assist orb");
    CHECK(!contains(out, "log in first") && calls == "assist-orb ");
    out = run_telnet("assist");
    CHECK(!contains(out, "log in first") && calls == "assist ");
    out = run_telnet("assist remote now");
    CHECK(contains(out, "log in first") && calls.empty());
    out = run_telnet("assist local off");
    CHECK(contains(out, "log in first") && sent.empty());
    // tz lookup check only prints; tz lookup applies.
    out = run_telnet("tz lookup check");
    CHECK(!contains(out, "log in first") && calls == "tz-check ");
    out = run_telnet("tz lookup");
    CHECK(contains(out, "log in first") && calls.empty());
    // osc k: the coefficient set by hand (tenths, rounded), forgotten,
    // refused out of range or not a number; bare, the PIC's osc shown.
    {
        struct
        {
            const char *line;
            uint32_t argument;
        } cases[] = {
            {"osc k +6.3", ((uint32_t)SML_OSC_K_SET << 16) | 63U},
            {"osc k -20", ((uint32_t)SML_OSC_K_SET << 16) | (uint16_t)(int16_t)-200},
            {"osc k 6.25", ((uint32_t)SML_OSC_K_SET << 16) | 63U},
            {"osc k .5", ((uint32_t)SML_OSC_K_SET << 16) | 5U},
            {"osc k forget", (uint32_t)SML_OSC_K_FORGET << 16},
        };

        for (const auto &c : cases)
        {
            sent.clear();
            run(c.line);
            CHECK(sent.size() == 1U && user(0) != NULL && user(0)->command == SML_USER_OSC_K &&
                  user(0)->argument == c.argument);
            if (user(0) != NULL)
                answer(user(0)->token, SML_USER_OSC_K, SML_RESULT_ACK, SML_ERROR_NONE);
            collect();
        }
        sent.clear();
        CHECK(contains(run("osc k 201"), "-200 to +200") && contains(run("osc k six"), "-200") &&
              contains(run("osc k 1.2.3"), "-200") && contains(run("osc k -"), "-200") &&
              sent.empty());
        run("osc k");
        CHECK(sent.size() == 1U && user(0) != NULL && user(0)->command == SML_USER_SHOW &&
              user(0)->argument == SML_SHOW_OSC);
        if (user(0) != NULL)
            answer(user(0)->token, SML_USER_SHOW, SML_RESULT_ACK, SML_ERROR_NONE);
        collect();
        sent.clear();
    }
    out = run("ntp gnss reset");
    CHECK(contains(out, "started again") && calls == "ntp-gnss-reset ");
    for (const char *line : {"reset", "save", "defaults", "esp reset", "esp rollback", "esp factory", "pic reset",
                             "pic boot run", "pic bootloader", "update install", "update pic force",
                             "update erase all", "update server x.example", "wifi forget",
                             "wifi disconnect", "wifi ipv6 off", "ntp pic off", "telnet off", "telnet port 2323",
                             "telnet passwd hunter22", "ntp server 2 x.example", "tz server x.example",
                             "tz offset +1", "brightness 100", "alarm off", "rtc set now",
                             "osc baseline 40000000", "osc k +6.3", "osc k forget", "pic resync"})
    {
        out = run_telnet(line);
        if (!contains(out, "telnet: log in first"))
            printf("  not refused: %s\n", line);
        CHECK(contains(out, "telnet: log in first") && calls.empty() && sent.empty());
    }
    // A setting shown, not changed: open.
    out = run_telnet("tz offset");
    CHECK(!contains(out, "log in first"));
    // The serial console needs no login.
    out = run("telnet login smolclock");
    CHECK(contains(out, "this console needs none"));
    const std::string login_made = std::string("telnet login ") + current_made;

    // Wrong passwords: five, then a 30 s lockout; commands still run.
    for (unsigned attempt = 1; attempt < TELNET_LOGIN_GRACE; attempt++)
    {
        out = run_telnet("telnet login wrong");
        CHECK(contains(out, "wrong password (") && !telnet_logged_in);
    }
    out = run_telnet("telnet login wrong");
    CHECK(contains(out, "logins locked for 30 s"));
    out = run_telnet(login_made);
    CHECK(contains(out, "locked for another 30 s") && !telnet_logged_in);
    out = run_telnet("tz");
    CHECK(!contains(out, "log in first") && !contains(out, "locked"));
    fake_millis += 29000;
    out = run_telnet(login_made);
    CHECK(contains(out, "locked for another 1 s"));
    fake_millis += 1000;
    out = run_telnet("telnet login wrong"); // past the grace: locked again at once
    CHECK(contains(out, "logins locked for 30 s"));
    // A password change from the serial console ends it.
    out = run("telnet passwd abc");
    CHECK(contains(out, "4 to 64 characters"));
    out = run("telnet passwd hunter22");
    CHECK(contains(out, "password changed") && auth_stored && telnet_auth_failures() == 0);
    out = run_telnet(login_made);
    CHECK(contains(out, "wrong password (4 tries"));
    out = run_telnet("telnet login hunter22");
    CHECK(contains(out, "telnet: logged in") && telnet_logged_in);
    out = run_telnet("tz offset +1");
    CHECK(!contains(out, "log in first"));
    run("tz offset auto");
    // Stored: kept over a restart, the default no longer.
    telnet_auth_init();
    CHECK(telnet_auth_password() == TELNET_PASSWORD_SET);
    // help marks what needs it.
    out = run_telnet("help update");
    CHECK(contains(out, "* update install") && contains(out, "  update check"));
    out = run_telnet("help");
    CHECK(contains(out, "* reset") && contains(out, "  tz "));
    telnet_connected = false;
    telnet_logged_in = false;
}


// Every SML_USER_* code in the shared header has a name for "PIC <name>:
// ACK" (osc k printed "PIC ?: ACK"). Read from the header itself, so a code
// added later without a name fails here.
static void test_command_names(void)
{
    FILE *header = fopen("../../src/pic/sml/sml_proto.h", "r");
    char line[256];
    int codes = 0;

    printf("command names: every SML_USER_* code\n");
    CHECK(header != NULL);
    if (header == NULL)
    {
        return;
    }
    while (fgets(line, sizeof line, header) != NULL)
    {
        char name[64];
        unsigned code;

        if (sscanf(line, "#define SML_USER_%63s 0x%xU", name, &code) != 2 ||
            strcmp(name, "ESP_FIRST") == 0)
        {
            continue;
        }
        codes++;
        if (strcmp(pic_report_command_name((uint16_t)code), "?") == 0)
        {
            printf("  no name for SML_USER_%s (0x%04X)\n", name, code);
            CHECK(false);
        }
    }
    fclose(header);
    CHECK(codes >= 20);
}


// 2.17: what the assistance client needs of the link.
static void test_link_assist(void)
{
    SML_CMD_ASSIST_RESPONSE_PAYLOAD answer_in;
    SML_CMD_ASSIST_RESPONSE_PAYLOAD taken;
    SML_GNSS_ORBITS_PAYLOAD orbits;
    uint8_t count = 0;
    const SmlMessage *messages = sml_messages(&count);
    int held = 0;
    int from = 0;

    printf("the link, for assistance\n");
    // Every PIC->ESP message with a fixed length is held (HELD_MAX).
    for (uint8_t index = 0; index < count; index++)
    {
        uint8_t zero[SML_MAX_PAYLOAD_BYTES] = {0};
        const SmlMessage *m = &messages[index];

        if ((m->direction & SML_FROM_PIC) == 0 || m->length == 0 ||
            (m->class_id == SML_CLASS_CMD &&
             (m->message_id == SML_CMD_USER || m->message_id == SML_CMD_RESPONSE)) ||
            m->class_id == SML_CLASS_BOOT)
        {
            continue; // commands and answers are acted on; BOOT moves the link to the SPL
        }
        from++;
        from_pic(m->class_id, m->message_id, zero);
    }
    for (uint8_t index = 0; index < count; index++)
    {
        const SmlMessage *m = &messages[index];

        if ((m->direction & SML_FROM_PIC) != 0 && m->length != 0 && m->class_id != SML_CLASS_BOOT &&
            !(m->class_id == SML_CLASS_CMD &&
              (m->message_id == SML_CMD_USER || m->message_id == SML_CMD_RESPONSE)))
        {
            held += pic_link_get(m->class_id, m->message_id, NULL, 1000) ? 1 : 0;
        }
    }
    CHECK(from >= 18 && held == from);
    memset(&orbits, 0, sizeof(orbits));
    orbits.held = 7;
    from_pic(SML_CLASS_GNSS, SML_GNSS_ORBITS, &orbits);
    CHECK(pic_link_get(SML_CLASS_GNSS, SML_GNSS_ORBITS, &orbits, 1000) && orbits.held == 7);
    // CMD-ASSIST-RESPONSE: taken once per arrival.
    (void)pic_link_take(SML_CLASS_CMD, SML_CMD_ASSIST_RESPONSE, &taken); // the zero one above
    memset(&answer_in, 0, sizeof(answer_in));
    answer_in.token = 0x4242;
    answer_in.sequence = 3;
    answer_in.accepted = 9;
    from_pic(SML_CLASS_CMD, SML_CMD_ASSIST_RESPONSE, &answer_in);
    CHECK(pic_link_take(SML_CLASS_CMD, SML_CMD_ASSIST_RESPONSE, &taken) && taken.token == 0x4242 &&
          taken.sequence == 3 && taken.accepted == 9);
    CHECK(!pic_link_take(SML_CLASS_CMD, SML_CMD_ASSIST_RESPONSE, &taken));
    from_pic(SML_CLASS_CMD, SML_CMD_ASSIST_RESPONSE, &answer_in); // the same again (a repeat)
    CHECK(pic_link_take(SML_CLASS_CMD, SML_CMD_ASSIST_RESPONSE, &taken));
    // CMD-ASSIST goes as given (variable length, wire order).
    {
        uint8_t payload[20] = {0x00, 0x01, 0x12, 0x34, 0x00, 0x00, 0, 0, 0x6B, 0x2C, 0x3F, 0x00,
                               0xB5, 0x62, 0x13, 0x00, 0, 0, 0, 0};
        uint8_t frame[SML_MAX_FRAME_BYTES];
        uint16_t length = sml_frame(SML_CLASS_CMD, SML_CMD_ASSIST, payload, sizeof payload, frame);

        link_uart->tx.clear();
        CHECK(pic_link_send_assist(payload, sizeof payload));
        CHECK(link_uart->tx.size() == length && memcmp(link_uart->tx.data(), frame, length) == 0);
        link_uart->tx.clear();
    }
    // The position hint: the link's token; its answer printed and kept.
    {
        SML_CMD_POSITION_HINT_PAYLOAD hint;
        uint16_t token;
        uint16_t status = 0;
        uint16_t detail = 0;

        memset(&hint, 0, sizeof(hint));
        hint.latitude_e7 = 525000000;
        hint.longitude_e7 = -12000000;
        hint.accuracy_m = 38018;
        hint.source = SML_HINT_GEOIP;
        hint.token = 999; // ignored
        console.out.clear();
        token = pic_link_position_hint(&hint, &console);
        collect();
        CHECK(token != 0 && token != 999 && sent.size() == 1 && sent[0].class_id == SML_CLASS_CMD &&
              sent[0].message_id == SML_CMD_POSITION_HINT);
        {
            const SML_CMD_POSITION_HINT_PAYLOAD *out = (const SML_CMD_POSITION_HINT_PAYLOAD *)sent[0].payload;
            CHECK(out->token == token && out->latitude_e7 == 525000000 &&
                  out->longitude_e7 == -12000000 && out->accuracy_m == 38018);
        }
        CHECK(!pic_link_answer(token, &status, &detail));
        answer(token, SML_OPERATION_POSITION_HINT, SML_RESULT_NACK, SML_ERROR_STATE);
        CHECK(pic_link_answer(token, &status, &detail) && status == SML_RESULT_NACK &&
              detail == SML_ERROR_STATE);
            CHECK(contains(console.out, "PIC position hint: NACK (state)"));
        CHECK(!pic_link_answer(0, &status, &detail));
    }
}

int main(void)
{
    test_time_text();
    test_command_names();
    pic_link_init();
    link_uart = pic_link_uart();
    collect();
    // At start: SHOW everything (token 0) and a request for STAT-SETTINGS.
    CHECK(sent.size() == 2 && user(0) != NULL && user(0)->command == SML_USER_SHOW &&
          user(0)->argument == SML_SHOW_ALL && user(1) != NULL &&
          user(1)->command == SML_USER_REQUEST_MESSAGE);
    pic_settings.flags = SML_SETTINGS_VALID;
    pic_settings.revision = 5;
    pic_settings.settings.schema_version = SML_SETTINGS_SCHEMA;
    pic_settings.settings.flags = SML_SETTING_TZ_AUTO | SML_SETTING_DST_AUTO | SML_SETTING_BRI_AUTO;
    pic_settings.settings.calibration_fosc_hz = 40000000UL;
    pic_settings.settings.brightness = 2000;
    pic_settings.settings.selected_display = SML_DISPLAY_HHMM;

    test_parsers();
    test_settings();
    test_pic_actions();
    test_alarm();
    test_esp();
    test_grammar();
    test_text_and_poll();
    test_telnet_login();
    test_link_assist();
    printf("esp -v: a password never kept as what a console was doing\n");
    loop_timing_start(6000000);
    run("telnet login hunter2");
    loop_timing_note("telnet", 7600000);
    loop_timing_end(7600000, true, 1763000007U);
    loop_timing_start(8000000);
    run("telnet passwd zq9"); // too short: refused, nothing changed
    loop_timing_note("serial", 9700000);
    loop_timing_end(9700000, true, 1763000009U);
    std::string out = run("esp -v");
    CHECK(contains(out, "telnet 1.600 s \"telnet login\" (1 over 1 s)") &&
          contains(out, "serial 1.700 s \"telnet passwd\" (1 over 1 s)") && !contains(out, "hunter2") && !contains(out, "zq9"));

    printf("esp -v: a time for every service loop() has\n");
    {
        static const char *const names[] = {"s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9",
                                            "s10", "s11", "s12", "s13", "s14", "led", "updater"};

        loop_timing_start(10000000);
        for (int n = 0; n < 16; n++)
        {
            loop_timing_note(names[n], 10000000 + (n + 1) * 1000); // with those above, over 17
        }
        loop_timing_end(10016000, true, 1763000011U);
        out = run("esp -v");
        CHECK(contains(out, "led 1.000 ms") && contains(out, "updater 1.000 ms"));
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

/*
 * Smol Clock V2 ESP32: network co-processor for the dsPIC timekeeper.
 *
 *   src/pic/       SML link to the PIC (pic_link), its state (pic_report),
 *                  its updates (pic_boot, pic_update, the files staged in
 *                  picfw: pic_store); sml/ links to common/
 *   src/timing/    NTP client and clock model, ESP PPS out, edge captures
 *   src/tz/        tzinfo v1 -> SML-TZ-STATE, TIME-LEAP
 *   src/net/       Wi-Fi, telnet, OTA updates (and the ESP image's rollback:
 *                  app_image), STAT-NET
 *   src/console/   console lines and commands (serial and telnet)
 *   src/settings/  NVS settings
 *   src/common/    links to the repository's common/
 *
 * Everything runs from loop(), except the NTP exchanges (their own task)
 * and the edges (interrupts). Blocking work (HTTP, OTA) holds up loop()
 * only: the ESP PPS runs on in its interrupt, and the PIC link's 4 KB
 * receive buffer holds several seconds of PIC traffic.
 */
#include <Arduino.h>
#include <SmolTime.h>
#include <esp_timer.h>

#include "src/assist/assist.h"
#include "src/board.h"
#include "src/console/commands.h"
#include "src/console/console.h"
#include "src/console/ntp_print.h"
#include "src/net/app_image.h"
#include "src/net/net_status.h"
#include "src/net/net_task.h"
#include "src/net/telnet.h"
#include "src/net/updater.h"
#include "src/net/wifi_link.h"
#include "src/pic/ntp_report.h"
#include "src/pic/pic_boot.h"
#include "src/pic/pic_link.h"
#include "src/settings/ntp_settings.h"
#include "src/settings/nvs_cache.h"
#include "src/settings/user_prefs.h"
#include "src/timing/ntp_gnss.h"
#include "src/timing/esp_time.h"
#include "src/timing/pps_capture.h"
#include "src/timing/temp_comp.h"
#include "src/tz/leap.h"
#include "src/tz/tzinfo.h"
#include "src/util/loop_timing.h"
#include "src/util/watchdog.h"
#include "src/version.h"

#define LED_PULSE_MS 100U
// While the NTP servers disagree, each pulse is two short flashes.
#define LED_FLASH_MS 40U
#define LED_GAP_MS   80U
#define MINUTE_MS    60000U

SmolTimeClient clock_ntp; // NTP and the ESP PPS (ntp_settings.h)

static ConsoleLine serial_line;
static uint32_t led_on_ms;
static bool led_double;
static uint32_t last_minute_ms;

void setup()
{
    watchdog_note_reset(); // before the reset is reported
    Serial.begin(BOARD_CONSOLE_BAUD);
    Serial.printf("\nSmol Clock ESP %s (reset: %s)\n", ESP_VERSION, commands_reset_reason());
    pinMode(BOARD_STATUS_LED_PIN, OUTPUT);
    digitalWrite(BOARD_STATUS_LED_PIN, LOW);

    user_prefs_init(&Serial);
    // A new image's fate, or the last one's: rolled back from (app_image.h).
    app_image_init(&Serial, user_prefs_wifi_enabled != 0);
    nvs_cache_init(&Serial); // what may be lost without harm (nvs_cache.h)
    pps_capture_init();
    // Low until the NTP client takes it over (ntp_settings_init()).
    pinMode(BOARD_ESP_PPS_PIN, OUTPUT);
    digitalWrite(BOARD_ESP_PPS_PIN, LOW);
    pic_link_init();
    pic_link_set_command_handler(commands_from_pic);
    pic_boot_init(&Serial);
    wifi_link_init(&Serial);
    telnet_init(&Serial);
    smol_time_client_set_event_handler(&clock_ntp, ntp_print_event, NULL);
    if (!ntp_settings_init())
    {
        Serial.print("NTP: configuration refused, NOT STARTED\n");
    }
    net_task_init(); // HTTPS off loop(): tzinfo's and the updater's (net_task.h)
    tzinfo_init(&Serial);
    assist_init(&Serial); // GNSS assistance (assist/assist.h)
    watchdog_start();
    Serial.print("> ");
}


// Each ESP PPS edge: TIME-NTP to the PIC, and the status LED while synced:
// one flash, or two while the NTP servers disagree.
// The board's temperature, from the PIC's STAT-ENV while it is fresh, to
// the ESP crystal's temperature compensation. No reading for a while (no
// BME280, or the PIC silent) and the compensation holds (temp_comp.h).
static void service_temperature(void)
{
    SML_STAT_ENV_PAYLOAD env;

    if (pic_link_get(SML_CLASS_STAT, SML_STAT_ENV, &env, 1000U) &&
        (env.flags & SML_ENV_BOARD_TEMP_VALID))
    {
        temp_comp_temperature(esp_timer_get_time(), env.board_temperature_centic);
    }
}

static void service_ntp(bool network_up)
{
    ntp_settings_service(); // the settings to the client, what it learns kept
    smol_time_client_service(&clock_ntp, network_up);
}

static void service_ntp_report(void)
{
    SML_TIME_NTP_PAYLOAD report;

    if (!ntp_take_report(&report))
    {
        return;
    }
    pic_link_send(SML_CLASS_TIME, SML_TIME_NTP, &report);
    {
        SML_TIME_ESP_PAYLOAD esp; // the same edge's: what the clock follows

        ntp_esp_report(&esp);
        pic_link_send(SML_CLASS_TIME, SML_TIME_ESP, &esp);
    }
    if (smol_time_client_is_synced(&clock_ntp) && wifi_link_is_up())
    {
        digitalWrite(BOARD_STATUS_LED_PIN, HIGH);
        led_on_ms = millis();
        led_double = smol_time_client_servers_disagree(&clock_ntp) ||
                     smol_time_client_servers_split(&clock_ntp);
    }
}


// Each service timed as it returns: the longest pass and its cause in esp -v.
// Entered first, so a watchdog restart can say which never returned.
#define TIMED(name, call)                                    \
    do                                                       \
    {                                                        \
        loop_timing_enter(name);                             \
        call;                                                \
        loop_timing_note(name, esp_timer_get_time());        \
    } while (0)

void loop()
{
    bool network_up;
    uint32_t utc = 0;

    loop_timing_start(esp_timer_get_time());
    TIMED("pic_link", pic_link_service());
    TIMED("ntp_gnss", ntp_gnss_service());
    TIMED("pic_boot", pic_boot_service());
    TIMED("wifi", wifi_link_service());
    network_up = wifi_link_is_up();
    TIMED("temperature", service_temperature());
    TIMED("ntp", service_ntp(network_up));
    TIMED("ntp_report", service_ntp_report());
    TIMED("tzinfo", tzinfo_service(network_up));
    TIMED("assist", assist_service(network_up));
    TIMED("leap", leap_service());
    TIMED("net_status", net_status_service());
    TIMED("updater_poll", updater_poll(network_up));
    TIMED("app_image",
          app_image_service(network_up,
                            pic_link_in_spl() ||
                                pic_link_get(SML_CLASS_STAT, SML_STAT_SYS, NULL,
                                             PIC_LINK_STATE_TIMEOUT_MS)));

    loop_timing_enter("serial");
    if (console_read_line(&serial_line, &Serial, true))
    {
        commands_execute(&Serial, serial_line.text);
        console_line_clear(&serial_line);
        Serial.print("> ");
    }
    loop_timing_note("serial", esp_timer_get_time());
    TIMED("telnet", telnet_service());

    loop_timing_enter("led");
    if (led_on_ms != 0)
    {
        uint32_t lit_ms = millis() - led_on_ms;

        if (!led_double && lit_ms >= LED_PULSE_MS)
        {
            digitalWrite(BOARD_STATUS_LED_PIN, LOW);
            led_on_ms = 0;
        }
        else if (led_double)
        {
            bool on = lit_ms < LED_FLASH_MS || (lit_ms >= LED_FLASH_MS + LED_GAP_MS &&
                                                lit_ms < 2 * LED_FLASH_MS + LED_GAP_MS);

            digitalWrite(BOARD_STATUS_LED_PIN, on ? HIGH : LOW);
            if (lit_ms >= 2 * LED_FLASH_MS + LED_GAP_MS)
            {
                led_on_ms = 0;
            }
        }
    }
    loop_timing_note("led", esp_timer_get_time());
    if (network_up && millis() - last_minute_ms >= MINUTE_MS)
    {
        uint32_t local;
        bool have_local = tzinfo_local_now(&local);

        last_minute_ms = millis();
        TIMED("updater", updater_service(have_local, local));
    }
    loop_timing_enter("loop");
    loop_timing_end(esp_timer_get_time(), esp_time_utc_now(&utc), utc);
}

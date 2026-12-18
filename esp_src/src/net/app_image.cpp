#include "app_image.h"

#include <Preferences.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <string.h>

#include "../console/console.h"
#include "../version.h"
#include "app_image_logic.h"

// The record and the rejected version in NVS, beside the updater's own.
#define IMAGE_NAMESPACE "updater"
#define RECORD_KEY      "install"
#define REJECTED_KEY    "rejected"

// The Arduino core asks this in initArduino() before setup(): false (its
// default) and it marks a pending image valid at once, so a crash in setup()
// could never roll back. Declared in esp32-hal.h, C linkage.
extern "C" bool verifyRollbackLater(void)
{
    return true;
}

static esp_ota_img_states_t boot_state;
static bool state_known;
static bool pending;
static bool record_present;
static AppInstallRecord record;
static char rejected[APP_IMAGE_VERSION_LEN];
static AppHealth health;
static AppBootOutcome outcome;

static const char *state_name(void)
{
    if (!state_known)
    {
        return "no OTA state";
    }
    switch (boot_state)
    {
    case ESP_OTA_IMG_NEW: return "new";
    case ESP_OTA_IMG_PENDING_VERIFY: return "pending";
    case ESP_OTA_IMG_VALID: return "valid";
    case ESP_OTA_IMG_INVALID: return "invalid";
    case ESP_OTA_IMG_ABORTED: return "aborted";
    case ESP_OTA_IMG_UNDEFINED: return "undefined";
    default: return "unknown";
    }
}

static const char *running_label(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();

    return running != NULL ? running->label : "?";
}

static void record_save(void)
{
    Preferences store;

    store.begin(IMAGE_NAMESPACE, false);
    store.putBytes(RECORD_KEY, &record, sizeof(record));
    store.end();
}

static void record_clear(void)
{
    Preferences store;

    record_present = false;
    store.begin(IMAGE_NAMESPACE, false);
    if (store.isKey(RECORD_KEY))
    {
        store.remove(RECORD_KEY);
    }
    store.end();
}

static void rejected_save(const char *version)
{
    Preferences store;

    strncpy(rejected, version, sizeof(rejected) - 1);
    rejected[sizeof(rejected) - 1] = '\0';
    store.begin(IMAGE_NAMESPACE, false);
    if (rejected[0] != '\0')
    {
        store.putString(REJECTED_KEY, rejected);
    }
    else if (store.isKey(REJECTED_KEY))
    {
        store.remove(REJECTED_KEY);
    }
    store.end();
}

static void load(void)
{
    Preferences store;

    store.begin(IMAGE_NAMESPACE, true);
    record_present = store.getBytesLength(RECORD_KEY) == sizeof(record) &&
                     store.getBytes(RECORD_KEY, &record, sizeof(record)) == sizeof(record) &&
                     record.format == APP_IMAGE_RECORD_FORMAT;
    if (record_present)
    {
        record.version[sizeof(record.version) - 1] = '\0';
        record.label[sizeof(record.label) - 1] = '\0';
    }
    if (store.isKey(REJECTED_KEY))
    {
        store.getString(REJECTED_KEY, rejected, sizeof(rejected));
    }
    store.end();
}

static const char *reason_text(uint8_t reason)
{
    return reason == APP_REASON_NETWORK ? "no network"
           : reason == APP_REASON_PIC   ? "no PIC"
           : reason == APP_REASON_MANUAL ? "by hand, esp rollback"
                                         : "power lost before it was confirmed";
}


void app_image_init(Stream *output, bool wifi_enabled)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
    esp_reset_reason_t reset = esp_reset_reason(); // this start's: a power cut is no fault

    state_known = running != NULL && esp_ota_get_state_partition(running, &boot_state) == ESP_OK;
    pending = state_known && boot_state == ESP_OTA_IMG_PENDING_VERIFY;
    load();
    outcome = app_boot_outcome(record_present ? &record : NULL, running_label(), pending,
                               invalid != NULL ? invalid->label : NULL,
                               reset == ESP_RST_POWERON || reset == ESP_RST_BROWNOUT);
    switch (outcome)
    {
    case APP_BOOT_PLAIN: break;
    case APP_BOOT_NEW_PENDING: break; // the record kept: the image before reads it
    case APP_BOOT_NEW_VALID:
        output->printf("ESP image: %s installed but already %s at start: no rollback here\n",
                       record.version, state_name());
        record_clear();
        break;
    case APP_BOOT_REJECTED:
        output->printf("ESP image: ROLLED BACK from %s (%s): skipped from now on "
                       "(\"update esp force\" to install it all the same)\n",
                       record.version,
                       record.reason == APP_REASON_MANUAL ? reason_text(record.reason)
                                                          : "it crashed or hung");
        rejected_save(record.version);
        record_clear();
        break;
    case APP_BOOT_RETRY:
        output->printf("ESP image: ROLLED BACK from %s (%s): offered again at the next check\n",
                       record.version, reason_text(record.reason));
        record_clear();
        break;
    case APP_BOOT_NOT_TAKEN: record_clear(); break;
    }
    if (!pending)
    {
        return;
    }
    if (!esp_ota_check_rollback_is_possible())
    {
        output->printf("ESP image: new, but no image to fall back to: confirmed\n");
        esp_ota_mark_app_valid_cancel_rollback();
        pending = false;
        record_clear();
        return;
    }
    app_health_start(&health, millis(), wifi_enabled, record_present && record.need_pic != 0U);
    output->printf("ESP image: new in %s, confirmed after %lu s with%s%s%s, else rolled back\n",
                   running_label(), (unsigned long)(APP_IMAGE_SETTLE_MS / 1000U),
                   health.need_network || health.need_pic ? "" : " nothing more",
                   health.need_network ? " the network" : "",
                   health.need_pic ? (health.need_network ? " and the PIC" : " the PIC") : "");
}


void app_image_service(bool network_up, bool pic_heard)
{
    AppHealthVerdict verdict;

    if (!pending)
    {
        return;
    }
    verdict = app_health_judge(&health, millis(), network_up, pic_heard);
    if (verdict == APP_HEALTH_WAIT)
    {
        return;
    }
    if (verdict == APP_HEALTH_GOOD)
    {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();

        pending = false;
        if (err != ESP_OK)
        {
            console_printf("ESP image: could not be confirmed (%s)\n", esp_err_to_name(err));
            return;
        }
        boot_state = ESP_OTA_IMG_VALID;
        record_clear();
        if (strcmp(rejected, ESP_VERSION) == 0)
        {
            rejected_save(""); // installed by force, and it works
        }
        console_printf("ESP image: %s confirmed\n", ESP_VERSION);
        return;
    }
    // Given up: say why for the image before, then back to it.
    if (!record_present)
    {
        memset(&record, 0, sizeof(record));
        record.format = APP_IMAGE_RECORD_FORMAT;
        strncpy(record.version, ESP_VERSION, sizeof(record.version) - 1);
        strncpy(record.label, running_label(), sizeof(record.label) - 1);
        record_present = true;
    }
    record.reason = verdict == APP_HEALTH_NO_NETWORK ? APP_REASON_NETWORK : APP_REASON_PIC;
    record_save();
    console_printf("ESP image: %s not confirmed (%s in %lu min): rolling back\n", ESP_VERSION,
                   reason_text(record.reason), (unsigned long)(APP_IMAGE_TIMEOUT_MS / 60000U));
    delay(500); // the line out
    {
        esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot(); // returns only if it failed

        console_printf("ESP image: rollback failed (%s): kept\n", esp_err_to_name(err));
        esp_ota_mark_app_valid_cancel_rollback();
        pending = false;
        record_clear();
    }
}


bool app_image_pending(void)
{
    return pending;
}


const char *app_image_rejected(void)
{
    return rejected;
}


void app_image_note_install(const char *version, bool pic_heard)
{
    const esp_partition_t *next = esp_ota_get_boot_partition(); // set by Update.end()

    memset(&record, 0, sizeof(record));
    record.format = APP_IMAGE_RECORD_FORMAT;
    record.need_pic = pic_heard ? 1U : 0U;
    strncpy(record.version, version, sizeof(record.version) - 1);
    strncpy(record.label, next != NULL ? next->label : "?", sizeof(record.label) - 1);
    record_present = true;
    record_save();
}


void app_image_rollback(Stream *output)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
    esp_app_desc_t desc;
    esp_err_t err;

    if (running == NULL || other == NULL ||
        esp_ota_get_partition_description(other, &desc) != ESP_OK)
    {
        output->printf("ESP rollback: no image in the other slot\n");
        return;
    }
    if (invalid != NULL && invalid->address == other->address)
    {
        output->printf("ESP rollback: the image in %s is the one rolled back from: not started "
                       "(\"update esp force\" for a new one)\n",
                       other->label);
        return;
    }
    memset(&record, 0, sizeof(record));
    record.format = APP_IMAGE_RECORD_FORMAT;
    record.reason = APP_REASON_MANUAL;
    strncpy(record.version, ESP_VERSION, sizeof(record.version) - 1);
    strncpy(record.label, running->label, sizeof(record.label) - 1);
    record_present = true;
    record_save();
    err = esp_ota_set_boot_partition(other); // checks the image first
    if (err != ESP_OK)
    {
        record_clear();
        output->printf("ESP rollback: the image in %s cannot start (%s)\n", other->label,
                       esp_err_to_name(err));
        return;
    }
    output->printf("ESP rollback: from %s in %s to the image in %s, restarting; %s skipped "
                   "from now on\n",
                   ESP_VERSION, running->label, other->label, ESP_VERSION);
    delay(500); // the line out
    ESP.restart();
}


void app_image_print(Stream *output)
{
    output->printf("Image:     %s, %s", running_label(), state_name());
    if (pending)
    {
        output->printf(" (confirming, %lu s so far)",
                       (unsigned long)((millis() - health.start_ms) / 1000U));
    }
    else if (!state_known)
    {
        output->printf("; rollback not known until an update (flashed over USB)");
    }
    else if (boot_state == ESP_OTA_IMG_UNDEFINED)
    {
        output->printf("; NO ROLLBACK (off in this bootloader and ESP-IDF)");
    }
    else
    {
        output->printf("; rollback %s", esp_ota_check_rollback_is_possible()
                                            ? "possible"
                                            : "not possible (no other image)");
    }
    if (rejected[0] != '\0')
    {
        output->printf("; %s skipped (rolled back from)", rejected);
    }
    output->printf("\n");
}

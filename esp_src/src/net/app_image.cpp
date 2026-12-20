#include "app_image.h"

#include <Preferences.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <string.h>

#include "../console/console.h"
#include "../version.h"
#include "app_image_logic.h"
#include "manifest.h"

// The record and the rejected version in NVS, beside the updater's own.
#define IMAGE_NAMESPACE "updater"
#define RECORD_KEY      "install"
#define REJECTED_KEY    "rejected"

// What this image is, for whoever reads its slot (app_image_logic.h): kept
// by the reference in app_image_init().
extern "C" const AppCustomDesc smol_app_desc
    __attribute__((section(".rodata_custom_desc"), used)) = {
        {APP_DESC_MAGIC_0, APP_DESC_MAGIC_1}, APP_DESC_FORMAT, {0, 0, 0}, ESP_VERSION, {0}};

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

static const char *state_text(esp_ota_img_states_t state)
{
    switch (state)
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

static const char *state_name(void)
{
    return state_known ? state_text(boot_state) : "no OTA state";
}

// What a slot holds: false if no image. version "" if the image has no
// descriptor of ours; elf: the start of its ELF's SHA-256, as hex.
static bool slot_read(const esp_partition_t *slot, char version[APP_IMAGE_VERSION_LEN],
                      char elf[9])
{
    esp_app_desc_t desc;
    uint8_t head[APP_DESC_SCAN_BYTES];

    version[0] = '\0';
    elf[0] = '\0';
    if (slot == NULL || esp_ota_get_partition_description(slot, &desc) != ESP_OK)
    {
        return false;
    }
    snprintf(elf, 9, "%02x%02x%02x%02x", desc.app_elf_sha256[0], desc.app_elf_sha256[1],
             desc.app_elf_sha256[2], desc.app_elf_sha256[3]);
    if (esp_partition_read(slot, 0, head, sizeof(head)) != ESP_OK ||
        !app_desc_find(head, sizeof(head), version))
    {
        version[0] = '\0';
    }
    return true;
}

static void slot_print(Stream *output, const esp_partition_t *slot, bool running)
{
    char version[APP_IMAGE_VERSION_LEN];
    char elf[9];
    esp_ota_img_states_t state;

    output->printf("%s ", slot->label);
    if (!slot_read(slot, version, elf))
    {
        output->printf("empty");
        return;
    }
    if (version[0] != '\0')
    {
        output->printf("%s", version);
    }
    else
    {
        output->printf("unknown version (ELF %s...)", elf);
    }
    output->printf("%s", running ? " running" : "");
    if (esp_ota_get_state_partition(slot, &state) == ESP_OK)
    {
        output->printf(", %s", state_text(state));
    }
    if (version[0] != '\0' && app_version_rejected(rejected, version))
    {
        output->printf(", SKIPPED");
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

// A skip only matters for a version newer than the one running: the updater
// installs nothing older or the same unless forced. False if either is not
// a version.
static bool newer_than_running(const char *version)
{
    int order = 0;

    return manifest_compare_versions(version, ESP_VERSION, &order) && order > 0;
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

    char own[APP_IMAGE_VERSION_LEN];
    char elf[9];

    // Read once so the descriptor is linked in; then found in our own slot.
    (void)*(volatile const uint8_t *)&smol_app_desc.format;
    if (slot_read(running, own, elf) && strcmp(own, ESP_VERSION) != 0)
    {
        output->printf("ESP image: its own descriptor not found in %s (%s): slots show "
                       "no version\n",
                       running_label(), own[0] != '\0' ? own : "none");
    }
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
        output->printf("ESP image: ROLLED BACK from %s (%s)%s\n", record.version,
                       record.reason == APP_REASON_MANUAL ? reason_text(record.reason)
                                                          : "it crashed or hung",
                       newer_than_running(record.version)
                           ? ": skipped from now on (\"update esp force\" to install it all the same)"
                           : "");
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
    // Forgotten once this image is as new: back by hand to a newer one, or
    // a newer one installed since.
    if (rejected[0] != '\0' && !newer_than_running(rejected))
    {
        rejected_save("");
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


// Marked valid: no rollback from here on. how: "" or " (why)".
static void confirm(const char *how)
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
    console_printf("ESP image: %s confirmed%s\n", ESP_VERSION, how);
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
        confirm("");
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


void app_image_confirm_by_hand(void)
{
    if (pending)
    {
        confirm(" (restarted by hand: \"esp rollback\" to go back)");
    }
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


void app_image_rollback(Stream *output, bool force)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
    char version[APP_IMAGE_VERSION_LEN];
    char elf[9];
    char target[48];
    esp_err_t err;

    if (running == NULL || other == NULL || !slot_read(other, version, elf))
    {
        output->printf("ESP rollback: no image in the other slot\n");
        return;
    }
    if (version[0] != '\0')
    {
        snprintf(target, sizeof(target), "%s in %s", version, other->label);
    }
    else
    {
        snprintf(target, sizeof(target), "the image in %s (ELF %s...)", other->label, elf);
    }
    if (!force && invalid != NULL && invalid->address == other->address)
    {
        output->printf("ESP rollback: %s is the image rolled back from after it failed: not "
                       "started (\"esp rollback force\" all the same)\n",
                       target);
        return;
    }
    if (!force && version[0] != '\0' && app_version_rejected(rejected, version))
    {
        output->printf("ESP rollback: %s is skipped (rolled back from): not started "
                       "(\"esp rollback force\" all the same)\n",
                       target);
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
        output->printf("ESP rollback: %s cannot start (%s)\n", target, esp_err_to_name(err));
        return;
    }
    {
        int order = 0;
        // Skipped only if going back to an older one (or one of unknown version).
        bool skipped = version[0] == '\0' ||
                       (manifest_compare_versions(ESP_VERSION, version, &order) && order > 0);

        output->printf("ESP rollback: from %s in %s to %s, restarting%s%s%s\n", ESP_VERSION,
                       running->label, target, skipped ? "; " : "", skipped ? ESP_VERSION : "",
                       skipped ? " skipped from now on" : "");
    }
    delay(500); // the line out
    ESP.restart();
}


void app_image_print(Stream *output)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);

    output->printf("Image:    %s, %s", running_label(), state_name());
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
    else if (esp_ota_check_rollback_is_possible())
    {
        output->printf("; rollback possible");
    }
    else
    {
        const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
        char version[APP_IMAGE_VERSION_LEN];
        char elf[9];

        if (other == NULL || !slot_read(other, version, elf))
        {
            output->printf("; rollback not possible (no other image)");
        }
        else if (invalid != NULL && invalid->address == other->address)
        {
            output->printf("; rollback not possible (%s's image failed)", other->label);
        }
        else
        {
            output->printf("; rollback not possible (%s's image not valid)", other->label);
        }
    }
    if (rejected[0] != '\0')
    {
        output->printf("; %s skipped (rolled back from)", rejected);
    }
    output->printf("\n");
    if (running != NULL && other != NULL)
    {
        const esp_partition_t *first = running->address < other->address ? running : other;
        const esp_partition_t *second = first == running ? other : running;

        output->printf("Slots:    ");
        slot_print(output, first, first == running);
        output->printf("; ");
        slot_print(output, second, second == running);
    }
    output->printf("\n");
}

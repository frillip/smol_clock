/*
 * The ESP's own image after an over-the-air update: the decisions, apart
 * from the ESP-IDF calls (app_image.h), so the host can test them.
 *
 * A new image boots pending (ESP_OTA_IMG_PENDING_VERIFY, the bootloader's
 * app rollback). It is confirmed once it has run APP_IMAGE_SETTLE_MS and,
 * within APP_IMAGE_TIMEOUT_MS, seen the network (if Wi-Fi is on) and the PIC
 * (if the image before had heard it). A reset before that (a panic, the
 * watchdog, a power cut) and the bootloader starts the image before. Given
 * up for want of the network or the PIC, it rolls back itself, saying why.
 *
 * The image before, started again, finds the install record the updater
 * left (AppInstallRecord) and the slot the bootloader marked invalid:
 * after a crash or a hang (no reason given, and not a power cut by its own
 * reset reason), that version is skipped from then on
 * (app_version_rejected()); for want of the network or the PIC, or after a
 * power cut, it is offered again, as the cause may be elsewhere (the access
 * point, the PIC in its SPL, the supply). Rolled back by hand ("esp
 * rollback", app_image_rollback()), the version left is skipped too, the
 * image before started as the boot image (no slot marked invalid).
 */
#ifndef APP_IMAGE_LOGIC_H
#define APP_IMAGE_LOGIC_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define APP_IMAGE_SETTLE_MS   60000UL  // run at least this long
#define APP_IMAGE_TIMEOUT_MS  600000UL // the network and the PIC seen by then
#define APP_IMAGE_VERSION_LEN 24U
#define APP_IMAGE_LABEL_LEN   17U      // a partition label, 16 and the NUL
#define APP_IMAGE_RECORD_FORMAT 1U

// Why a new image gave up on itself: none for a crash or a hang (it never
// got to say).
#define APP_REASON_NONE    0U
#define APP_REASON_NETWORK 1U
#define APP_REASON_PIC     2U
#define APP_REASON_MANUAL  3U // "esp rollback"

// Saved by the updater once an image is written, before the restart into
// it; reason set by the new image as it gives up; cleared once it is
// confirmed or its fate is known.
typedef struct
{
    uint8_t format;   // APP_IMAGE_RECORD_FORMAT
    uint8_t need_pic; // the image before had heard the PIC
    uint8_t reason;   // APP_REASON_*
    char version[APP_IMAGE_VERSION_LEN]; // installed
    char label[APP_IMAGE_LABEL_LEN];     // the slot it went into
} AppInstallRecord;

typedef enum
{
    APP_BOOT_PLAIN,       // no record: as flashed, or as before
    APP_BOOT_NEW_PENDING, // the record's image, awaiting confirmation
    APP_BOOT_NEW_VALID,   // the record's image, already valid: no rollback here
    APP_BOOT_REJECTED,    // back from the record's image after a crash or hang, or by hand
    APP_BOOT_RETRY,       // back from it for want of the network or the PIC, or power
    APP_BOOT_NOT_TAKEN,   // the record's image did not run, or not here
} AppBootOutcome;

// record NULL if none (or not this format); invalid_label NULL if no slot
// is marked invalid; power_reset: this start followed a power cut or a
// brownout (the reset reason), not a panic, a watchdog or a restart.
AppBootOutcome app_boot_outcome(const AppInstallRecord *record, const char *running_label,
                                bool running_pending, const char *invalid_label,
                                bool power_reset);

typedef struct
{
    uint32_t start_ms;
    bool need_network;
    bool need_pic;
    bool seen_network;
    bool seen_pic;
} AppHealth;

typedef enum
{
    APP_HEALTH_WAIT,
    APP_HEALTH_GOOD,
    APP_HEALTH_NO_NETWORK,
    APP_HEALTH_NO_PIC,
} AppHealthVerdict;

void app_health_start(AppHealth *health, uint32_t now_ms, bool need_network, bool need_pic);
// Each pass while pending: what has been seen so far is kept.
AppHealthVerdict app_health_judge(AppHealth *health, uint32_t now_ms, bool network_up,
                                  bool pic_heard);

// The version offered is the one rolled back from (rejected "" for none).
bool app_version_rejected(const char *rejected, const char *offered);

#ifdef __cplusplus
}
#endif

#endif // APP_IMAGE_LOGIC_H

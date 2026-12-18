/*
 * The ESP's own image and the bootloader's app rollback (the decisions in
 * app_image_logic.h). Two OTA slots are only worth having if a new image
 * that fails falls back to the one before, as the PIC's bootloader does.
 *
 * The Arduino core marks a new image valid in initArduino(), before setup(),
 * unless verifyRollbackLater() says otherwise: here it does, so the image
 * stays pending until app_image_service() confirms it. A panic or a
 * watchdog reset before then and the bootloader starts the image before.
 * Rollback needs the bootloader and ESP-IDF built with
 * CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE: without it a new image is never
 * pending, and the start-up line says so.
 *
 * While pending, the updater installs nothing (updater.h): not the PIC's
 * files an unproven image would leave behind, and not another ESP image
 * over the one to fall back to.
 */
#ifndef APP_IMAGE_H
#define APP_IMAGE_H

#include <Arduino.h>

// Early in setup(), after the settings (wifi_enabled: Wi-Fi is on): what
// the last update came to, said on output.
void app_image_init(Stream *output, bool wifi_enabled);
// Each pass of loop(): confirms the image, or rolls it back.
void app_image_service(bool network_up, bool pic_heard);
// The running image awaits confirmation.
bool app_image_pending(void);
// The version this ESP rolled back from after it crashed or hung ("" if
// none): skipped by the updater unless forced.
const char *app_image_rejected(void);
// By the updater, once an image is written and set to boot (Update.end()):
// its version, and whether the PIC has been heard (the new image must hear
// it too). Before the restart.
void app_image_note_install(const char *version, bool pic_heard);
// "esp rollback": the image in the other slot made the boot image and the
// ESP restarted; this version skipped from then on. Refused (and said why)
// if that slot holds no image, or the image this ESP rolled back from
// before. Works whether or not the bootloader's rollback is on.
void app_image_rollback(Stream *output);
// "Image:    app0, valid; rollback on (app1 to fall back to)" and the like.
void app_image_print(Stream *output);

#endif // APP_IMAGE_H

#include "app_image_logic.h"

#include <string.h>

AppBootOutcome app_boot_outcome(const AppInstallRecord *record, const char *running_label,
                                bool running_pending, const char *invalid_label,
                                bool power_reset)
{
    if (record == NULL)
    {
        return APP_BOOT_PLAIN;
    }
    if (strncmp(running_label, record->label, APP_IMAGE_LABEL_LEN) == 0)
    {
        return running_pending ? APP_BOOT_NEW_PENDING : APP_BOOT_NEW_VALID;
    }
    // By hand: the image before made the boot image, nothing marked invalid.
    if (record->reason == APP_REASON_MANUAL)
    {
        return APP_BOOT_REJECTED;
    }
    if (invalid_label != NULL && strncmp(invalid_label, record->label, APP_IMAGE_LABEL_LEN) == 0)
    {
        return record->reason == APP_REASON_NONE && !power_reset ? APP_BOOT_REJECTED
                                                                 : APP_BOOT_RETRY;
    }
    return APP_BOOT_NOT_TAKEN;
}


void app_health_start(AppHealth *health, uint32_t now_ms, bool need_network, bool need_pic)
{
    memset(health, 0, sizeof(*health));
    health->start_ms = now_ms;
    health->need_network = need_network;
    health->need_pic = need_pic;
}


AppHealthVerdict app_health_judge(AppHealth *health, uint32_t now_ms, bool network_up,
                                  bool pic_heard)
{
    uint32_t elapsed = now_ms - health->start_ms; // wraps safely
    bool network_ok;
    bool pic_ok;

    health->seen_network = health->seen_network || network_up;
    health->seen_pic = health->seen_pic || pic_heard;
    if (elapsed < APP_IMAGE_SETTLE_MS)
    {
        return APP_HEALTH_WAIT;
    }
    network_ok = !health->need_network || health->seen_network;
    pic_ok = !health->need_pic || health->seen_pic;
    if (network_ok && pic_ok)
    {
        return APP_HEALTH_GOOD;
    }
    if (elapsed < APP_IMAGE_TIMEOUT_MS)
    {
        return APP_HEALTH_WAIT;
    }
    return !network_ok ? APP_HEALTH_NO_NETWORK : APP_HEALTH_NO_PIC;
}


bool app_version_rejected(const char *rejected, const char *offered)
{
    return rejected[0] != '\0' && strncmp(rejected, offered, APP_IMAGE_VERSION_LEN) == 0;
}


bool app_desc_find(const uint8_t *image, size_t length, char version[APP_IMAGE_VERSION_LEN])
{
    size_t offset;

    for (offset = 0; offset + sizeof(AppCustomDesc) <= length; offset += 4U)
    {
        AppCustomDesc desc;

        memcpy(&desc, image + offset, sizeof(desc));
        if (desc.magic[0] != APP_DESC_MAGIC_0 || desc.magic[1] != APP_DESC_MAGIC_1)
        {
            continue;
        }
        if (desc.format != APP_DESC_FORMAT || desc.version[0] == '\0' ||
            memchr(desc.version, '\0', sizeof(desc.version)) == NULL)
        {
            return false; // ours, but not one this firmware reads
        }
        memcpy(version, desc.version, APP_IMAGE_VERSION_LEN);
        return true;
    }
    return false;
}

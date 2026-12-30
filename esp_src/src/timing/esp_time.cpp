#include "esp_time.h"

#include "../pic/pic_link.h"
#include "../settings/ntp_settings.h"

bool esp_time_utc_now(uint32_t *utc_seconds)
{
    return smol_time_client_utc_now(&clock_ntp, utc_seconds) || pic_link_utc_now(utc_seconds);
}

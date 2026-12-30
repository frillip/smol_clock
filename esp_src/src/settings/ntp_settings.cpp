#include "ntp_settings.h"

#include <esp_timer.h>

#include "../board.h"
#include "../console/ntp_print.h"
#include "../net/ntp_network.h"
#include "../timing/temp_comp.h"
#include "user_prefs.h"

#define LEARNT_SAVE_US (3600LL * 1000000)

static_assert(SMOL_TIME_HOST_SIZE >= USER_PREFS_STORED_STRING_SIZE,
              "a stored name fits the client");

static void config_from_settings(SmolTimeConfig *config)
{
    *config = SmolTimeConfig();
    for (int index = 0; index < SMOL_TIME_SERVERS; index++)
    {
        config->server[index] = user_prefs_ntp_server(index);
    }
    config->dhcp = (SmolTimeDhcpMode)user_prefs_ntp_dhcp;
    config->interval_s = user_prefs.fields.ntp.interval;
    config->asymmetry_us = user_prefs_ntp_asymmetry_us;
    for (int server = 0; server <= SMOL_TIME_SERVERS; server++)
    {
        config->offset_us[server] = user_prefs_ntp_offset_us[server];
    }
    config->pps_pin = BOARD_ESP_PPS_PIN;
    config->compensation = &temp_comp_compensation; // on or off is its own setting
    config->network = &ntp_network;
}

bool ntp_settings_init(void)
{
    SmolTimeConfig config;

    temp_comp_init();
    temp_comp_restore(user_prefs_esp_tcomp.learnt_ppb_per_c, user_prefs_esp_tcomp.learnt_estimates);
    config_from_settings(&config);
    return smol_time_client_init(&clock_ntp, &config);
}

bool ntp_settings_apply(void)
{
    SmolTimeConfig config;

    config_from_settings(&config);
    return smol_time_client_configure(&clock_ntp, &config);
}

static void keep_learnt(int64_t now)
{
    static int64_t saved_us;
    static bool pending;
    int32_t ppb_per_c, estimates;

    if (temp_comp_take_learnt(&ppb_per_c, &estimates))
    {
        char text[SMOL_TIME_EVENT_TEXT];

        snprintf(text, sizeof(text), "crystal %+ld ppb/C learnt (%ld estimates)", (long)ppb_per_c,
                 (long)estimates);
        ntp_print_event(text, NULL); // with the client's own
        user_prefs_esp_tcomp.learnt_ppb_per_c = ppb_per_c;
        user_prefs_esp_tcomp.learnt_estimates = estimates;
        pending = true;
        if (estimates == 1)
        {
            saved_us = now - LEARNT_SAVE_US;
        }
    }
    if (pending && now - saved_us >= LEARNT_SAVE_US)
    {
        user_prefs_save_tcomp_learnt();
        saved_us = now;
        pending = false;
    }
}

void ntp_settings_service(void)
{
    int64_t now = esp_timer_get_time();

    ntp_settings_apply();
    temp_comp_configure(now, user_prefs_esp_tcomp.enabled != 0, user_prefs_esp_tcomp.set_ppb_per_c);
    temp_comp_service(now);
    keep_learnt(now);
}

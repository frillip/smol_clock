/*
 * The clock's settings (user_prefs.h) as the NTP client's configuration
 * (smol_time_config.h), with the clock's PPS pin and its crystal's temperature
 * compensation (timing/temp_comp.h), and what that learns, kept. The client itself
 * knows nothing of the settings, nor of the temperature.
 */
#ifndef NTP_SETTINGS_H
#define NTP_SETTINGS_H

#include <stdbool.h>

#include <smol_time_client.h>

// The clock's NTP client, declared in the sketch.
extern SmolTimeClient clock_ntp;

// Starts the temperature compensation, from what was learnt before, and the NTP
// client (smol_time_client_init) on the settings as they are.
bool ntp_settings_init(void);
// The settings to the client, now. Only what differs has any effect. False
// if it refused them: out of range, which user_prefs.cpp and the commands
// do not let through.
bool ntp_settings_apply(void);
// Every pass, before smol_time_client_service(): the settings applied, however they were
// changed, and what the temperature compensation learns put in them and
// stored: the first at once, then at most hourly (flash wear).
void ntp_settings_service(void);

#endif // NTP_SETTINGS_H

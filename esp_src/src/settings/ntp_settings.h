/*
 * The clock's settings (user_prefs.h) as the NTP client's configuration
 * (timing/ntp_config.h), and what the client learns, kept. The client itself
 * knows nothing of the settings.
 */
#ifndef NTP_SETTINGS_H
#define NTP_SETTINGS_H

#include <stdbool.h>

// Starts the NTP client (ntp_init) on the settings as they are.
bool ntp_settings_init(void);
// The settings to the client, now. Only what differs has any effect. False
// if it refused them: out of range, which user_prefs.cpp and the commands
// do not let through.
bool ntp_settings_apply(void);
// Every pass, before ntp_service(): the settings applied, however they were
// changed, and what the temperature compensation learns put in them and
// stored: the first at once, then at most hourly (flash wear).
void ntp_settings_service(void);

#endif // NTP_SETTINGS_H

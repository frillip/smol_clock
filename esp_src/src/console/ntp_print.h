/*
 * The NTP client's status (smol_time_status.h) on the console: the ntp
 * commands' tables, its lines in the status, and its events.
 */
#ifndef NTP_PRINT_H
#define NTP_PRINT_H

#include <Arduino.h>

// Two lines for the status, or everything (ntp -v).
void ntp_print(Stream *output, bool verbose);
// Every server, as chronyc sources; verbose adds ntp_print_stats.
void ntp_print_sources(Stream *output, bool verbose);
// Each server's fitted line.
void ntp_print_stats(Stream *output);
// The server followed and the clock, as chronyc tracking.
void ntp_print_tracking(Stream *output);

// The client's events (smol_time_client_set_event_handler) to the console, led by the NTP
// clock's UTC time of day ("12:34:56Z NTP: following ..."), so a session log
// can be lined up with "ntp gnss -v"; "--:--:--Z" before the clock is set.
void ntp_print_event(const char *text, void *context);

#endif // NTP_PRINT_H

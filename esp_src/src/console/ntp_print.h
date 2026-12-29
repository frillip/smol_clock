/*
 * The NTP client's status (timing/ntp_status.h) on the console: the ntp
 * commands' tables, and its lines in the status.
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

#endif // NTP_PRINT_H

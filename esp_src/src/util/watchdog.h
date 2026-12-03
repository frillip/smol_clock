#ifndef WATCHDOG_H
#define WATCHDOG_H

/*
 * The task watchdog on loop(): the ESP restarts if a pass of loop() takes
 * longer than WATCHDOG_TIMEOUT_MS. loop()'s longest passes are now flash
 * erases (~0.06 s; "update erase all" 0.22 s) and "wifi scan" (a few
 * seconds); HTTPS runs in the network task. Core 0's idle task stays
 * watched too (as the core sets it up), so a task spinning there without a
 * break is caught; core 1's is not: loop() never waits, so it never runs.
 *
 * Which service never returned is kept in RTC memory (loop_timing_enter()),
 * which a restart leaves, and shown after a watchdog restart:
 * "last reset: task watchdog (in telnet: update erase all)".
 */

#include <stdint.h>

#define WATCHDOG_TIMEOUT_MS 10000U

// First in setup(): where loop() was, if the task watchdog restarted the
// ESP; the record kept from now on.
void watchdog_note_reset(void);
// Last in setup() (which may take longer): the watchdog set to
// WATCHDOG_TIMEOUT_MS, and loop() watched.
void watchdog_start(void);
// "task watchdog", with where loop() was if that was kept.
const char *watchdog_reset_text(void);
// Whether loop() is watched (the watchdog could be set up).
bool watchdog_running(void);

#endif // WATCHDOG_H

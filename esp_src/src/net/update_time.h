/*
 * When a clock's daily automatic update runs, and when to keep the network quiet
 * for it.
 *
 * Every clock at the start of the same hour would ask the update server at once,
 * restart together, and then ask the NTP servers and the time-zone service together
 * too, that day and (the time-zone lookup being daily) the next. So each has its own
 * second of the hour, always the same, from its ID.
 *
 * Portable C99, no dependencies. Local times are civil time in seconds, as
 * tzinfo_local_now() gives them.
 */
#ifndef UPDATE_TIME_H
#define UPDATE_TIME_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

// Nothing else that can wait starts from this long before the update until this
// long after its start.
#define UPDATE_QUIET_S 300U

    // The second of the day it runs at: hour (0 to 23), and a second of that hour from
    // clock_id (the last three bytes of the MAC).
    uint32_t update_time_start_s(uint32_t hour, uint32_t clock_id);
    // Whether local is within the hour from start_s. *day: which day's update that is,
    // or, outside it, whose was the latest (it may end after midnight).
    bool update_time_due(uint32_t local, uint32_t start_s, uint32_t *day);
    // How long the quiet around start_s lasts yet, s; 0 outside it.
    uint32_t update_time_quiet_s(uint32_t local, uint32_t start_s);

#ifdef __cplusplus
}
#endif

#endif // UPDATE_TIME_H

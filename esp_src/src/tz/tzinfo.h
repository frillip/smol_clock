/*
 * Time zone from the tzinfo server (protocol v1), sent to the PIC as
 * SML-TZ-STATE.
 *
 * Lookups (only with tzinfo enabled and Wi-Fi up):
 *   - Location: the PIC's GNSS position, rounded to tzinfo.gnss_accuracy
 *     decimal places, while it has a fix; otherwise none, and the server uses
 *     the clock's IP address (GeoIP). With gnss_accuracy -1 no position is
 *     ever sent. The first lookup after start waits up to 60 s for a fix,
 *     unless the PIC reports no receiver, or no schedule is cached (then
 *     GeoIP at once, and the GNSS position refines it once there is a fix).
 *   - When: at start, as soon as tzinfo is enabled, every tzinfo.interval
 *     seconds (sooner if the server's refresh_after says so), when the rounded
 *     position changes, and on request. A failure is retried after 5 min,
 *     doubling to 1 h; while no schedule is held at all, after 30 s,
 *     doubling to 5 min.
 *   - How: in the network task (net_task.h), never in loop(): started when
 *     due, taken on a later pass. With the task busy (the updater), a due
 *     lookup waits for it.
 *
 * The request carries the rounded position with its precision (prec), or
 * nothing (GeoIP). The answer's leap object is kept for leap.cpp.
 *
 * The request, the reading of the answer, local time by the schedule and the
 * judging of the leap seconds are smol_tzinfo's client_c, copied into lib/
 * (tools/sync_common.py). Here: when to look up, what is kept, and the PIC.
 *
 * The latest schedule and leap object are kept in the cache partition
 * (nvs_cache.h); the schedule is sent at start as source CACHE until a
 * lookup replaces it.
 *
 * TZ-STATE is sent to a PIC in SML mode: when the schedule changes, when
 * STAT-UI shows the PIC holds none (it reset), and every 10 min. Nothing is
 * sent while tzinfo is disabled: the PIC then uses its manual offsets.
 */
#ifndef TZINFO_H
#define TZINFO_H

#include <Arduino.h>
#include <stdint.h>

#include "lib/tzinfo_leap.h"
#include "lib/tzinfo_response.h"
#include "lib/tzinfo_schedule.h"

void tzinfo_init(Stream *output);
void tzinfo_service(bool network_up);

// Start a lookup now, applied when its result arrives from the network
// task (tz lookup, ESP_TZ_LOOKUP), and shown on every console then. False,
// with the reason printed, if it cannot start.
bool tzinfo_update(Stream *output);
// Start a lookup now whose result is printed, not used (tz lookup check).
bool tzinfo_check(Stream *output);
void tzinfo_set_enabled(bool enabled);
void tzinfo_set_server(const char *server);
void tzinfo_set_path(const char *path);
// Pins the zone by name (NULL or "": unpinned, by position or GeoIP) and
// looks up at once. False, nothing changed, if the name is not valid
// (user_prefs_tz_zone_valid()); whether the server knows it, the lookup says.
bool tzinfo_set_zone(const char *name);
// Why the zone held may not be current, or "": lookups off, offline (no
// network), waiting for the time, a lookup under way, or the last failed.
void tzinfo_lookup_state(char *text, size_t size);

// The schedule held, valid or not.
const TzinfoSchedule *tzinfo_schedule(void);
// What its answer said of itself, the position it was for among it. Of the
// schedule held: zeroed while there is none.
const TzinfoDetails *tzinfo_details(void);
// The server's leap object from the latest good lookup, or the cache;
// present false if none (tzinfo_leap_at() judges it).
const TzinfoLeap *tzinfo_leap(void);
bool tzinfo_last_ok(void);
uint32_t tzinfo_updated_utc(void); // last successful lookup, 0 if none
uint32_t tzinfo_refresh_utc(void); // next lookup due, 0 if unknown

// Local civil time now as the PIC shows it (STAT-UI offsets), else by the
// schedule held, else UTC. False only if UTC itself is unknown.
bool tzinfo_local_now(uint32_t *local_seconds);

// One line, or everything (status -v).
void tzinfo_print(Stream *output, bool verbose);

#endif // TZINFO_H

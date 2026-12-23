/*
 * GNSS assistance from smol_assist (remote), on top of the PIC's own aiding
 * with its time and recorded position (local, the PIC's setting).
 *
 * The PIC tells the ESP what the receiver is (GNSS-RECEIVER) and what it
 * holds (GNSS-ORBITS, from NAV-ORB). With remote on, while GNSS-ORBITS says
 * CURRENT (identified, no fix, its time aid accepted, ACK-aiding on), its
 * time trusted and nothing busy:
 *
 *   1. a quiet NAV-ORB poll first if GNSS-ORBITS is over a minute old;
 *   2. the orbit data fetched (network task, content=ubx, the family's
 *      systems, the position: the PIC's record, else tzinfo's location,
 *      else none and every satellite), unless a set fetched earlier is
 *      still before its expires and has not been used;
 *   3. the difference sent, one CMD-ASSIST at a time (assist_session.h);
 *   4. still no fix 30 s after a session whose position was tzinfo's: one
 *      more fetch without a position, and its difference (the satellites
 *      in view may not be the ones tzinfo's position gave);
 *   5. while there is still no fix, a new set after expires, at most once
 *      an hour after a failure and every ASSIST_FETCH_GAP_S otherwise.
 *
 * Remote with local off does nothing: the receiver needs the time first,
 * which local sends. `assist` says so rather than turning local on.
 *
 * The position hint (CMD-POSITION-HINT): with remote on, once per receiver
 * start, for a receiver with no recorded position and no fix, tzinfo's
 * location with accuracy 2 x radius_m + 25 km. A pinned zone has none.
 *
 * The frame store takes each kept frame as its own small allocation (20 to
 * 108 bytes, ~7 KB for 63 frames), as it is read, and gives them back at
 * expires: no large block, which TLS's buffers leave none of during the
 * fetch. While the network task fills it, loop() reads nothing of it.
 */
#ifndef ASSIST_H
#define ASSIST_H

#include <Arduino.h>
#include <stdint.h>

#define ASSIST_FETCH_GAP_S     300U  // between automatic fetches (the server: 12 an hour)
#define ASSIST_FAILURE_WAIT_S  3600U // after a failed fetch (the API's obligation)
#define ASSIST_REFETCH_AFTER_S 30U   // no fix this long after a session: step 4
#define ASSIST_THIN_WAIT_S     900U  // after a thin set (expires = generated)
#define ASSIST_SET_MAX_AGE_S   3600U // an unsent set past expires: the service's horizon
#define ASSIST_ORBITS_OLD_S    60U   // GNSS-ORBITS older: a quiet poll first
#define ASSIST_HINT_MARGIN_M   25000U

void assist_init(Stream *output);
void assist_service(bool network_up);

void assist_set_remote(bool on);
void assist_set_server(const char *server);
void assist_set_path(const char *path);
// The set held, the back-offs, the refetch and the hint forgotten, as at a
// start: for testing.
void assist_remote_forget(Stream *output);
// Fetch (if the set held is used or old) and send now, whatever was sent
// before: for testing. False, with why printed, if it cannot start.
bool assist_remote_now(Stream *output);

// assist / assist -v.
void assist_print(Stream *output, bool verbose);
// Per system: what the receiver holds, what the ESP holds usable, and what
// would be sent. Without a NAV-ORB in the last ASSIST_ORBITS_OLD_S (the PIC
// polls by itself only without a fix), a quiet poll is asked for and the
// table printed on every console when it answers.
void assist_print_orb(Stream *output);

#endif // ASSIST_H

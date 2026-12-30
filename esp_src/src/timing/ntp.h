/*
 * NTP time on the ESP: polls up to NTP_SERVERS servers (ntp_client), one at
 * a time, chooses the one to follow (ntp_select), disciplines the clock
 * model (esp_clock) by it alone, and, given a pin, drives the ESP PPS
 * (pps_output), saying what the clock was at each edge (ntp_take_edge).
 *
 * Each server is its own client: it is resolved once and its addresses
 * kept (the first record lwIP returns for each family, preferred family
 * first, the other if the first never answers), again only after two failed
 * polls, on network return, or weekly (resolve_if_needed in ntp.cpp), and
 * keeps its own reach, up to 48 samples with a weighted line through the
 * latest of them (lib/smol_time_line.h) and its own poll interval, so each path
 * is judged on its own. They start again when
 * the server's address changes, or a sample is off its line by more than a
 * step. Two servers may resolve to the same address. The first good sample
 * of all sets the clock; after that, after every poll, each server's line
 * is run on to now, the servers whose offsets agree within their root
 * distances are found, the closest of those followed, and those that agree
 * closely enough combined (ntp_select.h): the clock is steered to the
 * combined offset at the combined frequency. Changing server restarts the
 * clock's own sample window (esp_clock_new_reference), which its
 * uncertainty, and its frequency before any server has a line, come from.
 *
 * The client is a SmolTimeClient (ntp_state.h) that the sketch declares, static or
 * global as it is about 11 KB, and passes to every call:
 *
 *   static SmolTimeClient client;
 *   ntp_init(&client, &config);        // setup()
 *   ntp_service(&client, network_up);  // loop()
 *
 * It is configured by ntp_config.h's struct and says how it is in
 * ntp_status.h's: it reads no settings and prints nothing itself.
 *
 * Polling: each server at once when Wi-Fi comes up, then after 64, 128, 128 s while the
 * frequency is being learnt, then adaptively from 128 s up to ntp.interval
 * (lib/smol_time_poll.h), each server at its own interval: it doubles after
 * eight samples in a row that its line predicted, and falls to 128 s after three
 * in a row that it did not (the crystal moving). A failed poll is retried after
 * 60 s, doubling up to the interval.
 *
 * Each correction is slewed in by the clock model (esp_clock.h): gently,
 * over about two polls, so the ESP PPS moves slowly enough to be followed; a
 * large one quickly, the edges meanwhile marked as correcting.
 *
 * Status: synced while an update is no older than 2 x ntp.interval + 5 min.
 * After that the clock coasts on its frequency estimate (holdover) and the
 * uncertainty keeps growing; after 24 h it is said to be free-running. Edges
 * are reported only once the clock has been set.
 */
#ifndef NTP_H
#define NTP_H

#include <stdbool.h>
#include <stdint.h>

#include "ntp_config.h"
#include "ntp_status.h"

struct SmolTimeClient; // ntp_state.h

// What happens in the client, a line of text for each event, no newline:
// "following pool.example (192.0.2.10)". For a log or a console. Called from
// within ntp_service() and the calls below, as it happens, so it should be
// quick, and may ask for the time or a status but not configure. NULL for
// none, as at first. Set it before ntp_init() to miss nothing.
#define NTP_EVENT_TEXT 224 // the longest, with the NUL: longer ones are cut
typedef void (*NtpEventHandler)(const char *text, void *context);
void ntp_set_event_handler(SmolTimeClient *client, NtpEventHandler handler, void *context);
// Starts the client, from nothing if it ran before. False, and nothing started, if
// config is out of range (ntp_config.h), its PPS pin cannot be used, or another
// client has been started: there is one PPS output and one task for the requests.
bool ntp_init(SmolTimeClient *client, const NtpConfig *config);
// A new configuration, in whole: only what differs from the one in force has
// any effect, so it may be called with the same one at any time. A server
// whose name changes starts again. A correction that changes moves the
// samples kept with it, so the lines carry on. The PPS pin and the compensation
// stay as they were at ntp_init(). False, and nothing changed, if out of range.
bool ntp_configure(SmolTimeClient *client, const NtpConfig *config);
void ntp_service(SmolTimeClient *client, bool network_up);
// Poll now (ntp sync, SML_USER_ESP_NTP_SYNC).
void ntp_resync(SmolTimeClient *client);

bool ntp_is_valid(const SmolTimeClient *client);  // the clock has been set
bool ntp_is_synced(const SmolTimeClient *client); // ... and recently updated
// The servers steering the clock (those combined), bit n for server
// n (0 DHCP's, 1 to 4 those set). 0 if none.
uint8_t ntp_servers_in_use(const SmolTimeClient *client);
// UTC now, whole seconds, if the clock is set.
bool ntp_utc_now(const SmolTimeClient *client, uint32_t *utc_seconds);
// UTC at a local time (esp_timer microseconds), if the clock is set.
bool ntp_utc_at(const SmolTimeClient *client, int64_t local_us, int64_t *utc_us);

// Each ESP PPS edge once, with the clock as it was then: true if there has been
// one since the last call. Never without a PPS pin.
bool ntp_take_edge(SmolTimeClient *client, NtpEdge *edge);
// Changes to the clock's reference since start (NtpStatus reference_changes).
uint32_t ntp_reference_changes(const SmolTimeClient *client);

// The usable servers have no majority (ntp_select.h): the clock follows
// one the others do not vouch for.
bool ntp_servers_disagree(const SmolTimeClient *client);
// A group of the other servers sits away from the one followed (ntp_split()).
bool ntp_servers_split(const SmolTimeClient *client);

// The clock and the servers together, now.
void ntp_status(const SmolTimeClient *client, NtpStatus *status);
// One server's, 0 DHCP's, 1 to NTP_SERVERS those set. False if it is not
// configured.
bool ntp_server_status(const SmolTimeClient *client, int server, NtpServerStatus *status);

#endif // NTP_H

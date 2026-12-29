/*
 * NTP time on the ESP: polls up to NTP_SERVERS servers (ntp_client), one at
 * a time, chooses the one to follow (ntp_select), disciplines the clock
 * model (esp_clock) by it alone, drives the ESP PPS (pps) and builds
 * SML-TIME-NTP for each PPS edge. The PIC sees one NTP source: this clock.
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
 * It is configured by ntp_config.h's struct, and reads no settings itself.
 *
 * Polling: each server at once when Wi-Fi comes up, then after 64, 128, 128 s while the
 * frequency is being learnt, then adaptively from 128 s up to ntp.interval
 * (lib/smol_time_poll.h), each server at its own interval: it doubles after
 * eight samples in a row that its line predicted, and falls to 128 s after three
 * in a row that it did not (the crystal moving). A failed poll is retried after
 * 60 s, doubling up to the interval.
 *
 * Each correction is slewed in by the clock model (esp_clock.h): gently,
 * over about two polls, so the ESP PPS moves slowly enough for the PIC to
 * follow; a large one quickly, with SML_NTP_CORRECTING set in TIME-NTP.
 *
 * Status: synced while an update is no older than 2 x ntp.interval + 5 min.
 * After that the clock coasts on its frequency estimate (source ESP,
 * HOLDOVER) and the uncertainty keeps growing; after 24 h it is reported as
 * FREE_RUNNING. TIME-NTP is only built once the clock has been set.
 */
#ifndef NTP_H
#define NTP_H

#include <Arduino.h>
#include <stdint.h>

extern "C"
{
#include "../pic/sml/sml.h"
}
#include "ntp_config.h"

// Starts the client. False, and nothing started, if config is out of range
// (ntp_config.h).
bool ntp_init(const NtpConfig *config);
// A new configuration, in whole: only what differs from the one in force has
// any effect, so it may be called with the same one at any time. A server
// whose name changes starts again. A correction that changes moves the
// samples kept with it, so the lines carry on. False, and nothing changed, if
// out of range.
bool ntp_configure(const NtpConfig *config);
void ntp_service(bool network_up);
// Poll now (ntp sync, SML_USER_ESP_NTP_SYNC).
void ntp_resync(void);

bool ntp_is_valid(void);  // the clock has been set
bool ntp_is_synced(void); // ... and recently updated
// The board's temperature (the PIC's BME280, STAT-ENV), 0.01 C, as it
// arrives: for the ESP crystal's temperature compensation (temp_comp.h).
void ntp_board_temperature(int32_t centic);
// A new coefficient learnt from it since the last call: true, with it and the
// estimates behind it, to keep for the next start's configuration.
bool ntp_take_learnt(int32_t *ppb_per_c, int32_t *estimates);
// The servers steering the clock (those combined), bit n for server
// n (0 DHCP's, 1 to 4 those set). 0 if none.
uint8_t ntp_servers_in_use(void);
// UTC now, whole seconds, if the clock is set.
bool ntp_utc_now(uint32_t *utc_seconds);
// UTC at a local time (esp_timer microseconds), if the clock is set.
bool ntp_utc_at(int64_t local_us, int64_t *utc_us);

// After each ESP PPS edge: the TIME-NTP labelling it. True once per edge.
bool ntp_take_report(SML_TIME_NTP_PAYLOAD *payload);
// ntp pic on|off: TIME-NTP (and TIME-ESP) sent to the PIC, or not, so the
// PIC loses NTP while the ESP keeps it: a holdover test, measured as the
// PIC's epoch against the ESP's NTP time (pic_report_epoch_vs_ntp). Not
// saved; on at every start. Off, ntp_take_report() still takes each report
// but returns false.
void ntp_set_pic_report(bool send);
bool ntp_pic_report(void);
// The TIME-ESP built with it (sent after it): what the clock follows, how
// often that has changed, and the crystal (sml_proto.h).
void ntp_esp_report(SML_TIME_ESP_PAYLOAD *payload);
// Changes to the clock's reference since start (TIME-ESP reference_changes).
uint32_t ntp_reference_changes(void);

// The usable servers have no majority (ntp_select.h): the clock follows
// one the others do not vouch for.
bool ntp_servers_disagree(void);
// A group of the other servers sits away from the one followed (ntp_split()).
bool ntp_servers_split(void);

// Two lines for the status, or everything (ntp -v).
void ntp_print(Stream *output, bool verbose);
// Every server, as chronyc sources; verbose adds ntp_print_stats.
void ntp_print_sources(Stream *output, bool verbose);
// Each server's fitted line.
void ntp_print_stats(Stream *output);
// The server followed and the clock, as chronyc tracking.
void ntp_print_tracking(Stream *output);

#endif // NTP_H

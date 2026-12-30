/*
 * The NTP client's state (smol_time_client.h), a struct so that the sketch declares
 * it and decides where its 11 KB live. All of it is the client's own: read it
 * through smol_time_client_status() and the other calls, and change it through
 * smol_time_client_configure(). Only where it is declared needs this header;
 * smol_time_client.h does for the calls.
 */
#ifndef SMOL_TIME_CLIENT_STATE_H
#define SMOL_TIME_CLIENT_STATE_H

#include <Arduino.h>
#include <stdbool.h>
#include <stdint.h>

#include "smol_time_clock.h"
#include "core/smol_time_combine.h"
#include "core/smol_time_line.h"
#include "core/smol_time_poll.h"
#include "smol_time_client.h"
#include "smol_time_network.h"
#include "smol_time_request.h"
#include "smol_time_packet.h"
#include "smol_time_select.h"

// Server 0 is the one DHCP offers (SmolTimeConfig dhcp), 1 to SMOL_TIME_SERVERS those set.
#define SMOL_TIME_SLOTS (SMOL_TIME_SERVERS + 1)

typedef struct
{
    char host[SMOL_TIME_HOST_SIZE]; // as configured when last reset
    bool configured;
    int64_t next_poll_us;
    bool due;    // poll as soon as the link allows (start, link up, resync)
    bool resync; // a poll asked for (smol_time_client_resync), not yet started
    uint32_t retry_s;
    uint32_t learn_step; // 64, 128, 256 s polls done
    uint8_t reach;       // a bit per poll, the latest lowest: 1 = good
    // The name's addresses, preferred family first, and the one in use: a
    // poll with no reply at all goes on to the next at once. Resolved once
    // and kept (see lookup_wanted), so a pool or anycast name keeps its
    // address, and its statistics, from poll to poll.
    IPAddress targets[SMOL_TIME_ADDRESSES];
    int target_count;
    int target;
    int64_t resolved_us;   // when, 0 = never
    uint8_t failures;      // polls in a row with no good sample
    bool resolve;          // resolve again before the next poll
    uint32_t resolves;
    char address[SMOL_TIME_ADDRESS_SIZE];       // the address last polled
    char stats_address[SMOL_TIME_ADDRESS_SIZE]; // the address its line is of, "" with no samples
    SmolTimeClockSample sample;                 // the latest good one
    uint32_t count;        // good samples since reset
    uint32_t restarts;     // its statistics started again: another address, or a jump
    int64_t measured_us;      // the latest sample against the clock when it came
    int64_t applied_local_us; // the latest sample given to the clock, if any
    SmolTimePollResult last;  // the latest poll, good or bad
    bool have_last;
    // From the latest selection: its line's offset now against the clock,
    // its root distance and the samples' spread about the line.
    int64_t offset_us;
    int64_t distance_us;
    int64_t jitter_us;
    SmolTimeVerdict verdict;
    uint32_t polls;
    uint32_t good_polls;
    uint32_t fallbacks;
    uint32_t dns_failures;
    // 1 + the server it is the same as (a lower number): not selected or
    // counted, and not polled (but for a same-host check). 0 = none.
    uint8_t same_as;
    uint8_t same_how; // SameHow
    // Its identity (smol_time_packet.h) at the latest good poll, first and last
    // reply, and what is known of it being another's host: twin, 1 + the
    // lower-numbered server matched; matches at different reference times.
    SmolTimeIdentity id_first;
    SmolTimeIdentity id_last;
    int64_t identity_us; // when that poll was handled
    uint8_t twin;
    uint8_t twin_matches;
    uint64_t twin_reference;
    IPAddress aside_at;     // set aside as SAME_HOST: the address that matched
    int64_t check_after_us; // ... its next check once this has passed
    uint8_t check_misses;   // checks in a row that did not match
    uint32_t checks;
    SmolTimePoll poll;    // its poll interval
    uint32_t line_span_s; // the least span its line was last given
    // Kiss-o'-death: the shortest interval it has asked for (RATE, 0 none), and
    // whether it has refused (DENY, RSTR); counts of each code.
    uint32_t rate_min_s;
    uint8_t good_since_rate;
    bool refused;
    char refused_code[5];
    uint32_t kisses_rate;
    uint32_t kisses_refused;
    uint32_t kisses_other;
} SmolTimeSource;

typedef struct SmolTimeClient
{
    // Survive smol_time_client_init(), which clears the rest: they may be set before it.
    SmolTimeEventHandler event_handler = NULL;
    void *event_context = NULL;
    bool started = false; // smol_time_client_init() took its configuration
    // As last configured (smol_time_client_configure()), its names in config_hosts.
    SmolTimeConfig config;
    char config_hosts[SMOL_TIME_SERVERS][SMOL_TIME_HOST_SIZE];
    const SmolTimeCompensation *compensation; // as at smol_time_client_init(), NULL for none
    const SmolTimeNetwork *network;           // the same, the built-in if none was given
    SmolTimeClock clock;                      // UTC by the local timer
    // Each server's samples and fitted line, apart from the rest: they are
    // large, and SmolTimeSource is reset by assignment.
    SmolTimeLine lines[SMOL_TIME_SLOTS];
    SmolTimeSource servers[SMOL_TIME_SLOTS];
    int peer;    // the server the clock follows, -1 if none
    int polling; // the server with a poll in flight, -1 if none
    // The server whose name the client task is looking up (-1 if none),
    // and the name, to tell its result from a setting changed meanwhile.
    int resolving;
    char resolving_host[SMOL_TIME_HOST_SIZE];
    int fed_by;  // the server whose samples the frequency window holds: -1 none
                 // yet, FED_BY_OTHER one since changed
    SmolTimeSelection selection;
    uint32_t combined_updates; // clock updates from more than one server
    SmolTimeCombine combine;    // which servers were combined last, for its hysteresis
    uint8_t combined_mask;        // the servers combined last, reported on change
    bool disagree;           // reported: the usable servers have no majority
    bool split;              // reported: a group of the others away from the followed side
    uint8_t split_run;       // selections in a row with a split (to set) or without (to clear)
    int split_count;         // the latest split's group, and its gap
    int64_t split_gap_us;
    uint32_t max_interval_s; // the longest poll interval, as configured
    uint32_t longest_s;      // the longest now: that, or less while short polls are asked for
    // The longest poll the compensation wanted at the last pass, 0 for no
    // wish, and why.
    uint32_t short_polls_s;
    const char *short_polls_reason;
    bool edge_ready; // edge is new since it was last taken
    SmolTimeEdge edge; // the latest ESP PPS edge
    // The clock's reference: changes since start (another server followed,
    // its address or line, the combined set, a step, a setting), the
    // latest's cause and UTC.
    uint32_t reference_changes;
    SmolTimeChange change_cause;
    uint32_t reference_changed_utc;
    uint32_t steps_seen;
    uint32_t edges;
    bool polled_on_link; // a poll has been started since the network came up
    bool network_was_up;
    uint32_t network_up_ms; // when it came up
} SmolTimeClient;

#endif // SMOL_TIME_CLIENT_STATE_H

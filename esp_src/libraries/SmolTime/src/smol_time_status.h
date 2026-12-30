/*
 * What the NTP client (smol_time_client.h) says of itself, as plain structs: the
 * clock and the servers together (smol_time_client_status()), one server
 * (smol_time_client_source_status()), and each ESP PPS edge
 * (smol_time_client_take_edge()). Showing them, or sending them on, is the caller's.
 *
 * Copies, taken when asked for: nothing in them changes afterwards.
 */
#ifndef SMOL_TIME_STATUS_H
#define SMOL_TIME_STATUS_H

#include <stdbool.h>
#include <stdint.h>

#include "smol_time_clock.h"
#include "smol_time_config.h"
#include "smol_time_select.h"

// The cause of a change to the clock's reference.
typedef enum
{
    SMOL_TIME_CHANGE_NONE = 0, // none since the start
    SMOL_TIME_CHANGE_FOLLOWED, // another server followed
    SMOL_TIME_CHANGE_ADDRESS,  // the followed server's address (its name looked up again)
    SMOL_TIME_CHANGE_RESTART,  // the followed server's line started again (its time jumped)
    SMOL_TIME_CHANGE_COMBINED, // the set of servers combined
    SMOL_TIME_CHANGE_STEP,     // the clock stepped
    SMOL_TIME_CHANGE_SETTING,  // the asymmetry, or a server's offset
} SmolTimeChange;

typedef struct
{
    // The clock now
    bool valid;  // it has been set
    bool synced; // ... and recently updated
    uint32_t utc_seconds;
    uint32_t uncertainty_ns; // UINT32_MAX: not bounded within 4.29 s
    uint32_t update_age_s;
    SmolTimeClockStatus clock; // its model (smol_time_clock.h)
    int64_t drift_ppb;    // allowed for since the latest sample
    // The servers
    int followed; // -1 if none
    int servers;  // configured
    int falsetickers;
    int unusable;
    bool disagree;              // no majority: following one the others do not vouch for
    bool split;                 // a group of the others away from the followed side
    int split_count;            // ... how many
    int64_t split_gap_us;       // ... and how far
    int combined;               // servers steering the clock, 0 with none followed
    bool followed_combined;     // the followed one is among them
    int64_t combined_offset_us; // their view of the clock's error
    int64_t followed_offset_us; // ... and the followed one's alone
    uint32_t combined_updates;  // clock updates from more than one server
    // Polling
    uint32_t interval_s;            // the followed server's; with none, the longest
    uint32_t max_interval_s;        // as configured
    uint32_t short_polls_s;         // the longest while short polls are wanted, 0 if not
    const char *short_polls_reason; // ... why, "" if not
    uint32_t polls;
    uint32_t good_polls;
    uint32_t exchanges;
    uint32_t timeouts;
    // The clock's reference
    uint32_t reference_changes;     // since the start
    SmolTimeChange change;          // the latest's cause
    uint32_t reference_changed_utc; // ... and when, 0 if the clock was not set
    // The corrections in force
    int32_t asymmetry_us;
    int32_t offset_us[SMOL_TIME_SERVERS + 1]; // by server number, 0 DHCP's
    // The ESP PPS
    uint32_t edges;
    int32_t last_edge_phase_ns; // the latest edge less its whole second
} SmolTimeStatus;

#define SMOL_TIME_ADDRESS_SIZE 48

typedef struct
{
    bool configured; // if not, nothing else is filled in
    char host[SMOL_TIME_HOST_SIZE];
    char address[SMOL_TIME_ADDRESS_SIZE]; // the one last polled, "" if none yet
    SmolTimeVerdict verdict;
    bool combined;
    uint32_t interval_s; // its poll interval now
    uint8_t reach;       // a bit for each of the last eight polls, the latest lowest: 1 = good
    // The latest good sample, if there is one
    bool have_sample;
    uint8_t stratum;
    uint32_t sample_age_s;
    int64_t offset_us;   // against the clock when it came
    int64_t distance_us; // its root distance at the latest selection
    int64_t delay_us;
    int64_t jitter_us; // the typical error of one fast exchange
    // Its line, once it has one
    bool have_line;
    int line_samples;
    int64_t line_span_us;
    double line_frequency_ppb; // + = local slow
    double line_bound_ppb;
    int64_t line_offset_us; // the line now against the clock
    // Since it was configured
    uint32_t polls;
    uint32_t good_polls;
    uint32_t fallbacks; // to the other address family
    uint32_t resolves;
    uint32_t dns_failures;
    uint32_t restarts; // its samples started again: another address, or a jump
    // Kiss-o'-death
    uint32_t kisses_rate;
    uint32_t kisses_refused; // DENY, RSTR
    uint32_t kisses_other;
    uint32_t rate_min_s; // the least it has asked for between polls, 0 if nothing
    bool refused;        // not polled
    char refused_code[5];
    // Not used, being the same as a lower-numbered server
    int same_as;    // -1 if not
    bool same_host; // ... the same host at another address: checked now and then
    uint32_t checks;
    uint8_t check_misses; // in a row that did not match
    uint32_t next_check_s;
    int twin; // its replies have matched this one's, not yet set aside; -1 if none
    uint8_t twin_matches;
    // The latest poll, if it failed
    const char *failure;  // why, NULL if it did not
    char failure_kiss[5]; // ... with this kiss code, "" if none
} SmolTimeSourceStatus;

// How well the clock was held at an edge.
typedef enum
{
    SMOL_TIME_LOCK_ACQUIRING, // synced, the followed server's line not settled
    SMOL_TIME_LOCK_LOCKED,
    SMOL_TIME_LOCK_HOLDOVER,     // no update for a while: on its frequency estimate
    SMOL_TIME_LOCK_FREE_RUNNING, // ... for a day
} SmolTimeLock;

// An ESP PPS edge, and the clock as it was then.
typedef struct
{
    uint32_t sequence;
    uint32_t utc_seconds;    // the second it marks
    int32_t phase_ns;        // when it happened less that second
    uint32_t uncertainty_ns; // UINT32_MAX: not bounded within 4.29 s
    bool correcting;         // a step or fast slew is moving it
    bool synced;
    SmolTimeLock lock;
    // The latest update
    bool updated;
    uint32_t last_update_utc;
    int64_t update_age_us;
    int64_t round_trip_us;
    int64_t last_offset_us;
    uint32_t interval_s; // the followed server's poll interval
    // The crystal, + = local slow: the model's estimate, and what the
    // compensation adds to it
    bool frequency_known;
    int32_t frequency_ppb;
    int64_t compensation_ppb;
    // The servers, bit n for server n
    int followed; // -1 if none
    uint8_t combined;
    uint8_t usable;
    bool disagree;
    bool split;
    uint32_t reference_changes;
    SmolTimeChange change;
    uint32_t reference_changed_utc;
} SmolTimeEdge;

// A server as named, and the address it was polled at unless that is its name:
// "pool.example (192.0.2.10)", "192.0.2.10". Returns text.
#define SMOL_TIME_SOURCE_TEXT (SMOL_TIME_HOST_SIZE + 52)
const char *smol_time_source_text(const char *host, const char *address,
                                  char text[SMOL_TIME_SOURCE_TEXT]);

#endif // SMOL_TIME_STATUS_H

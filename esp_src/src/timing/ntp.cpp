#include "ntp.h"

#include <stdarg.h>

#include <Network.h>
#include <esp_timer.h>
#include <math.h>
#include <strings.h>
#include <sys/time.h>

#include "../net/dhcp_ntp.h"
#include "../net/net_connect.h"
#include "../util/time_text.h"
#include "esp_clock.h"
#include "lib/smol_time_combine.h"
#include "lib/smol_time_line.h"
#include "lib/smol_time_poll.h"
#include "ntp_client.h"
#include "ntp_select.h"
#include "pps_output.h"

#define LEARN_FIRST_S     64U
#define POLL_MIN_S        128U // each server's interval adapts from here to ntp.interval
#define RETRY_FIRST_S     60U
// Kiss-o'-death (RFC 5905 7.4): RATE makes twice that server's interval the
// shortest it is polled at, up to a day, halved again after every
// RATE_EASE_POLLS good polls; DENY and RSTR stop
// polling it until its setting changes, the network comes back, ntp sync,
// or a week (NTP_REFRESH_S) has passed.
#define RATE_MAX_S        86400U
#define RATE_EASE_POLLS   8U
// Server 0 is the one DHCP offers (ntp.dhcp), 1 to NTP_SERVERS those set.
#define NTP_SLOTS  (NTP_SERVERS + 1)
#define DHCP_SLOT  0
#define DHCP_HOST  "dhcp"
#define NTP_RESOLVE_FAILURES 2U     // failed polls in a row before resolving again
#define NTP_REFRESH_S        604800U // and once a week
#define NTP_SPLIT_SELECTIONS 3U      // selections in a row to report a split, or its end
#define SYNC_SLACK_S      300U
#define FREE_RUN_AFTER_S  86400U
// The first poll on a link waits this long at most for SLAAC's global IPv6
// address, which follows IPv4 by a few seconds: started on IPv4, the
// frequency would be learnt on one path and continued on another.
#define IPV6_WAIT_MS 15000U
// With the crystal's temperature compensated it moves little in this time, so
// no shorter line is used: a path shifted for a few polls would tilt it. Seen on
// the LAN 2026-11-22 (200 us for 5 minutes at 128 s polls), the clock ringing
// 600 us peak to peak for 20 minutes after. Uncompensated the crystal moves more
// than such a line could follow, so none is asked for then.
#define COMPENSATED_SPAN_S 1800U

static_assert(NTP_SLOTS <= SMOL_TIME_COMBINE_SLOTS && NTP_SLOTS <= NTP_SELECT_MAX,
              "a slot for each server");

#define FED_BY_OTHER (-2)
// A server is usable while one of its last three polls was good ...
#define REACH_RECENT 0x07U
// The same host at two addresses (same_host_check): taken for one after
// SAME_HOST_MATCHES matches at different reference times; then checked once
// every SAME_HOST_CHECK_S, and polled again after SAME_HOST_MISSES checks in
// a row that do not match.
#define SAME_HOST_MATCHES 2U
#define SAME_HOST_CHECK_S 21600U
#define SAME_HOST_MISSES  3U
// A check counts only against the kept server's identity from this recently
// (it is normally polled just before): one started by a resync, or the
// network coming back, waits for the kept server's next poll instead.
#define SAME_HOST_FRESH_S 120U

typedef enum
{
    SAME_ADDRESS, // polled at an address a lower-numbered server is polled at
    SAME_HOST,    // another address, but its replies are that server's host's
} SameHow;

typedef struct
{
    char host[NTP_HOST_SIZE]; // as configured when last reset
    bool configured;
    int64_t next_poll_us;
    bool due;    // poll as soon as the link allows (start, link up, resync)
    bool resync; // a poll asked for (ntp_resync), not yet started
    uint32_t retry_s;
    uint32_t learn_step; // 64, 128, 256 s polls done
    uint8_t reach;       // a bit per poll, the latest lowest: 1 = good
    // The name's addresses, preferred family first, and the one in use: a
    // poll with no reply at all goes on to the next at once. Resolved once
    // and kept (see lookup_wanted), so a pool or anycast name keeps its
    // address, and its statistics, from poll to poll.
    IPAddress targets[NET_ADDRESSES];
    int target_count;
    int target;
    int64_t resolved_us;   // when, 0 = never
    uint8_t failures;      // polls in a row with no good sample
    bool resolve;          // resolve again before the next poll
    uint32_t resolves;
    char address[NTP_ADDRESS_SIZE]; // the address last polled
    char stats_address[48]; // the address its line is of, "" with no samples
    EspClockSample sample; // the latest good one
    uint32_t count;        // good samples since reset
    uint32_t restarts;     // its statistics started again: another address, or a jump
    int64_t measured_us;      // the latest sample against the clock when it came
    int64_t applied_local_us; // the latest sample given to the clock, if any
    NtpPollResult last;       // the latest poll, good or bad
    bool have_last;
    // From the latest selection: its line's offset now against the clock,
    // its root distance and the samples' spread about the line.
    int64_t offset_us;
    int64_t distance_us;
    int64_t jitter_us;
    NtpVerdict verdict;
    uint32_t polls;
    uint32_t good_polls;
    uint32_t fallbacks;
    uint32_t dns_failures;
    // 1 + the server it is the same as (a lower number): not selected or
    // counted, and not polled (but for a same-host check). 0 = none.
    uint8_t same_as;
    uint8_t same_how; // SameHow
    // Its identity (ntp_packet.h) at the latest good poll, first and last
    // reply, and what is known of it being another's host: twin, 1 + the
    // lower-numbered server matched; matches at different reference times.
    NtpIdentity id_first;
    NtpIdentity id_last;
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
} NtpServer;

typedef struct
{
    bool started; // ntp_init() took its configuration
    NtpServer servers[NTP_SLOTS];
    int peer;    // the server the clock follows, -1 if none
    int polling; // the server with a poll in flight, -1 if none
    // The server whose name the client task is looking up (-1 if none),
    // and the name, to tell its result from a setting changed meanwhile.
    int resolving;
    char resolving_host[NTP_HOST_SIZE];
    int fed_by;  // the server whose samples the frequency window holds: -1 none
                 // yet, FED_BY_OTHER one since changed
    NtpSelection selection;
    uint32_t combined_updates; // clock updates from more than one server
    SmolTimeCombine combine;    // which servers were combined last, for its hysteresis
    uint8_t combined_mask;        // the servers combined last, reported on change
    bool disagree;           // reported: the usable servers have no majority
    bool split;              // reported: a group of the others away from the followed side
    uint8_t split_run;       // selections in a row with a split (to set) or without (to clear)
    int split_count;         // the latest split's group, and its gap
    int64_t split_gap_us;
    uint32_t max_interval_s; // ntp.interval: the longest poll interval
    uint32_t longest_s;      // the longest now: that, or less while short polls are asked for
    // The longest poll the compensation wanted at the last pass, 0 for no
    // wish, and why.
    uint32_t short_polls_s;
    const char *short_polls_reason;
    bool edge_ready; // edge is new since it was last taken
    NtpEdge edge;    // the latest ESP PPS edge
    // The clock's reference: changes since start (another server followed,
    // its address or line, the combined set, a step, a setting), the
    // latest's cause and UTC.
    uint32_t reference_changes;
    NtpChange change_cause;
    uint32_t reference_changed_utc;
    uint32_t steps_seen;
    uint32_t edges;
    bool polled_on_link; // a poll has been started since the network came up
    bool network_was_up;
    uint32_t network_up_ms; // when it came up
} Ntp;

static Ntp ntp;
static NtpEventHandler event_handler;
static void *event_context;
// As last configured (ntp_configure), its names in config_hosts.
static NtpConfig config;
static char config_hosts[NTP_SERVERS][NTP_HOST_SIZE];
static const NtpCompensation *compensation; // as at ntp_init(), NULL for none
// Each server's samples and fitted line (lib/smol_time_line.h), apart from the
// rest: they are large, and NtpServer is reset by assignment.
static SmolTimeLine server_lines[NTP_SLOTS];

static void set_aside(int index, int other, SameHow how);
static void release_twins_of(int index, const char *why);

static int64_t now_us(void);

// The clock's reference changed: what measures by it (the clock's PIC) leaves
// the minutes after out.
static void note_reference(NtpChange cause)
{
    ntp.reference_changes++;
    ntp.change_cause = cause;
    ntp.reference_changed_utc =
        esp_clock_is_valid() ? (uint32_t)(esp_clock_utc_us(now_us()) / 1000000) : 0U;
}


static int64_t now_us(void)
{
    return esp_timer_get_time();
}


// What a slot is set to: "dhcp" for server 0 unless disabled, else server
// index's name ("" if none).
static const char *slot_host(int index)
{
    if (index == DHCP_SLOT)
    {
        return config.dhcp != NTP_DHCP_DISABLED ? DHCP_HOST : "";
    }
    return config.server[index - 1];
}


// A server's samples forgotten: its line and its poll interval start again.
static void reset_line(int index)
{
    smol_time_line_reset(&server_lines[index]);
    smol_time_poll_reset(&ntp.servers[index].poll, POLL_MIN_S, ntp.longest_s);
    smol_time_combine_forget(&ntp.combine, index);
    ntp.servers[index].stats_address[0] = '\0';
    ntp.servers[index].line_span_s = 0;
}


static void reset_server(int index)
{
    NtpServer *server = &ntp.servers[index];

    *server = NtpServer(); // zeroed, with IPAddress constructed
    snprintf(server->host, sizeof(server->host), "%s", slot_host(index));
    server->configured = server->host[0] != '\0';
    server->due = true;
    server->retry_s = RETRY_FIRST_S;
    server->verdict = server->configured ? NTP_VERDICT_UNUSABLE : NTP_VERDICT_NONE;
    reset_line(index);
    if (ntp.peer == index)
    {
        ntp.peer = -1;
    }
    if (ntp.fed_by == index)
    {
        ntp.fed_by = FED_BY_OTHER;
    }
    release_twins_of(index, "it has changed");
}


static bool config_ok(const NtpConfig *wanted)
{
    for (int index = 0; index < NTP_SERVERS; index++)
    {
        if (wanted->server[index] != NULL && strlen(wanted->server[index]) >= NTP_HOST_SIZE)
        {
            return false;
        }
    }
    for (int server = 0; server < NTP_SLOTS; server++)
    {
        if (wanted->offset_us[server] < -NTP_OFFSET_MAX_US ||
            wanted->offset_us[server] > NTP_OFFSET_MAX_US)
        {
            return false;
        }
    }
    return wanted->interval_s >= NTP_INTERVAL_MIN && wanted->interval_s <= NTP_INTERVAL_MAX &&
           wanted->asymmetry_us >= -NTP_ASYMMETRY_MAX_US &&
           wanted->asymmetry_us <= NTP_ASYMMETRY_MAX_US;
}


static bool compensation_ok(const NtpCompensation *wanted)
{
    return wanted == NULL ||
           (wanted->correction_us != NULL && wanted->rate_ppb != NULL && wanted->active != NULL);
}


// wanted taken on as config, its names copied.
static void keep_config(const NtpConfig *wanted)
{
    config = *wanted;
    for (int index = 0; index < NTP_SERVERS; index++)
    {
        snprintf(config_hosts[index], NTP_HOST_SIZE, "%s",
                 wanted->server[index] != NULL ? wanted->server[index] : "");
        config.server[index] = config_hosts[index];
    }
}


void ntp_set_event_handler(NtpEventHandler handler, void *context)
{
    event_handler = handler;
    event_context = context;
}


bool ntp_init(const NtpConfig *wanted)
{
    if (!config_ok(wanted))
    {
        return false;
    }
    if (!compensation_ok(wanted->compensation) ||
        (wanted->pps_pin >= 0 && !pps_output_init(wanted->pps_pin)))
    {
        return false;
    }
    keep_config(wanted);
    compensation = wanted->compensation;
    esp_clock_init();
    esp_clock_set_compensation(compensation);
    ntp_client_init();
    ntp.peer = -1;
    ntp.polling = -1;
    ntp.resolving = -1;
    ntp.fed_by = -1;
    ntp.max_interval_s = config.interval_s;
    ntp.longest_s = ntp.max_interval_s;
    ntp.short_polls_s = 0;
    ntp.short_polls_reason = "";
    smol_time_combine_reset(&ntp.combine);
    for (int index = 0; index < NTP_SLOTS; index++)
    {
        reset_server(index);
    }
    ntp.started = true;
    return true;
}


// A poll of every server now: or, for one being polled, as soon as it ends,
// which would otherwise schedule the next for an interval on.
void ntp_resync(void)
{
    for (int index = 0; index < NTP_SLOTS; index++)
    {
        ntp.servers[index].due = true;
        ntp.servers[index].resync = true;
    }
}


bool ntp_is_valid(void)
{
    return esp_clock_is_valid();
}


static uint32_t update_age_s(void)
{
    int64_t age = now_us() - esp_clock_status()->last_update_local_us;

    return age < 0 ? 0 : (uint32_t)(age / 1000000);
}


// The rest is taken up from config as it is used: the servers' names and the
// interval by check_settings().
bool ntp_configure(const NtpConfig *wanted)
{
    bool moved = false;

    if (!config_ok(wanted))
    {
        return false;
    }
    for (int index = 0; index < NTP_SLOTS; index++)
    {
        int64_t delta = ((int64_t)wanted->asymmetry_us + wanted->offset_us[index]) -
                        ((int64_t)config.asymmetry_us + config.offset_us[index]);

        if (delta != 0)
        {
            smol_time_line_shift(&server_lines[index], delta);
            ntp.servers[index].sample.offset_us += delta;
            moved = true;
        }
    }
    keep_config(wanted);
    if (moved)
    {
        // The clock's own window holds the old samples: start it again. The
        // next update slews the clock by the change.
        esp_clock_new_reference();
        note_reference(NTP_CHANGE_SETTING);
    }
    return true;
}


uint8_t ntp_servers_in_use(void)
{
    return ntp.peer >= 0 ? ntp.combined_mask : 0;
}


bool ntp_is_synced(void)
{
    return esp_clock_is_valid() && update_age_s() <= 2U * ntp.max_interval_s + SYNC_SLACK_S;
}


bool ntp_servers_disagree(void)
{
    return ntp.disagree;
}


bool ntp_servers_split(void)
{
    return ntp.split;
}


bool ntp_utc_at(int64_t local_us, int64_t *utc_us)
{
    if (!esp_clock_is_valid())
    {
        return false;
    }
    *utc_us = esp_clock_utc_us(local_us);
    return true;
}


bool ntp_utc_now(uint32_t *utc_seconds)
{
    int64_t utc;

    if (!ntp_utc_at(now_us(), &utc))
    {
        return false;
    }
    *utc_seconds = (uint32_t)(utc / 1000000);
    return true;
}


// The system clock follows the model, for anything using time() or TLS.
static void set_system_time(void)
{
    int64_t utc = esp_clock_utc_us(now_us());
    struct timeval value;

    value.tv_sec = (time_t)(utc / 1000000);
    value.tv_usec = (suseconds_t)(utc % 1000000);
    settimeofday(&value, NULL);
}


// The longest poll the compensation wants now, s, and why; 0 and "" for no wish.
static uint32_t wanted_poll_s(const char **reason)
{
    const char *why = "";
    uint32_t wanted_s = 0;

    if (compensation != NULL && compensation->longest_poll_s != NULL)
    {
        wanted_s = compensation->longest_poll_s(compensation->context, now_us(), &why);
    }
    *reason = wanted_s != 0 ? why : "";
    return wanted_s;
}


// That within the adaptive range; 0: none.
static uint32_t short_polls_s(uint32_t cap)
{
    if (cap == 0)
    {
        return 0;
    }
    cap = cap < ntp.max_interval_s ? cap : ntp.max_interval_s;
    return cap > POLL_MIN_S ? cap : POLL_MIN_S; // ntp.interval is never less (NTP_INTERVAL_MIN)
}


static uint32_t shortest_poll_s(const NtpServer *server)
{
    return server->rate_min_s > POLL_MIN_S ? server->rate_min_s : POLL_MIN_S;
}


/*
 * This server's interval. Each has its own (lib/smol_time_poll.h), longer while
 * its line predicts its samples well and shorter while it does not, between
 * POLL_MIN_S and ntp.longest_s. The limits as they stand are applied here, as the
 * interval itself follows them only at its next sample. What a server has asked
 * for (RATE) comes before the longest.
 */
static uint32_t server_interval_s(const NtpServer *server)
{
    uint32_t interval_s = smol_time_poll_interval_s(&server->poll);
    uint32_t shortest_s = shortest_poll_s(server);

    interval_s = interval_s < ntp.longest_s ? interval_s : ntp.longest_s;
    return interval_s > shortest_s ? interval_s : shortest_s;
}


// The followed server's; coasting, the longest.
static uint32_t followed_interval_s(void)
{
    return ntp.peer >= 0 ? server_interval_s(&ntp.servers[ntp.peer]) : ntp.longest_s;
}


static uint32_t next_delay_s(NtpServer *server, bool good)
{
    uint32_t delay_s;

    if (!good)
    {
        delay_s = server->retry_s;
        server->retry_s = server->retry_s * 2U < server_interval_s(server) ? server->retry_s * 2U
                                                                           : server_interval_s(server);
        return delay_s;
    }
    server->retry_s = RETRY_FIRST_S;
    if (esp_clock_status()->frequency_samples < 2 && server->learn_step < 3 &&
        server->rate_min_s == 0)
    {
        delay_s = LEARN_FIRST_S << server->learn_step++;
        return delay_s < server_interval_s(server) ? delay_s : server_interval_s(server);
    }
    return server_interval_s(server);
}


static void schedule_next(NtpServer *server, bool good)
{
    uint32_t delay_s = next_delay_s(server, good); // keeps its own count either way

    server->next_poll_us = now_us() + (int64_t)delay_s * 1000000;
    server->due = server->resync;
}


static void start_pps(void)
{
    int64_t utc = esp_clock_utc_us(now_us());
    int64_t next_second = (utc / 1000000 + 1) * 1000000;

    pps_output_start(esp_clock_local_us(next_second), esp_clock_period_adjust_q16());
}


const char *ntp_server_text(const char *host, const char *address, char text[NTP_SERVER_TEXT])
{
    if (address[0] == '\0' || strcasecmp(address, host) == 0)
    {
        snprintf(text, NTP_SERVER_TEXT, "%s", host);
    }
    else
    {
        snprintf(text, NTP_SERVER_TEXT, "%s (%s)", host, address);
    }
    return text;
}


static const char *server_text(const NtpServer *server, char *text)
{
    return ntp_server_text(server->host, server->address, text);
}


static const char *poll_failure(const NtpPollResult *poll)
{
    if (poll->dns_failed)
    {
        return "DNS lookup failed";
    }
    if (poll->last_result == NTP_REPLY_OK)
    {
        return "no reply";
    }
    return ntp_reply_name(poll->last_result);
}


// ---- Samples and selection -----------------------------------------------------

// An event, to whoever asked for them (ntp_set_event_handler).
static void ntp_event(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void ntp_event(const char *format, ...)
{
    char text[NTP_EVENT_TEXT];
    va_list args;

    if (event_handler == NULL)
    {
        return;
    }
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    event_handler(text, event_context);
}


static const EspClockSample *latest(const NtpServer *server)
{
    return &server->sample;
}


// A sample's offset against the clock as it now stands: the server's view
// of our error at the time it was taken.
static int64_t against_clock(const EspClockSample *sample)
{
    return sample->local_us + sample->offset_us - esp_clock_model_utc_us(sample->local_us);
}


// The server's line run on to now, against the clock: its
// view of our error now.
static int64_t line_against_clock(int index, int64_t now)
{
    return now + smol_time_line_offset_at(&server_lines[index], now) - esp_clock_model_utc_us(now);
}


// A line rather than the latest sample alone: three samples.
static bool has_line(int index)
{
    return smol_time_line_samples(&server_lines[index]) > 0;
}


/*
 * How far the truth may be from the server's line at now: at least half the
 * round trip (the path's lopsidedness could be all of it), half the server's root
 * delay and its root dispersion, and more as its samples age
 * (lib/smol_time_line.h).
 */
static int64_t root_distance_us(int index, int64_t now)
{
    int64_t distance = smol_time_line_distance_us(&server_lines[index], now);

    return distance > 0 ? distance : 1;
}


/*
 * What the followed server is chosen by: its root distance, but for a line not
 * yet settled the distance as it was at its latest sample. While samples are few
 * and minutes apart they say little of the crystal's rate, so the distance grows
 * by up to 20 us a second between polls and whichever server was polled last
 * would look closest: at power-on an Internet server 1.3 ms off was once followed
 * over the LAN one for minutes. The distance itself (agreement) is not changed.
 */
static int64_t rank_distance_us(int index, int64_t now)
{
    int64_t latest_us = ntp.servers[index].sample.local_us;

    return root_distance_us(index, smol_time_line_settled(&server_lines[index], now) ? now : latest_us);
}


/*
 * The distance to agree by while the servers disagree: no more than it was at the
 * latest sample. A line whose samples contradict each other (its server's clock
 * was moved) has a distance that grows by 20 us a second, and soon overlaps
 * anything: with two servers 20 ms apart, the one followed moving by 6 ms was
 * taken for agreeing with the other, and the clock went over to that one with only
 * its small bound (test_ntp). Doubt is not agreement: to end a disagreement the
 * servers have to say the same when heard.
 */
static int64_t sure_distance_us(int index, int64_t now)
{
    int64_t at_latest = root_distance_us(index, ntp.servers[index].sample.local_us);
    int64_t distance = root_distance_us(index, now);

    return at_latest < distance ? at_latest : distance;
}


static bool reachable(int index, int64_t now)
{
    const NtpServer *server = &ntp.servers[index];
    // Its own interval may be longer than ntp.interval (RATE).
    uint32_t interval_s = server_interval_s(server);
    int64_t limit_us = (2LL * (interval_s > ntp.max_interval_s ? interval_s : ntp.max_interval_s) +
                        SYNC_SLACK_S) * 1000000;

    return server->configured && server->count != 0 && (server->reach & REACH_RECENT) != 0 &&
           now - latest(server)->local_us <= limit_us;
}


/*
 * A server can be selected once it has a line (three samples): before that its
 * distance is mostly the time since it was polled, so whichever had answered last
 * looked best and the clock hopped between them for the first few minutes. Until
 * any server has a line, the one that set the clock is kept (select_server).
 */
static bool usable(int index, int64_t now)
{
    return reachable(index, now) && has_line(index);
}


/*
 * The server's latest sample to the clock, unless it has had it, with the
 * estimate to steer by: the servers' combined offset now (combine_servers(),
 * each server's line run on to now) and their combined frequency once
 * there is a line. The first sample of all sets the clock by itself.
 */
static void apply(int index)
{
    NtpServer *server = &ntp.servers[index];
    const EspClockSample *sample = latest(server);
    const EspClockStatus *status = esp_clock_status();
    EspClockEstimate estimate;
    EspClockAction action;
    int64_t now = now_us();
    bool estimated = esp_clock_is_valid() && ntp.selection.selected == index;

    if (server->count == 0 || server->applied_local_us == sample->local_us)
    {
        return;
    }
    if (estimated)
    {
        // The combined offset is our error now: UTC - local is that plus
        // the model's.
        estimate.offset_us = ntp.selection.combined_offset_us + esp_clock_model_utc_us(now) - now;
        estimate.frequency_known = ntp.selection.frequency_known;
        estimate.frequency_ppb = (int32_t)llround(ntp.selection.combined_frequency_ppb);
        estimate.skew_ppb = (int32_t)llround(ntp.selection.combined_bound_ppb); // at most 7.4e6
        if (ntp.selection.combined > 1)
        {
            ntp.combined_updates++;
        }
    }
    if (ntp.fed_by != index)
    {
        if (ntp.fed_by != -1)
        {
            esp_clock_new_reference();
        }
        ntp.fed_by = index;
    }
    server->applied_local_us = sample->local_us;
    // A gentle correction is spread over about two polls: the next sample
    // replaces what is left of it.
    action = esp_clock_update(sample, now, (int64_t)followed_interval_s() * 2000000,
                              estimated ? &estimate : NULL);
    set_system_time();
    if (action == ESP_CLOCK_STEPPED)
    {
        char step[TIME_NS_TEXT];
        char name[NTP_SERVER_TEXT];

        if (status->steps == 1)
        {
            // The first: nothing before it to have stepped from.
            ntp_event("clock set from %s", server_text(server, name));
        }
        else
        {
            time_format_ns(step, status->last_correction_us * 1000, true);
            ntp_event("clock stepped by %s from %s (%u steps)", step,
                           server_text(server, name), (unsigned)status->steps);
        }
        start_pps();
    }
    else if (action == ESP_CLOCK_SLEWED_FAST)
    {
        char slew[TIME_NS_TEXT];

        time_format_ns(slew, status->slew_us * 1000, true);
        ntp_event("correcting %s at %d ppm", slew, ESP_CLOCK_FAST_SLEW_PPM);
    }
}


/*
 * Chooses the server to follow (ntp_select.h) after any poll, and gives the
 * clock that server's latest sample if it has not had it: fresh is the
 * server just polled. The first good sample of all sets the clock, there
 * being nothing to judge it against.
 */
static void note_combined(void);
static void note_split(void);
static void combine_servers(int64_t now, bool followed_alone);


static void select_server(int fresh)
{
    NtpCandidate candidates[NTP_SLOTS];
    int64_t now = now_us();
    int previous = ntp.peer;
    bool followed_alone = false;
    bool disagree;

    if (!esp_clock_is_valid())
    {
        if (fresh < 0 || ntp.servers[fresh].count == 0)
        {
            return;
        }
        ntp.peer = fresh;
        apply(fresh);
        previous = fresh;
    }
    for (int index = 0; index < NTP_SLOTS; index++)
    {
        NtpServer *server = &ntp.servers[index];

        const SmolTimeLine *line = &server_lines[index];

        candidates[index].configured = server->configured && server->same_as == 0;
        candidates[index].usable = server->same_as == 0 && usable(index, now);
        if (server->count != 0)
        {
            server->jitter_us = (int64_t)llround(smol_time_line_scatter_us(line));
            server->offset_us = line_against_clock(index, now);
            server->distance_us = root_distance_us(index, now);
        }
        candidates[index].offset_us = server->offset_us;
        candidates[index].distance_us = server->distance_us;
        if (ntp.disagree && server->count != 0)
        {
            candidates[index].distance_us = sure_distance_us(index, now);
        }
        candidates[index].rank_us = server->count != 0 ? rank_distance_us(index, now) : 0;
        candidates[index].short_line = !smol_time_line_settled(line, now);
        candidates[index].sd_us = server->count != 0 ? smol_time_line_scatter_us(line) : 0;
    }
    ntp_select(candidates, NTP_SLOTS, ntp.peer, &ntp.selection);
    if (ntp.selection.usable == 0 && previous >= 0 && reachable(previous, now))
    {
        // None has a line yet: stay with the server followed (the one that
        // set the clock), steering by its samples alone.
        ntp.selection.selected = previous;
        ntp.selection.verdict[previous] = NTP_VERDICT_SELECTED;
    }
    if (config.dhcp == NTP_DHCP_PREFERRED &&
        (ntp.selection.verdict[DHCP_SLOT] == NTP_VERDICT_CANDIDATE ||
         ntp.selection.verdict[DHCP_SLOT] == NTP_VERDICT_SELECTED))
    {
        // DHCP's server preferred, as chronyd's prefer: followed while it
        // agrees with the majority, and the others not combined with it.
        if (ntp.selection.selected >= 0 && ntp.selection.selected != DHCP_SLOT)
        {
            ntp.selection.verdict[ntp.selection.selected] = NTP_VERDICT_CANDIDATE;
        }
        ntp.selection.selected = DHCP_SLOT;
        ntp.selection.verdict[DHCP_SLOT] = NTP_VERDICT_SELECTED;
        followed_alone = true;
    }
    combine_servers(now, followed_alone);
    ntp_split(candidates, NTP_SLOTS, &ntp.selection);
    note_combined();
    for (int index = 0; index < NTP_SLOTS; index++)
    {
        ntp.servers[index].verdict = ntp.selection.verdict[index];
    }

    ntp.peer = ntp.selection.selected;
    if (ntp.peer >= 0 && previous >= 0 && ntp.peer != previous)
    {
        note_reference(NTP_CHANGE_FOLLOWED);
    }
    if (ntp.peer >= 0 && ntp.peer != previous)
    {
        char name[NTP_SERVER_TEXT];

        ntp_event("following %s", server_text(&ntp.servers[ntp.peer], name));
    }
    else if (ntp.peer < 0 && previous >= 0)
    {
        ntp_event("no server usable, coasting");
    }
    if (ntp.peer >= 0)
    {
        apply(ntp.peer);
    }

    disagree = !ntp.selection.majority && ntp.selection.usable >= 2;
    if (disagree != ntp.disagree)
    {
        ntp.disagree = disagree;
        ntp_event(disagree ? "servers DISAGREE, no majority" : "servers agree");
    }
    note_split();
}


/*
 * The selection's combined fields, from the servers that agree
 * (lib/smol_time_combine.h): those settled and not far worse than the best, each
 * weighed by its scatter and its round trip. One that has joined leaves only at a
 * wider limit, so one near it does not come and go. Without a majority, or before
 * any is settled, the followed server alone.
 */
static void combine_servers(int64_t now, bool followed_alone)
{
    NtpSelection *selection = &ntp.selection;
    SmolTimeCombineInput input = {};
    SmolTimeCombineResult result;

    for (int index = 0; index < NTP_SLOTS; index++)
    {
        NtpVerdict verdict = selection->verdict[index];

        input.lines[index] = ntp.servers[index].count != 0 ? &server_lines[index] : NULL;
        input.agrees[index] = (verdict == NTP_VERDICT_SELECTED || verdict == NTP_VERDICT_CANDIDATE) &&
                              (!followed_alone || index == selection->selected);
    }
    input.followed = selection->selected; // -1, none followed: no answer
    input.majority = selection->majority;
    input.local_us = now;
    if (!smol_time_combine_update(&ntp.combine, &input, &result))
    {
        return;
    }
    selection->frequency_known = true;
    for (int index = 0; index < NTP_SLOTS; index++)
    {
        if (result.used & (1U << index))
        {
            selection->in_combined[index] = true;
            selection->combined++;
            selection->frequency_known = selection->frequency_known && has_line(index);
        }
    }
    selection->combined_offset_us = now + result.offset_us - esp_clock_model_utc_us(now);
    selection->combined_frequency_ppb = result.frequency_ppb;
    selection->combined_bound_ppb = result.frequency_bound_ppb;
}


/*
 * A split (ntp_split()) kept for NTP_SPLIT_SELECTIONS selections in a row
 * before it is reported and the bound widened, and gone as long before it
 * is cleared: one odd poll does neither.
 */
static void note_split(void)
{
    bool now = ntp.selection.split && !ntp.disagree;

    if (now)
    {
        ntp.split_count = ntp.selection.split_count;
        ntp.split_gap_us = ntp.selection.split_gap_us;
    }
    if (now == ntp.split)
    {
        ntp.split_run = 0;
        return;
    }
    if (++ntp.split_run < NTP_SPLIT_SELECTIONS)
    {
        return;
    }
    ntp.split_run = 0;
    ntp.split = now;
    if (now)
    {
        ntp_event("servers SPLIT: %d others agree %+.3f ms from the clock; bound widened",
                  ntp.split_count, (double)ntp.split_gap_us / 1000.0);
    }
    else
    {
        ntp_event("servers no longer split");
    }
}


// "NTP: combining 1, 2" (server numbers) when the set combined changes,
// "NTP: combining 2 alone" when it falls to one: usually the followed server.
static void note_combined(void)
{
    uint8_t mask = 0;

    for (int index = 0; index < NTP_SLOTS; index++)
    {
        if (ntp.selection.in_combined[index])
        {
            mask = (uint8_t)(mask | (1U << index));
        }
    }
    if (mask == ntp.combined_mask)
    {
        return;
    }
    if (ntp.combined_mask != 0 && mask != 0)
    {
        note_reference(NTP_CHANGE_COMBINED);
    }
    ntp.combined_mask = mask;
    if (mask == 0)
    {
        return;
    }
    {
        char list[4 * NTP_SLOTS] = "";
        size_t used = 0;

        for (int index = 0; index < NTP_SLOTS; index++)
        {
            if (mask & (1U << index))
            {
                used += (size_t)snprintf(list + used, sizeof(list) - used, "%s%d",
                                         used != 0 ? ", " : "", index);
            }
        }
        ntp_event("combining %s%s", list, ntp.selection.combined == 1 ? " alone" : "");
    }
}


/*
 * A good sample to the server's line and poll interval. They start again for
 * another address (another server behind the name, another path), or a sample off
 * the server's line by more than a step (the server's time jumped): the old
 * samples would hold the line, and the clock, where it was.
 */
static void add_to_line(int index, const EspClockSample *sample)
{
    NtpServer *server = &ntp.servers[index];
    SmolTimeLine *line = &server_lines[index];
    SmolTimeLineSample entry;
    // With the crystal compensated: COMPENSATED_SPAN_S.
    uint32_t span_s =
        compensation != NULL && compensation->active(compensation->context) ? COMPENSATED_SPAN_S : 0U;

    if (server->stats_address[0] != '\0') // it has samples
    {
        int64_t off_line_us = sample->offset_us - smol_time_line_offset_at(line, sample->local_us);
        bool moved = strcmp(server->stats_address, server->address) != 0;

        if (moved)
        {
            // Another host, most likely (a pool's next address): any set
            // aside as this one's host are no longer known to be.
            release_twins_of(index, "that one now has another address");
        }
        if (moved || off_line_us > ESP_CLOCK_STEP_US || off_line_us < -ESP_CLOCK_STEP_US)
        {
            reset_line(index);
            server->restarts++;
            if (ntp.peer == index)
            {
                note_reference(moved ? NTP_CHANGE_ADDRESS : NTP_CHANGE_RESTART);
            }
            if (ntp.fed_by == index)
            {
                // Another address, or a jump: the clock's window holds the
                // old path's samples, so it starts again at the next one
                // given to it, as when the server followed changes.
                ntp.fed_by = FED_BY_OTHER;
            }
        }
    }
    static_assert(sizeof(server->stats_address) == sizeof(server->address), "same size");
    memcpy(server->stats_address, server->address, sizeof(server->stats_address));
    entry.local_us = sample->local_us;
    entry.offset_us = sample->offset_us;
    entry.delay_us = sample->delay_us < 0 ? 0U : (uint32_t)sample->delay_us;
    entry.server_error_us = sample->root_delay_us / 2U + sample->root_dispersion_us;
    if (span_s != server->line_span_s)
    {
        server->line_span_s = span_s;
        smol_time_line_set_least_span(line, span_s); // fits the line again: only when it changes
    }
    // The interval first: it compares the sample with what the line says without it.
    smol_time_poll_set_limits(&server->poll, shortest_poll_s(server), ntp.longest_s);
    smol_time_poll_update(&server->poll, line, &entry);
    smol_time_line_add(line, &entry);
}


/*
 * A kiss-o'-death (stratum 0; its origin already matched our request, so
 * not spoofed off-path), as RFC 5905 7.4 asks. True if handled here (RATE,
 * DENY, RSTR): the poll is then scheduled by its code, not as a failure's
 * retry. Other codes are failures as before.
 */
static bool kissed(NtpServer *server, const char *code)
{
    if (strcmp(code, "RATE") == 0)
    {
        server->kisses_rate++;
        uint32_t interval_s = server_interval_s(server);

        server->rate_min_s = interval_s < RATE_MAX_S / 2U ? interval_s * 2U : RATE_MAX_S;
        server->good_since_rate = 0;
        server->next_poll_us = now_us() + (int64_t)server_interval_s(server) * 1000000;
        server->due = false;
        ntp_event("%s asks to be polled less often (RATE): every %lu s", server->host,
                  (unsigned long)server_interval_s(server));
        return true;
    }
    if (strcmp(code, "DENY") == 0 || strcmp(code, "RSTR") == 0)
    {
        server->kisses_refused++;
        server->refused = true;
        snprintf(server->refused_code, sizeof(server->refused_code), "%s", code);
        server->next_poll_us = now_us() + (int64_t)NTP_REFRESH_S * 1000000;
        server->due = false;
        ntp_event("%s refuses to serve (%s): not polled again for a week, or until its "
                  "setting changes, the network returns or ntp sync",
                  server->host, code);
        return true;
    }
    server->kisses_other++;
    return false;
}


// ---- The same host at two addresses ----------------------------------------------

/*
 * Two servers whose latest polls carry the same identity (ntp_packet.h):
 * either's first or last reply against either's, as the polls nearest in
 * time are. The reference timestamp matched, or 0.
 */
static uint64_t identities_match(const NtpServer *a, const NtpServer *b)
{
    const NtpIdentity *ours[2] = {&a->id_first, &a->id_last};
    const NtpIdentity *theirs[2] = {&b->id_first, &b->id_last};

    for (int i = 0; i < 2; i++)
    {
        for (int j = 0; j < 2; j++)
        {
            if (ntp_identity_same(ours[i], theirs[j]))
            {
                return ours[i]->reference;
            }
        }
    }
    return 0;
}


/*
 * One host polled at two addresses (its IPv4 and IPv6, two names for one
 * machine) is one server under two numbers, as a shared address is
 * (same_address_as): combined at double weight, counted twice towards a
 * majority. Found by each good poll's identity against every other
 * server's latest: the same at SAME_HOST_MATCHES different reference times
 * (each one only from that host, between two of its updates), and the
 * higher number is set aside as for a shared address. Servers' polls fall
 * a burst or a few apart, so a match comes within a few polls; a server
 * whose reference time changes between every two polls is never matched,
 * and stays as it was. True if index itself was set aside.
 */
static bool same_host_check(int index)
{
    NtpServer *server = &ntp.servers[index];

    for (int other = 0; other < NTP_SLOTS; other++)
    {
        NtpServer *peer = &ntp.servers[other];
        uint64_t reference;

        if (other == index || !peer->configured || peer->same_as != 0 ||
            (reference = identities_match(server, peer)) == 0)
        {
            continue;
        }
        int low = index < other ? index : other;
        int high = index < other ? other : index;
        NtpServer *twin = &ntp.servers[high];

        if (twin->twin != 0 && twin->twin < low + 1)
        {
            // Already matching a lower number (three or more servers on one
            // host): kept to that one, so the two do not reset each other.
            continue;
        }
        if (twin->twin != low + 1)
        {
            twin->twin = (uint8_t)(low + 1);
            twin->twin_matches = 1;
            twin->twin_reference = reference;
        }
        else if (reference != twin->twin_reference && twin->twin_matches < UINT8_MAX)
        {
            twin->twin_matches++;
            twin->twin_reference = reference;
        }
        if (twin->twin_matches >= SAME_HOST_MATCHES)
        {
            set_aside(high, low, SAME_HOST);
            if (high == index)
            {
                return true;
            }
        }
    }
    return false;
}


// Server index, set aside as the same host as another, polled again.
static void release_same_host(int index, const char *why)
{
    NtpServer *server = &ntp.servers[index];

    ntp_event("server %d is no longer taken for the same host as server %d: %s", index,
              server->same_as - 1, why);
    server->same_as = 0;
    server->twin = 0;
    server->twin_matches = 0;
    server->check_misses = 0;
    server->due = true;
}


// Any set aside as the same host as server index, polled again, and any
// matches towards it forgotten: it has changed or been set aside itself
// (they are found again, against whichever is kept).
static void release_twins_of(int index, const char *why)
{
    for (int other = 0; other < NTP_SLOTS; other++)
    {
        NtpServer *server = &ntp.servers[other];

        if (other != index && server->same_as == index + 1 && server->same_how == SAME_HOST)
        {
            release_same_host(other, why);
        }
        else if (other != index && server->twin == index + 1)
        {
            server->twin = 0; // matches so far: with what it was, not what it is
            server->twin_matches = 0;
        }
    }
}


static void schedule_check(NtpServer *server)
{
    int64_t now = now_us();

    server->check_after_us = now + (int64_t)SAME_HOST_CHECK_S * 1000000;
    // Normally started just after the kept server's next good poll, when
    // its identity is freshest (handle_poll); this only if it never polls.
    server->next_poll_us = now + 3LL * SAME_HOST_CHECK_S * 1000000;
    server->due = false;
}


/*
 * A check of a server set aside as the same host as another: still that
 * host if its identity matches the kept server's latest, polled just
 * before. Polled again (released) once the kept server is no longer
 * reachable (this address may be the path that works), or after
 * SAME_HOST_MISSES checks in a row without a match. The check's sample is
 * not used.
 */
static void handle_check(int index, const NtpPollResult *poll)
{
    NtpServer *server = &ntp.servers[index];
    int kept = server->same_as - 1;

    server->last = *poll;
    server->have_last = true;
    server->polls++;
    server->checks++;
    if (poll->ok)
    {
        server->good_polls++;
        server->id_first = poll->first;
        server->id_last = poll->last;
    }
    if (!reachable(kept, now_us()))
    {
        release_same_host(index, "that one is not reachable");
        return;
    }
    if (now_us() - ntp.servers[kept].identity_us > (int64_t)SAME_HOST_FRESH_S * 1000000)
    {
        // Not just after the kept server's poll: tells nothing either way.
        schedule_check(server);
        server->check_after_us = now_us();
        return;
    }
    if (poll->ok && identities_match(server, &ntp.servers[kept]) != 0)
    {
        server->check_misses = 0;
    }
    else if (++server->check_misses >= SAME_HOST_MISSES)
    {
        release_same_host(index, "not matched at its last checks");
        return;
    }
    schedule_check(server);
}


// After a good poll of server index: those set aside as its host whose
// check is due, polled next, while its identity is fresh.
static void start_checks_of(int index)
{
    int64_t now = now_us();

    for (int other = 0; other < NTP_SLOTS; other++)
    {
        NtpServer *server = &ntp.servers[other];

        if (server->same_as == index + 1 && server->same_how == SAME_HOST &&
            now >= server->check_after_us)
        {
            server->due = true;
        }
    }
}


static void handle_poll(int index, const NtpPollResult *poll)
{
    NtpServer *server = &ntp.servers[index];
    EspClockSample sample;

    if (server->same_as != 0 && server->same_how == SAME_HOST)
    {
        handle_check(index, poll);
        return;
    }
    server->last = *poll;
    server->have_last = true;
    server->polls++;
    server->reach = (uint8_t)(server->reach << 1 | (poll->ok ? 1U : 0U));
    // A kiss is the server answering, not the path failing: it does not
    // count towards looking the name up again.
    if (!poll->ok && poll->kiss[0] == '\0' && server->failures < UINT8_MAX)
    {
        server->failures++;
    }
    if (poll->ok)
    {
        server->failures = 0;
    }
    if (!poll->ok)
    {
        if (poll->kiss[0] != '\0' && kissed(server, poll->kiss))
        {
            select_server(-1);
            return;
        }
        ntp_event("poll of %s failed (%s%s%s)", server->host, poll_failure(poll),
                  poll->kiss[0] != '\0' ? " " : "", poll->kiss);
        schedule_next(server, false);
        if (!reachable(index, now_us()))
        {
            // Any set aside as its host: their addresses may be the paths that work.
            release_twins_of(index, "that one is not reachable");
        }
        select_server(-1);
        return;
    }
    server->good_polls++;
    server->refused = false;
    server->id_first = poll->first;
    server->id_last = poll->last;
    server->identity_us = now_us();
    if (same_host_check(index))
    {
        select_server(-1);
        return; // its sample is the other's, and set_aside has scheduled its check
    }
    start_checks_of(index);
    if (server->rate_min_s != 0 && ++server->good_since_rate >= RATE_EASE_POLLS)
    {
        // Answered at the slower rate for a while: the next faster one allowed.
        server->rate_min_s = server->rate_min_s / 2U > POLL_MIN_S ? server->rate_min_s / 2U : 0U;
        server->good_since_rate = 0;
    }
    // ntp.asymmetry: the ESP's own end of every path; ntp offset: this
    // server's path.
    sample = poll->sample;
    sample.offset_us += config.asymmetry_us + config.offset_us[index];
    if (compensation != NULL)
    {
        if (index == ntp.peer && compensation->sample != NULL)
        {
            compensation->sample(compensation->context, sample.local_us, sample.offset_us,
                                 sample.delay_us, index);
        }
        // The compensation taken off: the lines and the model see what it
        // does not explain.
        sample.offset_us -= compensation->correction_us(compensation->context, sample.local_us);
    }
    server->measured_us = esp_clock_is_valid() ? against_clock(&sample) : 0;
    server->sample = sample;
    server->count++;
    add_to_line(index, &sample);
    select_server(index);
    schedule_next(server, true);
}


// ---- The ESP PPS ----------------------------------------------------------------

/*
 * The clock's bound at local_us, ns (esp_clock_uncertainty_ns()); UINT32_MAX
 * when it is not bounded within 4.29 s.
 *
 * While the usable servers disagree (no majority), the truth is in one of
 * their intervals but which is not known: the clock may be as far off as
 * the furthest edge of any of them.
 *
 * While they split (a group of the others away from the followed side,
 * note_split()), less is in doubt: a majority still agrees, and either the
 * followed side is right (the clock within its own bound) or the group is
 * (the clock off by about the gap). So the gap is added to the clock's own
 * bound: as wide as the doubt, and no wider (the furthest interval's edge
 * was 21 ms for an 8 ms gap, 2026-12-17, and pushed an NTP-only clock to
 * a holdover it had no record for). The one followed is kept (no coasting),
 * but the bound says so. Worked out at local_us, from each server's line
 * run on to then and against the clock then, so a slew under way since
 * the last selection is in it (a bound taken at selection and carried on
 * understated it by however much had been slewed since).
 */
static uint32_t ntp_uncertainty_ns(int64_t local_us)
{
    uint32_t clock_ns = esp_clock_uncertainty_ns(local_us);
    int64_t ns = clock_ns;

    if (clock_ns == UINT32_MAX)
    {
        return UINT32_MAX;
    }
    if (ntp.split && !ntp.disagree)
    {
        int64_t gap_us = ntp.split_gap_us < 0 ? -ntp.split_gap_us : ntp.split_gap_us;

        ns += gap_us * 1000;
    }
    if (ntp.disagree)
    {
        for (int index = 0; index < NTP_SLOTS; index++)
        {
            int64_t edge_us;

            if (ntp.servers[index].same_as != 0 || ntp.servers[index].count == 0 ||
                !usable(index, local_us))
            {
                continue;
            }
            edge_us = line_against_clock(index, local_us);
            edge_us = (edge_us < 0 ? -edge_us : edge_us) + root_distance_us(index, local_us);
            ns = edge_us * 1000 > ns ? edge_us * 1000 : ns;
        }
    }
    return ns >= (int64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)ns;
}


static NtpLock lock_now(const EspClockStatus *status)
{
    if (ntp_is_synced())
    {
        // LOCKED once the server followed has a settled line (its frequency is
        // known, not guessed from two or three samples).
        bool mature = ntp.peer >= 0 ? smol_time_line_settled(&server_lines[ntp.peer], now_us())
                                    : status->frequency_samples != 0;

        return status->frequency_samples != 0 && mature ? NTP_LOCK_LOCKED : NTP_LOCK_ACQUIRING;
    }
    return update_age_s() > FREE_RUN_AFTER_S ? NTP_LOCK_FREE_RUNNING : NTP_LOCK_HOLDOVER;
}


static void note_edge(const PpsEdge *pps)
{
    NtpEdge *edge = &ntp.edge;
    const EspClockStatus *status = esp_clock_status();
    int64_t now = now_us();
    int64_t utc = esp_clock_utc_us(pps->local_us);
    int64_t second = (utc + 500000) / 1000000;

    // A step after the first (which set the clock) moves the reference too.
    if (status->steps > ntp.steps_seen)
    {
        if (ntp.steps_seen != 0)
        {
            note_reference(NTP_CHANGE_STEP);
        }
        ntp.steps_seen = status->steps;
    }
    *edge = NtpEdge();
    edge->sequence = pps->sequence;
    edge->utc_seconds = (uint32_t)second;
    edge->phase_ns = (int32_t)((utc - second * 1000000) * 1000);
    edge->uncertainty_ns = ntp_uncertainty_ns(pps->local_us);
    edge->correcting = esp_clock_correcting(pps->local_us);
    edge->synced = ntp_is_synced();
    edge->lock = lock_now(status);
    edge->updated = status->updates != 0;
    edge->last_update_utc = (uint32_t)(status->last_update_utc_us / 1000000);
    edge->update_age_us = now - status->last_update_local_us;
    edge->round_trip_us = status->last.delay_us;
    edge->last_offset_us = status->last_error_us;
    edge->interval_s = followed_interval_s();
    edge->frequency_known = status->frequency_samples != 0;
    edge->frequency_ppb = status->frequency_ppb;
    edge->compensation_ppb =
        compensation != NULL ? compensation->rate_ppb(compensation->context) : 0;
    edge->followed = ntp.peer;
    edge->combined = ntp_servers_in_use();
    for (int index = 0; index < NTP_SLOTS; index++)
    {
        if (usable(index, now))
        {
            edge->usable = (uint8_t)(edge->usable | (1U << index));
        }
    }
    edge->disagree = ntp.disagree;
    edge->split = ntp.split;
    edge->reference_changes = ntp.reference_changes;
    edge->change = ntp.change_cause;
    edge->reference_changed_utc = ntp.reference_changed_utc;
    ntp.edge_ready = true;
}


static void service_pps(void)
{
    PpsEdge edge;

    if (!pps_output_take(&edge) || !esp_clock_is_valid())
    {
        return;
    }
    ntp.edges++;
    note_edge(&edge);
    // The next edge: the next whole UTC second after this one.
    pps_output_plan(esp_clock_local_us(((int64_t)ntp.edge.utc_seconds + 1) * 1000000),
                    esp_clock_period_adjust_q16());
}


// ---- Polling --------------------------------------------------------------------

// A poll of server index at address, by the client task.
static void start_poll(int index, const IPAddress *address)
{
    NtpServer *server = &ntp.servers[index];
    NtpServerAddress target;
    IPAddress copy = *address;

    memset(&target, 0, sizeof(target));
    target.ipv6 = copy.type() == IPv6;
    memcpy(target.bytes, &copy[0], target.ipv6 ? 16 : 4);
    target.zone = copy.zone();
    snprintf(server->address, sizeof(server->address), "%s", copy.toString().c_str());
    if (ntp_client_poll(&target))
    {
        ntp.polling = index;
    }
}


/*
 * The longest interval changed (ntp.interval set, or short polls asked for). Cut,
 * polls already scheduled would otherwise stand (a day, say, after going to
 * 128 s). Each one still to come is brought in by the ratio of its server's
 * interval now to before, so they keep their spread rather than all falling due at
 * once, and none is left further off than its interval; retries' back-off is
 * capped at it. Raised, nothing moves: each interval lengthens by its usual rule.
 */
static void set_longest_poll(uint32_t longest_s)
{
    uint32_t before_s[NTP_SLOTS];
    int64_t now = now_us();

    if (longest_s == ntp.longest_s)
    {
        return;
    }
    for (int index = 0; index < NTP_SLOTS; index++)
    {
        before_s[index] = server_interval_s(&ntp.servers[index]);
    }
    ntp.longest_s = longest_s;
    for (int index = 0; index < NTP_SLOTS; index++)
    {
        NtpServer *server = &ntp.servers[index];
        uint32_t interval_s = server_interval_s(server);
        int64_t limit_us = (int64_t)interval_s * 1000000;
        int64_t left_us = server->next_poll_us - now;

        if (interval_s >= before_s[index])
        {
            continue;
        }
        server->retry_s = server->retry_s < interval_s ? server->retry_s : interval_s;
        if (server->refused || left_us <= 0)
        {
            continue; // a refusal's week stands; overdue ones are due anyway
        }
        left_us = left_us * (int64_t)interval_s / (int64_t)before_s[index];
        server->next_poll_us = now + (left_us < limit_us ? left_us : limit_us);
    }
}


// ntp.interval, or less while the temperature compensation wants short polls.
static void update_longest_poll(void)
{
    uint32_t cap = short_polls_s(ntp.short_polls_s);

    set_longest_poll(cap != 0 ? cap : ntp.max_interval_s);
}


// A server's setting changed (ntp server, defaults): it starts again.
static void check_settings(void)
{
    if (ntp.max_interval_s != config.interval_s)
    {
        ntp.max_interval_s = config.interval_s;
        update_longest_poll();
    }
    for (int index = 0; index < NTP_SLOTS; index++)
    {
        if (index != ntp.polling && index != ntp.resolving &&
            strcmp(ntp.servers[index].host, slot_host(index)) != 0)
        {
            reset_server(index);
            select_server(-1);
        }
    }
}


static void take_result(bool network_up)
{
    NtpPollResult poll;
    NtpServer *server;

    if (ntp.polling < 0 || !ntp_client_take(&poll))
    {
        return;
    }
    server = &ntp.servers[ntp.polling];
    if (strcmp(server->host, slot_host(ntp.polling)) != 0)
    {
        ntp.polling = -1; // changed while it was polled: check_settings resets it
        return;
    }
    // No reply at all, rather than a refusal (a kiss) or a bad reply: the
    // address family may not route. The other, if there is one.
    bool silent = !poll.ok && poll.kiss[0] == '\0' && poll.last_result == NTP_REPLY_OK;
    int index = ntp.polling;

    ntp.polling = -1;
    net_note_result(server->targets[server->target], !silent);
    if (silent && server->target + 1 < server->target_count && network_up)
    {
        server->target++;
        server->fallbacks++;
        ntp_event("no reply from %s, trying %s", poll.address,
                       server->targets[server->target].toString().c_str());
        start_poll(index, &server->targets[server->target]);
        return;
    }
    handle_poll(index, &poll);
}


/*
 * The server's addresses: both families, the preferred first
 * (net_connect.h), looked up by the client task (ntp_client.h) so a slow
 * DNS server never holds up the loop. Looked up once and kept, as chronyd
 * keeps a source's address: a pool or anycast name gives another address
 * almost every time, and each new address restarts the server's
 * statistics, so a server looked up at every poll never had a line
 * (uk.pool.ntp.org restarted 22 times in 23 polls). Looked up again only:
 *
 *   - with none yet, or after the network came back;
 *   - after NTP_RESOLVE_FAILURES polls in a row without a good sample (the
 *     address may have gone), taking the first address the name now gives;
 *   - once every NTP_REFRESH_S, a week (chronyd's refresh is two weeks), staying
 *     on the address in use if the name still gives it.
 *
 * True if a lookup is wanted before this poll. DHCP's server needs none:
 * the latest lease's is read here.
 */
static bool lookup_wanted(int index)
{
    NtpServer *server = &ntp.servers[index];
    int64_t now = now_us();
    bool have = server->target_count > 0;

    if (index == DHCP_SLOT)
    {
        // DHCP's server: no lookup, but the latest lease's, read each poll
        // (a new lease may offer another; its statistics then restart).
        IPAddress offered;

        if (dhcp_ntp_server(&offered) && (!have || !(server->targets[0] == offered)))
        {
            server->targets[0] = offered;
            server->target_count = 1;
            server->target = 0;
            server->resolves++;
            server->resolved_us = now;
        }
        return false;
    }
    return !have || server->resolve || server->failures >= NTP_RESOLVE_FAILURES ||
           now - server->resolved_us >= (int64_t)NTP_REFRESH_S * 1000000;
}


/*
 * A lookup's addresses (count of them, 0 if the name did not resolve) taken
 * on: if none, the kept addresses are polled, for now.
 */
static void apply_lookup(int index, const IPAddress *fresh, int count)
{
    NtpServer *server = &ntp.servers[index];
    IPAddress current;
    bool have = server->target_count > 0;
    bool failing = server->failures >= NTP_RESOLVE_FAILURES;

    server->resolve = false;
    if (count == 0)
    {
        server->dns_failures++;
        return;
    }
    if (have)
    {
        current = server->targets[server->target];
    }
    server->resolves++;
    server->resolved_us = now_us();
    server->failures = failing ? 0 : server->failures;
    server->target_count = count;
    server->target = 0;
    for (int i = 0; i < count; i++)
    {
        server->targets[i] = fresh[i];
        if (have && !failing && fresh[i] == current)
        {
            server->target = i; // still given: stay on it
        }
    }
}


/*
 * A lower-numbered server polled at the same address (another name for it,
 * DHCP's offering a server also set by name, a pool handing out one already
 * listed), or -1. One server under two numbers would be combined at double
 * weight and counted twice towards a majority, so a wrong server set twice
 * could outvote a right one. chronyd refuses a second source at an address
 * it has. The lower number is kept (DHCP's 0 first).
 */
static int same_address_as(int index, const IPAddress *address)
{
    for (int other = 0; other < index; other++)
    {
        const NtpServer *server = &ntp.servers[other];

        if (server->configured && server->same_as == 0 && server->target_count > 0 &&
            server->targets[server->target] == *address)
        {
            return other;
        }
    }
    return -1;
}


// Server index set aside as the same address as server other: its samples
// and line dropped (they are other's), not polled until that changes.
static void set_aside(int index, int other, SameHow how)
{
    NtpServer *server = &ntp.servers[index];
    char name[NTP_SERVER_TEXT];

    if (server->same_as == other + 1 && server->same_how == how)
    {
        return;
    }
    server->same_as = (uint8_t)(other + 1);
    server->same_how = (uint8_t)how;
    server->twin = 0;
    server->twin_matches = 0;
    server->check_misses = 0;
    snprintf(server->address, sizeof(server->address), "%s",
             server->targets[server->target].toString().c_str());
    server->count = 0;
    server->reach = 0;
    server->verdict = NTP_VERDICT_NONE;
    reset_line(index);
    if (ntp.peer == index)
    {
        ntp.peer = -1;
    }
    if (ntp.fed_by == index)
    {
        ntp.fed_by = FED_BY_OTHER;
    }
    if (how == SAME_HOST)
    {
        // Polled now and then (handle_check), to see that it still is.
        server->aside_at = server->targets[server->target];
        schedule_check(server);
        ntp_event("%s is the same host as server %d (its replies match): not used, checked "
                  "every %u h",
                  server_text(server, name), other, SAME_HOST_CHECK_S / 3600U);
    }
    else
    {
        ntp_event("%s is the same address as server %d: not polled", server_text(server, name),
                  other);
    }
    // Any set aside as this one's host: found again against the one kept.
    release_twins_of(index, "that one is set aside too");
    if (config.offset_us[index] != config.offset_us[other])
    {
        // One path, two corrections: server other's is the one used. Not
        // carried over, so which applies never depends on what DHCP offers.
        ntp_event("server %d's offset %+ld us is not used: server %d's (%+ld us) is", index,
                  (long)config.offset_us[index], other, (long)config.offset_us[other]);
    }
}


// The server to poll next: due, the longest overdue first.
static int next_due(void)
{
    int64_t now = now_us();
    int chosen = -1;

    for (int index = 0; index < NTP_SLOTS; index++)
    {
        const NtpServer *server = &ntp.servers[index];

        if (!server->configured || (!server->due && now < server->next_poll_us))
        {
            continue;
        }
        if (index == DHCP_SLOT && server->target_count == 0)
        {
            IPAddress offered;

            if (!dhcp_ntp_server(&offered))
            {
                continue; // none offered (yet): nothing to poll
            }
        }
        if (chosen < 0 || (server->due && !ntp.servers[chosen].due) ||
            (server->due == ntp.servers[chosen].due &&
             server->next_poll_us < ntp.servers[chosen].next_poll_us))
        {
            chosen = index;
        }
    }
    return chosen;
}


// Short polls asked for (the compensation): in at once, not from the next
// adaptation, which could be an interval away. After their end each
// interval lengthens by the usual rule.
static void short_polls_now(void)
{
    const char *reason;
    uint32_t wanted_s = wanted_poll_s(&reason);

    if (wanted_s != ntp.short_polls_s || strcmp(reason, ntp.short_polls_reason) != 0)
    {
        if (wanted_s != 0)
        {
            ntp_event("short polls: %s, %lu s", reason, (unsigned long)short_polls_s(wanted_s));
        }
        else
        {
            ntp_event("short polls end");
        }
        ntp.short_polls_s = wanted_s;
        ntp.short_polls_reason = reason;
    }
    update_longest_poll();
}


static void poll_now(int index);


// A lookup finished: its addresses taken on, and the poll it was for
// started (the client is free again).
static void take_lookup(bool network_up)
{
    IPAddress fresh[NET_ADDRESSES];
    int count = 0;
    int index = ntp.resolving;

    if (index < 0 || !ntp_client_take_addresses(fresh, &count))
    {
        return;
    }
    ntp.resolving = -1;
    if (strcmp(ntp.resolving_host, slot_host(index)) != 0 ||
        strcmp(ntp.servers[index].host, slot_host(index)) != 0)
    {
        return; // changed while it was looked up: check_settings resets it
    }
    apply_lookup(index, fresh, count);
    if (!network_up)
    {
        ntp.servers[index].due = true; // polled once the network is back
        return;
    }
    poll_now(index);
}


void ntp_service(bool network_up)
{
    NtpServer *server;
    int index;

    if (!ntp.started)
    {
        return;
    }
    short_polls_now();
    check_settings();
    take_result(network_up);
    take_lookup(network_up);
    service_pps();

    if (!network_up)
    {
        for (index = 0; index < NTP_SLOTS; index++)
        {
            ntp.servers[index].due = true;     // poll as soon as it is back,
            ntp.servers[index].resolve = true; // the addresses may have changed
        }
        ntp.polled_on_link = false;
        ntp.network_was_up = false;
        return;
    }
    if (!ntp.network_was_up)
    {
        ntp.network_was_up = true;
        ntp.network_up_ms = millis();
    }
    // The first poll on this link: once there is a global IPv6 address, or
    // it is clear there will not be one soon (an IPv4-only network).
    if (!ntp.polled_on_link && net_ipv6_allowed() && !net_ipv6_ready() &&
        millis() - ntp.network_up_ms < IPV6_WAIT_MS)
    {
        return;
    }
    if (ntp.polling >= 0 || ntp.resolving >= 0 || ntp_client_busy())
    {
        return;
    }
    index = next_due();
    if (index < 0)
    {
        return;
    }
    server = &ntp.servers[index];
    ntp.polled_on_link = true;
    server->due = false;
    server->resync = false;
    if (lookup_wanted(index))
    {
        if (ntp_client_resolve(server->host))
        {
            // Polled once its addresses are in (take_lookup).
            ntp.resolving = index;
            snprintf(ntp.resolving_host, sizeof(ntp.resolving_host), "%s", server->host);
        }
        else
        {
            server->due = true; // the client busy after all: the next pass
        }
        return;
    }
    poll_now(index);
}


// A server's poll, its addresses in hand (or none: a failed poll).
static void poll_now(int index)
{
    NtpServer *server = &ntp.servers[index];

    if (server->target_count == 0)
    {
        NtpPollResult failed;

        memset(&failed, 0, sizeof(failed));
        failed.dns_failed = true;
        handle_poll(index, &failed);
        return;
    }
    int other = same_address_as(index, &server->targets[server->target]);
    if (other >= 0)
    {
        // Checked again at its next poll time, in case either has moved.
        set_aside(index, other, SAME_ADDRESS);
        schedule_next(server, true);
        return;
    }
    if (server->same_as != 0 && server->same_how == SAME_ADDRESS)
    {
        ntp_event("server %d is no longer the same address as server %d", index,
                  server->same_as - 1);
        server->same_as = 0;
    }
    if (server->same_as != 0 && server->same_how == SAME_HOST &&
        !(server->targets[server->target] == server->aside_at))
    {
        // Looked up again (the network came back, the weekly refresh) and
        // given another address: a pool's, almost certainly another host.
        // Polled as itself from now, rather than after three checks.
        release_same_host(index, "its name now gives another address");
    }
    start_poll(index, &server->targets[server->target]); // a check, if still set aside as SAME_HOST
}


bool ntp_take_edge(NtpEdge *edge)
{
    if (!ntp.edge_ready)
    {
        return false;
    }
    *edge = ntp.edge;
    ntp.edge_ready = false;
    return true;
}


uint32_t ntp_reference_changes(void)
{
    return ntp.reference_changes;
}


// ---- Its status ----------------------------------------------------------------------

void ntp_status(NtpStatus *status)
{
    const NtpClientStats *stats = ntp_client_stats();
    const char *reason;
    uint32_t wanted_s = wanted_poll_s(&reason);

    *status = NtpStatus();
    status->valid = esp_clock_is_valid();
    status->synced = ntp_is_synced();
    status->uncertainty_ns = UINT32_MAX;
    if (ntp_utc_now(&status->utc_seconds))
    {
        status->uncertainty_ns = ntp_uncertainty_ns(now_us());
    }
    status->update_age_s = update_age_s();
    status->clock = *esp_clock_status();
    status->drift_ppb = esp_clock_drift_ppb();

    status->followed = ntp.peer;
    for (int index = 0; index < NTP_SLOTS; index++)
    {
        status->servers += ntp.servers[index].configured ? 1 : 0;
        status->falsetickers += ntp.servers[index].verdict == NTP_VERDICT_FALSETICKER ? 1 : 0;
        status->unusable += ntp.servers[index].verdict == NTP_VERDICT_UNUSABLE ? 1 : 0;
        status->offset_us[index] = config.offset_us[index];
    }
    status->disagree = ntp.disagree;
    status->split = ntp.split;
    status->split_count = ntp.split_count;
    status->split_gap_us = ntp.split_gap_us;
    status->combined = ntp.selection.combined;
    status->combined_offset_us = ntp.selection.combined_offset_us;
    status->combined_updates = ntp.combined_updates;
    if (ntp.peer >= 0)
    {
        status->followed_combined = ntp.selection.in_combined[ntp.peer];
        status->followed_offset_us = ntp.servers[ntp.peer].offset_us;
    }

    status->interval_s = followed_interval_s();
    status->max_interval_s = ntp.max_interval_s;
    status->short_polls_s = short_polls_s(wanted_s);
    status->short_polls_reason = reason;
    status->polls = stats->polls;
    status->good_polls = stats->good_polls;
    status->exchanges = stats->exchanges;
    status->timeouts = stats->timeouts;

    status->reference_changes = ntp.reference_changes;
    status->change = ntp.change_cause;
    status->reference_changed_utc = ntp.reference_changed_utc;
    status->asymmetry_us = config.asymmetry_us;
    status->edges = ntp.edges;
    status->last_edge_phase_ns = ntp.edge.phase_ns;
}


// From the oldest sample in the line to the newest. The library has no call for
// it, so this reads its private fields.
static int64_t line_span_us(const SmolTimeLine *line)
{
    return line->used > 0 ? line->samples[line->held - 1].local_us -
                                line->samples[line->held - line->used].local_us
                          : 0;
}


bool ntp_server_status(int index, NtpServerStatus *status)
{
    const NtpServer *server;
    const SmolTimeLine *line;
    int64_t now = now_us();

    *status = NtpServerStatus();
    status->same_as = -1;
    status->twin = -1;
    if (index < 0 || index >= NTP_SLOTS || !ntp.servers[index].configured)
    {
        return false;
    }
    server = &ntp.servers[index];
    line = &server_lines[index];
    status->configured = true;
    snprintf(status->host, sizeof(status->host), "%s", server->host);
    snprintf(status->address, sizeof(status->address), "%s", server->address);
    status->verdict = server->verdict;
    status->combined = ntp.selection.in_combined[index];
    status->interval_s = server_interval_s(server);
    status->reach = server->reach;
    if (server->count != 0)
    {
        status->have_sample = true;
        status->stratum = server->sample.stratum;
        status->sample_age_s = (uint32_t)((now - server->sample.local_us) / 1000000);
        status->offset_us = server->measured_us;
        status->distance_us = server->distance_us;
        status->delay_us = server->sample.delay_us;
        status->jitter_us = server->jitter_us;
    }
    if (has_line(index))
    {
        status->have_line = true;
        status->line_samples = smol_time_line_samples(line);
        status->line_span_us = line_span_us(line);
        status->line_frequency_ppb = smol_time_line_frequency_ppb(line);
        status->line_bound_ppb = smol_time_line_frequency_bound_ppb(line);
        status->line_offset_us = esp_clock_is_valid() ? line_against_clock(index, now) : 0;
    }
    status->polls = server->polls;
    status->good_polls = server->good_polls;
    status->fallbacks = server->fallbacks;
    status->resolves = server->resolves;
    status->dns_failures = server->dns_failures;
    status->restarts = server->restarts;
    status->kisses_rate = server->kisses_rate;
    status->kisses_refused = server->kisses_refused;
    status->kisses_other = server->kisses_other;
    status->rate_min_s = server->rate_min_s;
    status->refused = server->refused;
    memcpy(status->refused_code, server->refused_code, sizeof(status->refused_code));
    if (server->same_as != 0)
    {
        status->same_as = server->same_as - 1;
        status->same_host = server->same_how == SAME_HOST;
        status->checks = server->checks;
        status->check_misses = server->check_misses;
        status->next_check_s = server->check_after_us > now
                                   ? (uint32_t)((server->check_after_us - now) / 1000000)
                                   : 0U;
    }
    if (server->twin != 0)
    {
        status->twin = server->twin - 1;
        status->twin_matches = server->twin_matches;
    }
    if (server->have_last && !server->last.ok)
    {
        status->failure = poll_failure(&server->last);
        memcpy(status->failure_kiss, server->last.kiss, sizeof(status->failure_kiss));
    }
    return true;
}

#include "smol_time_client_state.h"

#include <stdarg.h>

#include <Network.h>
#include <esp_timer.h>
#include <math.h>
#include <new>
#include <strings.h>
#include <sys/time.h>

#include "smol_time_pps.h"

#define LEARN_FIRST_S     64U
#define POLL_MIN_S        128U // each server's interval adapts from here to interval_s
#define RETRY_FIRST_S     60U
// Kiss-o'-death (RFC 5905 7.4): RATE makes twice that server's interval the
// shortest it is polled at, up to a day, halved again after every
// RATE_EASE_POLLS good polls; DENY and RSTR stop
// polling it until its setting changes, the network comes back, a resync,
// or a week (REFRESH_S) has passed.
#define RATE_MAX_S        86400U
#define RATE_EASE_POLLS   8U
#define DHCP_SLOT 0
#define DHCP_HOST "dhcp"
#define RESOLVE_FAILURES  2U      // failed polls in a row before resolving again
#define REFRESH_S         604800U // and once a week
#define SPLIT_SELECTIONS  3U      // selections in a row to report a split, or its end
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

static_assert(SMOL_TIME_SLOTS <= SMOL_TIME_COMBINE_SLOTS && SMOL_TIME_SLOTS <= SMOL_TIME_SELECT_MAX,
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

// The client started: only one can be, as the task that makes its requests
// (smol_time_request.h) and the PPS output are single.
static const SmolTimeClient *running;

static void set_aside(SmolTimeClient *client, int index, int other, SameHow how);
static void release_twins_of(SmolTimeClient *client, int index, const char *why);

static int64_t now_us(void);

// The clock's reference changed: what measures by it may leave
// the minutes after out.
static void note_reference(SmolTimeClient *client, SmolTimeChange cause)
{
    client->reference_changes++;
    client->change_cause = cause;
    client->reference_changed_utc =
        smol_time_clock_is_valid(&client->clock)
            ? (uint32_t)(smol_time_clock_utc_us(&client->clock, now_us()) / 1000000)
            : 0U;
}


static int64_t now_us(void)
{
    return esp_timer_get_time();
}


// The server DHCP offers now.
static bool dhcp_server(const SmolTimeClient *client, IPAddress *address)
{
    return client->network->dhcp_server != NULL &&
           client->network->dhcp_server(address, client->network->context);
}


static bool ipv6_pending(const SmolTimeClient *client)
{
    return client->network->ipv6_pending != NULL &&
           client->network->ipv6_pending(client->network->context);
}


// What a slot is set to: "dhcp" for server 0 unless disabled, else server
// index's name ("" if none).
static const char *slot_host(const SmolTimeClient *client, int index)
{
    if (index == DHCP_SLOT)
    {
        return client->config.dhcp != SMOL_TIME_DHCP_DISABLED &&
                       client->network->dhcp_server != NULL
                   ? DHCP_HOST
                   : "";
    }
    return client->config.server[index - 1];
}


// A server's samples forgotten: its line and its poll interval start again.
static void reset_line(SmolTimeClient *client, int index)
{
    smol_time_line_reset(&client->lines[index]);
    smol_time_poll_reset(&client->servers[index].poll, POLL_MIN_S, client->longest_s);
    smol_time_combine_forget(&client->combine, index);
    client->servers[index].stats_address[0] = '\0';
    client->servers[index].line_span_s = 0;
}


static void reset_server(SmolTimeClient *client, int index)
{
    SmolTimeSource *server = &client->servers[index];

    *server = SmolTimeSource(); // zeroed, with IPAddress constructed
    snprintf(server->host, sizeof(server->host), "%s", slot_host(client, index));
    server->configured = server->host[0] != '\0';
    server->due = true;
    server->retry_s = RETRY_FIRST_S;
    server->verdict = server->configured ? SMOL_TIME_VERDICT_UNUSABLE : SMOL_TIME_VERDICT_NONE;
    reset_line(client, index);
    if (client->peer == index)
    {
        client->peer = -1;
    }
    if (client->fed_by == index)
    {
        client->fed_by = FED_BY_OTHER;
    }
    release_twins_of(client, index, "it has changed");
}


static bool config_ok(const SmolTimeConfig *wanted)
{
    for (int index = 0; index < SMOL_TIME_SERVERS; index++)
    {
        if (wanted->server[index] != NULL && strlen(wanted->server[index]) >= SMOL_TIME_HOST_SIZE)
        {
            return false;
        }
    }
    for (int server = 0; server < SMOL_TIME_SLOTS; server++)
    {
        if (wanted->offset_us[server] < -SMOL_TIME_OFFSET_MAX_US ||
            wanted->offset_us[server] > SMOL_TIME_OFFSET_MAX_US)
        {
            return false;
        }
    }
    return wanted->interval_s >= SMOL_TIME_INTERVAL_MIN &&
           wanted->interval_s <= SMOL_TIME_INTERVAL_MAX &&
           wanted->asymmetry_us >= -SMOL_TIME_ASYMMETRY_MAX_US &&
           wanted->asymmetry_us <= SMOL_TIME_ASYMMETRY_MAX_US;
}


static bool compensation_ok(const SmolTimeCompensation *wanted)
{
    return wanted == NULL ||
           (wanted->correction_us != NULL && wanted->rate_ppb != NULL && wanted->active != NULL);
}


// wanted taken on as config, its names copied.
static void keep_config(SmolTimeClient *client, const SmolTimeConfig *wanted)
{
    client->config = *wanted;
    for (int index = 0; index < SMOL_TIME_SERVERS; index++)
    {
        snprintf(client->config_hosts[index], SMOL_TIME_HOST_SIZE, "%s",
                 wanted->server[index] != NULL ? wanted->server[index] : "");
        client->config.server[index] = client->config_hosts[index];
    }
}


void smol_time_client_set_event_handler(SmolTimeClient *client, SmolTimeEventHandler handler,
                                        void *context)
{
    client->event_handler = handler;
    client->event_context = context;
}


bool smol_time_client_init(SmolTimeClient *client, const SmolTimeConfig *wanted)
{
    SmolTimeEventHandler handler = client->event_handler;
    void *context = client->event_context;

    if ((running != NULL && running != client) || !config_ok(wanted) ||
        !compensation_ok(wanted->compensation) ||
        (wanted->network != NULL && wanted->network->resolve == NULL) ||
        (wanted->pps_pin >= 0 && !smol_time_pps_init(wanted->pps_pin)))
    {
        return false;
    }
    // Cleared where it is: it is larger than most tasks' stacks.
    client->~SmolTimeClient();
    new (client) SmolTimeClient();
    client->event_handler = handler;
    client->event_context = context;
    running = client;
    keep_config(client, wanted);
    client->compensation = wanted->compensation;
    client->network = wanted->network != NULL ? wanted->network : &smol_time_network_builtin;
    smol_time_clock_init(&client->clock);
    smol_time_clock_set_compensation(&client->clock, client->compensation);
    smol_time_request_init(client->network);
    client->peer = -1;
    client->polling = -1;
    client->resolving = -1;
    client->fed_by = -1;
    client->max_interval_s = client->config.interval_s;
    client->longest_s = client->max_interval_s;
    client->short_polls_reason = "";
    smol_time_combine_reset(&client->combine);
    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        reset_server(client, index);
    }
    client->started = true;
    return true;
}


// A poll of every server now: or, for one being polled, as soon as it ends,
// which would otherwise schedule the next for an interval on.
void smol_time_client_resync(SmolTimeClient *client)
{
    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        client->servers[index].due = true;
        client->servers[index].resync = true;
    }
}


bool smol_time_client_is_valid(const SmolTimeClient *client)
{
    return smol_time_clock_is_valid(&client->clock);
}


static uint32_t update_age_s(const SmolTimeClient *client)
{
    int64_t age = now_us() - smol_time_clock_status(&client->clock)->last_update_local_us;

    return age < 0 ? 0 : (uint32_t)(age / 1000000);
}


// The rest is taken up from config as it is used: the servers' names and the
// interval by check_settings().
bool smol_time_client_configure(SmolTimeClient *client, const SmolTimeConfig *wanted)
{
    bool moved = false;

    if (!config_ok(wanted))
    {
        return false;
    }
    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        int64_t delta = ((int64_t)wanted->asymmetry_us + wanted->offset_us[index]) -
                        ((int64_t)client->config.asymmetry_us + client->config.offset_us[index]);

        if (delta != 0)
        {
            smol_time_line_shift(&client->lines[index], delta);
            client->servers[index].sample.offset_us += delta;
            moved = true;
        }
    }
    keep_config(client, wanted);
    if (moved)
    {
        // The clock's own window holds the old samples: start it again. The
        // next update slews the clock by the change.
        smol_time_clock_new_reference(&client->clock);
        note_reference(client, SMOL_TIME_CHANGE_SETTING);
    }
    return true;
}


uint8_t smol_time_client_servers_in_use(const SmolTimeClient *client)
{
    return client->peer >= 0 ? client->combined_mask : 0;
}


bool smol_time_client_is_synced(const SmolTimeClient *client)
{
    return smol_time_clock_is_valid(&client->clock) &&
           update_age_s(client) <= 2U * client->max_interval_s + SYNC_SLACK_S;
}


bool smol_time_client_servers_disagree(const SmolTimeClient *client)
{
    return client->disagree;
}


bool smol_time_client_servers_split(const SmolTimeClient *client)
{
    return client->split;
}


bool smol_time_client_utc_at(const SmolTimeClient *client, int64_t local_us, int64_t *utc_us)
{
    if (!smol_time_clock_is_valid(&client->clock))
    {
        return false;
    }
    *utc_us = smol_time_clock_utc_us(&client->clock, local_us);
    return true;
}


bool smol_time_client_utc_now(const SmolTimeClient *client, uint32_t *utc_seconds)
{
    int64_t utc;

    if (!smol_time_client_utc_at(client, now_us(), &utc))
    {
        return false;
    }
    *utc_seconds = (uint32_t)(utc / 1000000);
    return true;
}


// The system clock follows the model, for anything using time() or TLS.
static void set_system_time(const SmolTimeClient *client)
{
    int64_t utc = smol_time_clock_utc_us(&client->clock, now_us());
    struct timeval value;

    value.tv_sec = (time_t)(utc / 1000000);
    value.tv_usec = (suseconds_t)(utc % 1000000);
    settimeofday(&value, NULL);
}


// The longest poll the compensation wants now, s, and why; 0 and "" for no wish.
static uint32_t wanted_poll_s(const SmolTimeClient *client, const char **reason)
{
    const char *why = "";
    uint32_t wanted_s = 0;

    if (client->compensation != NULL && client->compensation->longest_poll_s != NULL)
    {
        wanted_s =
            client->compensation->longest_poll_s(client->compensation->context, now_us(), &why);
    }
    *reason = wanted_s != 0 ? why : "";
    return wanted_s;
}


// That within the adaptive range; 0: none.
static uint32_t short_polls_s(const SmolTimeClient *client, uint32_t cap)
{
    if (cap == 0)
    {
        return 0;
    }
    cap = cap < client->max_interval_s ? cap : client->max_interval_s;
    return cap > POLL_MIN_S ? cap : POLL_MIN_S; // the longest is never less
}


static uint32_t shortest_poll_s(const SmolTimeSource *server)
{
    return server->rate_min_s > POLL_MIN_S ? server->rate_min_s : POLL_MIN_S;
}


/*
 * This server's interval. Each has its own (core/smol_time_poll.h), longer while
 * its line predicts its samples well and shorter while it does not, between
 * POLL_MIN_S and longest_s. The limits as they stand are applied here, as the
 * interval itself follows them only at its next sample. What a server has asked
 * for (RATE) comes before the longest.
 */
static uint32_t server_interval_s(const SmolTimeClient *client, const SmolTimeSource *server)
{
    uint32_t interval_s = smol_time_poll_interval_s(&server->poll);
    uint32_t shortest_s = shortest_poll_s(server);

    interval_s = interval_s < client->longest_s ? interval_s : client->longest_s;
    return interval_s > shortest_s ? interval_s : shortest_s;
}


// The followed server's; coasting, the longest.
static uint32_t followed_interval_s(const SmolTimeClient *client)
{
    return client->peer >= 0 ? server_interval_s(client, &client->servers[client->peer])
                             : client->longest_s;
}


static uint32_t next_delay_s(const SmolTimeClient *client, SmolTimeSource *server, bool good)
{
    uint32_t delay_s;

    if (!good)
    {
        delay_s = server->retry_s;
        server->retry_s = server->retry_s * 2U < server_interval_s(client, server)
                              ? server->retry_s * 2U
                              : server_interval_s(client, server);
        return delay_s;
    }
    server->retry_s = RETRY_FIRST_S;
    if (smol_time_clock_status(&client->clock)->frequency_samples < 2 && server->learn_step < 3 &&
        server->rate_min_s == 0)
    {
        delay_s = LEARN_FIRST_S << server->learn_step++;
        return delay_s < server_interval_s(client, server) ? delay_s
                                                           : server_interval_s(client, server);
    }
    return server_interval_s(client, server);
}


static void schedule_next(const SmolTimeClient *client, SmolTimeSource *server, bool good)
{
    uint32_t delay_s = next_delay_s(client, server, good); // keeps its own count either way

    server->next_poll_us = now_us() + (int64_t)delay_s * 1000000;
    server->due = server->resync;
}


static void start_pps(const SmolTimeClient *client)
{
    int64_t utc = smol_time_clock_utc_us(&client->clock, now_us());
    int64_t next_second = (utc / 1000000 + 1) * 1000000;

    smol_time_pps_start(smol_time_clock_local_us(&client->clock, next_second),
                        smol_time_clock_period_adjust_q16(&client->clock));
}


const char *smol_time_source_text(const char *host, const char *address,
                                  char text[SMOL_TIME_SOURCE_TEXT])
{
    if (address[0] == '\0' || strcasecmp(address, host) == 0)
    {
        snprintf(text, SMOL_TIME_SOURCE_TEXT, "%s", host);
    }
    else
    {
        snprintf(text, SMOL_TIME_SOURCE_TEXT, "%s (%s)", host, address);
    }
    return text;
}


static const char *server_text(const SmolTimeSource *server, char *text)
{
    return smol_time_source_text(server->host, server->address, text);
}


static const char *poll_failure(const SmolTimePollResult *poll)
{
    if (poll->dns_failed)
    {
        return "DNS lookup failed";
    }
    if (poll->last_result == SMOL_TIME_REPLY_OK)
    {
        return "no reply";
    }
    return smol_time_reply_name(poll->last_result);
}


// ---- Samples and selection -----------------------------------------------------

// An event, to whoever asked for them (smol_time_client_set_event_handler).
static void client_event(const SmolTimeClient *client, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
static void client_event(const SmolTimeClient *client, const char *format, ...)
{
    char text[SMOL_TIME_EVENT_TEXT];
    va_list args;

    if (client->event_handler == NULL)
    {
        return;
    }
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    client->event_handler(text, client->event_context);
}


// A correction to four figures, in the largest unit that leaves a whole part:
// "+56.70 us", "-5.185 ms", "+1.250 s".
#define INTERVAL_TEXT 32
static void interval_text(char text[INTERVAL_TEXT], int64_t us)
{
    static const char *const units[] = {"us", "ms", "s"};
    static const uint32_t powers[] = {1, 10, 100, 1000};
    uint64_t size = (uint64_t)(us < 0 ? -us : us);
    uint64_t scale = 1; // the unit, us

    for (int unit = 0; unit < 3; unit++, scale *= 1000U)
    {
        // As many decimals as fit once rounded, or the next unit; seconds may have none.
        for (int decimals = 3; decimals >= (unit < 2 ? 1 : 0); decimals--)
        {
            uint64_t rounded = (size * powers[decimals] + scale / 2U) / scale;

            if (rounded < 10000U || decimals == 0)
            {
                snprintf(text, INTERVAL_TEXT, "%c%.*f %s", us < 0 ? '-' : '+', decimals,
                         (double)rounded / powers[decimals], units[unit]);
                return;
            }
        }
    }
}


static const SmolTimeClockSample *latest(const SmolTimeSource *server)
{
    return &server->sample;
}


// A sample's offset against the clock as it now stands: the server's view
// of our error at the time it was taken.
static int64_t against_clock(const SmolTimeClient *client, const SmolTimeClockSample *sample)
{
    return sample->local_us + sample->offset_us -
           smol_time_clock_model_utc_us(&client->clock, sample->local_us);
}


// The server's line run on to now, against the clock: its
// view of our error now.
static int64_t line_against_clock(const SmolTimeClient *client, int index, int64_t now)
{
    return now + smol_time_line_offset_at(&client->lines[index], now) -
           smol_time_clock_model_utc_us(&client->clock, now);
}


// A line rather than the latest sample alone: three samples.
static bool has_line(const SmolTimeClient *client, int index)
{
    return smol_time_line_samples(&client->lines[index]) > 0;
}


/*
 * How far the truth may be from the server's line at now: at least half the
 * round trip (the path's lopsidedness could be all of it), half the server's root
 * delay and its root dispersion, and more as its samples age
 * (core/smol_time_line.h).
 */
static int64_t root_distance_us(const SmolTimeClient *client, int index, int64_t now)
{
    int64_t distance = smol_time_line_distance_us(&client->lines[index], now);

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
static int64_t rank_distance_us(const SmolTimeClient *client, int index, int64_t now)
{
    int64_t latest_us = client->servers[index].sample.local_us;

    return root_distance_us(client, index,
                            smol_time_line_settled(&client->lines[index], now) ? now : latest_us);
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
static int64_t sure_distance_us(const SmolTimeClient *client, int index, int64_t now)
{
    int64_t at_latest = root_distance_us(client, index, client->servers[index].sample.local_us);
    int64_t distance = root_distance_us(client, index, now);

    return at_latest < distance ? at_latest : distance;
}


static bool reachable(const SmolTimeClient *client, int index, int64_t now)
{
    const SmolTimeSource *server = &client->servers[index];
    // Its own interval may be longer than the longest (RATE).
    uint32_t interval_s = server_interval_s(client, server);
    int64_t limit_us =
        (2LL * (interval_s > client->max_interval_s ? interval_s : client->max_interval_s) +
         SYNC_SLACK_S) *
        1000000;

    return server->configured && server->count != 0 && (server->reach & REACH_RECENT) != 0 &&
           now - latest(server)->local_us <= limit_us;
}


/*
 * A server can be selected once it has a line (three samples): before that its
 * distance is mostly the time since it was polled, so whichever had answered last
 * looked best and the clock hopped between them for the first few minutes. Until
 * any server has a line, the one that set the clock is kept (select_server).
 */
static bool usable(const SmolTimeClient *client, int index, int64_t now)
{
    return reachable(client, index, now) && has_line(client, index);
}


/*
 * The server's latest sample to the clock, unless it has had it, with the
 * estimate to steer by: the servers' combined offset now (combine_servers(),
 * each server's line run on to now) and their combined frequency once
 * there is a line. The first sample of all sets the clock by itself.
 */
static void apply(SmolTimeClient *client, int index)
{
    SmolTimeSource *server = &client->servers[index];
    const SmolTimeClockSample *sample = latest(server);
    const SmolTimeClockStatus *status = smol_time_clock_status(&client->clock);
    SmolTimeClockEstimate estimate;
    SmolTimeClockAction action;
    int64_t now = now_us();
    bool estimated =
        smol_time_clock_is_valid(&client->clock) && client->selection.selected == index;

    if (server->count == 0 || server->applied_local_us == sample->local_us)
    {
        return;
    }
    if (estimated)
    {
        // The combined offset is our error now: UTC - local is that plus
        // the model's.
        estimate.offset_us = client->selection.combined_offset_us +
                             smol_time_clock_model_utc_us(&client->clock, now) - now;
        estimate.frequency_known = client->selection.frequency_known;
        estimate.frequency_ppb = (int32_t)llround(client->selection.combined_frequency_ppb);
        estimate.skew_ppb = (int32_t)llround(client->selection.combined_bound_ppb); // at most 7.4e6
        if (client->selection.combined > 1)
        {
            client->combined_updates++;
        }
    }
    if (client->fed_by != index)
    {
        if (client->fed_by != -1)
        {
            smol_time_clock_new_reference(&client->clock);
        }
        client->fed_by = index;
    }
    server->applied_local_us = sample->local_us;
    // A gentle correction is spread over about two polls: the next sample
    // replaces what is left of it.
    action = smol_time_clock_update(&client->clock, sample, now,
                                    (int64_t)followed_interval_s(client) * 2000000,
                                    estimated ? &estimate : NULL);
    set_system_time(client);
    if (action == SMOL_TIME_CLOCK_STEPPED)
    {
        char step[INTERVAL_TEXT];
        char name[SMOL_TIME_SOURCE_TEXT];

        if (status->steps == 1)
        {
            // The first: nothing before it to have stepped from.
            client_event(client, "clock set from %s", server_text(server, name));
        }
        else
        {
            interval_text(step, status->last_correction_us);
            client_event(client, "clock stepped by %s from %s (%u steps)", step,
                         server_text(server, name), (unsigned)status->steps);
        }
        start_pps(client);
    }
    else if (action == SMOL_TIME_CLOCK_SLEWED_FAST)
    {
        char slew[INTERVAL_TEXT];

        interval_text(slew, status->slew_us);
        client_event(client, "correcting %s at %d ppm", slew, SMOL_TIME_CLOCK_FAST_SLEW_PPM);
    }
}


/*
 * Chooses the server to follow (smol_time_select.h) after any poll, and gives the
 * clock that server's latest sample if it has not had it: fresh is the
 * server just polled. The first good sample of all sets the clock, there
 * being nothing to judge it against.
 */
static void note_combined(SmolTimeClient *client);
static void note_split(SmolTimeClient *client);
static void combine_servers(SmolTimeClient *client, int64_t now, bool followed_alone);


static void select_server(SmolTimeClient *client, int fresh)
{
    SmolTimeCandidate candidates[SMOL_TIME_SLOTS];
    int64_t now = now_us();
    int previous = client->peer;
    bool followed_alone = false;
    bool disagree;

    if (!smol_time_clock_is_valid(&client->clock))
    {
        if (fresh < 0 || client->servers[fresh].count == 0)
        {
            return;
        }
        client->peer = fresh;
        apply(client, fresh);
        previous = fresh;
    }
    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        SmolTimeSource *server = &client->servers[index];

        const SmolTimeLine *line = &client->lines[index];

        candidates[index].configured = server->configured && server->same_as == 0;
        candidates[index].usable = server->same_as == 0 && usable(client, index, now);
        if (server->count != 0)
        {
            server->jitter_us = (int64_t)llround(smol_time_line_scatter_us(line));
            server->offset_us = line_against_clock(client, index, now);
            server->distance_us = root_distance_us(client, index, now);
        }
        candidates[index].offset_us = server->offset_us;
        candidates[index].distance_us = server->distance_us;
        if (client->disagree && server->count != 0)
        {
            candidates[index].distance_us = sure_distance_us(client, index, now);
        }
        candidates[index].rank_us = server->count != 0 ? rank_distance_us(client, index, now) : 0;
        candidates[index].short_line = !smol_time_line_settled(line, now);
        candidates[index].sd_us = server->count != 0 ? smol_time_line_scatter_us(line) : 0;
    }
    smol_time_select(candidates, SMOL_TIME_SLOTS, client->peer, &client->selection);
    if (client->selection.usable == 0 && previous >= 0 && reachable(client, previous, now))
    {
        // None has a line yet: stay with the server followed (the one that
        // set the clock), steering by its samples alone.
        client->selection.selected = previous;
        client->selection.verdict[previous] = SMOL_TIME_VERDICT_SELECTED;
    }
    if (client->config.dhcp == SMOL_TIME_DHCP_PREFERRED &&
        (client->selection.verdict[DHCP_SLOT] == SMOL_TIME_VERDICT_CANDIDATE ||
         client->selection.verdict[DHCP_SLOT] == SMOL_TIME_VERDICT_SELECTED))
    {
        // DHCP's server preferred, as chronyd's prefer: followed while it
        // agrees with the majority, and the others not combined with it.
        if (client->selection.selected >= 0 && client->selection.selected != DHCP_SLOT)
        {
            client->selection.verdict[client->selection.selected] = SMOL_TIME_VERDICT_CANDIDATE;
        }
        client->selection.selected = DHCP_SLOT;
        client->selection.verdict[DHCP_SLOT] = SMOL_TIME_VERDICT_SELECTED;
        followed_alone = true;
    }
    combine_servers(client, now, followed_alone);
    smol_time_select_split(candidates, SMOL_TIME_SLOTS, &client->selection);
    note_combined(client);
    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        client->servers[index].verdict = client->selection.verdict[index];
    }

    client->peer = client->selection.selected;
    if (client->peer >= 0 && previous >= 0 && client->peer != previous)
    {
        note_reference(client, SMOL_TIME_CHANGE_FOLLOWED);
    }
    if (client->peer >= 0 && client->peer != previous)
    {
        char name[SMOL_TIME_SOURCE_TEXT];

        client_event(client, "following %s", server_text(&client->servers[client->peer], name));
    }
    else if (client->peer < 0 && previous >= 0)
    {
        client_event(client, "no server usable, coasting");
    }
    if (client->peer >= 0)
    {
        apply(client, client->peer);
    }

    disagree = !client->selection.majority && client->selection.usable >= 2;
    if (disagree != client->disagree)
    {
        client->disagree = disagree;
        client_event(client, disagree ? "servers DISAGREE, no majority" : "servers agree");
    }
    note_split(client);
}


/*
 * The selection's combined fields, from the servers that agree
 * (core/smol_time_combine.h): those settled and not far worse than the best, each
 * weighed by its scatter and its round trip. One that has joined leaves only at a
 * wider limit, so one near it does not come and go. Without a majority, or before
 * any is settled, the followed server alone.
 */
static void combine_servers(SmolTimeClient *client, int64_t now, bool followed_alone)
{
    SmolTimeSelection *selection = &client->selection;
    SmolTimeCombineInput input = {};
    SmolTimeCombineResult result;

    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        SmolTimeVerdict verdict = selection->verdict[index];

        input.lines[index] = client->servers[index].count != 0 ? &client->lines[index] : NULL;
        input.agrees[index] =
            (verdict == SMOL_TIME_VERDICT_SELECTED || verdict == SMOL_TIME_VERDICT_CANDIDATE) &&
            (!followed_alone || index == selection->selected);
    }
    input.followed = selection->selected; // -1, none followed: no answer
    input.majority = selection->majority;
    input.local_us = now;
    if (!smol_time_combine_update(&client->combine, &input, &result))
    {
        return;
    }
    selection->frequency_known = true;
    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        if (result.used & (1U << index))
        {
            selection->in_combined[index] = true;
            selection->combined++;
            selection->frequency_known = selection->frequency_known && has_line(client, index);
        }
    }
    selection->combined_offset_us =
        now + result.offset_us - smol_time_clock_model_utc_us(&client->clock, now);
    selection->combined_frequency_ppb = result.frequency_ppb;
    selection->combined_bound_ppb = result.frequency_bound_ppb;
}


/*
 * A split (smol_time_select_split()) kept for SPLIT_SELECTIONS selections in a row
 * before it is reported and the bound widened, and gone as long before it
 * is cleared: one odd poll does neither.
 */
static void note_split(SmolTimeClient *client)
{
    bool now = client->selection.split && !client->disagree;

    if (now)
    {
        client->split_count = client->selection.split_count;
        client->split_gap_us = client->selection.split_gap_us;
    }
    if (now == client->split)
    {
        client->split_run = 0;
        return;
    }
    if (++client->split_run < SPLIT_SELECTIONS)
    {
        return;
    }
    client->split_run = 0;
    client->split = now;
    if (now)
    {
        client_event(client,
                     "servers SPLIT: %d others agree %+.3f ms from the clock; bound widened",
                     client->split_count, (double)client->split_gap_us / 1000.0);
    }
    else
    {
        client_event(client, "servers no longer split");
    }
}


// "NTP: combining 1, 2" (server numbers) when the set combined changes,
// "NTP: combining 2 alone" when it falls to one: usually the followed server.
static void note_combined(SmolTimeClient *client)
{
    uint8_t mask = 0;

    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        if (client->selection.in_combined[index])
        {
            mask = (uint8_t)(mask | (1U << index));
        }
    }
    if (mask == client->combined_mask)
    {
        return;
    }
    if (client->combined_mask != 0 && mask != 0)
    {
        note_reference(client, SMOL_TIME_CHANGE_COMBINED);
    }
    client->combined_mask = mask;
    if (mask == 0)
    {
        return;
    }
    {
        char list[4 * SMOL_TIME_SLOTS] = "";
        size_t used = 0;

        for (int index = 0; index < SMOL_TIME_SLOTS; index++)
        {
            if (mask & (1U << index))
            {
                used += (size_t)snprintf(list + used, sizeof(list) - used, "%s%d",
                                         used != 0 ? ", " : "", index);
            }
        }
        client_event(client, "combining %s%s", list,
                     client->selection.combined == 1 ? " alone" : "");
    }
}


/*
 * A good sample to the server's line and poll interval. They start again for
 * another address (another server behind the name, another path), or a sample off
 * the server's line by more than a step (the server's time jumped): the old
 * samples would hold the line, and the clock, where it was.
 */
static void add_to_line(SmolTimeClient *client, int index, const SmolTimeClockSample *sample)
{
    SmolTimeSource *server = &client->servers[index];
    SmolTimeLine *line = &client->lines[index];
    SmolTimeLineSample entry;
    // With the crystal compensated: COMPENSATED_SPAN_S.
    uint32_t span_s =
        client->compensation != NULL && client->compensation->active(client->compensation->context)
            ? COMPENSATED_SPAN_S
            : 0U;

    if (server->stats_address[0] != '\0') // it has samples
    {
        int64_t off_line_us = sample->offset_us - smol_time_line_offset_at(line, sample->local_us);
        bool moved = strcmp(server->stats_address, server->address) != 0;

        if (moved)
        {
            // Another host, most likely (a pool's next address): any set
            // aside as this one's host are no longer known to be.
            release_twins_of(client, index, "that one now has another address");
        }
        if (moved || off_line_us > SMOL_TIME_CLOCK_STEP_US ||
            off_line_us < -SMOL_TIME_CLOCK_STEP_US)
        {
            reset_line(client, index);
            server->restarts++;
            if (client->peer == index)
            {
                note_reference(client, moved ? SMOL_TIME_CHANGE_ADDRESS : SMOL_TIME_CHANGE_RESTART);
            }
            if (client->fed_by == index)
            {
                // Another address, or a jump: the clock's window holds the
                // old path's samples, so it starts again at the next one
                // given to it, as when the server followed changes.
                client->fed_by = FED_BY_OTHER;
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
    smol_time_poll_set_limits(&server->poll, shortest_poll_s(server), client->longest_s);
    smol_time_poll_update(&server->poll, line, &entry);
    smol_time_line_add(line, &entry);
}


/*
 * A kiss-o'-death (stratum 0; its origin already matched our request, so
 * not spoofed off-path), as RFC 5905 7.4 asks. True if handled here (RATE,
 * DENY, RSTR): the poll is then scheduled by its code, not as a failure's
 * retry. Other codes are failures as before.
 */
static bool kissed(const SmolTimeClient *client, SmolTimeSource *server, const char *code)
{
    if (strcmp(code, "RATE") == 0)
    {
        server->kisses_rate++;
        uint32_t interval_s = server_interval_s(client, server);

        server->rate_min_s = interval_s < RATE_MAX_S / 2U ? interval_s * 2U : RATE_MAX_S;
        server->good_since_rate = 0;
        server->next_poll_us = now_us() + (int64_t)server_interval_s(client, server) * 1000000;
        server->due = false;
        client_event(client, "%s asks to be polled less often (RATE): every %lu s", server->host,
                     (unsigned long)server_interval_s(client, server));
        return true;
    }
    if (strcmp(code, "DENY") == 0 || strcmp(code, "RSTR") == 0)
    {
        server->kisses_refused++;
        server->refused = true;
        snprintf(server->refused_code, sizeof(server->refused_code), "%s", code);
        server->next_poll_us = now_us() + (int64_t)REFRESH_S * 1000000;
        server->due = false;
        client_event(client,
                     "%s refuses to serve (%s): not polled again for a week, or until its "
                     "setting changes, the network returns or ntp sync",
                     server->host, code);
        return true;
    }
    server->kisses_other++;
    return false;
}


// ---- The same host at two addresses ----------------------------------------------

/*
 * Two servers whose latest polls carry the same identity (smol_time_packet.h):
 * either's first or last reply against either's, as the polls nearest in
 * time are. The reference timestamp matched, or 0.
 */
static uint64_t identities_match(const SmolTimeSource *a, const SmolTimeSource *b)
{
    const SmolTimeIdentity *ours[2] = {&a->id_first, &a->id_last};
    const SmolTimeIdentity *theirs[2] = {&b->id_first, &b->id_last};

    for (int i = 0; i < 2; i++)
    {
        for (int j = 0; j < 2; j++)
        {
            if (smol_time_identity_same(ours[i], theirs[j]))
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
static bool same_host_check(SmolTimeClient *client, int index)
{
    SmolTimeSource *server = &client->servers[index];

    for (int other = 0; other < SMOL_TIME_SLOTS; other++)
    {
        SmolTimeSource *peer = &client->servers[other];
        uint64_t reference;

        if (other == index || !peer->configured || peer->same_as != 0 ||
            (reference = identities_match(server, peer)) == 0)
        {
            continue;
        }
        int low = index < other ? index : other;
        int high = index < other ? other : index;
        SmolTimeSource *twin = &client->servers[high];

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
            set_aside(client, high, low, SAME_HOST);
            if (high == index)
            {
                return true;
            }
        }
    }
    return false;
}


// Server index, set aside as the same host as another, polled again.
static void release_same_host(SmolTimeClient *client, int index, const char *why)
{
    SmolTimeSource *server = &client->servers[index];

    client_event(client, "server %d is no longer taken for the same host as server %d: %s", index,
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
static void release_twins_of(SmolTimeClient *client, int index, const char *why)
{
    for (int other = 0; other < SMOL_TIME_SLOTS; other++)
    {
        SmolTimeSource *server = &client->servers[other];

        if (other != index && server->same_as == index + 1 && server->same_how == SAME_HOST)
        {
            release_same_host(client, other, why);
        }
        else if (other != index && server->twin == index + 1)
        {
            server->twin = 0; // matches so far: with what it was, not what it is
            server->twin_matches = 0;
        }
    }
}


static void schedule_check(SmolTimeSource *server)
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
static void handle_check(SmolTimeClient *client, int index, const SmolTimePollResult *poll)
{
    SmolTimeSource *server = &client->servers[index];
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
    if (!reachable(client, kept, now_us()))
    {
        release_same_host(client, index, "that one is not reachable");
        return;
    }
    if (now_us() - client->servers[kept].identity_us > (int64_t)SAME_HOST_FRESH_S * 1000000)
    {
        // Not just after the kept server's poll: tells nothing either way.
        schedule_check(server);
        server->check_after_us = now_us();
        return;
    }
    if (poll->ok && identities_match(server, &client->servers[kept]) != 0)
    {
        server->check_misses = 0;
    }
    else if (++server->check_misses >= SAME_HOST_MISSES)
    {
        release_same_host(client, index, "not matched at its last checks");
        return;
    }
    schedule_check(server);
}


// After a good poll of server index: those set aside as its host whose
// check is due, polled next, while its identity is fresh.
static void start_checks_of(SmolTimeClient *client, int index)
{
    int64_t now = now_us();

    for (int other = 0; other < SMOL_TIME_SLOTS; other++)
    {
        SmolTimeSource *server = &client->servers[other];

        if (server->same_as == index + 1 && server->same_how == SAME_HOST &&
            now >= server->check_after_us)
        {
            server->due = true;
        }
    }
}


static void handle_poll(SmolTimeClient *client, int index, const SmolTimePollResult *poll)
{
    SmolTimeSource *server = &client->servers[index];
    SmolTimeClockSample sample;

    if (server->same_as != 0 && server->same_how == SAME_HOST)
    {
        handle_check(client, index, poll);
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
        if (poll->kiss[0] != '\0' && kissed(client, server, poll->kiss))
        {
            select_server(client, -1);
            return;
        }
        client_event(client, "poll of %s failed (%s%s%s)", server->host, poll_failure(poll),
                     poll->kiss[0] != '\0' ? " " : "", poll->kiss);
        schedule_next(client, server, false);
        if (!reachable(client, index, now_us()))
        {
            // Any set aside as its host: their addresses may be the paths that work.
            release_twins_of(client, index, "that one is not reachable");
        }
        select_server(client, -1);
        return;
    }
    server->good_polls++;
    server->refused = false;
    server->id_first = poll->first;
    server->id_last = poll->last;
    server->identity_us = now_us();
    if (same_host_check(client, index))
    {
        select_server(client, -1);
        return; // its sample is the other's, and set_aside has scheduled its check
    }
    start_checks_of(client, index);
    if (server->rate_min_s != 0 && ++server->good_since_rate >= RATE_EASE_POLLS)
    {
        // Answered at the slower rate for a while: the next faster one allowed.
        server->rate_min_s = server->rate_min_s / 2U > POLL_MIN_S ? server->rate_min_s / 2U : 0U;
        server->good_since_rate = 0;
    }
    // asymmetry_us: the ESP's own end of every path; offset_us: this
    // server's path.
    sample = poll->sample;
    sample.offset_us += client->config.asymmetry_us + client->config.offset_us[index];
    if (client->compensation != NULL)
    {
        if (index == client->peer && client->compensation->sample != NULL)
        {
            client->compensation->sample(client->compensation->context, sample.local_us,
                                         sample.offset_us, sample.delay_us, index);
        }
        // The compensation taken off: the lines and the model see what it
        // does not explain.
        sample.offset_us -=
            client->compensation->correction_us(client->compensation->context, sample.local_us);
    }
    server->measured_us =
        smol_time_clock_is_valid(&client->clock) ? against_clock(client, &sample) : 0;
    server->sample = sample;
    server->count++;
    add_to_line(client, index, &sample);
    select_server(client, index);
    schedule_next(client, server, true);
}


// ---- The ESP PPS ----------------------------------------------------------------

/*
 * The clock's bound at local_us, ns (smol_time_clock_uncertainty_ns()); UINT32_MAX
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
static uint32_t uncertainty_ns(const SmolTimeClient *client, int64_t local_us)
{
    uint32_t clock_ns = smol_time_clock_uncertainty_ns(&client->clock, local_us);
    int64_t ns = clock_ns;

    if (clock_ns == UINT32_MAX)
    {
        return UINT32_MAX;
    }
    if (client->split && !client->disagree)
    {
        int64_t gap_us = client->split_gap_us < 0 ? -client->split_gap_us : client->split_gap_us;

        ns += gap_us * 1000;
    }
    if (client->disagree)
    {
        for (int index = 0; index < SMOL_TIME_SLOTS; index++)
        {
            int64_t edge_us;

            if (client->servers[index].same_as != 0 || client->servers[index].count == 0 ||
                !usable(client, index, local_us))
            {
                continue;
            }
            edge_us = line_against_clock(client, index, local_us);
            edge_us =
                (edge_us < 0 ? -edge_us : edge_us) + root_distance_us(client, index, local_us);
            ns = edge_us * 1000 > ns ? edge_us * 1000 : ns;
        }
    }
    return ns >= (int64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)ns;
}


static SmolTimeLock lock_now(const SmolTimeClient *client, const SmolTimeClockStatus *status)
{
    if (smol_time_client_is_synced(client))
    {
        // LOCKED once the server followed has a settled line (its frequency is
        // known, not guessed from two or three samples).
        bool mature = client->peer >= 0
                          ? smol_time_line_settled(&client->lines[client->peer], now_us())
                          : status->frequency_samples != 0;

        return status->frequency_samples != 0 && mature ? SMOL_TIME_LOCK_LOCKED
                                                        : SMOL_TIME_LOCK_ACQUIRING;
    }
    return update_age_s(client) > FREE_RUN_AFTER_S ? SMOL_TIME_LOCK_FREE_RUNNING
                                                   : SMOL_TIME_LOCK_HOLDOVER;
}


static void note_edge(SmolTimeClient *client, const SmolTimePpsEdge *pps)
{
    SmolTimeEdge *edge = &client->edge;
    const SmolTimeClockStatus *status = smol_time_clock_status(&client->clock);
    int64_t now = now_us();
    int64_t utc = smol_time_clock_utc_us(&client->clock, pps->local_us);
    int64_t second = (utc + 500000) / 1000000;

    // A step after the first (which set the clock) moves the reference too.
    if (status->steps > client->steps_seen)
    {
        if (client->steps_seen != 0)
        {
            note_reference(client, SMOL_TIME_CHANGE_STEP);
        }
        client->steps_seen = status->steps;
    }
    *edge = SmolTimeEdge();
    edge->sequence = pps->sequence;
    edge->utc_seconds = (uint32_t)second;
    edge->phase_ns = (int32_t)((utc - second * 1000000) * 1000);
    edge->uncertainty_ns = uncertainty_ns(client, pps->local_us);
    edge->correcting = smol_time_clock_correcting(&client->clock, pps->local_us);
    edge->synced = smol_time_client_is_synced(client);
    edge->lock = lock_now(client, status);
    edge->updated = status->updates != 0;
    edge->last_update_utc = (uint32_t)(status->last_update_utc_us / 1000000);
    edge->update_age_us = now - status->last_update_local_us;
    edge->round_trip_us = status->last.delay_us;
    edge->last_offset_us = status->last_error_us;
    edge->interval_s = followed_interval_s(client);
    edge->frequency_known = status->frequency_samples != 0;
    edge->frequency_ppb = status->frequency_ppb;
    edge->compensation_ppb = client->compensation != NULL
                                 ? client->compensation->rate_ppb(client->compensation->context)
                                 : 0;
    edge->followed = client->peer;
    edge->combined = smol_time_client_servers_in_use(client);
    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        if (usable(client, index, now))
        {
            edge->usable = (uint8_t)(edge->usable | (1U << index));
        }
    }
    edge->disagree = client->disagree;
    edge->split = client->split;
    edge->reference_changes = client->reference_changes;
    edge->change = client->change_cause;
    edge->reference_changed_utc = client->reference_changed_utc;
    client->edge_ready = true;
}


static void service_pps(SmolTimeClient *client)
{
    SmolTimePpsEdge edge;

    if (!smol_time_pps_take(&edge) || !smol_time_clock_is_valid(&client->clock))
    {
        return;
    }
    client->edges++;
    note_edge(client, &edge);
    // The next edge: the next whole UTC second after this one.
    smol_time_pps_plan(
        smol_time_clock_local_us(&client->clock, ((int64_t)client->edge.utc_seconds + 1) * 1000000),
        smol_time_clock_period_adjust_q16(&client->clock));
}


// ---- Polling --------------------------------------------------------------------

// A poll of server index at address, by the client task.
static void start_poll(SmolTimeClient *client, int index, const IPAddress *address)
{
    SmolTimeSource *server = &client->servers[index];
    SmolTimeAddress target;
    IPAddress copy = *address;

    memset(&target, 0, sizeof(target));
    target.ipv6 = copy.type() == IPv6;
    memcpy(target.bytes, &copy[0], target.ipv6 ? 16 : 4);
    target.zone = copy.zone();
    snprintf(server->address, sizeof(server->address), "%s", copy.toString().c_str());
    if (smol_time_request_poll(&target))
    {
        client->polling = index;
    }
}


/*
 * The longest interval changed (interval_s set, or short polls asked for). Cut,
 * polls already scheduled would otherwise stand (a day, say, after going to
 * 128 s). Each one still to come is brought in by the ratio of its server's
 * interval now to before, so they keep their spread rather than all falling due at
 * once, and none is left further off than its interval; retries' back-off is
 * capped at it. Raised, nothing moves: each interval lengthens by its usual rule.
 */
static void set_longest_poll(SmolTimeClient *client, uint32_t longest_s)
{
    uint32_t before_s[SMOL_TIME_SLOTS];
    int64_t now = now_us();

    if (longest_s == client->longest_s)
    {
        return;
    }
    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        before_s[index] = server_interval_s(client, &client->servers[index]);
    }
    client->longest_s = longest_s;
    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        SmolTimeSource *server = &client->servers[index];
        uint32_t interval_s = server_interval_s(client, server);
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


// interval_s, or less while the temperature compensation wants short polls.
static void update_longest_poll(SmolTimeClient *client)
{
    uint32_t cap = short_polls_s(client, client->short_polls_s);

    set_longest_poll(client, cap != 0 ? cap : client->max_interval_s);
}


// A server's setting changed: it starts again.
static void check_settings(SmolTimeClient *client)
{
    if (client->max_interval_s != client->config.interval_s)
    {
        client->max_interval_s = client->config.interval_s;
        update_longest_poll(client);
    }
    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        if (index != client->polling && index != client->resolving &&
            strcmp(client->servers[index].host, slot_host(client, index)) != 0)
        {
            reset_server(client, index);
            select_server(client, -1);
        }
    }
}


static void take_result(SmolTimeClient *client, bool network_up)
{
    SmolTimePollResult poll;
    SmolTimeSource *server;

    if (client->polling < 0 || !smol_time_request_take(&poll))
    {
        return;
    }
    server = &client->servers[client->polling];
    if (strcmp(server->host, slot_host(client, client->polling)) != 0)
    {
        client->polling = -1; // changed while it was polled: check_settings resets it
        return;
    }
    // No reply at all, rather than a refusal (a kiss) or a bad reply: the
    // address family may not route. The other, if there is one.
    bool silent = !poll.ok && poll.kiss[0] == '\0' && poll.last_result == SMOL_TIME_REPLY_OK;
    int index = client->polling;

    client->polling = -1;
    if (client->network->note_result != NULL)
    {
        client->network->note_result(server->targets[server->target], !silent,
                                     client->network->context);
    }
    if (silent && server->target + 1 < server->target_count && network_up)
    {
        server->target++;
        server->fallbacks++;
        client_event(client, "no reply from %s, trying %s", poll.address,
                     server->targets[server->target].toString().c_str());
        start_poll(client, index, &server->targets[server->target]);
        return;
    }
    handle_poll(client, index, &poll);
}


/*
 * The server's addresses: both families, the preferred first
 * (smol_time_network.h), looked up by the client task (smol_time_request.h) so a slow
 * DNS server never holds up the loop. Looked up once and kept, as chronyd
 * keeps a source's address: a pool or anycast name gives another address
 * almost every time, and each new address restarts the server's
 * statistics, so a server looked up at every poll never had a line
 * (uk.pool.ntp.org restarted 22 times in 23 polls). Looked up again only:
 *
 *   - with none yet, or after the network came back;
 *   - after RESOLVE_FAILURES polls in a row without a good sample (the
 *     address may have gone), taking the first address the name now gives;
 *   - once every REFRESH_S, a week (chronyd's refresh is two weeks), staying
 *     on the address in use if the name still gives it.
 *
 * True if a lookup is wanted before this poll. DHCP's server needs none:
 * the latest lease's is read here.
 */
static bool lookup_wanted(SmolTimeClient *client, int index)
{
    SmolTimeSource *server = &client->servers[index];
    int64_t now = now_us();
    bool have = server->target_count > 0;

    if (index == DHCP_SLOT)
    {
        // DHCP's server: no lookup, but the latest lease's, read each poll
        // (a new lease may offer another; its statistics then restart).
        IPAddress offered;

        if (dhcp_server(client, &offered) && (!have || !(server->targets[0] == offered)))
        {
            server->targets[0] = offered;
            server->target_count = 1;
            server->target = 0;
            server->resolves++;
            server->resolved_us = now;
        }
        return false;
    }
    return !have || server->resolve || server->failures >= RESOLVE_FAILURES ||
           now - server->resolved_us >= (int64_t)REFRESH_S * 1000000;
}


/*
 * A lookup's addresses (count of them, 0 if the name did not resolve) taken
 * on: if none, the kept addresses are polled, for now.
 */
static void apply_lookup(SmolTimeClient *client, int index, const IPAddress *fresh, int count)
{
    SmolTimeSource *server = &client->servers[index];
    IPAddress current;
    bool have = server->target_count > 0;
    bool failing = server->failures >= RESOLVE_FAILURES;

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
static int same_address_as(const SmolTimeClient *client, int index, const IPAddress *address)
{
    for (int other = 0; other < index; other++)
    {
        const SmolTimeSource *server = &client->servers[other];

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
static void set_aside(SmolTimeClient *client, int index, int other, SameHow how)
{
    SmolTimeSource *server = &client->servers[index];
    char name[SMOL_TIME_SOURCE_TEXT];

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
    server->verdict = SMOL_TIME_VERDICT_NONE;
    reset_line(client, index);
    if (client->peer == index)
    {
        client->peer = -1;
    }
    if (client->fed_by == index)
    {
        client->fed_by = FED_BY_OTHER;
    }
    if (how == SAME_HOST)
    {
        // Polled now and then (handle_check), to see that it still is.
        server->aside_at = server->targets[server->target];
        schedule_check(server);
        client_event(client,
                     "%s is the same host as server %d (its replies match): not used, checked "
                     "every %u h",
                     server_text(server, name), other, SAME_HOST_CHECK_S / 3600U);
    }
    else
    {
        client_event(client, "%s is the same address as server %d: not polled",
                     server_text(server, name), other);
    }
    // Any set aside as this one's host: found again against the one kept.
    release_twins_of(client, index, "that one is set aside too");
    if (client->config.offset_us[index] != client->config.offset_us[other])
    {
        // One path, two corrections: server other's is the one used. Not
        // carried over, so which applies never depends on what DHCP offers.
        client_event(client, "server %d's offset %+ld us is not used: server %d's (%+ld us) is",
                     index, (long)client->config.offset_us[index], other,
                     (long)client->config.offset_us[other]);
    }
}


// The server to poll next: due, the longest overdue first.
static int next_due(const SmolTimeClient *client)
{
    int64_t now = now_us();
    int chosen = -1;

    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        const SmolTimeSource *server = &client->servers[index];

        if (!server->configured || (!server->due && now < server->next_poll_us))
        {
            continue;
        }
        if (index == DHCP_SLOT && server->target_count == 0)
        {
            IPAddress offered;

            if (!dhcp_server(client, &offered))
            {
                continue; // none offered (yet): nothing to poll
            }
        }
        if (chosen < 0 || (server->due && !client->servers[chosen].due) ||
            (server->due == client->servers[chosen].due &&
             server->next_poll_us < client->servers[chosen].next_poll_us))
        {
            chosen = index;
        }
    }
    return chosen;
}


// Short polls asked for (the compensation): in at once, not from the next
// adaptation, which could be an interval away. After their end each
// interval lengthens by the usual rule.
static void short_polls_now(SmolTimeClient *client)
{
    const char *reason;
    uint32_t wanted_s = wanted_poll_s(client, &reason);

    if (wanted_s != client->short_polls_s || strcmp(reason, client->short_polls_reason) != 0)
    {
        if (wanted_s != 0)
        {
            client_event(client, "short polls: %s, %lu s", reason,
                         (unsigned long)short_polls_s(client, wanted_s));
        }
        else
        {
            client_event(client, "short polls end");
        }
        client->short_polls_s = wanted_s;
        client->short_polls_reason = reason;
    }
    update_longest_poll(client);
}


static void poll_now(SmolTimeClient *client, int index);


// A lookup finished: its addresses taken on, and the poll it was for
// started (the client is free again).
static void take_lookup(SmolTimeClient *client, bool network_up)
{
    IPAddress fresh[SMOL_TIME_ADDRESSES];
    int count = 0;
    int index = client->resolving;

    if (index < 0 || !smol_time_request_take_addresses(fresh, &count))
    {
        return;
    }
    client->resolving = -1;
    if (strcmp(client->resolving_host, slot_host(client, index)) != 0 ||
        strcmp(client->servers[index].host, slot_host(client, index)) != 0)
    {
        return; // changed while it was looked up: check_settings resets it
    }
    apply_lookup(client, index, fresh, count);
    if (!network_up)
    {
        client->servers[index].due = true; // polled once the network is back
        return;
    }
    poll_now(client, index);
}


void smol_time_client_service(SmolTimeClient *client, bool network_up)
{
    SmolTimeSource *server;
    int index;

    if (!client->started)
    {
        return;
    }
    short_polls_now(client);
    check_settings(client);
    take_result(client, network_up);
    take_lookup(client, network_up);
    service_pps(client);

    if (!network_up)
    {
        for (index = 0; index < SMOL_TIME_SLOTS; index++)
        {
            client->servers[index].due = true;     // poll as soon as it is back,
            client->servers[index].resolve = true; // the addresses may have changed
        }
        client->polled_on_link = false;
        client->network_was_up = false;
        return;
    }
    if (!client->network_was_up)
    {
        client->network_was_up = true;
        client->network_up_ms = millis();
    }
    // The first poll on this link: once there is a global IPv6 address, or
    // it is clear there will not be one soon (an IPv4-only network).
    if (!client->polled_on_link && ipv6_pending(client) &&
        millis() - client->network_up_ms < IPV6_WAIT_MS)
    {
        return;
    }
    if (client->polling >= 0 || client->resolving >= 0 || smol_time_request_busy())
    {
        return;
    }
    index = next_due(client);
    if (index < 0)
    {
        return;
    }
    server = &client->servers[index];
    client->polled_on_link = true;
    server->due = false;
    server->resync = false;
    if (lookup_wanted(client, index))
    {
        if (smol_time_request_resolve(server->host))
        {
            // Polled once its addresses are in (take_lookup).
            client->resolving = index;
            snprintf(client->resolving_host, sizeof(client->resolving_host), "%s", server->host);
        }
        else
        {
            server->due = true; // the client busy after all: the next pass
        }
        return;
    }
    poll_now(client, index);
}


// A server's poll, its addresses in hand (or none: a failed poll).
static void poll_now(SmolTimeClient *client, int index)
{
    SmolTimeSource *server = &client->servers[index];

    if (server->target_count == 0)
    {
        SmolTimePollResult failed;

        memset(&failed, 0, sizeof(failed));
        failed.dns_failed = true;
        handle_poll(client, index, &failed);
        return;
    }
    int other = same_address_as(client, index, &server->targets[server->target]);
    if (other >= 0)
    {
        // Checked again at its next poll time, in case either has moved.
        set_aside(client, index, other, SAME_ADDRESS);
        schedule_next(client, server, true);
        return;
    }
    if (server->same_as != 0 && server->same_how == SAME_ADDRESS)
    {
        client_event(client, "server %d is no longer the same address as server %d", index,
                     server->same_as - 1);
        server->same_as = 0;
    }
    if (server->same_as != 0 && server->same_how == SAME_HOST &&
        !(server->targets[server->target] == server->aside_at))
    {
        // Looked up again (the network came back, the weekly refresh) and
        // given another address: a pool's, almost certainly another host.
        // Polled as itself from now, rather than after three checks.
        release_same_host(client, index, "its name now gives another address");
    }
    start_poll(client, index,
               &server->targets[server->target]); // a check, if still set aside as SAME_HOST
}


bool smol_time_client_take_edge(SmolTimeClient *client, SmolTimeEdge *edge)
{
    if (!client->edge_ready)
    {
        return false;
    }
    *edge = client->edge;
    client->edge_ready = false;
    return true;
}


uint32_t smol_time_client_reference_changes(const SmolTimeClient *client)
{
    return client->reference_changes;
}


// ---- Its status ----------------------------------------------------------------------

void smol_time_client_status(const SmolTimeClient *client, SmolTimeStatus *status)
{
    const SmolTimeRequestStats *stats = smol_time_request_stats();
    const char *reason;
    uint32_t wanted_s = wanted_poll_s(client, &reason);

    *status = SmolTimeStatus();
    status->valid = smol_time_clock_is_valid(&client->clock);
    status->synced = smol_time_client_is_synced(client);
    status->uncertainty_ns = UINT32_MAX;
    if (smol_time_client_utc_now(client, &status->utc_seconds))
    {
        status->uncertainty_ns = uncertainty_ns(client, now_us());
    }
    status->update_age_s = update_age_s(client);
    status->clock = *smol_time_clock_status(&client->clock);
    status->drift_ppb = smol_time_clock_drift_ppb(&client->clock);

    status->followed = client->peer;
    for (int index = 0; index < SMOL_TIME_SLOTS; index++)
    {
        status->servers += client->servers[index].configured ? 1 : 0;
        status->falsetickers +=
            client->servers[index].verdict == SMOL_TIME_VERDICT_FALSETICKER ? 1 : 0;
        status->unusable += client->servers[index].verdict == SMOL_TIME_VERDICT_UNUSABLE ? 1 : 0;
        status->offset_us[index] = client->config.offset_us[index];
    }
    status->disagree = client->disagree;
    status->split = client->split;
    status->split_count = client->split_count;
    status->split_gap_us = client->split_gap_us;
    status->combined = client->selection.combined;
    status->combined_offset_us = client->selection.combined_offset_us;
    status->combined_updates = client->combined_updates;
    if (client->peer >= 0)
    {
        status->followed_combined = client->selection.in_combined[client->peer];
        status->followed_offset_us = client->servers[client->peer].offset_us;
    }

    status->interval_s = followed_interval_s(client);
    status->max_interval_s = client->max_interval_s;
    status->short_polls_s = short_polls_s(client, wanted_s);
    status->short_polls_reason = reason;
    status->polls = stats->polls;
    status->good_polls = stats->good_polls;
    status->exchanges = stats->exchanges;
    status->timeouts = stats->timeouts;

    status->reference_changes = client->reference_changes;
    status->change = client->change_cause;
    status->reference_changed_utc = client->reference_changed_utc;
    status->asymmetry_us = client->config.asymmetry_us;
    status->edges = client->edges;
    status->last_edge_phase_ns = client->edge.phase_ns;
}


// From the oldest sample in the line to the newest. The library has no call for
// it, so this reads its private fields.
static int64_t line_span_us(const SmolTimeLine *line)
{
    return line->used > 0 ? line->samples[line->held - 1].local_us -
                                line->samples[line->held - line->used].local_us
                          : 0;
}


bool smol_time_client_source_status(const SmolTimeClient *client, int index,
                                    SmolTimeSourceStatus *status)
{
    const SmolTimeSource *server;
    const SmolTimeLine *line;
    int64_t now = now_us();

    *status = SmolTimeSourceStatus();
    status->same_as = -1;
    status->twin = -1;
    if (index < 0 || index >= SMOL_TIME_SLOTS || !client->servers[index].configured)
    {
        return false;
    }
    server = &client->servers[index];
    line = &client->lines[index];
    status->configured = true;
    snprintf(status->host, sizeof(status->host), "%s", server->host);
    snprintf(status->address, sizeof(status->address), "%s", server->address);
    status->verdict = server->verdict;
    status->combined = client->selection.in_combined[index];
    status->interval_s = server_interval_s(client, server);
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
    if (has_line(client, index))
    {
        status->have_line = true;
        status->line_samples = smol_time_line_samples(line);
        status->line_span_us = line_span_us(line);
        status->line_frequency_ppb = smol_time_line_frequency_ppb(line);
        status->line_bound_ppb = smol_time_line_frequency_bound_ppb(line);
        status->line_offset_us =
            smol_time_clock_is_valid(&client->clock) ? line_against_clock(client, index, now) : 0;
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

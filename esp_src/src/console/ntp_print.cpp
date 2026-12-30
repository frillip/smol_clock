#include "ntp_print.h"

#include <esp_timer.h>

#include "../pic/ntp_report.h"
#include "../settings/ntp_settings.h"
#include <smol_time_pps.h>
#include "../util/time_text.h"
#include "console.h"

// How the servers stand together, after "; ": nothing with only one.
static void print_agreement(Stream *output, const SmolTimeStatus *ntp)
{
    if (ntp->servers < 2)
    {
        return;
    }
    output->printf("; %d servers", ntp->servers);
    if (ntp->disagree)
    {
        output->printf(", DISAGREE");
    }
    else if (ntp->split)
    {
        output->printf(", SPLIT");
    }
    else if (ntp->falsetickers != 0)
    {
        output->printf(", %d FALSETICKER", ntp->falsetickers);
    }
    if (ntp->unusable != 0)
    {
        output->printf(", %d UNUSABLE", ntp->unusable);
    }
}

static void print_clock_line(Stream *output, const SmolTimeStatus *ntp, const char *label)
{
    output->printf("%s", label);
    if (!ntp->valid)
    {
        output->printf("not set\n");
        return;
    }
    time_print_utc(output, ntp->utc_seconds);
    if (ntp->uncertainty_ns == UINT32_MAX)
    {
        output->printf(" +/- over 4.29 s");
    }
    else
    {
        output->printf(" +/-");
        time_print_ns(output, ntp->uncertainty_ns);
    }
    output->printf(", %s%s\n", ntp->synced ? "synced" : "NOT SYNCED",
                   ntp_pic_report() ? "" : ", NOT SENT TO THE PIC (ntp pic off)");
}

// The server followed, by its name and address.
static void print_followed(Stream *output, const SmolTimeStatus *ntp)
{
    SmolTimeSourceStatus server;
    char name[SMOL_TIME_SOURCE_TEXT];

    smol_time_client_source_status(&clock_ntp, ntp->followed, &server);
    output->printf("%s, stratum %u", smol_time_source_text(server.host, server.address, name),
                   ntp->clock.last.stratum);
}

// Two lines: the ESP's time and how well it is known, as the PIC's UTC
// line; then the server followed and how the others stand.
static void print_brief(Stream *output, const SmolTimeStatus *ntp)
{
    print_clock_line(output, ntp, "NTP:      ");
    output->printf("Server:   ");
    if (ntp->followed >= 0)
    {
        print_followed(output, ntp);
        output->printf(", updated ");
        time_print_duration(output, ntp->update_age_s);
        output->printf(" ago");
    }
    else
    {
        output->printf("NONE usable");
    }
    print_agreement(output, ntp);
    output->printf("\n");
}

static void print_us(Stream *output, int64_t us, bool plus)
{
    char text[TIME_NS_TEXT];

    time_format_ns(text, us * 1000, plus);
    output->printf(" %10s", text);
}

// ntp -v: what each server's polls have come to.
static void print_server_counts(Stream *output, int index, const SmolTimeSourceStatus *server)
{
    output->printf("  %d: %lu polls (%lu good), %lu to the other address family, "
                   "resolved %lu times, %lu DNS failures, statistics restarted %lu times",
                   index, (unsigned long)server->polls, (unsigned long)server->good_polls,
                   (unsigned long)server->fallbacks, (unsigned long)server->resolves,
                   (unsigned long)server->dns_failures, (unsigned long)server->restarts);
    if (server->kisses_rate + server->kisses_refused + server->kisses_other != 0)
    {
        output->printf("; kisses: %lu RATE, %lu DENY or RSTR, %lu other",
                       (unsigned long)server->kisses_rate, (unsigned long)server->kisses_refused,
                       (unsigned long)server->kisses_other);
    }
    if (server->rate_min_s != 0)
    {
        output->printf("; at least %lu s between polls (RATE)", (unsigned long)server->rate_min_s);
    }
    if (server->refused)
    {
        output->printf("; REFUSED (%s), not polled", server->refused_code);
    }
    if (server->same_as >= 0 && server->same_host)
    {
        output->printf("; same host as server %d, checked %lu times (%u not matched), next "
                       "in %lu min",
                       server->same_as, (unsigned long)server->checks, server->check_misses,
                       (unsigned long)(server->next_check_s / 60U));
    }
    else if (server->twin >= 0)
    {
        output->printf("; replies matched server %d's %u times", server->twin,
                       server->twin_matches);
    }
    if (server->failure != NULL)
    {
        output->printf("; last poll failed (%s%s%s)", server->failure,
                       server->failure_kiss[0] != '\0' ? " " : "", server->failure_kiss);
    }
    output->printf("\n");
}

/*
 * Like chronyc sources: * the server followed, + one that agrees and is
 * combined, - one that agrees but is not (not settled, or far worse than the best;
 * the followed one may be left out so too: ntp tracking), x one
 * the others outvote (or, without a majority, do not vouch for), ? one
 * without a recent good sample. Reach is the last eight polls in octal, as
 * chronyc shows it (377: all good). Offset is the latest sample's, against
 * the clock when it came; +/- its root distance now.
 */
void ntp_print_sources(Stream *output, bool verbose)
{
    SmolTimeStatus ntp;
    SmolTimeSourceStatus server;

    smol_time_client_status(&clock_ntp, &ntp);
    output->printf("  # %-24s %2s %6s %5s %6s %10s %10s", "Server", "St", "Poll", "Reach", "LastRx",
                   "Offset", "+/-");
    if (verbose)
    {
        output->printf(" %10s %10s", "Delay", "Jitter");
    }
    output->printf("  Address\n");
    for (int index = 0; index <= SMOL_TIME_SERVERS; index++)
    {
        char age[TIME_AGE_TEXT];

        if (!smol_time_client_source_status(&clock_ntp, index, &server))
        {
            if (verbose)
            {
                output->printf("  %d -\n", index);
            }
            continue;
        }
        output->printf(
            "%c %d %-24.24s",
            server.same_as >= 0 ? '=' : smol_time_verdict_marker(server.verdict, server.combined),
            index, server.host);
        if (!server.have_sample)
        {
            output->printf(" %2s %5lus %5o %6s %10s %10s", "-", (unsigned long)server.interval_s,
                           server.reach, "-", "-", "-");
            if (verbose)
            {
                output->printf(" %10s %10s", "-", "-");
            }
        }
        else
        {
            time_format_age(age, server.sample_age_s);
            output->printf(" %2u %5lus %5o %6s", server.stratum, (unsigned long)server.interval_s,
                           server.reach, age);
            print_us(output, server.offset_us, true);
            print_us(output, server.distance_us, false);
            if (verbose)
            {
                print_us(output, server.delay_us, false);
                print_us(output, server.jitter_us, false);
            }
        }
        output->printf("  %s", server.address[0] != '\0' ? server.address : "-");
        if (server.same_as >= 0)
        {
            int other = server.same_as;

            output->printf(server.same_host ? ", same host as server %d" : ", as server %d", other);
            if (ntp.offset_us[index] != ntp.offset_us[other])
            {
                output->printf(" (its offset %+ld us used, not %+ld)", (long)ntp.offset_us[other],
                               (long)ntp.offset_us[index]);
            }
        }
        output->printf("\n");
    }
    if (ntp.disagree)
    {
        output->printf("Servers DISAGREE: no majority, following the one in use\n");
    }
    else if (ntp.split)
    {
        output->printf("Servers SPLIT: %d others agree %+.3f ms from the clock; following the "
                       "one in use, the bound widened by the gap\n",
                       ntp.split_count, (double)ntp.split_gap_us / 1000.0);
    }
    if (!verbose)
    {
        return;
    }
    ntp_print_stats(output);
    for (int index = 0; index <= SMOL_TIME_SERVERS; index++)
    {
        if (smol_time_client_source_status(&clock_ntp, index, &server))
        {
            print_server_counts(output, index, &server);
        }
    }
}

/*
 * Each server's line. Used: samples in the line, Span: from the oldest of them to
 * the latest, Freq: the line's slope as the ESP's frequency error (+ = fast),
 * Bound: how far off that may be for the samples' noise, Offset: the line now
 * against the clock (with no line yet, the latest sample when it was taken),
 * Scatter: the typical error of one fast exchange about it.
 */
void ntp_print_stats(Stream *output)
{
    SmolTimeSourceStatus server;

    output->printf("  # %-24s %4s %6s %10s %10s %10s %10s\n", "Server", "Used", "Span", "Freq ppm",
                   "Bound ppm", "Offset", "Scatter");
    for (int index = 0; index <= SMOL_TIME_SERVERS; index++)
    {
        char span[TIME_AGE_TEXT];

        if (!smol_time_client_source_status(&clock_ntp, index, &server) || !server.have_sample)
        {
            continue;
        }
        time_format_age(span, (uint32_t)(server.line_span_us / 1000000));
        output->printf("  %d %-24.24s %4d %6s", index, server.host, server.line_samples, span);
        if (server.have_line)
        {
            output->printf(" %+10.3f %10.3f", -server.line_frequency_ppb / 1000.0,
                           server.line_bound_ppb / 1000.0);
            print_us(output, server.line_offset_us, true);
            print_us(output, server.jitter_us, false);
        }
        else
        {
            // Its latest sample as it was taken: run on to now without a
            // frequency, it would drift off at the crystal's error.
            output->printf(" %10s %10s", "-", "-");
            print_us(output, server.offset_us, true);
            output->printf(" %10s", "-");
        }
        output->printf("\n");
    }
}

static const char *change_name(SmolTimeChange change)
{
    switch (change)
    {
        case SMOL_TIME_CHANGE_FOLLOWED: return "another server followed";
        case SMOL_TIME_CHANGE_ADDRESS: return "the followed server's new address";
        case SMOL_TIME_CHANGE_RESTART: return "the followed server's line restarted";
        case SMOL_TIME_CHANGE_COMBINED: return "the servers combined";
        case SMOL_TIME_CHANGE_STEP: return "a step";
        case SMOL_TIME_CHANGE_SETTING: return "a setting";
        case SMOL_TIME_CHANGE_NONE: break;
    }
    return "none";
}

// Like chronyc tracking: the server followed and the clock's state.
static void print_tracking(Stream *output, const SmolTimeStatus *ntp)
{
    const SmolTimeClockStatus *clock = &ntp->clock;
    int64_t slewing_us = clock->slew_end_us - esp_timer_get_time();

    output->printf("Server:    ");
    if (ntp->followed >= 0)
    {
        output->printf("%d ", ntp->followed);
        print_followed(output, ntp);
    }
    else
    {
        output->printf("NONE usable");
    }
    print_agreement(output, ntp);
    output->printf("\n");
    if (ntp->combined > 1 || (ntp->followed >= 0 && !ntp->followed_combined))
    {
        output->printf("Combined:  %d server%s, offset ", ntp->combined,
                       ntp->combined == 1 ? "" : "s");
        time_print_ns(output, ntp->combined_offset_us * 1000);
        output->printf(" (the followed one's ");
        time_print_ns(output, ntp->followed_offset_us * 1000);
        output->printf("); %lu updates combined\n", (unsigned long)ntp->combined_updates);
    }
    print_clock_line(output, ntp, "Clock:     ");
    if (!ntp->valid)
    {
        return;
    }
    output->printf("Updated:   ");
    time_print_utc(output, (uint32_t)(clock->last_update_utc_us / 1000000));
    output->printf(", ");
    time_print_duration(output, ntp->update_age_s);
    output->printf(" ago\nLast:      sample ");
    time_print_ns(output, clock->last_error_us * 1000);
    output->printf(", correction ");
    time_print_ns(output, clock->last_correction_us * 1000);
    output->printf(", round trip ");
    time_print_ns(output, clock->last.delay_us * 1000);
    output->printf("\nRoot:      delay ");
    time_print_ns(output, (int64_t)clock->last.root_delay_us * 1000);
    output->printf(", dispersion ");
    time_print_ns(output, (int64_t)clock->last.root_dispersion_us * 1000);
    output->printf("\nFrequency: %+.3f ppm", -(float)clock->frequency_ppb / 1000.0f);
    if (clock->skew_ppb >= 0)
    {
        output->printf(", skew %.3f (%lu estimates, the servers' lines)",
                       (float)clock->skew_ppb / 1000.0f, (unsigned long)clock->frequency_samples);
    }
    else
    {
        if (clock->frequency_samples != 0 && clock->frequency_error_ppb >= 0)
        {
            output->printf(" +/- %.3f", (float)clock->frequency_error_ppb / 1000.0f);
        }
        output->printf(" (%lu estimates, latest from %u samples)",
                       (unsigned long)clock->frequency_samples, clock->frequency_used);
    }
    output->printf("; drift allowed %.2f ppm\n", (float)ntp->drift_ppb / 1000.0f);
    output->printf("Slewing:   ");
    time_print_ns(output, clock->slew_us * 1000);
    if (slewing_us > 0)
    {
        output->printf(" %s, done in ", clock->fast ? "fast" : "gently");
        time_print_duration(output, (uint32_t)(slewing_us / 1000000));
    }
    else
    {
        output->printf(", done");
    }
    output->printf(" (%lu fast)\n", (unsigned long)clock->fast_slews);
    output->printf("Interval:  %lu s (adaptive, at most %lu s", (unsigned long)ntp->interval_s,
                   (unsigned long)ntp->max_interval_s);
    if (ntp->short_polls_s != 0)
    {
        output->printf(", short: %s, %lu s", ntp->short_polls_reason,
                       (unsigned long)ntp->short_polls_s);
    }
    output->printf(")\n");
    output->printf("Reference: %lu changes", (unsigned long)ntp->reference_changes);
    if (ntp->reference_changes != 0)
    {
        output->printf(", the latest %s", change_name(ntp->change));
        if (ntp->reference_changed_utc != 0 && ntp->utc_seconds >= ntp->reference_changed_utc)
        {
            output->printf(", ");
            time_print_duration(output, ntp->utc_seconds - ntp->reference_changed_utc);
            output->printf(" ago");
        }
    }
    output->printf("\n");
    // The corrections set by hand: ntp asymmetry, then each ntp server offset.
    output->printf("Asymmetry: %+ld us", (long)ntp->asymmetry_us);
    for (int server = 0; server <= SMOL_TIME_SERVERS; server++)
    {
        if (ntp->offset_us[server] != 0)
        {
            output->printf(", server %d %+ld us", server, (long)ntp->offset_us[server]);
        }
    }
    output->printf(" (+ = clock later)\n");
}

void ntp_print_tracking(Stream *output)
{
    SmolTimeStatus ntp;

    smol_time_client_status(&clock_ntp, &ntp);
    print_tracking(output, &ntp);
}

void ntp_print(Stream *output, bool verbose)
{
    const SmolTimePpsStats *pps = smol_time_pps_stats();
    SmolTimeStatus ntp;

    smol_time_client_status(&clock_ntp, &ntp);
    if (!verbose)
    {
        print_brief(output, &ntp);
        return;
    }
    print_tracking(output, &ntp);
    ntp_print_sources(output, true);
    output->printf("Polls:     %lu (%lu good), %lu exchanges, %lu timeouts, %lu updates, "
                   "%lu steps\n",
                   (unsigned long)ntp.polls, (unsigned long)ntp.good_polls,
                   (unsigned long)ntp.exchanges, (unsigned long)ntp.timeouts,
                   (unsigned long)ntp.clock.updates, (unsigned long)ntp.clock.steps);
    output->printf("ESP PPS:   %s, %lu edges, %lu planned, %lu ran on, latency %ld us (max %ld), "
                   "armed %ld us early\n",
                   smol_time_pps_running() ? "running" : "stopped", (unsigned long)ntp.edges,
                   (unsigned long)pps->planned, (unsigned long)pps->extrapolated,
                   (long)pps->latency_us, (long)pps->latency_max_us, (long)pps->lead_us);
    if (ntp.edges != 0)
    {
        output->printf("Last edge: UTC + ");
        time_print_ns(output, ntp.last_edge_phase_ns);
        output->printf("\n");
    }
}


void ntp_print_event(const char *text, void *context)
{
    uint32_t utc;

    (void)context;
    if (smol_time_client_utc_now(&clock_ntp, &utc))
    {
        uint32_t day_s = utc % 86400U;

        console_printf("%02u:%02u:%02uZ NTP: %s\n", (unsigned)(day_s / 3600U),
                       (unsigned)(day_s / 60U % 60U), (unsigned)(day_s % 60U), text);
    }
    else
    {
        console_printf("--:--:--Z NTP: %s\n", text);
    }
}

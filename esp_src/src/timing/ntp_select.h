/*
 * Choosing the NTP server the clock follows, by interval agreement (Marzullo;
 * RFC 5905 selects its truechimers this way). Portable, for the host tests.
 *
 * Each usable server says the clock is off by offset, give or take its root
 * distance: the interval [offset - distance, offset + distance] should hold
 * the truth. The largest set of servers whose intervals share a point are
 * the ones that agree; the rest are falsetickers. A tie goes to the set
 * holding the server in use, then to the one holding the lowest-numbered
 * server, so with two servers that disagree the clock keeps to the one it
 * has (or the first) rather than coast with neither.
 *
 * Without a majority (two servers disagreeing, or two pairs) the choice is
 * made all the same, and reported (majority false): the clock follows a
 * server the others do not vouch for.
 *
 * Among those that agree, the one with the shortest distance is followed;
 * the one in use is kept unless another's distance is under half of its.
 *
 * What the clock is steered by is worked out after this, from the servers that
 * agree (combine_servers() in ntp.cpp, lib/smol_time_combine.h). Those that agree
 * but are left out of it are shown '-', as chronyc does.
 *
 * A split (ntp_split): the clock follows a server (with those combined with
 * it) while a group of the others, at least as many, agree closely among
 * themselves and sit well away from it, further than their scatter says
 * chance would put them. Selection cannot tell which side is wrong when
 * every interval still overlaps (a LAN server off by 8 ms beside Internet
 * servers whose distances are 8-12 ms, 2026-12-17), and counting votes
 * would not settle it: the Internet servers share the clock's uplink, and
 * any asymmetry there moves them together. So nothing is chosen by it: the
 * caller widens its bound by the gap (either side may be right) and says
 * so, a lesser doubt than no majority at all. Only lines that have settled are judged
 * (short_line clear on the followed side and in the group): a line of three
 * samples has a scatter that means nothing, and just after a start every
 * server's offset is still mostly noise (a split 2 ms "wide" reported 4 min
 * after a start, 2026-12-17).
 */
#ifndef NTP_SELECT_H
#define NTP_SELECT_H

#include <stdbool.h>
#include <stdint.h>

#define NTP_SELECT_MAX    5 // server 0 (DHCP's) and 1 to 4
// ntp_split(): the group's members within this of its median, or 4 x their
// own sd if more; the gap from the followed side at least NTP_SPLIT_MIN_US
// and NTP_SPLIT_SIGMAS x the group's sd, beyond the group's own spread.
#define NTP_SPLIT_GROUP_US 1000
#define NTP_SPLIT_MIN_US   1000
#define NTP_SPLIT_SIGMAS   4.0

typedef enum
{
    NTP_VERDICT_NONE = 0,    // not configured
    NTP_VERDICT_UNUSABLE,    // no recent good sample: ?
    NTP_VERDICT_FALSETICKER, // outside the set that agrees: x
    NTP_VERDICT_CANDIDATE,   // agrees, not followed: +
    NTP_VERDICT_SELECTED,    // followed: *
} NtpVerdict;

typedef struct
{
    bool configured;
    bool usable;
    int64_t offset_us;   // the server's view of our clock's error
    int64_t distance_us; // its root distance, > 0
    // The distance to choose the followed server by, if not distance_us (0):
    // an unsettled line's as it was at its latest sample (ntp.cpp), so the luck
    // of which server was polled last does not choose while every line is short.
    int64_t rank_us;
    double sd_us; // its samples' scatter about its line (0: not known)
    // Its line is not settled (smol_time_line_settled()): not judged for a split.
    bool short_line;
} NtpCandidate;

typedef struct
{
    int selected;  // the server to follow, -1 if none is usable
    bool majority; // the agreeing set is more than half the usable servers
    int usable;
    int agreeing;
    NtpVerdict verdict[NTP_SELECT_MAX];
    // Filled in by the caller, from smol_time_combine_update() (ntp.cpp), after
    // ntp_select() has cleared them:
    int combined;                  // servers in the answer, 0 with none followed
    bool in_combined[NTP_SELECT_MAX]; // the followed one may be left out
    int64_t combined_offset_us;    // their combined view of our clock's error
    bool frequency_known;          // they have lines
    double combined_frequency_ppb;
    double combined_bound_ppb;
    // ntp_split():
    bool split;            // a group of the others sits away from the followed side
    int split_count;       // ... its members
    int64_t split_gap_us;  // ... its mean offset less the followed side's
} NtpSelection;

// current: the server followed now, or -1.
void ntp_select(const NtpCandidate *candidates, int count, int current, NtpSelection *selection);

// On the same candidates, once the combined fields are filled in: whether the others split
// away from the followed side (above). Chooses nothing.
void ntp_split(const NtpCandidate *candidates, int count, NtpSelection *selection);

// *, +, x, ? or a space; combined false turns + into - (agrees, left out).
char ntp_verdict_marker(NtpVerdict verdict, bool combined);

#endif // NTP_SELECT_H

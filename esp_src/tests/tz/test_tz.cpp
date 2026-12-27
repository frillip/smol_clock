/*
 * What the clock adds to smol_tzinfo's client_c (src/tz/lib): the schedule
 * as SML-TZ-STATE (src/tz/tz_state.cpp), and the server's leap seconds as
 * SML-TIME-LEAP and against the receiver's (src/tz/tz_leap.cpp). The core's
 * own tests, the parser's among them, are in smol_tzinfo.
 */
#include <stdio.h>
#include <string.h>

#include "../../src/tz/tz_leap.h"
#include "../../src/tz/tz_state.h"

static int failures, checks;
#define CHECK(cond)                                          \
    do                                                       \
    {                                                        \
        checks++;                                            \
        if (!(cond))                                         \
        {                                                    \
            failures++;                                      \
            printf("  FAIL line %d: %s\n", __LINE__, #cond); \
        }                                                    \
    } while (0)

// London, as the server answered on 2026-12-14.
static TzinfoSchedule london(void)
{
    static const uint32_t changes[] = {1792890000UL, 1806195600UL, 1824944400UL,
                                       1837645200UL, 1856394000UL, 1869094800UL,
                                       1887843600UL, 1901149200UL, 1919293200UL};
    TzinfoSchedule s;

    memset(&s, 0, sizeof(s));
    s.valid = true;
    s.source = TZINFO_SOURCE_GEOIP;
    s.generated_utc = 1797280184UL;
    s.refresh_utc = 1797884984UL;
    s.horizon_end_utc = 1932598800UL;
    strcpy(s.zone, "Europe/London");
    for (s.count = 0; s.count < 9; s.count++)
    {
        s.entries[s.count].utc_seconds = changes[s.count];
        s.entries[s.count].dst_offset_s = 3600;
        s.entries[s.count].dst_active = s.count % 2 != 0;
    }
    return s;
}

// ---- tz_state --------------------------------------------------------------

static void test_state(void)
{
    TzinfoSchedule s = london();
    SML_TZ_STATE_PAYLOAD state;

    // Before the first change: everything goes.
    tz_state_from_schedule(&s, true, 1797280184UL, &state);
    CHECK(state.flags == SML_TZ_VALID && state.source == SML_TZ_SOURCE_GEOIP);
    CHECK(state.issued_utc == 1797280184UL && state.horizon_end_utc == 1932598800UL);
    CHECK(state.subsecond_offset_ns == 0);
    CHECK(state.count == 8 && state.current.utc_seconds == 1792890000UL);
    CHECK(state.current.flags == 0 && state.current.dst_offset_s == 3600 &&
          state.current.base_offset_s == 0);
    CHECK(state.next[0].utc_seconds == 1806195600UL &&
          state.next[0].flags == SML_TZ_ENTRY_DST_ACTIVE);
    CHECK(state.next[7].utc_seconds == 1919293200UL && state.next[7].flags == 0);

    // The second before a change, and the change: folded into current.
    tz_state_from_schedule(&s, true, 1806195599UL, &state);
    CHECK(state.count == 8 && state.current.utc_seconds == 1792890000UL);
    tz_state_from_schedule(&s, true, 1806195600UL, &state);
    CHECK(state.count == 7 && state.current.utc_seconds == 1806195600UL &&
          (state.current.flags & SML_TZ_ENTRY_DST_ACTIVE));
    CHECK(state.next[0].utc_seconds == 1824944400UL && state.next[7].utc_seconds == 0);

    // The time not known: as the server answered, whatever utc_now holds.
    tz_state_from_schedule(&s, false, 1900000000UL, &state);
    CHECK(state.count == 8 && state.current.utc_seconds == 1792890000UL);

    // Past the last change: that one, and none after it.
    tz_state_from_schedule(&s, true, 1919293200UL, &state);
    CHECK(state.flags == SML_TZ_VALID && state.count == 0 &&
          state.current.utc_seconds == 1919293200UL);

    // Offsets west and an odd base, sources and the flag, as they are.
    s.entries[0].base_offset_s = -16200;
    s.entries[0].dst_offset_s = -3600;
    s.entries[0].dst_active = true;
    s.ambiguous = true;
    s.source = TZINFO_SOURCE_CACHE;
    tz_state_from_schedule(&s, false, 0, &state);
    CHECK(state.flags == (SML_TZ_VALID | SML_TZ_AMBIGUOUS) && state.source == SML_TZ_SOURCE_CACHE);
    CHECK(state.current.base_offset_s == -16200 && state.current.dst_offset_s == -3600 &&
          state.current.flags == SML_TZ_ENTRY_DST_ACTIVE);

    // One entry only (a zone without changes).
    s.count = 1;
    tz_state_from_schedule(&s, true, 1900000000UL, &state);
    CHECK((state.flags & SML_TZ_VALID) && state.count == 0);

    // None held: nothing for the PIC to apply.
    s.valid = false;
    tz_state_from_schedule(&s, true, 1900000000UL, &state);
    CHECK(state.flags == 0 && state.source == SML_TZ_SOURCE_NONE && state.count == 0);
}

// ---- tz_leap ---------------------------------------------------------------

static TzinfoLeap good_leap(void)
{
    TzinfoLeap leap;

    memset(&leap, 0, sizeof(leap));
    leap.present = leap.file_valid = leap.hash_valid = leap.have_dtai = true;
    leap.dtai = 37;
    leap.since_utc = 1483228800UL;
    leap.issued_utc = 1783323897UL;
    leap.expires_utc = 1814140800UL; // 2027-06-28
    return leap;
}

#define NOW 1797280184UL // 2026-12-14

static void test_leap_payload(void)
{
    TzinfoLeap leap = good_leap();
    SML_TIME_LEAP_PAYLOAD p;

    CHECK(tz_leap_payload(&leap, NOW, &p) == TZINFO_LEAP_USABLE);
    CHECK(p.flags == SML_LEAP_VALID && p.source == SML_LEAP_SOURCE_SERVER);
    CHECK(p.tai_utc_s == 37 && p.change == 0 && p.event_utc == 0);
    CHECK(p.expires_utc == 1814140800UL);

    leap.have_next = true;
    leap.next_utc = 1814400000UL; // 2027-07-01
    leap.next_dtai = 38;
    leap.expires_utc = 1830297600UL; // a later file: 2027-12-28
    CHECK(tz_leap_payload(&leap, NOW, &p) == TZINFO_LEAP_USABLE);
    CHECK(p.flags == (SML_LEAP_VALID | SML_LEAP_EVENT_PENDING));
    CHECK(p.tai_utc_s == 37 && p.change == 1 && p.event_utc == 1814400000UL);
    // One second before, still pending; at the second, rolled on.
    CHECK(tz_leap_payload(&leap, 1814399999UL, &p) == TZINFO_LEAP_USABLE);
    CHECK((p.flags & SML_LEAP_EVENT_PENDING) && p.tai_utc_s == 37);
    CHECK(tz_leap_payload(&leap, 1814400000UL, &p) == TZINFO_LEAP_USABLE);
    CHECK(p.flags == SML_LEAP_VALID && p.tai_utc_s == 38 && p.change == 0 && p.event_utc == 0);
    // A negative leap second.
    leap.next_dtai = 36;
    CHECK(tz_leap_payload(&leap, NOW, &p) == TZINFO_LEAP_USABLE);
    CHECK(p.change == -1);
    leap.next_dtai = 39;
    CHECK(tz_leap_payload(&leap, NOW, &p) == TZINFO_LEAP_BAD_CHANGE);
    CHECK(p.flags == 0);
}

static void test_leap_refusals(void)
{
    TzinfoLeap leap;
    SML_TIME_LEAP_PAYLOAD p;

    leap = good_leap();
    leap.present = false;
    CHECK(tz_leap_payload(&leap, NOW, &p) == TZINFO_LEAP_ABSENT && p.flags == 0);
    leap = good_leap();
    leap.hash_valid = false;
    CHECK(tz_leap_payload(&leap, NOW, &p) == TZINFO_LEAP_INVALID && p.flags == 0);
    leap = good_leap();
    leap.file_valid = false;
    CHECK(tz_leap_payload(&leap, NOW, &p) == TZINFO_LEAP_INVALID);
    leap = good_leap();
    leap.have_dtai = false;
    CHECK(tz_leap_payload(&leap, NOW, &p) == TZINFO_LEAP_NO_VALUE);
    leap = good_leap();
    CHECK(tz_leap_payload(&leap, 1814140799UL, &p) == TZINFO_LEAP_USABLE);
    CHECK(tz_leap_payload(&leap, 1814140800UL, &p) == TZINFO_LEAP_EXPIRED && p.flags == 0);
}

static SML_TIME_LEAP_PAYLOAD leap_of(uint8_t source, int16_t tai, int8_t change, uint32_t event)
{
    SML_TIME_LEAP_PAYLOAD p;

    memset(&p, 0, sizeof(p));
    p.flags = SML_LEAP_VALID | (change != 0 ? SML_LEAP_EVENT_PENDING : 0);
    p.source = source;
    p.tai_utc_s = tai;
    p.change = change;
    p.event_utc = event;
    return p;
}

static void test_leap_choose(void)
{
    SML_TIME_LEAP_PAYLOAD gnss = leap_of(SML_LEAP_SOURCE_GNSS, 37, 0, 0);
    SML_TIME_LEAP_PAYLOAD server = leap_of(SML_LEAP_SOURCE_SERVER, 37, 0, 0);
    SML_TIME_LEAP_PAYLOAD chosen;
    bool disagree;

    tz_leap_choose(&gnss, &server, &chosen, &disagree);
    CHECK(chosen.source == SML_LEAP_SOURCE_GNSS && !disagree);
    tz_leap_choose(NULL, &server, &chosen, &disagree);
    CHECK(chosen.source == SML_LEAP_SOURCE_SERVER && !disagree);
    tz_leap_choose(&gnss, NULL, &chosen, &disagree);
    CHECK(chosen.source == SML_LEAP_SOURCE_GNSS && !disagree);
    tz_leap_choose(NULL, NULL, &chosen, &disagree);
    CHECK(chosen.flags == 0 && chosen.source == SML_LEAP_SOURCE_NONE && !disagree);

    // Different values: GNSS wins, and it is a disagreement.
    server = leap_of(SML_LEAP_SOURCE_SERVER, 38, 0, 0);
    tz_leap_choose(&gnss, &server, &chosen, &disagree);
    CHECK(chosen.source == SML_LEAP_SOURCE_GNSS && chosen.tai_utc_s == 37 && disagree);

    // Only the server announces a change: the receiver has yet to.
    server = leap_of(SML_LEAP_SOURCE_SERVER, 37, 1, 1814400000UL);
    tz_leap_choose(&gnss, &server, &chosen, &disagree);
    CHECK(!disagree && (chosen.flags & SML_LEAP_EVENT_PENDING) == 0);

    // Both announce, differently.
    gnss = leap_of(SML_LEAP_SOURCE_GNSS, 37, 1, 1830297600UL);
    tz_leap_choose(&gnss, &server, &chosen, &disagree);
    CHECK(disagree && chosen.event_utc == 1830297600UL);
    gnss = leap_of(SML_LEAP_SOURCE_GNSS, 37, -1, 1814400000UL);
    tz_leap_choose(&gnss, &server, &chosen, &disagree);
    CHECK(disagree);
    gnss = leap_of(SML_LEAP_SOURCE_GNSS, 37, 1, 1814400000UL);
    tz_leap_choose(&gnss, &server, &chosen, &disagree);
    CHECK(!disagree);
}

int main(void)
{
    test_state();
    test_leap_payload();
    test_leap_refusals();
    test_leap_choose();
    printf("tz: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}

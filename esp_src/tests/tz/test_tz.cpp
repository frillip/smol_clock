/*
 * The tzinfo v1 response (src/tz/tz_schedule.cpp) and the server's leap
 * seconds (src/tz/tz_leap.cpp). The two full responses are rubidium's own,
 * 2026-12-14, as the service sent them.
 */
#include <stdio.h>
#include <string.h>

#include <string>

#include "../../src/tz/tz_leap.h"
#include "../../src/tz/tz_schedule.h"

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

// GeoIP, from rubidium. Indented as it came.
static const char geoip_london[] = R"({
  "data": {"boundary": "timezonefinder 8.2.0", "tzdata": "2026f"},
  "generated": 1797280184,
  "leap": {"dtai": 37, "expires": 1814140800, "file_valid": true, "hash_valid": true,
           "issued": 1783323897, "next": null, "since": 1483228800},
  "location": {"lat": 51.3864, "lon": 0.4942, "radius_m": 50000},
  "refresh_after": 1797884984,
  "source": "geoip",
  "tz": {
    "ambiguous": false,
    "current": [{"dst": false, "dst_offset": 3600, "offset": 0, "transition_utc": 1792890000}],
    "geoip_mismatch": false,
    "horizon_end": 1932598800,
    "horizon_start": 1792890000,
    "next": [
      {"dst": true, "dst_offset": 3600, "offset": 0, "transition_utc": 1806195600},
      {"dst": false, "dst_offset": 3600, "offset": 0, "transition_utc": 1824944400},
      {"dst": true, "dst_offset": 3600, "offset": 0, "transition_utc": 1837645200},
      {"dst": false, "dst_offset": 3600, "offset": 0, "transition_utc": 1856394000},
      {"dst": true, "dst_offset": 3600, "offset": 0, "transition_utc": 1869094800},
      {"dst": false, "dst_offset": 3600, "offset": 0, "transition_utc": 1887843600},
      {"dst": true, "dst_offset": 3600, "offset": 0, "transition_utc": 1901149200},
      {"dst": false, "dst_offset": 3600, "offset": 0, "transition_utc": 1919293200}
    ],
    "posix": "GMT0BST,M3.5.0/1,M10.5.0",
    "zone": "Europe/London"
  },
  "version": 1
})";

// GNSS at Troll, from rubidium, from the UK: the POSIX rule's < and > came
// escaped, and MaxMind disagrees.
static const char gnss_troll[] = R"({"data":{"boundary":"timezonefinder 8.2.0","tzdata":"2026f"},
"generated":1797280245,
"leap":{"dtai":37,"expires":1814140800,"file_valid":true,"hash_valid":true,"issued":1783323897,"next":null,"since":1483228800},
"location":{"lat":-72.0117,"lon":2.535,"radius_m":6},"refresh_after":1797885045,"source":"gnss",
"tz":{"ambiguous":false,
"current":[{"dst":false,"dst_offset":7200,"offset":0,"transition_utc":1792890000}],
"geoip_mismatch":true,"geoip_zone":"Europe/London","horizon_end":1932598800,"horizon_start":1792890000,
"next":[{"dst":true,"dst_offset":7200,"offset":0,"transition_utc":1806195600},
{"dst":false,"dst_offset":7200,"offset":0,"transition_utc":1824944400},
{"dst":true,"dst_offset":7200,"offset":0,"transition_utc":1837645200},
{"dst":false,"dst_offset":7200,"offset":0,"transition_utc":1856394000},
{"dst":true,"dst_offset":7200,"offset":0,"transition_utc":1869094800},
{"dst":false,"dst_offset":7200,"offset":0,"transition_utc":1887843600},
{"dst":true,"dst_offset":7200,"offset":0,"transition_utc":1901149200},
{"dst":false,"dst_offset":7200,"offset":0,"transition_utc":1919293200}],
"posix":"<+00>0<+02>-2,M3.5.0/1,M10.5.0/3","zone":"Antarctica/Troll"},
"version":1})";

static std::string replaced(const char *base, const char *from, const char *to)
{
    std::string text = base;
    size_t at = text.find(from);

    if (at == std::string::npos)
    {
        printf("  FIXTURE: \"%s\" not found\n", from);
        failures++;
        return text;
    }
    text.replace(at, strlen(from), to);
    return text;
}

static TzParseResult parse(const std::string &json, TzSchedule *schedule, TzLeap *leap,
                           char *error = NULL, size_t size = 0)
{
    char scratch[96];

    if (error == NULL)
    {
        error = scratch;
        size = sizeof(scratch);
    }
    return tz_schedule_parse_v1(json.data(), json.size(), schedule, leap, error, size);
}

static void test_geoip_response(void)
{
    TzSchedule s;
    TzLeap leap;

    CHECK(parse(geoip_london, &s, &leap) == TZ_PARSE_OK);
    CHECK(s.valid);
    CHECK(strcmp(s.zone, "Europe/London") == 0);
    CHECK(s.source == SML_TZ_SOURCE_GEOIP);
    CHECK(s.generated_utc == 1797280184UL);
    CHECK(s.refresh_utc == 1797884984UL);
    CHECK(s.count == 9);
    CHECK(s.entries[0].utc_seconds == 1792890000UL && !s.entries[0].dst_active &&
          s.entries[0].dst_offset_s == 3600);
    CHECK(s.entries[8].utc_seconds == 1919293200UL);
    // Exactly 8 sent: the server's horizon, no longer the last entry + 1 s.
    CHECK(s.horizon_end_utc == 1932598800UL);
    CHECK(strcmp(s.posix, "GMT0BST,M3.5.0/1,M10.5.0") == 0);
    CHECK(!s.ambiguous && !s.geoip_mismatch && s.geoip_zone[0] == '\0');
    CHECK(s.have_location && s.lat > 51.3863f && s.lat < 51.3865f && s.radius_m == 50000);
    CHECK(strcmp(s.tzdata, "2026f") == 0 && strcmp(s.boundary, "timezonefinder 8.2.0") == 0);

    CHECK(leap.present && leap.file_valid && leap.hash_valid && leap.have_dtai);
    CHECK(leap.dtai == 37 && leap.since_utc == 1483228800UL);
    CHECK(leap.issued_utc == 1783323897UL && leap.expires_utc == 1814140800UL);
    CHECK(!leap.have_next);
}

static void test_gnss_response(void)
{
    TzSchedule s;
    TzLeap leap;

    CHECK(parse(gnss_troll, &s, &leap) == TZ_PARSE_OK);
    CHECK(s.source == SML_TZ_SOURCE_GNSS);
    CHECK(strcmp(s.zone, "Antarctica/Troll") == 0);
    CHECK(strcmp(s.posix, "<+00>0<+02>-2,M3.5.0/1,M10.5.0/3") == 0); // < decoded
    CHECK(s.geoip_mismatch && strcmp(s.geoip_zone, "Europe/London") == 0);
    CHECK(s.entries[1].dst_active && s.entries[1].dst_offset_s == 7200);
    CHECK(s.have_location && s.radius_m == 6);
}

static void test_pinned_response(void)
{
    TzSchedule s;
    TzLeap leap;
    std::string json = replaced(geoip_london, R"("source": "geoip")", R"("source": "pinned")");

    json = replaced(json.c_str(), R"({"lat": 51.3864, "lon": 0.4942, "radius_m": 50000})", "null");
    CHECK(parse(json, &s, &leap) == TZ_PARSE_OK);
    CHECK(s.source == SML_TZ_SOURCE_PINNED);
    CHECK(!s.have_location);
}

static void test_refused_layouts(void)
{
    TzSchedule s;
    TzLeap leap;
    char error[96];

    // The layout before December 2026.
    CHECK(
        parse(R"({"current": [{"dst": false, "dst_offset": 3600, "offset": 0, "transition_utc": 1}],
                    "generated": 2, "next": [], "source": "gnss", "valid_until": 3, "version": 1,
                    "zone": "Europe/London"})",
              &s, &leap) == TZ_PARSE_VERSION);
    CHECK(!s.valid);
    CHECK(parse(replaced(geoip_london, R"("version": 1)", R"("version": 2)"), &s, &leap) ==
          TZ_PARSE_VERSION);
    CHECK(parse("not json", &s, &leap) == TZ_PARSE_JSON);
    CHECK(parse(R"({"error": {"code": "unknown_zone", "message": "zone is not known"}})", &s, &leap,
                error, sizeof(error)) == TZ_PARSE_SERVER_ERROR);
    CHECK(strcmp(error, "unknown_zone: zone is not known") == 0);
}

static void test_missing_fields(void)
{
    TzSchedule s;
    TzLeap leap;
    const char *cases[][2] = {
        {R"("refresh_after": 1797884984,)", ""},
        {R"("horizon_end": 1932598800,)", ""},
        {R"("ambiguous": false,)", ""},
        {R"("geoip_mismatch": false,)", ""},
        {R"("posix": "GMT0BST,M3.5.0/1,M10.5.0",)", ""},
        {R"("source": "geoip")", R"("source": "elsewhere")"},
        {R"("zone": "Europe/London")",
         R"("zone": "Europe/London_with_a_name_far_too_long_to_keep_x")"},
    };
    size_t index;

    for (index = 0; index < sizeof(cases) / sizeof(cases[0]); index++)
    {
        TzParseResult result =
            parse(replaced(geoip_london, cases[index][0], cases[index][1]), &s, &leap);

        if (result != TZ_PARSE_FIELD)
        {
            printf("  case %zu: %s\n", index, tz_parse_name(result));
        }
        CHECK(result == TZ_PARSE_FIELD);
    }
}

static void test_horizon(void)
{
    TzSchedule s;
    TzLeap leap;
    std::string json;

    // More than 8 sent (TZINFO_MAX_TRANSITIONS 9): the ninth is the horizon.
    json =
        replaced(geoip_london,
                 R"({"dst": false, "dst_offset": 3600, "offset": 0, "transition_utc": 1919293200})",
                 R"({"dst": false, "dst_offset": 3600, "offset": 0, "transition_utc": 1919293200},
                       {"dst": true, "dst_offset": 3600, "offset": 0, "transition_utc": 1932598800})");
    json = replaced(json.c_str(), R"("horizon_end": 1932598800)", R"("horizon_end": 1950742800)");
    CHECK(parse(json, &s, &leap) == TZ_PARSE_OK);
    CHECK(s.count == 9 && s.horizon_end_utc == 1932598800UL);

    // No transitions left: open.
    json = replaced(geoip_london, R"("horizon_end": 1932598800)", R"("horizon_end": 4294967295)");
    CHECK(parse(json, &s, &leap) == TZ_PARSE_OK);
    CHECK(s.horizon_end_utc == 0xFFFFFFFFUL);

    // A horizon not after the last entry is refused.
    json = replaced(geoip_london, R"("horizon_end": 1932598800)", R"("horizon_end": 1919293200)");
    CHECK(parse(json, &s, &leap) == TZ_PARSE_ORDER);
}

static void test_posix_too_long(void)
{
    TzSchedule s;
    TzLeap leap;
    std::string json =
        replaced(geoip_london, R"("posix": "GMT0BST,M3.5.0/1,M10.5.0")",
                 R"("posix": "<+1245>-12:45<+1345>,M9.5.0/2:45,M4.1.0/3:45<+1245>-12:45<+1345>")");

    CHECK(parse(json, &s, &leap) == TZ_PARSE_OK);
    CHECK(s.posix[0] == '\0'); // dropped: only a fallback
    json = replaced(geoip_london, R"("posix": "GMT0BST,M3.5.0/1,M10.5.0")", R"("posix": "")");
    CHECK(parse(json, &s, &leap) == TZ_PARSE_OK);
    CHECK(s.posix[0] == '\0');
}

static void test_leap_object(void)
{
    TzSchedule s;
    TzLeap leap;
    const char *object =
        R"("leap": {"dtai": 37, "expires": 1814140800, "file_valid": true, "hash_valid": true,
           "issued": 1783323897, "next": null, "since": 1483228800})";
    std::string json;

    json = replaced(geoip_london, object, R"("leap": null)");
    CHECK(parse(json, &s, &leap) == TZ_PARSE_OK);
    CHECK(s.valid && !leap.present);

    json = replaced(geoip_london, R"("next": null)", R"("next": {"utc": 1814400000, "dtai": 38})");
    CHECK(parse(json, &s, &leap) == TZ_PARSE_OK);
    CHECK(leap.have_next && leap.next_utc == 1814400000UL && leap.next_dtai == 38);

    // An invalid file without a value: present, unusable, no error.
    json = replaced(
        geoip_london, object,
        R"("leap": {"dtai": null, "expires": null, "file_valid": false, "hash_valid": false,
                                "issued": null, "next": null, "since": null})");
    CHECK(parse(json, &s, &leap) == TZ_PARSE_OK);
    CHECK(leap.present && !leap.file_valid && !leap.have_dtai);

    // Malformed: the whole response is refused.
    CHECK(parse(replaced(geoip_london, R"("next": null)", R"("next": 5)"), &s, &leap) ==
          TZ_PARSE_LEAP);
    CHECK(parse(replaced(geoip_london, R"("next": null)", R"("next": {"utc": 1814400000})"), &s,
                &leap) == TZ_PARSE_LEAP);
    CHECK(parse(replaced(geoip_london, R"("file_valid": true, )", ""), &s, &leap) == TZ_PARSE_LEAP);
    CHECK(parse(replaced(geoip_london, object, R"("leap": 37)"), &s, &leap) == TZ_PARSE_LEAP);
}

static void test_same_and_state(void)
{
    TzSchedule a;
    TzSchedule b;
    TzLeap leap;
    SML_TZ_STATE_PAYLOAD state;

    CHECK(parse(geoip_london, &a, &leap) == TZ_PARSE_OK);
    CHECK(parse(replaced(geoip_london, R"("generated": 1797280184)", R"("generated": 1797280999)"),
                &b, &leap) == TZ_PARSE_OK);
    CHECK(tz_schedule_same(&a, &b)); // the time issued is ignored
    CHECK(parse(replaced(geoip_london, R"("lat": 51.3864)", R"("lat": 51.5)"), &b, &leap) ==
          TZ_PARSE_OK);
    CHECK(tz_schedule_same(&a, &b)); // and the location
    CHECK(parse(replaced(geoip_london, R"("posix": "GMT0BST,M3.5.0/1,M10.5.0")",
                         R"("posix": "GMT0")"),
                &b, &leap) == TZ_PARSE_OK);
    CHECK(!tz_schedule_same(&a, &b)); // but not the rule
    CHECK(parse(replaced(geoip_london, R"("ambiguous": false)", R"("ambiguous": true)"), &b,
                &leap) == TZ_PARSE_OK);
    CHECK(!tz_schedule_same(&a, &b));

    // At 2027-04-01 the March change is folded into current.
    tz_schedule_state(&a, true, 1806537600UL, &state);
    CHECK((state.flags & SML_TZ_VALID) && state.source == SML_TZ_SOURCE_GEOIP);
    CHECK(state.current.utc_seconds == 1806195600UL &&
          (state.current.flags & SML_TZ_ENTRY_DST_ACTIVE));
    CHECK(state.count == 7 && state.horizon_end_utc == 1932598800UL);
}

// ---- tz_leap ---------------------------------------------------------------

static TzLeap good_leap(void)
{
    TzLeap leap;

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
    TzLeap leap = good_leap();
    SML_TIME_LEAP_PAYLOAD p;

    CHECK(tz_leap_payload(&leap, true, NOW, &p) == TZ_LEAP_USABLE);
    CHECK(p.flags == SML_LEAP_VALID && p.source == SML_LEAP_SOURCE_SERVER);
    CHECK(p.tai_utc_s == 37 && p.change == 0 && p.event_utc == 0);
    CHECK(p.expires_utc == 1814140800UL);

    leap.have_next = true;
    leap.next_utc = 1814400000UL; // 2027-07-01
    leap.next_dtai = 38;
    leap.expires_utc = 1830297600UL; // a later file: 2027-12-28
    CHECK(tz_leap_payload(&leap, true, NOW, &p) == TZ_LEAP_USABLE);
    CHECK(p.flags == (SML_LEAP_VALID | SML_LEAP_EVENT_PENDING));
    CHECK(p.tai_utc_s == 37 && p.change == 1 && p.event_utc == 1814400000UL);
    // One second before, still pending; at the second, rolled on.
    CHECK(tz_leap_payload(&leap, true, 1814399999UL, &p) == TZ_LEAP_USABLE);
    CHECK((p.flags & SML_LEAP_EVENT_PENDING) && p.tai_utc_s == 37);
    CHECK(tz_leap_payload(&leap, true, 1814400000UL, &p) == TZ_LEAP_USABLE);
    CHECK(p.flags == SML_LEAP_VALID && p.tai_utc_s == 38 && p.change == 0 && p.event_utc == 0);
    // A negative leap second.
    leap.next_dtai = 36;
    CHECK(tz_leap_payload(&leap, true, NOW, &p) == TZ_LEAP_USABLE);
    CHECK(p.change == -1);
    leap.next_dtai = 39;
    CHECK(tz_leap_payload(&leap, true, NOW, &p) == TZ_LEAP_BAD_CHANGE);
    CHECK(p.flags == 0);
}

static void test_leap_refusals(void)
{
    TzLeap leap;
    SML_TIME_LEAP_PAYLOAD p;

    leap = good_leap();
    leap.present = false;
    CHECK(tz_leap_payload(&leap, true, NOW, &p) == TZ_LEAP_ABSENT && p.flags == 0);
    leap = good_leap();
    leap.hash_valid = false;
    CHECK(tz_leap_payload(&leap, true, NOW, &p) == TZ_LEAP_INVALID && p.flags == 0);
    leap = good_leap();
    leap.file_valid = false;
    CHECK(tz_leap_payload(&leap, true, NOW, &p) == TZ_LEAP_INVALID);
    leap = good_leap();
    leap.have_dtai = false;
    CHECK(tz_leap_payload(&leap, true, NOW, &p) == TZ_LEAP_NO_VALUE);
    leap = good_leap();
    CHECK(tz_leap_payload(&leap, false, 0, &p) == TZ_LEAP_NO_CLOCK);
    CHECK(tz_leap_payload(&leap, true, 1814140799UL, &p) == TZ_LEAP_USABLE);
    CHECK(tz_leap_payload(&leap, true, 1814140800UL, &p) == TZ_LEAP_EXPIRED && p.flags == 0);
    CHECK(strcmp(tz_leap_use_name(TZ_LEAP_EXPIRED), "expired") == 0);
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
    test_geoip_response();
    test_gnss_response();
    test_pinned_response();
    test_refused_layouts();
    test_missing_fields();
    test_horizon();
    test_posix_too_long();
    test_leap_object();
    test_same_and_state();
    test_leap_payload();
    test_leap_refusals();
    test_leap_choose();
    printf("tz: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}

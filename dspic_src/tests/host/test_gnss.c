// Host tests for the GNSS stack: UBX framing, decoding, encoding, epoch
// assembly, and the GNSS service against a simulated, already configured
// receiver (time labels, leap seconds, TIM-TP association).
#define _DEFAULT_SOURCE
#include "host_uart2.h"
#include "sim_receiver.h"
#include "../../gnss/gnss.h"
#include "../../gnss/ubx_encode.h"
#include "../../gnss/ubx_parser.h"
#include "../../sync/source_gnss.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures, checks;
#define CHECK(cond)                                                  \
    do                                                               \
    {                                                                \
        checks++;                                                    \
        if (!(cond))                                                 \
        {                                                            \
            failures++;                                              \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                            \
    } while (0)

extern unsigned long long memmove_bytes;

// ---- Parser helpers -----------------------------------------------------
static int dispatched;
static uint8_t last_class, last_id;
// source_gnss_select() routes the capture: not exercised here.
void pps_capture_route(PpsInput input)
{
    (void)input;
}


static void count_handler(uint8_t c, uint8_t i, const uint8_t *p, uint16_t l, uint32_t t, void *x)
{
    (void)p;
    (void)l;
    (void)t;
    (void)x;
    dispatched++;
    last_class = c;
    last_id = i;
}


static uint16_t frame(uint8_t *out, uint8_t c, uint8_t id, uint16_t len)
{
    uint8_t payload[1100];
    for (uint16_t k = 0; k < len; k++)
        payload[k] = (uint8_t)(k * 7U + 3U);
    return ubx_encode_frame(c, id, payload, len, out, 1200);
}


static void feed(UbxParser *p, const uint8_t *b, uint32_t n, uint32_t t)
{
    for (uint32_t i = 0; i < n; i++)
        ubx_parser_feed(p, b[i], t);
}


static void test_parser(void)
{
    UbxParser p;
    uint8_t f[1200];
    uint16_t n;
    printf("parser\n");

    // False preamble with a huge length must cost one byte, not the stream.
    ubx_parser_init(&p, count_handler, NULL);
    dispatched = 0;
    uint8_t junk[] = {0x11, 0xB5, 0x62, 0x55, 0x66, 0xFF, 0xF0};
    feed(&p, junk, sizeof junk, 0);
    for (int k = 0; k < 50; k++)
    {
        n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_TIMEUTC, 20);
        feed(&p, f, n, 0);
    }
    CHECK(dispatched == 50);
    CHECK(p.stats.false_syncs >= 1);

    // Known message, wrong length: false sync.
    ubx_parser_init(&p, count_handler, NULL);
    dispatched = 0;
    uint8_t bad_status[] = {0xB5, 0x62, 0x01, 0x03, 0x11, 0x00};
    feed(&p, bad_status, sizeof bad_status, 0);
    n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_STATUS, 16);
    feed(&p, f, n, 0);
    CHECK(dispatched == 1);

    // Corrupt MON-VER near the buffer limit: resync work must stay linear.
    ubx_parser_init(&p, count_handler, NULL);
    dispatched = 0;
    memmove_bytes = 0;
    n = frame(f, UBX_CLASS_MON, UBX_ID_MON_VER, 40 + 30 * 15);
    f[n - 1] ^= 0xFF;
    feed(&p, f, n, 0);
    n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_TIMEUTC, 20);
    feed(&p, f, n, 0);
    CHECK(dispatched == 1 && last_id == UBX_ID_NAV_TIMEUTC);
    CHECK(p.stats.checksum_errors == 1);
    // Adversarial: the corrupt frame's payload is packed with plausible
    // NAV-STATUS headers, each of which must be buffered and rejected.
    ubx_parser_init(&p, count_handler, NULL);
    dispatched = 0;
    memmove_bytes = 0;
    {
        uint8_t payload[490];
        static const uint8_t fake_header[] = {0xB5, 0x62, 0x01, 0x03, 0x10, 0x00};
        for (int k = 0; k < 490; k++)
            payload[k] = fake_header[k % 6];
        n = ubx_encode_frame(UBX_CLASS_MON, UBX_ID_MON_VER, payload, 490, f, sizeof f);
        f[n - 1] ^= 0xFF;
        feed(&p, f, n, 0);
        n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_TIMEUTC, 20);
        feed(&p, f, n, 0);
    }
    printf("  adversarial 490-byte frame: %llu bytes moved during resync\n", memmove_bytes);
    CHECK(dispatched == 1 && last_id == UBX_ID_NAV_TIMEUTC);
    CHECK(memmove_bytes < 4 * UBX_PARSER_BUFFER_BYTES);

    // NAV-ORB from a full M9 database (147 satellites, 890 bytes) is framed.
    ubx_parser_init(&p, count_handler, NULL);
    dispatched = 0;
    n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_ORB, 8 + 6 * 147);
    feed(&p, f, n, 0);
    CHECK(dispatched == 1 && last_id == UBX_ID_NAV_ORB);
    // One that is not 8 + 6n long is not, and the next frame survives.
    n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_ORB, 8 + 6 * 147 + 1);
    feed(&p, f, n, 0);
    n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_CLOCK, 20);
    feed(&p, f, n, 0);
    CHECK(dispatched == 2 && last_id == UBX_ID_NAV_CLOCK && p.stats.false_syncs >= 1);

    // An oversized MON-VER (beyond UBX_PARSER_MAX_PAYLOAD) is dropped; the
    // next frame survives.
    ubx_parser_init(&p, count_handler, NULL);
    dispatched = 0;
    n = frame(f, UBX_CLASS_MON, UBX_ID_MON_VER, 40 + 30 * 34);
    feed(&p, f, n, 0);
    n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_CLOCK, 20);
    feed(&p, f, n, 0);
    CHECK(dispatched == 1 && last_id == UBX_ID_NAV_CLOCK);

    // Messages the clock does not use (NAV-PVT, NAV-DOP) are passed over
    // whole, and counted by name rather than as noise.
    ubx_parser_init(&p, count_handler, NULL);
    dispatched = 0;
    for (int k = 0; k < 10; k++)
    {
        n = frame(f, UBX_CLASS_NAV, 0x07, 92);
        feed(&p, f, n, 0);
        n = frame(f, UBX_CLASS_NAV, 0x04, 18);
        feed(&p, f, n, 0);
        n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_STATUS, 16);
        feed(&p, f, n, 0);
    }
    CHECK(dispatched == 10 && last_id == UBX_ID_NAV_STATUS);
    CHECK(p.stats.false_syncs == 0 && p.stats.checksum_errors == 0);
    CHECK(p.stats.unexpected_frames == 20 && p.stats.unexpected_other == 0);
    CHECK(p.stats.unexpected[0].class_id == UBX_CLASS_NAV &&
          p.stats.unexpected[0].message_id == 0x07 && p.stats.unexpected[0].length == 92 &&
          p.stats.unexpected[0].count == 10);
    CHECK(p.stats.unexpected[1].message_id == 0x04 && p.stats.unexpected[1].count == 10);
    // More kinds than the table holds: the rest are still counted.
    for (uint8_t id = 0x40; id < 0x46; id++)
    {
        n = frame(f, UBX_CLASS_NAV, id, 8);
        feed(&p, f, n, 0);
    }
    CHECK(p.stats.unexpected_frames == 26 && p.stats.unexpected_other == 4);
    // A corrupt frame of an unexpected message is noise: a false sync.
    n = frame(f, UBX_CLASS_NAV, 0x04, 18);
    f[n - 1] ^= 0xFF;
    feed(&p, f, n, 0);
    n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_STATUS, 16);
    feed(&p, f, n, 0);
    CHECK(dispatched == 11 && p.stats.false_syncs >= 1 && p.stats.checksum_errors == 0);

    // A stray header claiming a plausible length holds up the frames behind
    // it. If the stream then goes quiet, the timeout releases them.
    ubx_parser_init(&p, count_handler, NULL);
    dispatched = 0;
    {
        uint8_t stray[] = {0xB5, 0x62, 0x01, 0x07, 0x5C, 0x00, 0x01, 0x02};
        feed(&p, stray, sizeof stray, 200);
        n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_STATUS, 16);
        feed(&p, f, n, 200);
        n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_EOE, 4);
        feed(&p, f, n, 200);
        CHECK(dispatched == 0);
        ubx_parser_check_timeout(&p, 260);
        CHECK(dispatched == 2 && last_id == UBX_ID_NAV_EOE && p.end == 0);
        CHECK(p.stats.timeouts == 1);
    }

    // The noise that broke the skip-by-length design: a VALGET header with a
    // huge length. It must cost one byte.
    ubx_parser_init(&p, count_handler, NULL);
    dispatched = 0;
    uint8_t fake_valget[] = {0xB5, 0x62, 0x06, 0x8B, 0x01, 0xDA, 0x7B};
    feed(&p, fake_valget, sizeof fake_valget, 0);
    n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_TIMELS, 24);
    feed(&p, f, n, 0);
    CHECK(dispatched == 1 && last_id == UBX_ID_NAV_TIMELS);

    // Timeout abandons a truncated frame.
    ubx_parser_init(&p, count_handler, NULL);
    dispatched = 0;
    n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_STATUS, 16);
    feed(&p, f, 10, 100);
    ubx_parser_check_timeout(&p, 140);
    CHECK(p.end == 10);
    ubx_parser_check_timeout(&p, 150);
    CHECK(p.end == 0 && p.stats.timeouts == 1);

    // Fuzz: noise between valid frames.
    srand(1234);
    ubx_parser_init(&p, count_handler, NULL);
    dispatched = 0;
    static const uint8_t types[][3] = {{1, 2, 28},    {1, 3, 16},    {1, 0x21, 20}, {1, 0x22, 20},
                                       {1, 0x26, 24}, {0x0D, 3, 28}, {0x0D, 1, 16}};
    int sent = 0;
    for (int k = 0; k < 20000; k++)
    {
        uint8_t noise[40];
        int nn = rand() % 40;
        for (int j = 0; j < nn; j++)
            noise[j] = (rand() % 5 == 0) ? (j % 2 ? 0x62 : 0xB5) : (uint8_t)rand();
        feed(&p, noise, (uint32_t)nn, (uint32_t)k);
        int t = rand() % 7;
        n = frame(f, types[t][0], types[t][1], types[t][2]);
        feed(&p, f, n, (uint32_t)k);
        sent++;
    }
    ubx_parser_check_timeout(&p, 1000000U); // the stream goes quiet
    printf("  fuzz: %d of %d frames recovered, %lu false syncs, %lu checksum errors, "
           "%lu unexpected\n",
           dispatched, sent, (unsigned long)p.stats.false_syncs,
           (unsigned long)p.stats.checksum_errors, (unsigned long)p.stats.unexpected_frames);
    CHECK(dispatched == sent);
}


static void test_encode(void)
{
    uint8_t poll[UBX_POLL_FRAME_LENGTH];
    static const uint8_t mon_ver_poll[] = {0xB5, 0x62, 0x0A, 0x04, 0x00, 0x00, 0x0E, 0x34};
    UbxCfgMessage m;
    printf("encode\n");
    ubx_encode_poll(UBX_CLASS_MON, UBX_ID_MON_VER, poll);
    CHECK(memcmp(poll, mon_ver_poll, sizeof poll) == 0);

    // CFG-VALSET RAM, UART1 baud 115200, assembled by hand from the interface description.
    static const uint8_t baud_set[] = {0xB5, 0x62, 0x06, 0x8A, 0x0C, 0x00, 0x00, 0x01, 0x00, 0x00,
                                       0x01, 0x00, 0x52, 0x40, 0x00, 0xC2, 0x01, 0x00, 0xF3, 0xA5};
    ubx_encode_valset_begin(&m, UBX_CFG_LAYER_RAM);
    CHECK(ubx_encode_valset_add(&m, UBX_CFG_UART1_BAUDRATE, 115200));
    CHECK(ubx_encode_cfg_finish(&m));
    CHECK(m.frame_length == sizeof baud_set && memcmp(m.frame, baud_set, sizeof baud_set) == 0);

    ubx_encode_valget_begin(&m, UBX_CFG_GET_LAYER_RAM);
    CHECK(!ubx_encode_cfg_finish(&m)); // no keys
    ubx_encode_valset_begin(&m, UBX_CFG_LAYER_RAM);
    for (int k = 0; k < 70; k++)
        ubx_encode_valset_add(&m, UBX_CFG_TP_PERIOD_TP1, 1);
    CHECK(m.overflowed && !ubx_encode_cfg_finish(&m));
}


// ---- TIM-TP decoding ------------------------------------------------------
static void test_time_pulse_decode(void)
{
    // Assembled by hand from the M9 interface description: towMS 345600000,
    // towSubMS 0x80000000 (0.5 ms), qErr -2345 ps, week 2440, flags UTC
    // available + qErrInvalid, refInfo GPS / USNO.
    static const uint8_t payload[16] = {0x00, 0x70, 0x99, 0x14, 0x00, 0x00, 0x00, 0x80,
                                        0xD7, 0xF6, 0xFF, 0xFF, 0x88, 0x09, 0x12, 0x30};
    UbxTimTp tp;
    uint8_t f[64];
    uint16_t n;
    UbxParser p;
    printf("time pulse\n");
    CHECK(ubx_decode_tim_tp(payload, sizeof payload, &tp));
    CHECK(tp.time_of_week_ms == 345600000UL && tp.time_of_week_sub_ms == 0x80000000UL);
    CHECK(tp.quantisation_error_ps == -2345 && tp.week == 2440);
    CHECK((tp.flags & UBX_TP_FLAGS_UTC_AVAILABLE) && (tp.flags & UBX_TP_FLAGS_QERR_INVALID));
    CHECK((tp.reference_info & UBX_TP_REFINFO_UTC_STANDARD_MASK) >>
              UBX_TP_REFINFO_UTC_STANDARD_SHIFT ==
          UBX_UTC_USNO);
    CHECK(!ubx_decode_tim_tp(payload, 15, &tp));
    // Framed by the parser at its length, rejected at any other.
    ubx_parser_init(&p, count_handler, NULL);
    dispatched = 0;
    n = ubx_encode_frame(UBX_CLASS_TIM, UBX_ID_TIM_TP, payload, 16, f, sizeof f);
    feed(&p, f, n, 0);
    CHECK(dispatched == 1 && last_class == UBX_CLASS_TIM && last_id == UBX_ID_TIM_TP);
    n = ubx_encode_frame(UBX_CLASS_TIM, UBX_ID_TIM_TP, payload, 12, f, sizeof f);
    feed(&p, f, n, 0);
    CHECK(dispatched == 1);
}


// ---- Epoch assembly ------------------------------------------------------
static UbxNavStatus status_at(uint32_t tow)
{
    UbxNavStatus s = {0};
    s.time_of_week_ms = tow;
    s.fix_type = UBX_FIX_3D;
    s.flags = 0x0D;
    return s;
}


static UbxNavTimeutc utc_at(uint32_t tow, int64_t t, int32_t nano)
{
    UbxNavTimeutc u = {0};
    struct tm tm;
    time_t tt = (time_t)t;
    gmtime_r(&tt, &tm);
    u.time_of_week_ms = tow;
    u.year = (uint16_t)(tm.tm_year + 1900);
    u.month = (uint8_t)(tm.tm_mon + 1);
    u.day = (uint8_t)tm.tm_mday;
    u.hour = (uint8_t)tm.tm_hour;
    u.minute = (uint8_t)tm.tm_min;
    u.second = (uint8_t)tm.tm_sec;
    u.fractional_second_ns = nano;
    u.validity_flags = 0x07;
    return u;
}


static void test_epoch(void)
{
    GnssEpochAssembler a;
    GnssPpsReference pps = {10, 1000, true};
    const int64_t t0 = 1791900000; // 2026-10-13
    printf("epoch\n");

    for (int k = 0; k < 2000; k++)
    {
        int64_t t = (int64_t)((unsigned)rand() % 4000000000u);
        struct tm tm;
        time_t tt = (time_t)t;
        gmtime_r(&tt, &tm);
        UtcCivil civil = {
            (uint16_t)(tm.tm_year + 1900), (uint8_t)(tm.tm_mon + 1), (uint8_t)tm.tm_mday,
            (uint8_t)tm.tm_hour,           (uint8_t)tm.tm_min,       (uint8_t)tm.tm_sec};
        if (utc_from_civil(&civil) != (uint32_t)t)
        {
            CHECK(0);
            break;
        }
    }

    gnss_epoch_init(&a);
    UbxNavPosllh pos = {0};
    pos.time_of_week_ms = 5000;
    pos.latitude_e7 = 42;
    gnss_epoch_add_position(&a, &pos); // arrives first, as on u-blox
    UbxNavStatus s = status_at(5000);
    UbxNavTimeutc u = utc_at(5000, t0, -150);
    CHECK(!gnss_epoch_add_status(&a, &s, 1120, pps));
    CHECK(gnss_epoch_add_time_utc(&a, &u, 1120, pps));
    const GnssEpoch *e = gnss_epoch_latest(&a);
    CHECK(e && e->time_valid && e->pps_associated && e->pps_sequence == 10 && e->utc_seconds == t0);
    CHECK(e->has_position && e->position.latitude_e7 == 42);
    UbxNavClock c = {0};
    c.time_of_week_ms = 5000;
    c.clock_bias_ns = 7;
    gnss_epoch_add_clock(&a, &c); // after publication
    CHECK(e->has_clock && e->clock.clock_bias_ns == 7);

    // Next epoch, but the PPS edge was missed: must not label edge 10 again.
    s = status_at(6000);
    u = utc_at(6000, t0 + 1, -150);
    gnss_epoch_add_status(&a, &s, 2120, pps);
    gnss_epoch_add_time_utc(&a, &u, 2120, pps);
    e = gnss_epoch_latest(&a);
    CHECK(e->time_valid && !e->pps_associated && a.stats.unassociated == 1);

    // Edge seen, but too long before the message.
    GnssPpsReference stale = {11, 2000, true};
    s = status_at(7000);
    u = utc_at(7000, t0 + 2, 0);
    gnss_epoch_add_status(&a, &s, 3100, stale);
    gnss_epoch_add_time_utc(&a, &u, 3100, stale);
    CHECK(!gnss_epoch_latest(&a)->pps_associated);

    // Rounding: 59.6 s rounds up into the next minute.
    GnssEpochAssembler b;
    gnss_epoch_init(&b);
    GnssPpsReference p2 = {1, 0, true};
    s = status_at(1000);
    u = utc_at(1000, t0 + 59 - (t0 % 60), 400000000);
    gnss_epoch_add_status(&b, &s, 100, p2);
    gnss_epoch_add_time_utc(&b, &u, 100, p2);
    CHECK(!gnss_epoch_latest(&b)->time_valid); // 400 ms off the second: misaligned
    s = status_at(2000);
    u = utc_at(2000, t0 + 59 - (t0 % 60), 999999800);
    p2.sequence = 2;
    gnss_epoch_add_status(&b, &s, 200, p2);
    gnss_epoch_add_time_utc(&b, &u, 200, p2);
    e = gnss_epoch_latest(&b);
    CHECK(e->time_valid && e->utc_seconds == t0 + 60 - (t0 % 60) &&
          e->offset_from_second_ns == -200);

    // Leap second 23:59:60.
    const UtcCivil eve_civil = {2026, 12, 31, 23, 59, 59};
    const uint32_t new_year_eve = utc_from_civil(&eve_civil);
    s = status_at(3000);
    u = utc_at(3000, new_year_eve, 0);
    u.second = 60; // 23:59:60
    p2.sequence = 3;
    gnss_epoch_add_status(&b, &s, 300, p2);
    gnss_epoch_add_time_utc(&b, &u, 300, p2);
    e = gnss_epoch_latest(&b);
    CHECK(e->leap_second && e->utc_seconds == new_year_eve && e->time_valid);

    // No fix: published but not time-valid. Abandoned epoch counted.
    s = status_at(4000);
    s.flags = 0;
    u = utc_at(4000, t0, 0);
    gnss_epoch_add_status(&b, &s, 400, p2);
    s = status_at(5000);
    gnss_epoch_add_status(&b, &s, 500, p2);
    CHECK(b.stats.abandoned == 1);
    s = status_at(5000);
    s.flags = 0;
    u = utc_at(5000, t0, 0);
    GnssEpochAssembler d;
    gnss_epoch_init(&d);
    gnss_epoch_add_status(&d, &s, 0, p2);
    gnss_epoch_add_time_utc(&d, &u, 0, p2);
    CHECK(!gnss_epoch_latest(&d)->time_valid && !gnss_epoch_latest(&d)->fix_ok);

    // NAV-EOE: marks the published epoch final; an epoch still missing a
    // required part is abandoned at once, and cannot be completed later.
    {
        UbxNavEoe end = {5000};
        GnssEpochAssembler e;
        gnss_epoch_init(&e);
        s = status_at(5000);
        u = utc_at(5000, t0, 0);
        gnss_epoch_add_status(&e, &s, 0, p2);
        gnss_epoch_add_time_utc(&e, &u, 0, p2);
        CHECK(!gnss_epoch_latest(&e)->ended);
        gnss_epoch_end(&e, &end);
        CHECK(gnss_epoch_latest(&e)->ended && e.stats.abandoned == 0);

        s = status_at(6000);
        u = utc_at(6000, t0 + 1, 0);
        end.time_of_week_ms = 6000;
        gnss_epoch_add_status(&e, &s, 1000, p2);
        gnss_epoch_end(&e, &end);
        CHECK(e.stats.abandoned == 1 && !e.building_active);
        CHECK(gnss_epoch_latest(&e)->time_of_week_ms == 5000);
        gnss_epoch_end(&e, &end); // repeated: no double count
        CHECK(e.stats.abandoned == 1);
    }
}


// ---- Service against a configured receiver ------------------------------
static uint32_t now;
static void run_until(uint32_t until)
{
    for (; now < until; now++)
    {
        sim_step(now);
        if (now % 10U == 0U)
            gnss_service(now, sim_pps_reference());
    }
}


// A receiver as provisioning will leave it: UBX at 115200, the clock's
// messages enabled.
static void boot_receiver_at(bool with_time_pulse, int64_t start_unix_seconds)
{
    SimReceiverConfig configured = {
        true, GNSS_OPERATING_BAUD, true, true, true, false, 120, false, false, 0, NULL};
    host_uart2_reset();
    now = 1;
    sim_init(&configured, start_unix_seconds);
    sim_set_message_rate(UBX_CFG_MSGOUT_NAV_POSLLH_UART1, 1);
    sim_set_message_rate(UBX_CFG_MSGOUT_NAV_STATUS_UART1, 1);
    sim_set_message_rate(UBX_CFG_MSGOUT_NAV_TIMEUTC_UART1, 1);
    sim_set_message_rate(UBX_CFG_MSGOUT_NAV_CLOCK_UART1, 1);
    sim_set_message_rate(UBX_CFG_MSGOUT_NAV_TIMELS_UART1, 10);
    sim_set_message_rate(UBX_CFG_MSGOUT_TIM_TP_UART1, with_time_pulse ? 1U : 0U);
    sim_set_message_rate(UBX_CFG_MSGOUT_TIM_TM2_UART1, 1);
    sim_set_message_rate(UBX_CFG_MSGOUT_NAV_EOE_UART1, 1);
    sim_set_epoch_mark_offset(37);
    gnss_init(40000000UL, now);
}


static void boot_configured_receiver(bool with_time_pulse)
{
    boot_receiver_at(with_time_pulse, 1791900000);
}


/* A leap second, end to end: NAV-TIMELS announces it, NAV-TIMEUTC reports
 * 23:59:60, and every PPS edge is labelled correctly both just after it is
 * captured (counted on from the previous epoch's label, as the clock reads
 * it) and once its own epoch has arrived. */
static void test_leap_second(int8_t change)
{
    const int64_t midnight = 1798761600; // 2027-01-01T00:00:00Z
    UtcLeap leap;
    int64_t labels[8];
    bool leaps[8];
    int n = 0, wrong = 0;
    bool announced = false;

    printf("leap second %+d\n", change);
    boot_receiver_at(false, midnight - 30);
    sim_schedule_leap(midnight, change);
    run_until(now + 1500);
    for (uint32_t end = now + 40000; now < end; now++)
    {
        sim_step(now);
        if (now % 10U == 0U)
            gnss_service(now, sim_pps_reference());
        if (now % 1000U == 1U || now % 1000U == 500U)
        {
            uint32_t utc;
            bool is_leap;
            bool ok = gnss_utc_at_pps(sim_pps_reference().sequence, now, &utc, &is_leap);
            if (!ok || utc != sim_utc_of_last_pps() || is_leap != sim_leap_of_last_pps())
            {
                wrong++;
                printf("  at %u ms: got %lld%s, edge was %lld%s\n", (unsigned)(now % 1000U),
                       (long long)utc, is_leap ? " leap" : "", (long long)sim_utc_of_last_pps(),
                       sim_leap_of_last_pps() ? " leap" : "");
            }
            // Ahead of the event, it is known as that midnight.
            if (now % 1000U == 500U && sim_utc_of_last_pps() == midnight - 10)
                announced = gnss_leap_event(now, &leap) && leap.event_utc == midnight &&
                            leap.change == change;
            if (now % 1000U == 1U && sim_utc_of_last_pps() >= midnight - 3 && n < 8)
            {
                labels[n] = utc;
                leaps[n++] = is_leap;
            }
        }
    }
    printf("  labels from 23:59:57:");
    for (int k = 0; k < n; k++)
        printf(" %+lld%s", (long long)(labels[k] - midnight), leaps[k] ? "(60)" : "");
    printf("\n");
    CHECK(wrong == 0);
    CHECK(n == 8);
    if (change > 0)
        CHECK(labels[0] == midnight - 3 && labels[2] == midnight - 1 && !leaps[2] &&
              labels[3] == midnight - 1 && leaps[3] && labels[4] == midnight);
    else
        CHECK(labels[0] == midnight - 3 && labels[1] == midnight - 2 && labels[2] == midnight);
    CHECK(announced);
}


static void test_service(void)
{
    const GnssState *g;
    const UbxTimTp *pulse;
    uint32_t utc;
    int8_t change, leap;
    int32_t to_event;
    long labelled = 0, pulses_matched = 0;
    printf("service\n");

    boot_configured_receiver(true);
    run_until(now + 1500); // first edge at 1 s, labelled ~120 ms later
    g = gnss_state();
    CHECK(g->detection.state == GNSS_DETECTION_CONFIRMED);
    CHECK(strcmp(g->detection.identity.module_name, "NEO-M9N") == 0);
    CHECK(host_uart2_baud() == GNSS_OPERATING_BAUD);

    // Every edge labelled with the right second, and every TIM-TP tied to
    // the edge it describes, with that edge's qErr.
    for (uint32_t end = now + 20000; now < end; now++)
    {
        sim_step(now);
        if (now % 10U == 0U)
            gnss_service(now, sim_pps_reference());
        if (now % 1000U == 1U) // just after an edge, as the epoch report runs
        {
            uint32_t edge = sim_pps_reference().sequence;
            CHECK(gnss_utc_at_pps(edge, now, &utc, NULL) && utc == sim_utc_of_last_pps());
            labelled++;
            if (gnss_time_pulse(edge, &pulse))
            {
                CHECK(pulse->quantisation_error_ps == sim_qerr_of_last_pps());
                pulses_matched++;
            }
        }
    }
    printf("  20 s: %ld edges labelled, %ld with their TIM-TP qErr\n", labelled, pulses_matched);
    CHECK(pulses_matched >= labelled - 1); // the first edge has none
    CHECK(gnss_is_present(now) && gnss_has_fix(now));
    CHECK(g->has_leap_seconds && gnss_leap_seconds(now, &leap) && leap == 18);
    CHECK(gnss_leap_pending(now, &change, &to_event) && change == 1 && to_event <= 3600);
    CHECK(g->time_pulses_unassociated == 0);

    // Every message the receiver sends is framed, NAV-EOE included, and the
    // latest epoch has been closed by it.
    {
        UbxParserStats stats;
        gnss_parser_stats(&stats);
        printf("  parser: %lu valid, %lu false syncs\n", (unsigned long)stats.valid_frames,
               (unsigned long)stats.false_syncs);
        CHECK(stats.false_syncs == 0 && stats.checksum_errors == 0);
        CHECK(gnss_fresh_epoch(now) != NULL && gnss_fresh_epoch(now)->ended);
    }

    // TIM-TM2: the epoch edge is the receiver's falling edge (inverted on the
    // board), 37 ns after the second; then 12 ns before it.
    {
        int32_t offset;
        uint32_t accuracy;
        CHECK(gnss_mark_offset(now, &offset, &accuracy) && offset == 37 && accuracy == 45);
        sim_set_epoch_mark_offset(-12);
        run_until(now + 1000);
        CHECK(gnss_mark_offset(now, &offset, &accuracy) && offset == -12);
        CHECK(g->time_marks_out_of_window == 0);

        // A latch pulse mid-second (V2: the display shares EXTINT) is not
        // the epoch edge, either side of the second.
        sim_set_epoch_mark_offset(250000000L);
        run_until(now + 1000);
        CHECK(!gnss_mark_offset(now, &offset, &accuracy));
        sim_set_epoch_mark_offset(-1000001L);
        run_until(now + 1000);
        CHECK(!gnss_mark_offset(now, &offset, &accuracy));
        CHECK(g->time_marks_out_of_window >= 2);
        sim_set_epoch_mark_offset(999999L);
        run_until(now + 1000);
        CHECK(gnss_mark_offset(now, &offset, &accuracy) && offset == 999999L);
        sim_set_epoch_mark_offset(37);
    }

    // The clock's view of GNSS as a time source (sync/source_gnss.c): the
    // edge captured in our epoch, its label, tAcc and the TM2 cross-check.
    {
        TimingSnapshot snap;
        SyncSourceReport report;
        run_until(now + 2000 - now % 1000U + 1U); // just after an edge, TM2 settled
        memset(&snap, 0, sizeof snap);
        // Watched, and captured too: the capture 1 us before the watch.
        snap.monitor.inputs[PPS_INPUT_GNSS].valid = true;
        snap.monitor.inputs[PPS_INPUT_GNSS].sequence = sim_pps_reference().sequence;
        snap.monitor.inputs[PPS_INPUT_GNSS].stamp = 1000040UL;
        snap.capture.reference_input = PPS_INPUT_GNSS;
        snap.capture.reference_capture_valid = true;
        snap.capture.reference_capture = 1000000UL;
        source_gnss_report(&snap, now, &report);
        CHECK(report.present && report.time_valid && report.edge && report.labelled);
        CHECK(report.captured && report.edge_stamp == 1000000UL);
        CHECK(report.utc_seconds == sim_utc_of_last_pps() && !report.leap_second);
        CHECK(report.edge_sequence == sim_pps_reference().sequence);
        CHECK(report.uncertainty_ns == 20U);
        CHECK(report.cross_check && report.cross_check_ns == 37);
        CHECK(report.leap.change == 0); // the sim's default TIMELS is not a midnight
        // Routed elsewhere (NTP selected): watched only, still labelled.
        snap.capture.reference_input = PPS_INPUT_ESP;
        source_gnss_report(&snap, now, &report);
        CHECK(report.edge && report.labelled && !report.captured);
        CHECK(report.edge_stamp == 1000040UL - PPS_MONITOR_LATENCY_TICKS);
        snap.monitor.inputs[PPS_INPUT_GNSS].valid = false;
        source_gnss_report(&snap, now, &report);
        CHECK(report.present && !report.edge && !report.labelled);
    }

    // Receiver goes unlocked: no PPS, time stops being usable, and qErr is
    // flagged invalid so no edge gets one.
    sim_set_locked(false);
    run_until(now + 3000);
    CHECK(!gnss_utc_at_pps(sim_pps_reference().sequence, now, &utc, NULL));
    {
        TimingSnapshot snap;
        SyncSourceReport report;
        memset(&snap, 0, sizeof snap);
        source_gnss_report(&snap, now, &report);
        CHECK(report.present && !report.time_valid);
    }
    CHECK(!gnss_time_pulse(sim_pps_reference().sequence + 1U, &pulse));
    sim_set_locked(true);
    run_until(now + 2000);
    CHECK(gnss_utc_at_pps(sim_pps_reference().sequence, now, &utc, NULL) &&
          utc == sim_utc_of_last_pps());

    // One missing pulse while locked must never mislabel the second, nor
    // attach a TIM-TP to the wrong edge.
    sim_drop_next_pps();
    for (uint32_t end = now + 3000; now < end; now++)
    {
        sim_step(now);
        if (now % 10U == 0U)
        {
            uint32_t edge = sim_pps_reference().sequence;
            gnss_service(now, sim_pps_reference());
            if (gnss_utc_at_pps(edge, now, &utc, NULL))
                CHECK(utc == sim_utc_of_last_pps());
            if (gnss_time_pulse(edge, &pulse))
                CHECK(pulse->quantisation_error_ps == sim_qerr_of_last_pps());
        }
    }

    // Receiver without TIM-TP enabled: everything else still works.
    boot_configured_receiver(false);
    run_until(now + 3000);
    CHECK(gnss_utc_at_pps(sim_pps_reference().sequence, now, &utc, NULL) &&
          utc == sim_utc_of_last_pps());
    CHECK(!gnss_state()->has_time_pulse);

    // Absent receiver: detection gives up, nothing claims to be present.
    {
        SimReceiverConfig absent = {
            false, GNSS_OPERATING_BAUD, true, true, true, false, 120, false, false, 0, NULL};
        host_uart2_reset();
        now = 1;
        sim_init(&absent, 1791900000);
        gnss_init(40000000UL, now);
        run_until(now + 3000);
        CHECK(gnss_state()->detection.state == GNSS_DETECTION_FAILED);
        CHECK(!gnss_is_present(now));
    }
}


// ---- Setup: the receiver's configuration on command ------------------------

// MON-RF decoding: the length must match the block count; blocks beyond
// the two kept are counted.
static void test_mon_rf_decode(void)
{
    uint8_t p[4 + 3 * 24];
    UbxMonRf rf;

    printf("MON-RF decode\n");
    memset(p, 0, sizeof p);
    p[1] = 2;
    p[4] = 0;
    p[5] = 0x02 | 0x40; // warning, and bits above the jamming field
    p[6] = UBX_RF_ANT_OPEN;
    p[7] = UBX_RF_POWER_OFF;
    // The interface description's offsets count the 4-byte header: noise at
    // 16 + n * 24 is the block's 12th byte.
    p[16] = 0x34;
    p[17] = 0x12; // noise 0x1234
    p[18] = 0xFF;
    p[19] = 0x1F; // AGC 8191
    p[20] = 200;
    p[28] = 1; // the second block: L5
    CHECK(ubx_decode_mon_rf(p, 4 + 2 * 24, &rf) && rf.block_count == 2);
    CHECK(rf.blocks[0].jamming == UBX_RF_JAMMING_WARNING &&
          rf.blocks[0].antenna_status == UBX_RF_ANT_OPEN &&
          rf.blocks[0].antenna_power == UBX_RF_POWER_OFF && rf.blocks[0].noise_per_ms == 0x1234 &&
          rf.blocks[0].agc_count == UBX_RF_AGC_FULL_SCALE && rf.blocks[0].cw_suppression == 200);
    CHECK(rf.blocks[1].block_id == 1);
    CHECK(!ubx_decode_mon_rf(p, 4 + 24, &rf)); // says 2, holds 1
    CHECK(!ubx_decode_mon_rf(p, 4 + 2 * 24 + 1, &rf));
    p[1] = 3;
    CHECK(ubx_decode_mon_rf(p, 4 + 3 * 24, &rf) && rf.block_count == 3 &&
          rf.blocks[1].block_id == 1);
    CHECK(!ubx_decode_mon_rf(p, 3, &rf));
}


// Bytes that cannot start a UBX frame are counted: NMEA, or noise.
static void test_non_ubx_count(void)
{
    static const char nmea[] = "$GNRMC,120000.00,A*6A\r\n";
    UbxParser parser;
    uint8_t f[64];
    uint16_t n = frame(f, UBX_CLASS_NAV, UBX_ID_NAV_EOE, UBX_NAV_EOE_LENGTH);

    printf("non-UBX bytes\n");
    ubx_parser_init(&parser, count_handler, NULL);
    feed(&parser, (const uint8_t *)nmea, sizeof nmea - 1U, 0);
    feed(&parser, f, n, 0);
    CHECK(parser.stats.non_ubx_bytes == sizeof nmea - 1U && parser.stats.valid_frames == 1);
    // A B5 not followed by 62: both bytes counted.
    f[1] = 0x00;
    feed(&parser, f, 2, 1);
    CHECK(parser.stats.non_ubx_bytes == sizeof nmea - 1U + 2U);
}


// A field V2's receiver: configured in u-center for the stock firmware, so
// UBX at 115200 with NAV-STATUS, TIMEUTC, CLOCK, POSLLH and TIM-TM2, but
// no NAV-TIMELS, NAV-EOE or TIM-TP, NMEA still on, the jamming monitor off.
static void boot_field_receiver(SimReceiverConfig config)
{
    host_uart2_reset();
    now = 1;
    sim_init(&config, 1791900000);
    sim_set_message_rate(UBX_CFG_MSGOUT_NAV_POSLLH_UART1, 1);
    sim_set_message_rate(UBX_CFG_MSGOUT_NAV_STATUS_UART1, 1);
    sim_set_message_rate(UBX_CFG_MSGOUT_NAV_TIMEUTC_UART1, 1);
    sim_set_message_rate(UBX_CFG_MSGOUT_NAV_CLOCK_UART1, 1);
    sim_set_message_rate(UBX_CFG_MSGOUT_TIM_TM2_UART1, 1);
    gnss_init(40000000UL, now);
}


static SimReceiverConfig field_receiver(void)
{
    SimReceiverConfig config = {
        true, GNSS_OPERATING_BAUD, true, true, true, false, 120, true, false, 0, NULL};
    return config;
}


// Runs until the operation started is done (or 5 s): its result.
static GnssSetupResult run_setup(GnssSetupOperation operation, bool print)
{
    GnssSetupResult result = gnss_setup_command(operation, now);
    uint32_t until = now + 5000U;

    if (result != GNSS_SETUP_OK)
    {
        return result;
    }
    while (now < until)
    {
        run_until(now + 10U);
        if (gnss_setup_done(&result))
        {
            if (print)
            {
                gnss_setup_report();
            }
            return result;
        }
    }
    return GNSS_SETUP_BUSY; // never ended
}


static uint8_t item_named(const char *name)
{
    for (uint8_t i = 0; i < GNSS_SETUP_ITEMS; i++)
        if (strcmp(gnss_setup_item(i)->name, name) == 0)
            return i;
    return GNSS_SETUP_ITEMS;
}


static bool layer_is(uint8_t layer, uint32_t key, uint32_t value)
{
    bool found;
    uint32_t held = sim_layer_value(layer, key, &found);
    return found && held == value;
}


static bool stored_in(uint8_t layer, uint32_t key)
{
    bool found;
    (void)sim_layer_value(layer, key, &found);
    return found;
}


static void test_setup(void)
{
    const GnssState *g = gnss_state();
    uint32_t frames;

    printf("setup\n");
    // The items: every one has an M9 key, none an F10 key yet.
    for (uint8_t i = 0; i < GNSS_SETUP_ITEMS; i++)
    {
        CHECK(gnss_setup_item(i)->keys[GNSS_FAMILY_M9] != 0UL);
        CHECK(gnss_setup_item(i)->keys[GNSS_FAMILY_F10] == 0UL);
    }
    CHECK(gnss_setup_family("NEO-M9N", "SPG 4.04") == GNSS_FAMILY_M9);
    CHECK(gnss_setup_family("NEO-F10T", "SPG 6.00") == GNSS_FAMILY_F10);
    CHECK(gnss_setup_family("NEO-F10N", NULL) == GNSS_FAMILY_F10);
    CHECK(gnss_setup_family("MAX-M10S", "SPG 5.10") == GNSS_FAMILY_UNKNOWN);
    // Without a name, from the firmware: M9's SPG 4.xx only. A name never
    // gives way to the firmware.
    CHECK(gnss_setup_family("", "SPG 4.04") == GNSS_FAMILY_M9);
    CHECK(gnss_setup_family(NULL, "SPG 4.03") == GNSS_FAMILY_M9);
    CHECK(gnss_setup_family("", "SPG 5.10") == GNSS_FAMILY_UNKNOWN);
    CHECK(gnss_setup_family("", "SPG 6.00") == GNSS_FAMILY_UNKNOWN);
    CHECK(gnss_setup_family("", "SPG 40.0") == GNSS_FAMILY_UNKNOWN);
    CHECK(gnss_setup_family("", "") == GNSS_FAMILY_UNKNOWN);
    CHECK(gnss_setup_family(NULL, NULL) == GNSS_FAMILY_UNKNOWN);
    CHECK(gnss_setup_family("MAX-M10S", "SPG 4.04") == GNSS_FAMILY_UNKNOWN);

    // Before: the watch names what is missing, once it can tell, and sees NMEA.
    boot_field_receiver(field_receiver());
    run_until(now + 2500);
    CHECK(g->detection.state == GNSS_DETECTION_CONFIRMED);
    CHECK(!gnss_watch_missing(&g->watch, item_named("NAV-EOE"), now)); // too soon to tell
    run_until(now + 35000);
    CHECK(gnss_watch_missing(&g->watch, item_named("NAV-EOE"), now));
    CHECK(gnss_watch_missing(&g->watch, item_named("NAV-TIMELS"), now));
    CHECK(gnss_watch_missing(&g->watch, item_named("TIM-TP"), now));
    CHECK(!gnss_watch_missing(&g->watch, item_named("NAV-STATUS"), now));
    CHECK(!gnss_watch_missing(&g->watch, item_named("TIM-TM2"), now));
    CHECK(!gnss_watch_missing(&g->watch, item_named("MON-RF"), now)); // optional
    CHECK(g->watch.non_ubx_last_window > GNSS_WATCH_NON_UBX_LIMIT);
    CHECK(!g->has_rf);
    gnss_print(now, true);

    // setup: read, the differing items set in RAM, read back. Nothing stored.
    frames = sim_cfg_frames();
    CHECK(run_setup(GNSS_SETUP_SETUP, true) == GNSS_SETUP_OK);
    CHECK(sim_cfg_frames() == frames + 3U); // VALGET, VALSET, VALGET
    CHECK(sim_last_layers() == UBX_CFG_LAYER_RAM);
    CHECK(layer_is(UBX_CFG_GET_LAYER_RAM, UBX_CFG_MSGOUT_NAV_EOE_UART1, 1));
    CHECK(layer_is(UBX_CFG_GET_LAYER_RAM, UBX_CFG_MSGOUT_NAV_TIMELS_UART1, 10));
    CHECK(layer_is(UBX_CFG_GET_LAYER_RAM, UBX_CFG_MSGOUT_TIM_TP_UART1, 1));
    CHECK(layer_is(UBX_CFG_GET_LAYER_RAM, UBX_CFG_MSGOUT_MON_RF_UART1, 10));
    CHECK(layer_is(UBX_CFG_GET_LAYER_RAM, UBX_CFG_UART1OUTPROT_NMEA, 0));
    CHECK(layer_is(UBX_CFG_GET_LAYER_RAM, UBX_CFG_ITFM_ENABLE, 1));
    CHECK(!stored_in(UBX_CFG_GET_LAYER_BBR, UBX_CFG_MSGOUT_NAV_EOE_UART1));
    CHECK(!stored_in(UBX_CFG_GET_LAYER_FLASH, UBX_CFG_MSGOUT_NAV_EOE_UART1));
    CHECK(g->setup.items[item_named("NAV-STATUS")].written == false);
    CHECK(g->setup.items[item_named("NAV-EOE")].written &&
          g->setup.items[item_named("NAV-EOE")].before == 0);

    // After: everything arrives, MON-RF with the jamming monitor's state,
    // and the NMEA stops.
    run_until(now + 35000);
    for (uint8_t i = 0; i < GNSS_SETUP_ITEMS; i++)
        CHECK(!gnss_watch_missing(&g->watch, i, now));
    CHECK(g->watch.non_ubx_last_window == 0);
    CHECK(g->has_rf && g->rf.block_count == 1 && g->rf.blocks[0].jamming == UBX_RF_JAMMING_OK &&
          g->rf.blocks[0].antenna_status == UBX_RF_ANT_DONTKNOW);
    CHECK(gnss_fresh_epoch(now) != NULL && gnss_fresh_epoch(now)->ended);
    gnss_print(now, true);

    // No fix: TIM-TP stops, as a NEO-M9N's does, and is not called missing;
    // once the fix is back it is judged again, after its window.
    sim_set_locked(false);
    run_until(now + 35000);
    CHECK(!gnss_watch_missing(&g->watch, item_named("TIM-TP"), now));
    CHECK(!gnss_watch_missing(&g->watch, item_named("NAV-EOE"), now));
    sim_set_locked(true);
    run_until(now + 2000);
    CHECK(!gnss_watch_missing(&g->watch, item_named("TIM-TP"), now)); // too soon to tell
    run_until(now + 10000);
    CHECK(!gnss_watch_missing(&g->watch, item_named("TIM-TP"), now));
    {
        // TIM-TP off while the fix holds: missing again.
        sim_set_message_rate(UBX_CFG_MSGOUT_TIM_TP_UART1, 0);
        run_until(now + 5000);
        CHECK(gnss_watch_missing(&g->watch, item_named("TIM-TP"), now));
        sim_set_message_rate(UBX_CFG_MSGOUT_TIM_TP_UART1, 1);
        run_until(now + 2000);
    }

    // Again: nothing differs, so only the read.
    frames = sim_cfg_frames();
    CHECK(run_setup(GNSS_SETUP_SETUP, true) == GNSS_SETUP_OK);
    CHECK(sim_cfg_frames() == frames + 1U);

    // save: everything in RAM, BBR and flash, each read back.
    frames = sim_cfg_frames();
    CHECK(run_setup(GNSS_SETUP_SAVE, true) == GNSS_SETUP_OK);
    CHECK(sim_cfg_frames() == frames + 4U); // VALSET, then a VALGET per layer
    CHECK(sim_last_layers() == (UBX_CFG_LAYER_RAM | UBX_CFG_LAYER_BBR | UBX_CFG_LAYER_FLASH));
    CHECK(layer_is(UBX_CFG_GET_LAYER_BBR, UBX_CFG_MSGOUT_NAV_EOE_UART1, 1));
    CHECK(layer_is(UBX_CFG_GET_LAYER_FLASH, UBX_CFG_MSGOUT_NAV_EOE_UART1, 1));
    CHECK(layer_is(UBX_CFG_GET_LAYER_FLASH, UBX_CFG_UART1OUTPROT_NMEA, 0));
    CHECK(layer_is(UBX_CFG_GET_LAYER_FLASH, UBX_CFG_MSGOUT_NAV_STATUS_UART1, 1));
    CHECK(layer_is(UBX_CFG_GET_LAYER_FLASH, UBX_CFG_ITFM_ENABLE, 1));
    // Only the setup's items: nothing report-only is stored.
    CHECK(!stored_in(UBX_CFG_GET_LAYER_FLASH, UBX_CFG_TP_ANT_CABLEDELAY));
    CHECK(!stored_in(UBX_CFG_GET_LAYER_BBR, UBX_CFG_UART1_BAUDRATE));

    // config: one read, nothing set.
    frames = sim_cfg_frames();
    CHECK(run_setup(GNSS_SETUP_CONFIG, true) == GNSS_SETUP_OK);
    CHECK(sim_cfg_frames() == frames + 1U);
    CHECK(g->setup.items[item_named("Antenna cable delay ns")].before == 50);
    CHECK(g->setup.items[item_named("UART1 baud")].before == GNSS_OPERATING_BAUD);

    // One at a time.
    CHECK(gnss_setup_command(GNSS_SETUP_SETUP, now) == GNSS_SETUP_OK);
    CHECK(gnss_setup_command(GNSS_SETUP_CONFIG, now) == GNSS_SETUP_BUSY);
    CHECK(run_setup(GNSS_SETUP_CONFIG, false) == GNSS_SETUP_BUSY);
    {
        GnssSetupResult result;
        run_until(now + 1000);
        CHECK(gnss_setup_done(&result) && result == GNSS_SETUP_OK);
        CHECK(!gnss_setup_done(&result)); // collected once
    }

    // No flash layer: save is set in RAM and BBR, and said to be.
    {
        SimReceiverConfig config = field_receiver();
        config.has_flash = false;
        boot_field_receiver(config);
        run_until(now + 2500);
        frames = sim_cfg_frames();
        CHECK(run_setup(GNSS_SETUP_SAVE, true) == GNSS_SETUP_FLASH_REFUSED);
        CHECK(sim_cfg_frames() == frames + 4U); // VALSET refused, again without flash, RAM, BBR
        CHECK(sim_last_layers() == (UBX_CFG_LAYER_RAM | UBX_CFG_LAYER_BBR));
        CHECK(layer_is(UBX_CFG_GET_LAYER_BBR, UBX_CFG_MSGOUT_NAV_EOE_UART1, 1));
        CHECK(layer_is(UBX_CFG_GET_LAYER_RAM, UBX_CFG_MSGOUT_NAV_EOE_UART1, 1));
    }

    // A receiver that never answers: the step times out.
    {
        SimReceiverConfig config = field_receiver();
        uint32_t started;
        config.ignores_cfg = true;
        boot_field_receiver(config);
        run_until(now + 2500);
        started = now;
        CHECK(run_setup(GNSS_SETUP_SETUP, true) == GNSS_SETUP_NO_ANSWER);
        CHECK(now - started >= GNSS_SETUP_STEP_TIMEOUT_MS && now - started < 1100U);
    }

    // A key ACKed but not applied: read back, not as set.
    {
        SimReceiverConfig config = field_receiver();
        config.unapplied_key = UBX_CFG_MSGOUT_NAV_EOE_UART1;
        boot_field_receiver(config);
        run_until(now + 2500);
        CHECK(run_setup(GNSS_SETUP_SETUP, true) == GNSS_SETUP_NOT_AS_SET);
    }

    // A key the receiver does not know: the whole read is NAKed.
    {
        SimReceiverConfig config = field_receiver();
        config.supports_tim_tm2 = false;
        boot_field_receiver(config);
        run_until(now + 2500);
        frames = sim_cfg_frames();
        CHECK(run_setup(GNSS_SETUP_SETUP, true) == GNSS_SETUP_REFUSED);
        CHECK(sim_cfg_frames() == frames + 1U); // nothing written
    }

    // Receivers whose keys are not known: refused before anything is sent.
    {
        SimReceiverConfig config = field_receiver();
        config.module = "NEO-F10T";
        boot_field_receiver(config);
        run_until(now + 2500);
        CHECK(strcmp(g->detection.identity.module_name, "NEO-F10T") == 0);
        CHECK(gnss_setup_command(GNSS_SETUP_SETUP, now) == GNSS_SETUP_UNSUPPORTED);
        config.module = "MAX-M10S";
        boot_field_receiver(config);
        run_until(now + 2500);
        CHECK(gnss_setup_command(GNSS_SETUP_CONFIG, now) == GNSS_SETUP_UNSUPPORTED);
        CHECK(sim_cfg_frames() == 0);
    }

    // A relabelled M9: no MOD= in MON-VER, SPG 4.04. Taken for an M9 by its
    // firmware, and set up like one.
    {
        SimReceiverConfig config = field_receiver();
        config.module = "";
        boot_field_receiver(config);
        run_until(now + 2500);
        CHECK(g->detection.state == GNSS_DETECTION_CONFIRMED);
        CHECK(g->detection.identity.module_name[0] == '\0');
        CHECK(strcmp(g->detection.identity.firmware_version, "SPG 4.04") == 0);
        CHECK(run_setup(GNSS_SETUP_SETUP, false) == GNSS_SETUP_OK);
        CHECK(g->setup.family == GNSS_FAMILY_M9);
        CHECK(strcmp(g->setup.module, "M9 by firmware") == 0);
        CHECK(sim_config_value(UBX_CFG_MSGOUT_NAV_EOE_UART1, NULL) == 1U);
        // ... with another firmware: refused before anything is sent.
        config.firmware = "SPG 5.10";
        boot_field_receiver(config);
        run_until(now + 2500);
        CHECK(g->detection.identity.module_name[0] == '\0');
        CHECK(gnss_setup_command(GNSS_SETUP_SETUP, now) == GNSS_SETUP_UNSUPPORTED);
        CHECK(sim_cfg_frames() == 0);
    }

    // No receiver: refused.
    {
        SimReceiverConfig config = field_receiver();
        config.present = false;
        boot_field_receiver(config);
        run_until(now + 2500);
        CHECK(gnss_setup_command(GNSS_SETUP_SETUP, now) == GNSS_SETUP_NO_RECEIVER);
    }
}


/* "gnss reset": CFG-RST as the interface description has it, GNSS only, so
 * an unsaved setup survives; then the fix watched: kept, or lost and back
 * with the time to first fix, or not back by the timeout. */
static void test_reset(void)
{
    const GnssState *g = gnss_state();
    uint8_t frame[GNSS_RESET_FRAME_LENGTH];
    static const uint8_t cold[GNSS_RESET_FRAME_LENGTH] = {0xB5, 0x62, 0x06, 0x04, 0x04, 0x00,
                                                          0xFF, 0xFF, 0x02, 0x00, 0x0E, 0x61};
    uint16_t mask;
    uint8_t mode;
    uint32_t sent;

    printf("reset\n");
    // The frames, byte for byte (checksums worked by hand from the spec).
    CHECK(gnss_reset_encode(GNSS_RESET_COLD, frame) == GNSS_RESET_FRAME_LENGTH);
    CHECK(memcmp(frame, cold, sizeof(cold)) == 0);
    CHECK(gnss_reset_encode(GNSS_RESET_WARM, frame) == GNSS_RESET_FRAME_LENGTH);
    CHECK(frame[6] == 0x01 && frame[7] == 0x00 && frame[8] == 0x02 && frame[10] == 0x11 &&
          frame[11] == 0x6C);
    CHECK(gnss_reset_encode(GNSS_RESET_HOT, frame) == GNSS_RESET_FRAME_LENGTH);
    CHECK(frame[6] == 0x00 && frame[7] == 0x00 && frame[10] == 0x10 && frame[11] == 0x68);

    // No receiver identified yet: refused, nothing sent.
    boot_field_receiver(field_receiver());
    CHECK(gnss_reset_command(GNSS_RESET_HOT, now) == GNSS_SETUP_NO_RECEIVER);
    run_until(now + 2500);
    CHECK(sim_resets(NULL, NULL) == 0U);

    // Set up in RAM only, then a hot start that keeps the fix: the setup
    // survives (GNSS only), and the fix is reported kept.
    CHECK(run_setup(GNSS_SETUP_SETUP, false) == GNSS_SETUP_OK);
    run_until(now + 3000);
    CHECK(gnss_has_fix(now));
    sim_set_reset_outage_ms(0);
    CHECK(gnss_reset_command(GNSS_RESET_HOT, now) == GNSS_SETUP_OK);
    run_until(now + 100);
    CHECK(sim_resets(&mask, &mode) == 1U && mask == 0x0000U && mode == 0x02U);
    CHECK(layer_is(UBX_CFG_GET_LAYER_RAM, UBX_CFG_MSGOUT_NAV_EOE_UART1, 1));
    CHECK(g->reset.phase == GNSS_RESET_AWAIT_LOSS);
    run_until(now + GNSS_RESET_LOSS_WINDOW_MS);
    CHECK(g->reset.phase == GNSS_RESET_IDLE && g->reset.outcome == GNSS_RESET_EVENT_KEPT);

    // Cold, the fix gone 30 s: lost within an epoch or so, back after 30 s.
    sim_set_reset_outage_ms(30000);
    sent = now;
    CHECK(gnss_reset_command(GNSS_RESET_COLD, now) == GNSS_SETUP_OK);
    run_until(now + 3000);
    CHECK(sim_resets(&mask, &mode) == 2U && mask == 0xFFFFU && mode == 0x02U);
    CHECK(g->reset.phase == GNSS_RESET_AWAIT_FIX && g->reset.lost_ms - sent <= 1500U);
    CHECK(!gnss_has_fix(now));
    run_until(sent + 32000);
    CHECK(g->reset.phase == GNSS_RESET_IDLE && g->reset.outcome == GNSS_RESET_EVENT_BACK);
    CHECK(g->reset.fix_after_ms >= 30000U && g->reset.fix_after_ms <= 31500U);
    printf("  cold, the fix gone 30 s: lost after %lu ms, back after %lu ms\n",
           (unsigned long)(g->reset.lost_ms - sent), (unsigned long)g->reset.fix_after_ms);
    gnss_print(now, true);

    // Not while a setup operation runs: its answers would stop with it.
    CHECK(gnss_setup_command(GNSS_SETUP_CONFIG, now) == GNSS_SETUP_OK);
    CHECK(gnss_reset_command(GNSS_RESET_WARM, now) == GNSS_SETUP_BUSY);
    run_until(now + 2000);
    {
        GnssSetupResult result;
        CHECK(gnss_setup_done(&result) && result == GNSS_SETUP_OK);
    }
    CHECK(sim_resets(NULL, NULL) == 2U);

    // No fix within the timeout: said once, then no longer watched.
    sim_set_reset_outage_ms(GNSS_RESET_FIX_TIMEOUT_MS + 60000UL);
    sent = now;
    CHECK(gnss_reset_command(GNSS_RESET_WARM, now) == GNSS_SETUP_OK);
    run_until(sent + GNSS_RESET_FIX_TIMEOUT_MS - 1000UL);
    CHECK(g->reset.phase == GNSS_RESET_AWAIT_FIX);
    run_until(sent + GNSS_RESET_FIX_TIMEOUT_MS + 100UL);
    CHECK(g->reset.phase == GNSS_RESET_IDLE && g->reset.outcome == GNSS_RESET_EVENT_NO_FIX);
    run_until(sent + GNSS_RESET_FIX_TIMEOUT_MS + 61000UL);
    CHECK(g->reset.outcome == GNSS_RESET_EVENT_NO_FIX); // the fix's return is not news now
    CHECK(sim_resets(NULL, NULL) == 3U && g->reset.count == 3U);
}



// ---- Aiding ------------------------------------------------------------------

// UBX checksum, worked here as the spec gives it (Fletcher-8 over class to
// the payload's end), not with the encoder's own.
static void spec_checksum(const uint8_t *frame, uint16_t length, uint8_t *a, uint8_t *b)
{
    *a = 0U;
    *b = 0U;
    for (uint16_t i = 2; i < length - 2U; i++)
    {
        *a = (uint8_t)(*a + frame[i]);
        *b = (uint8_t)(*b + *a);
    }
}

static GnssAidClock aid_clock_at(uint32_t utc, uint32_t bound_ns)
{
    GnssAidClock clock;

    memset(&clock, 0, sizeof(clock));
    clock.time_known = true;
    clock.utc_seconds = utc;
    clock.bound_valid = true;
    clock.bound_ns = bound_ns;
    clock.tai_known = true;
    clock.tai_minus_utc_s = 37;
    return clock;
}

static GnssPosition position_of(int32_t lat_e7, int32_t lon_e7)
{
    GnssPosition p;

    memset(&p, 0, sizeof(p));
    p.valid = true;
    p.latitude_e7 = lat_e7;
    p.longitude_e7 = lon_e7;
    p.height_mm = 70000;
    p.horizontal_accuracy_mm = 2500;
    return p;
}

static void test_aid_encode(void)
{
    GnssPosition p = position_of(516600000, -8400000);
    uint8_t frame[GNSS_AID_TIME_FRAME_LENGTH];
    uint8_t a;
    uint8_t b;
    // POS_LLH: type 1, lat 51.66, lon -0.84, alt 7000 cm, posAcc 250 + 10000 cm.
    static const uint8_t pos[] = {0xB5, 0x62, 0x13, 0x40, 0x14, 0x00, 0x01, 0x00, 0x00, 0x00,
                                  0xC0, 0xB0, 0xCA, 0x1E, // 516600000
                                  0x80, 0xD3, 0x7F, 0xFF, // -8400000
                                  0x58, 0x1B, 0x00, 0x00, // 7000
                                  0x0A, 0x28, 0x00, 0x00}; // 10250
    // TIME_UTC: 2026-12-14T20:29:44Z, ref EXTINT0 | fall | last, GPS-UTC 18,
    // tAcc 0 s + 1,001,000 ns.
    static const uint8_t time[] = {0xB5, 0x62, 0x13, 0x40, 0x18, 0x00, 0x10, 0x00, 0x31, 0x12,
                                   0xEA, 0x07, 0x0C, 0x0E, 0x14, 0x1D, 0x2C, 0x00,
                                   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                   0x28, 0x46, 0x0F, 0x00}; // 1001000

    printf("aiding: frames\n");
    CHECK(gnss_aid_encode_position(&p, frame) == GNSS_AID_POS_FRAME_LENGTH);
    CHECK(memcmp(frame, pos, sizeof(pos)) == 0);
    spec_checksum(frame, GNSS_AID_POS_FRAME_LENGTH, &a, &b);
    CHECK(frame[GNSS_AID_POS_FRAME_LENGTH - 2] == a && frame[GNSS_AID_POS_FRAME_LENGTH - 1] == b);
    CHECK(gnss_aid_encode_time(1797280184UL, 1001000UL, 18, true, frame) ==
          GNSS_AID_TIME_FRAME_LENGTH);
    CHECK(memcmp(frame, time, sizeof(time)) == 0);
    spec_checksum(frame, GNSS_AID_TIME_FRAME_LENGTH, &a, &b);
    CHECK(frame[GNSS_AID_TIME_FRAME_LENGTH - 2] == a && frame[GNSS_AID_TIME_FRAME_LENGTH - 1] == b);
    // V3's rising edge, unknown leap seconds, a bound over a second.
    CHECK(gnss_aid_encode_time(1797280184UL, 2500000000UL, GNSS_AID_LEAP_UNKNOWN, false, frame) ==
          GNSS_AID_TIME_FRAME_LENGTH);
    CHECK(frame[8] == 0x21 && frame[9] == 0x80 && frame[22] == 0x02 && frame[23] == 0x00 &&
          frame[26] == 0x00 && frame[27] == 0x65 && frame[28] == 0xCD && frame[29] == 0x1D);

    printf("aiding: accuracy and leap seconds\n");
    {
        uint32_t acc = 0;
        CHECK(!gnss_aid_time_accuracy(false, 100, &acc));
        CHECK(!gnss_aid_time_accuracy(true, GNSS_AID_TIME_BOUND_MAX_NS + 1UL, &acc));
        CHECK(gnss_aid_time_accuracy(true, 106, &acc) && acc == 106 + GNSS_AID_TIME_MARGIN_NS);
    }
    CHECK(gnss_aid_leap_seconds(true, 37, true, 17) == 18); // the ESP's first
    CHECK(gnss_aid_leap_seconds(false, 0, true, 18) == 18);
    CHECK(gnss_aid_leap_seconds(false, 0, false, 0) == GNSS_AID_LEAP_UNKNOWN);
    CHECK(gnss_aid_leap_seconds(true, 5, false, 0) == GNSS_AID_LEAP_UNKNOWN); // nonsense

    printf("aiding: distances\n");
    {
        GnssPosition q;
        // 0.001 degree of latitude: 111.3 m; of longitude at 51.66 N: 69.0 m.
        q = position_of(516610000, -8400000);
        CHECK(gnss_aid_distance_m(&p, &q) == 111);
        q = position_of(516600000, -8390000);
        CHECK(gnss_aid_distance_m(&p, &q) >= 68 && gnss_aid_distance_m(&p, &q) <= 69);
        q = position_of(516610000, -8390000); // 131.0 m
        CHECK(gnss_aid_distance_m(&p, &q) >= 130 && gnss_aid_distance_m(&p, &q) <= 131);
        q = position_of(526600000, -8400000);
        CHECK(gnss_aid_distance_m(&p, &q) == INT32_MAX);
        // Across the antimeridian: 0.002 degree at the equator, 222.6 m.
        p = position_of(0, 1799990000);
        q = position_of(0, -1799990000);
        CHECK(gnss_aid_distance_m(&p, &q) == 222);
        // At the pole, longitude means nothing.
        p = position_of(900000000, 0);
        q = position_of(900000000, 1000000);
        CHECK(gnss_aid_distance_m(&p, &q) == 0);
    }
}

static void test_aid_answers(void)
{
    GnssAid aid;
    uint8_t ack[UBX_MGA_ACK_LENGTH] = {1, 0, 0, UBX_ID_MGA_INI, UBX_MGA_INI_TYPE_TIME_UTC, 0, 0, 0};

    printf("aiding: answers\n");
    gnss_aid_init(&aid);
    CHECK(!gnss_aid_ack(&aid, ack, sizeof(ack))); // nothing sent
    gnss_aid_request(&aid, GNSS_AID_WHY_COMMAND, 100);
    gnss_aid_sent(&aid, true, true, 1797280184UL, 1106, 18, false, 100);
    CHECK(gnss_aid_ack(&aid, ack, sizeof(ack)) && aid.time.answer == GNSS_AID_ANSWER_ACCEPTED);
    CHECK(!gnss_aid_ack(&aid, ack, sizeof(ack))); // answered already
    ack[0] = 0;
    ack[2] = 2;
    ack[4] = UBX_MGA_INI_TYPE_POS_LLH;
    CHECK(gnss_aid_ack(&aid, ack, sizeof(ack)) && aid.position.answer == GNSS_AID_ANSWER_REFUSED &&
          aid.position.info_code == 2);
    CHECK(gnss_aid_service(&aid, true, false, 200)); // both in: its line, once
    CHECK(!gnss_aid_service(&aid, true, false, 300));
    ack[3] = 0x41; // another MGA message
    CHECK(!gnss_aid_ack(&aid, ack, sizeof(ack)));
    CHECK(!gnss_aid_ack(&aid, ack, 7));

    // Unanswered: "no answer" after the wait.
    gnss_aid_sent(&aid, true, false, 0, 0, GNSS_AID_LEAP_UNKNOWN, false, 1000);
    CHECK(aid.time.answer == GNSS_AID_ANSWER_NONE);
    CHECK(!gnss_aid_service(&aid, true, false, 1000 + GNSS_AID_ACK_WAIT_MS - 1));
    CHECK(gnss_aid_service(&aid, true, false, 1000 + GNSS_AID_ACK_WAIT_MS));
    CHECK(aid.position.answer == GNSS_AID_ANSWER_NO_ANSWER);
    gnss_aid_print_answers(&aid);

    // At start: once, only without a fix by then, only if automatic.
    gnss_aid_init(&aid);
    (void)gnss_aid_service(&aid, true, false, 5000);
    (void)gnss_aid_service(&aid, true, false, 5000 + GNSS_AID_START_WAIT_MS - 1);
    CHECK(!aid.requested);
    (void)gnss_aid_service(&aid, true, false, 5000 + GNSS_AID_START_WAIT_MS);
    CHECK(aid.requested && aid.why == GNSS_AID_WHY_START);
    CHECK(!gnss_aid_due(&aid, true, 20000) && !aid.requested); // a fix meanwhile: withdrawn
    (void)gnss_aid_service(&aid, true, false, 60000);
    CHECK(!aid.requested); // once per start
    gnss_aid_init(&aid);
    (void)gnss_aid_service(&aid, true, true, 1000); // a fix in time
    (void)gnss_aid_service(&aid, true, false, 1000 + GNSS_AID_START_WAIT_MS);
    CHECK(!aid.requested);
    gnss_aid_init(&aid);
    gnss_aid_set_automatic(&aid, false);
    (void)gnss_aid_service(&aid, true, false, 1000);
    (void)gnss_aid_service(&aid, true, false, 1000 + GNSS_AID_START_WAIT_MS);
    CHECK(!aid.requested);

    // After a reset: not before its wait; on command: whatever the fix.
    gnss_aid_init(&aid);
    gnss_aid_request(&aid, GNSS_AID_WHY_RESET, 10000);
    CHECK(!gnss_aid_due(&aid, true, 10000 + GNSS_AID_RESET_WAIT_MS - 1) && aid.requested);
    CHECK(gnss_aid_due(&aid, false, 10000 + GNSS_AID_RESET_WAIT_MS));
    gnss_aid_request(&aid, GNSS_AID_WHY_COMMAND, 20000);
    CHECK(gnss_aid_due(&aid, true, 20000));
}

static bool take(GnssPosition *record)
{
    GnssAidRecord taken;

    if (!gnss_take_aid_record(&taken))
    {
        return false;
    }
    *record = taken.position;
    CHECK(taken.automatic == gnss_state()->aid.automatic);
    return true;
}

static void set_stored(const GnssPosition *position, bool automatic)
{
    GnssAidRecord record;

    record.position = *position;
    record.automatic = automatic;
    gnss_set_aid_record(&record);
}

static void test_aid_record(void)
{
    const GnssState *g = gnss_state();
    GnssAidRecord taken;
    GnssPosition record;
    uint32_t records;

    (void)taken;

    printf("aiding: the position record\n");
    boot_configured_receiver(true);
    run_until(now + 3000);
    CHECK(gnss_has_fix(now));
    // None stored: the first good fix is recorded, then not again.
    CHECK(take(&record) && record.valid &&
          record.latitude_e7 == 516600000 && record.longitude_e7 == -8400000 &&
          record.height_mm == 70000 && record.horizontal_accuracy_mm == 2500U &&
          record.utc_seconds >= 1791900000UL);
    run_until(now + 5000);
    CHECK(!take(&record));
    records = g->aid.position_records;
    // 89 m: kept. 222 m: recorded again.
    sim_set_position(516608000, -8400000, 2500);
    run_until(now + 3000);
    CHECK(!take(&record) && g->aid.position_records == records);
    sim_set_position(516620000, -8400000, 2500);
    run_until(now + 3000);
    CHECK(take(&record) && record.latitude_e7 == 516620000);
    // Not worth it: 30 m accuracy. Twice as good: recorded.
    sim_set_position(516620000, -8400000, 30000);
    run_until(now + 3000);
    CHECK(!take(&record));
    sim_set_position(516620000, -8400000, 1200);
    run_until(now + 3000);
    CHECK(take(&record) && record.horizontal_accuracy_mm == 1200U);
    // Forgotten with a fix: handed over as none, and not recorded again
    // while that fix lasts (so a reset after it starts with none); the next
    // fix after a loss is recorded.
    CHECK(gnss_aid_command(GNSS_AID_FORGET, now) == GNSS_SETUP_OK);
    CHECK(take(&record) && !record.valid);
    run_until(now + 5000);
    CHECK(!take(&record) && !g->aid.stored.valid && gnss_has_fix(now));
    sim_set_locked(false);
    run_until(now + 3000);
    CHECK(!take(&record) && !gnss_has_fix(now));
    sim_set_locked(true);
    run_until(now + 3000);
    CHECK(take(&record) && record.valid);
    // A stored record at start is not recorded again.
    boot_configured_receiver(true);
    record = position_of(516600000, -8400000);
    set_stored(&record, true);
    run_until(now + 5000);
    CHECK(!take(&record));
}

// Every epoch, as main.c: the clock's second just passed.
static void run_epochs(uint32_t until, uint32_t *utc, uint32_t bound_ns)
{
    while (now < until)
    {
        GnssAidClock clock = aid_clock_at(*utc, bound_ns);

        run_until(now + 1000U);
        (*utc)++;
        clock.utc_seconds = *utc;
        gnss_aid_epoch(&clock, now);
    }
}

static void test_aid_sending(void)
{
    const GnssState *g = gnss_state();
    GnssPosition stored = position_of(516600000, -8400000);
    uint8_t payload[24];
    uint32_t utc = 1791900100UL;
    uint32_t sent_utc;

    printf("aiding: sending\n");
    // A receiver without a fix at start, set up (ACKAIDING on): position and
    // time once the wait is over, both accepted.
    boot_field_receiver(field_receiver());
    sim_set_locked(false);
    set_stored(&stored, true);
    run_until(now + 2500);
    CHECK(run_setup(GNSS_SETUP_SETUP, false) == GNSS_SETUP_OK);
    CHECK(layer_is(UBX_CFG_GET_LAYER_RAM, UBX_CFG_NAVSPG_ACKAIDING, 1));
    run_epochs(now + GNSS_AID_START_WAIT_MS + 1000U, &utc, 106);
    // Not before the wait after identification, and within an epoch of it.
    CHECK(g->aid.sent_any && g->aid.sent_why == GNSS_AID_WHY_START &&
          g->aid.sent_ms - g->aid.identified_ms >= GNSS_AID_START_WAIT_MS &&
          g->aid.sent_ms - g->aid.identified_ms <= GNSS_AID_START_WAIT_MS + 1000U);
    CHECK(sim_mga_received(0, payload) == 1U && sim_mga_received(1, NULL) == 1U);
    CHECK(payload[0] == UBX_MGA_INI_TYPE_POS_LLH && payload[4] == 0xC0 && payload[5] == 0xB0 &&
          payload[7] == 0x1E);
    sent_utc = g->aid.time_utc;
    (void)sim_mga_received(1, payload);
    {
        UtcCivil civil;
        utc_to_civil(sent_utc, false, &civil);
        CHECK(payload[2] == 0x31 && payload[3] == 18 && payload[4] == (civil.year & 0xFF) &&
              payload[8] == civil.hour && payload[9] == civil.minute && payload[10] == civil.second);
        CHECK(payload[20] == (uint8_t)(1106U & 0xFF) && payload[21] == (uint8_t)(1106U >> 8));
    }
    run_until(now + 500);
    CHECK(g->aid.sent_why == GNSS_AID_WHY_START && g->aid.position.answer == GNSS_AID_ANSWER_ACCEPTED &&
          g->aid.time.answer == GNSS_AID_ANSWER_ACCEPTED && g->aid.reported);
    run_epochs(now + 10000U, &utc, 106);
    CHECK(sim_mga_received(0, NULL) == 1U); // once
    gnss_print(now, true);

    // On command, with a fix: sent all the same. Refused: said so.
    sim_set_locked(true);
    run_epochs(now + 3000U, &utc, 106);
    CHECK(gnss_has_fix(now));
    sim_set_mga_refuse(true);
    CHECK(gnss_aid_command(GNSS_AID_SEND, now) == GNSS_SETUP_OK);
    run_epochs(now + 2000U, &utc, 106);
    CHECK(sim_mga_received(0, NULL) == 2U && g->aid.sent_with_fix &&
          g->aid.time.answer == GNSS_AID_ANSWER_REFUSED && g->aid.time.info_code == 2);
    sim_set_mga_refuse(false);

    // After a reset with an outage: not before its wait; then sent.
    sim_set_reset_outage_ms(30000);
    CHECK(gnss_reset_command(GNSS_RESET_COLD, now) == GNSS_SETUP_OK);
    run_epochs(now + GNSS_AID_RESET_WAIT_MS - 1000U, &utc, 106);
    CHECK(sim_mga_received(0, NULL) == 2U);
    run_epochs(now + 2000U, &utc, 106);
    CHECK(sim_mga_received(0, NULL) == 3U && g->aid.sent_why == GNSS_AID_WHY_RESET);

    // Off: no aiding after a reset (the command still works).
    CHECK(gnss_aid_command(GNSS_AID_OFF, now) == GNSS_SETUP_OK && !g->aid.automatic);
    {
        // Kept: handed over for the store, the position with it; once.
        GnssAidRecord kept;
        CHECK(gnss_take_aid_record(&kept) && !kept.automatic && kept.position.valid &&
              kept.position.latitude_e7 == 516600000);
        CHECK(gnss_aid_command(GNSS_AID_OFF, now) == GNSS_SETUP_OK && !gnss_take_aid_record(&kept));
    }
    CHECK(gnss_reset_command(GNSS_RESET_COLD, now) == GNSS_SETUP_OK);
    run_epochs(now + 5000U, &utc, 106);
    CHECK(sim_mga_received(0, NULL) == 3U);
    CHECK(gnss_aid_command(GNSS_AID_ON, now) == GNSS_SETUP_OK && g->aid.automatic);
    {
        GnssAidRecord kept;
        CHECK(gnss_take_aid_record(&kept) && kept.automatic);
    }

    // Without a bound: the position alone. Leap second: no time that second.
    CHECK(gnss_aid_command(GNSS_AID_SEND, now) == GNSS_SETUP_OK);
    run_epochs(now + 2000U, &utc, GNSS_AID_TIME_BOUND_MAX_NS + 1U);
    CHECK(sim_mga_received(0, NULL) == 4U && sim_mga_received(1, NULL) == 3U &&
          g->aid.time.answer == GNSS_AID_ANSWER_NONE);
    {
        GnssAidClock clock = aid_clock_at(utc, 106);
        clock.leap_second = true;
        CHECK(gnss_aid_command(GNSS_AID_SEND, now) == GNSS_SETUP_OK);
        gnss_aid_epoch(&clock, now);
        run_until(now + 100);
        CHECK(sim_mga_received(0, NULL) == 5U && sim_mga_received(1, NULL) == 3U);
    }
    // Nothing to send: no record, no time.
    sim_set_locked(false);
    run_until(now + 3000);
    CHECK(gnss_aid_command(GNSS_AID_FORGET, now) == GNSS_SETUP_OK);
    {
        GnssAidClock clock;
        uint32_t before = g->aid.nothing_to_send;

        memset(&clock, 0, sizeof(clock));
        CHECK(gnss_aid_command(GNSS_AID_SEND, now) == GNSS_SETUP_OK);
        gnss_aid_epoch(&clock, now);
        CHECK(g->aid.nothing_to_send == before + 1U && sim_mga_received(0, NULL) == 5U);
    }

    // ACK-aiding not to be had (a receiver that answers no CFG): sent, but
    // no answer. (Aiding at start off, to keep to one.)
    {
        SimReceiverConfig deaf = field_receiver();
        deaf.ignores_cfg = true;
        boot_field_receiver(deaf);
    }
    sim_set_locked(false);
    set_stored(&stored, false);
    run_until(now + 3000);
    CHECK(gnss_aid_command(GNSS_AID_SEND, now) == GNSS_SETUP_OK);
    run_epochs(now + 1000U + GNSS_AID_ACK_WAIT_MS + 1000U, &utc, 106);
    CHECK(g->aid.position.answer == GNSS_AID_ANSWER_NO_ANSWER &&
          g->aid.time.answer == GNSS_AID_ANSWER_NO_ANSWER);

    // Off in the record at start: nothing sent by itself.
    boot_field_receiver(field_receiver());
    sim_set_locked(false);
    set_stored(&stored, false);
    {
        uint32_t before = sim_mga_received(0, NULL);
        run_epochs(now + GNSS_AID_START_WAIT_MS + 5000U, &utc, 106);
        CHECK(!g->aid.automatic && sim_mga_received(0, NULL) == before);
    }

    // No receiver identified: refused.
    host_uart2_reset();
    gnss_init(40000000UL, now);
    CHECK(gnss_aid_command(GNSS_AID_SEND, now) == GNSS_SETUP_NO_RECEIVER);
}


// ---- Assistance: ACK-aiding, NAV-ORB, the time that follows ---------------
static void orb_block(uint8_t *blocks, uint8_t *count, uint8_t gnss_id, uint8_t sv,
                      uint8_t visibility, uint8_t usability, uint8_t source)
{
    uint8_t *b = blocks + *count * 6U;

    b[0] = gnss_id;
    b[1] = sv;
    b[2] = (uint8_t)(1U | visibility << 2); // healthy
    b[3] = (uint8_t)(usability | source << 5);
    b[4] = 0x1E; // almanac: some
    b[5] = 0U;
    (*count)++;
}


static uint16_t orb_payload(uint8_t *payload, const uint8_t *blocks, uint8_t count)
{
    memset(payload, 0, 8);
    payload[4] = 1U;
    payload[5] = count;
    memcpy(payload + 8, blocks, (size_t)count * 6U);
    return (uint16_t)(8U + count * 6U);
}


static void test_orb_decode(void)
{
    uint8_t blocks[60 * 6];
    uint8_t payload[8 + 60 * 6];
    uint8_t count = 0;
    uint16_t length;
    GnssOrbSummary s;
    GnssOrbCounts totals;

    printf("assistance: NAV-ORB\n");
    orb_block(blocks, &count, 0, 3, 2, 30, 1);  // GPS 3: up, over 450 min, from the sky
    orb_block(blocks, &count, 0, 5, 3, 2, 1);   // GPS 5: up, 15-30 min: not held
    orb_block(blocks, &count, 0, 7, 1, 3, 1);   // GPS 7: down, 30-45 min: held
    orb_block(blocks, &count, 0, 9, 0, 31, 0);  // GPS 9: unknown
    orb_block(blocks, &count, 0, 32, 2, 0, 1);  // GPS 32: expired
    orb_block(blocks, &count, 2, 11, 2, 5, 2);  // Galileo 11: aided
    orb_block(blocks, &count, 2, 36, 2, 30, 1); // Galileo 36: bit 35
    orb_block(blocks, &count, 3, 63, 2, 4, 2);  // BeiDou 63: bit 62, aided
    orb_block(blocks, &count, 5, 2, 2, 4, 1);   // QZSS 2
    orb_block(blocks, &count, 6, 24, 3, 3, 1);  // GLONASS slot 24
    orb_block(blocks, &count, 1, 131, 2, 30, 1); // SBAS: another system
    orb_block(blocks, &count, 6, 255, 2, 30, 1); // GLONASS, slot unknown
    // otherOrb: AssistNow Autonomous orbits on GPS 9 and 32 (10 days, unknown
    // days); none left on GPS 3; days but no type on GPS 5.
    blocks[3 * 6 + 5] = (uint8_t)(2U << 5 | 10U);
    blocks[4 * 6 + 5] = (uint8_t)(2U << 5 | 31U);
    blocks[0 * 6 + 5] = (uint8_t)(2U << 5 | 0U);
    blocks[1 * 6 + 5] = 10U;
    length = orb_payload(payload, blocks, count);
    CHECK(gnss_orb_decode(payload, length, &s));
    CHECK(s.valid && s.sv_count == 12 && s.others == 2);
    CHECK(s.systems[GNSS_ORB_GPS].known == 5 && s.systems[GNSS_ORB_GPS].visible == 3 &&
          s.systems[GNSS_ORB_GPS].held == 2 && s.systems[GNSS_ORB_GPS].unknown == 1 &&
          s.systems[GNSS_ORB_GPS].aided == 0);
    CHECK(s.systems[GNSS_ORB_GPS].held_bits == ((1ULL << 2) | (1ULL << 6)));
    CHECK(s.systems[GNSS_ORB_GALILEO].held == 2 && s.systems[GNSS_ORB_GALILEO].aided == 1 &&
          s.systems[GNSS_ORB_GALILEO].held_bits == ((1ULL << 10) | (1ULL << 35)));
    CHECK(s.systems[GNSS_ORB_BEIDOU].held_bits == (1ULL << 62) &&
          s.systems[GNSS_ORB_BEIDOU].aided == 1);
    CHECK(s.systems[GNSS_ORB_QZSS].held_bits == (1ULL << 1));
    CHECK(s.systems[GNSS_ORB_GLONASS].held_bits == (1ULL << 23) &&
          s.systems[GNSS_ORB_GLONASS].visible == 1);
    gnss_orb_totals(&s, &totals);
    CHECK(totals.known == 10 && totals.held == 7 && totals.aided == 2 && totals.unknown == 1 &&
          totals.visible == 8);
    CHECK(s.systems[GNSS_ORB_GPS].predicted == 2 && totals.predicted == 2);
    // Wrong length, wrong version, nothing at all: refused.
    CHECK(!gnss_orb_decode(payload, (uint16_t)(length - 1U), &s));
    payload[4] = 2U;
    CHECK(!gnss_orb_decode(payload, length, &s));
    CHECK(!gnss_orb_decode(payload, 7, &s));
    // An empty database (numSv 0) is a valid answer: nothing held.
    length = orb_payload(payload, blocks, 0);
    CHECK(gnss_orb_decode(payload, length, &s) && s.sv_count == 0 && s.systems[0].known == 0);
}


static void test_ackaid(void)
{
    const GnssState *g = gnss_state();
    GnssAssist pure;
    uint8_t frame[GNSS_ACKAID_FRAME_MAX];
    // CFG-VALGET RAM of 0x10110025, CFG-VALSET RAM of it to 1.
    static const uint8_t valget[] = {0xB5, 0x62, 0x06, 0x8B, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00,
                                     0x25, 0x00, 0x11, 0x10};
    static const uint8_t valset[] = {0xB5, 0x62, 0x06, 0x8A, 0x09, 0x00, 0x00, 0x01, 0x00, 0x00,
                                     0x25, 0x00, 0x11, 0x10, 0x01};

    printf("assistance: ACK-aiding\n");
    // Pure: what it sends, and that setup waits while it runs.
    gnss_assist_init(&pure);
    CHECK(!gnss_assist_busy(&pure) && gnss_assist_ackaid_frame(&pure, frame) == 0U);
    gnss_assist_identified(&pure, GNSS_FAMILY_M9, 0);
    CHECK(gnss_assist_busy(&pure));
    CHECK(gnss_assist_ackaid_frame(&pure, frame) == 16U && memcmp(frame, valget, 14) == 0);
    pure.ackaid = GNSS_ACKAID_SETTING;
    CHECK(gnss_assist_ackaid_frame(&pure, frame) == 17U && memcmp(frame, valset, 15) == 0);
    gnss_assist_identified(&pure, GNSS_FAMILY_F10, 0);
    CHECK(pure.ackaid == GNSS_ACKAID_UNSUPPORTED && !gnss_assist_busy(&pure));

    // A field receiver, ACKAIDING off: set in RAM at identification, read
    // back; nothing in BBR or flash. Its aiding is then answered.
    boot_field_receiver(field_receiver());
    run_until(now + 2500);
    CHECK(g->assist.ackaid == GNSS_ACKAID_ON && g->assist.ackaid_was_off);
    CHECK(layer_is(UBX_CFG_GET_LAYER_RAM, UBX_CFG_NAVSPG_ACKAIDING, 1));
    CHECK(!stored_in(UBX_CFG_GET_LAYER_BBR, UBX_CFG_NAVSPG_ACKAIDING) &&
          !stored_in(UBX_CFG_GET_LAYER_FLASH, UBX_CFG_NAVSPG_ACKAIDING) &&
          sim_flash_writes() == 0U);
    CHECK(sim_cfg_frames() == 3U); // read, set, read back
    CHECK(gnss_setup_command(GNSS_SETUP_CONFIG, now) == GNSS_SETUP_OK); // free again
    run_until(now + 2000);
    gnss_print(now, true);

    // Already on: read once, nothing set.
    boot_field_receiver(field_receiver());
    sim_set_message_rate(UBX_CFG_NAVSPG_ACKAIDING, 1);
    run_until(now + 2500);
    CHECK(g->assist.ackaid == GNSS_ACKAID_ON && !g->assist.ackaid_was_off &&
          sim_cfg_frames() == 1U);

    // An F10 (keys not verified): left alone, nothing sent.
    {
        SimReceiverConfig f10 = field_receiver();
        f10.module = "NEO-F10N";
        boot_field_receiver(f10);
        run_until(now + 2500);
        CHECK(g->assist.ackaid == GNSS_ACKAID_UNSUPPORTED && sim_cfg_frames() == 0U);
    }
    // No answer: failed, said so.
    {
        SimReceiverConfig deaf = field_receiver();
        deaf.ignores_cfg = true;
        boot_field_receiver(deaf);
        run_until(now + 2500);
        CHECK(g->assist.ackaid == GNSS_ACKAID_FAILED &&
              g->assist.ackaid_failure == GNSS_SETUP_NO_ANSWER && sim_cfg_frames() == 1U);
    }
}


static void test_orb_polling(void)
{
    const GnssState *g = gnss_state();
    GnssPosition stored = position_of(516600000, -8400000);
    uint8_t blocks[20 * 6];
    uint8_t count = 0;
    uint32_t utc = 1791900100UL;
    uint32_t polls;

    printf("assistance: when NAV-ORB is polled\n");
    for (uint8_t sv = 1; sv <= 8; sv++)
    {
        orb_block(blocks, &count, 0, sv, 0, 31, 0); // nothing known: usability unknown
    }
    // At start without a fix: after the time aid is accepted, once.
    boot_field_receiver(field_receiver());
    sim_set_locked(false);
    set_stored(&stored, true);
    sim_set_orb(blocks, count);
    run_epochs(now + GNSS_AID_START_WAIT_MS + 1000U, &utc, 106);
    CHECK(g->aid.time_accepts == 1U || g->aid.time.answer == GNSS_AID_ANSWER_WAITING);
    run_epochs(now + 2000U, &utc, 106);
    CHECK(g->aid.time_accepts == 1U);
    CHECK(sim_orb_polls() == 1U && g->assist.orb.valid && g->assist.orb.why == GNSS_ORB_WHY_TIME &&
          g->assist.orb.systems[GNSS_ORB_GPS].unknown == 8 && !g->assist.orb.with_fix);
    // Not before GNSS_ORB_AFTER_TIME_MS after the answer.
    CHECK(g->assist.orb.received_ms - g->assist.orb_sent_ms < 200U);
    // Still no fix: again after GNSS_ORB_PERIOD_MS, not before.
    run_epochs(now + GNSS_ORB_PERIOD_MS - 5000U, &utc, 106);
    CHECK(sim_orb_polls() == 1U);
    run_epochs(now + 6000U, &utc, 106);
    CHECK(sim_orb_polls() == 2U && g->assist.orb.why == GNSS_ORB_WHY_PERIOD);
    // "gnss orb" meanwhile: answered, and the minute polls carry on from it.
    CHECK(gnss_orb_command(false, now) == GNSS_SETUP_OK);
    run_epochs(now + 2000U, &utc, 106);
    CHECK(sim_orb_polls() == 3U && g->assist.orb.why == GNSS_ORB_WHY_COMMAND);
    run_epochs(now + GNSS_ORB_PERIOD_MS, &utc, 106);
    CHECK(sim_orb_polls() == 4U && g->assist.orb.why == GNSS_ORB_WHY_PERIOD);

    // A fix: no more polls by themselves.
    sim_set_locked(true);
    run_epochs(now + GNSS_ORB_PERIOD_MS + 10000U, &utc, 106);
    CHECK(gnss_has_fix(now) && sim_orb_polls() == 4U);
    // Lost: polled GNSS_ORB_AFTER_LOSS_MS later.
    sim_set_locked(false);
    run_epochs(now + 4000U, &utc, 106);
    polls = sim_orb_polls();
    CHECK(polls == 4U);
    run_epochs(now + GNSS_ORB_AFTER_LOSS_MS + 1000U, &utc, 106);
    CHECK(sim_orb_polls() == 5U && g->assist.orb.why == GNSS_ORB_WHY_LOSS);

    // On command, with a fix: polled, the full report.
    sim_set_locked(true);
    run_epochs(now + 3000U, &utc, 106);
    count = 0;
    orb_block(blocks, &count, 0, 3, 2, 30, 1);
    orb_block(blocks, &count, 2, 11, 2, 5, 2);
    sim_set_orb(blocks, count);
    CHECK(gnss_orb_command(false, now) == GNSS_SETUP_OK);
    run_until(now + 500);
    CHECK(sim_orb_polls() == 6U && g->assist.orb.why == GNSS_ORB_WHY_COMMAND &&
          g->assist.orb.with_fix && g->assist.orb.systems[GNSS_ORB_GALILEO].aided == 1);
    // No answer: tried GNSS_ORB_TRIES times, then given up, said so.
    sim_set_orb_silent(true);
    CHECK(gnss_orb_command(false, now) == GNSS_SETUP_OK);
    run_until(now + 3000);
    CHECK(sim_orb_polls() == 6U + GNSS_ORB_TRIES && g->assist.orb_failed &&
          g->assist.orb_unanswered == GNSS_ORB_TRIES);
    // The last summary is kept.
    CHECK(g->assist.orb.valid && g->assist.orb.systems[GNSS_ORB_GPS].held == 1);
    gnss_print(now, true);

    // No receiver identified: refused.
    host_uart2_reset();
    gnss_init(40000000UL, now);
    CHECK(gnss_orb_command(false, now) == GNSS_SETUP_NO_RECEIVER);
}


static void test_aid_time_later(void)
{
    const GnssState *g = gnss_state();
    GnssPosition stored = position_of(516600000, -8400000);
    uint32_t utc = 1791900100UL;
    uint32_t no_bound = GNSS_AID_TIME_BOUND_MAX_NS + 1U;

    printf("aiding: the time, once known\n");
    // At start, no bound yet (NTP not in): the position at once, the time
    // alone once there is a bound; then NAV-ORB.
    boot_field_receiver(field_receiver());
    sim_set_locked(false);
    set_stored(&stored, true);
    run_epochs(now + GNSS_AID_START_WAIT_MS + 3000U, &utc, no_bound);
    CHECK(sim_mga_received(0, NULL) == 1U && sim_mga_received(1, NULL) == 0U &&
          g->aid.time_pending && g->aid.position.answer == GNSS_AID_ANSWER_ACCEPTED);
    run_epochs(now + 10000U, &utc, no_bound);
    CHECK(sim_mga_received(1, NULL) == 0U && g->aid.time_pending);
    run_epochs(now + 2000U, &utc, 106);
    CHECK(sim_mga_received(0, NULL) == 1U && sim_mga_received(1, NULL) == 1U &&
          !g->aid.time_pending && g->aid.sent_why == GNSS_AID_WHY_START);
    run_epochs(now + 3000U, &utc, 106);
    CHECK(g->aid.time.answer == GNSS_AID_ANSWER_ACCEPTED && g->aid.time_accepts == 1U &&
          g->aid.position.answer == GNSS_AID_ANSWER_ACCEPTED && sim_orb_polls() == 1U);
    gnss_print(now, true);

    // No position recorded and no time: nothing yet, the time once known.
    boot_field_receiver(field_receiver());
    sim_set_locked(false);
    run_epochs(now + GNSS_AID_START_WAIT_MS + 3000U, &utc, no_bound);
    CHECK(sim_mga_received(0, NULL) == 0U && sim_mga_received(1, NULL) == 0U &&
          g->aid.time_pending && g->aid.nothing_to_send == 0U);
    run_epochs(now + 3000U, &utc, 106);
    CHECK(sim_mga_received(0, NULL) == 0U && sim_mga_received(1, NULL) == 1U &&
          g->aid.position.answer == GNSS_AID_ANSWER_NONE &&
          g->aid.time.answer == GNSS_AID_ANSWER_ACCEPTED);

    // The time never comes: given up after GNSS_AID_TIME_WAIT_MS.
    boot_field_receiver(field_receiver());
    sim_set_locked(false);
    set_stored(&stored, true);
    run_epochs(now + GNSS_AID_START_WAIT_MS + GNSS_AID_TIME_WAIT_MS + 3000U, &utc, no_bound);
    CHECK(!g->aid.time_pending && g->aid.time_waits_expired == 1U &&
          sim_mga_received(1, NULL) == 0U);
    run_epochs(now + 3000U, &utc, 106);
    CHECK(sim_mga_received(1, NULL) == 0U);

    // A fix meanwhile: the time is no longer needed.
    boot_field_receiver(field_receiver());
    sim_set_locked(false);
    set_stored(&stored, true);
    run_epochs(now + GNSS_AID_START_WAIT_MS + 2000U, &utc, no_bound);
    CHECK(g->aid.time_pending);
    sim_set_locked(true);
    run_epochs(now + 3000U, &utc, no_bound);
    run_epochs(now + 3000U, &utc, 106);
    CHECK(!g->aid.time_pending && sim_mga_received(1, NULL) == 0U);

    // On command without a bound: the position alone, no waiting.
    CHECK(gnss_aid_command(GNSS_AID_SEND, now) == GNSS_SETUP_OK);
    run_epochs(now + 2000U, &utc, no_bound);
    CHECK(!g->aid.time_pending && sim_mga_received(1, NULL) == 0U &&
          g->aid.sent_why == GNSS_AID_WHY_COMMAND);
}


// ---- Assistance from the ESP (CMD-ASSIST, 2.17) -------------------------
// An MGA frame: the type first, then the satellite, the rest a pattern.
static uint16_t mga_frame(uint8_t id, uint8_t type, uint8_t sv, uint16_t payload_length,
                          uint8_t *frame)
{
    uint8_t payload[96];

    for (uint16_t i = 0; i < payload_length; i++)
        payload[i] = (uint8_t)(i * 7U + sv);
    payload[0] = type;
    payload[1] = 0;
    payload[2] = sv;
    return ubx_encode_frame(UBX_CLASS_MGA, id, payload, payload_length, frame, 128);
}

// CMD-ASSIST's payload: the header, big-endian, then the frame.
static uint16_t assist_payload(uint16_t flags, uint16_t token, uint16_t sequence,
                               uint32_t valid_until, const uint8_t *frame, uint16_t length,
                               uint8_t *out)
{
    out[0] = (uint8_t)(flags >> 8);
    out[1] = (uint8_t)flags;
    out[2] = (uint8_t)(token >> 8);
    out[3] = (uint8_t)token;
    out[4] = (uint8_t)(sequence >> 8);
    out[5] = (uint8_t)sequence;
    out[6] = 0;
    out[7] = 0;
    out[8] = (uint8_t)(valid_until >> 24);
    out[9] = (uint8_t)(valid_until >> 16);
    out[10] = (uint8_t)(valid_until >> 8);
    out[11] = (uint8_t)valid_until;
    memcpy(out + SML_CMD_ASSIST_HEADER_BYTES, frame, length);
    return (uint16_t)(SML_CMD_ASSIST_HEADER_BYTES + length);
}

static void test_session_checks(void)
{
    uint8_t frame[128];
    uint16_t length;
    GnssSessionKind kind = GNSS_SESSION_KINDS;

    printf("assistance: the checks on a frame\n");
    length = mga_frame(0x00, 1, 5, 68, frame);
    CHECK(length == 76U && gnss_session_check_frame(frame, length, &kind) == SML_ERROR_NONE &&
          kind == GNSS_SESSION_GPS);
    length = mga_frame(0x03, 1, 5, 88, frame); // MGA-BDS-EPH: the longest
    CHECK(length == SML_ASSIST_FRAME_MAX &&
          gnss_session_check_frame(frame, length, &kind) == SML_ERROR_NONE &&
          kind == GNSS_SESSION_BEIDOU);
    length = mga_frame(0x02, 1, 5, 76, frame);
    CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_NONE &&
          kind == GNSS_SESSION_GALILEO);
    length = mga_frame(0x05, 1, 1, 68, frame);
    CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_NONE &&
          kind == GNSS_SESSION_QZSS);
    length = mga_frame(0x06, 1, 1, 48, frame);
    CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_NONE &&
          kind == GNSS_SESSION_GLONASS);
    length = mga_frame(0x00, 5, 0, 20, frame); // MGA-GPS-UTC
    CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_NONE &&
          kind == GNSS_SESSION_PARAMETERS);
    // TRUST: MGA-INI, MGA-ACK, MGA-DBD, CFG: never.
    length = mga_frame(UBX_ID_MGA_INI, 0x10, 0, 24, frame);
    CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_ARGUMENT);
    length = mga_frame(UBX_ID_MGA_ACK, 1, 0, 8, frame);
    CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_ARGUMENT);
    length = mga_frame(0x80, 1, 0, 12, frame);
    CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_ARGUMENT);
    {
        uint8_t payload[4] = {0, 0, 0, 0};
        length = ubx_encode_frame(UBX_CLASS_CFG, 0x04, payload, 4, frame, 128); // CFG-RST
        CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_ARGUMENT);
        // Another class with an MGA ID (CFG-PRT is 0x06 0x00): never.
        length = ubx_encode_frame(UBX_CLASS_CFG, 0x00, payload, 4, frame, 128);
        CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_ARGUMENT);
        length = ubx_encode_frame(UBX_CLASS_MGA, 0x00, payload, 0, frame, 128); // empty
        CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_ARGUMENT);
    }
    // Framing: the checksum, the declared length, the sync, too short or long.
    length = mga_frame(0x00, 1, 5, 68, frame);
    frame[20] ^= 1U;
    CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_CRC);
    frame[20] ^= 1U;
    CHECK(gnss_session_check_frame(frame, (uint16_t)(length - 1U), &kind) == SML_ERROR_LENGTH);
    frame[0] = 0xB6;
    CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_ARGUMENT);
    CHECK(gnss_session_check_frame(frame, 5, &kind) == SML_ERROR_LENGTH);
    length = mga_frame(0x03, 1, 5, 89, frame);
    CHECK(gnss_session_check_frame(frame, length, &kind) == SML_ERROR_ARGUMENT);
}

// The MGA-ACK for a frame: accepted or not.
static uint16_t ack_for(const uint8_t *frame, bool accepted, uint8_t *ack)
{
    ack[0] = accepted ? 1U : 0U;
    ack[1] = 0;
    ack[2] = accepted ? 0U : 2U;
    ack[3] = frame[3];
    memcpy(ack + 4, frame + UBX_HEADER_LENGTH, 4);
    return UBX_MGA_ACK_LENGTH;
}

static void test_session_logic(void)
{
    static GnssSession s;
    GnssSessionContext ready = {true, false, false, true, true, true, 1791900000UL};
    GnssSessionContext context;
    SML_CMD_ASSIST_RESPONSE_PAYLOAD r;
    uint8_t frame[128];
    uint8_t payload[160];
    uint8_t ack[8];
    uint16_t frame_length;
    uint16_t length;
    uint16_t due_length = 0;
    uint32_t until = 1791900000UL + 3600UL;
    uint32_t t = 5000;

    printf("assistance: a session\n");
    gnss_session_init(&s);
    frame_length = mga_frame(0x00, 1, 3, 68, frame);

    // Outside a session: STATE. Sequence other than 0 on BEGIN: ARGUMENT.
    length = assist_payload(0, 1, 0, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &ready, t);
    CHECK(gnss_session_take_response(&s, &r) && r.status == SML_RESULT_NACK &&
          r.detail == SML_ERROR_STATE && r.token == 1 && !gnss_session_busy(&s));
    length = assist_payload(SML_ASSIST_BEGIN, 1, 1, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &ready, t);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_ARGUMENT);
    // Unknown flags, and a header alone: refused, and nothing at all.
    length = assist_payload(0x0100, 1, 0, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &ready, t);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_ARGUMENT);
    gnss_session_frame(&s, payload, 11, &ready, t);
    CHECK(!gnss_session_take_response(&s, &r));

    // The receiver: each state refused.
    context = ready;
    context.fix = true;
    length = assist_payload(SML_ASSIST_BEGIN, 2, 0, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &context, t);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_STATE && !s.open);
    context = ready;
    context.ack_aiding = false;
    gnss_session_frame(&s, payload, length, &context, t);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_STATE);
    context = ready;
    context.identified = false;
    gnss_session_frame(&s, payload, length, &context, t);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_STATE);
    context = ready;
    context.busy = true;
    gnss_session_frame(&s, payload, length, &context, t);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_BUSY && !s.open);

    // BEGIN, the time aided already: written, accepted.
    gnss_session_frame(&s, payload, length, &ready, t);
    CHECK(!gnss_session_take_response(&s, &r) && s.open && gnss_session_busy(&s));
    CHECK(gnss_session_frame_due(&s, &due_length) != NULL && due_length == frame_length);
    gnss_session_written(&s, t);
    CHECK(gnss_session_frame_due(&s, &due_length) == NULL);
    ack_for(frame, true, ack);
    ack[5] ^= 1U; // another frame's answer: not ours
    CHECK(!gnss_session_ack(&s, ack, 8, t + 50));
    ack[5] ^= 1U;
    CHECK(gnss_session_ack(&s, ack, 8, t + 50));
    CHECK(gnss_session_take_response(&s, &r) && r.status == SML_RESULT_ACK && r.token == 2 &&
          r.sequence == 0 && r.accepted == 1 && r.time_aid == SML_AID_NOT_SENT);
    // The same again (its answer lost): the same answer, nothing written.
    gnss_session_frame(&s, payload, length, &ready, t + 60);
    CHECK(gnss_session_take_response(&s, &r) && r.status == SML_RESULT_ACK && r.sequence == 0 &&
          gnss_session_frame_due(&s, &due_length) == NULL && s.accepted == 1);
    // Another BEGIN, another token, meanwhile: BUSY.
    length = assist_payload(SML_ASSIST_BEGIN, 3, 0, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &ready, t + 70);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_BUSY && r.token == 3 &&
          s.token == 2);
    // Out of order: STATE.
    length = assist_payload(0, 2, 2, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &ready, t + 80);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_STATE);

    // Sequence 1, refused by the receiver: counted, its infoCode passed on.
    frame_length = mga_frame(0x02, 1, 11, 76, frame);
    length = assist_payload(0, 2, 1, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &ready, t + 100);
    // While in hand: the next is BUSY, a repeat of this one ignored.
    gnss_session_frame(&s, payload, length, &ready, t + 105);
    CHECK(!gnss_session_take_response(&s, &r));
    {
        uint8_t other[160];
        uint16_t other_length = assist_payload(0, 2, 2, until, frame, frame_length, other);
        gnss_session_frame(&s, other, other_length, &ready, t + 106);
        CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_BUSY && r.sequence == 2);
    }
    gnss_session_frame_due(&s, &due_length);
    gnss_session_written(&s, t + 110);
    ack_for(frame, false, ack);
    CHECK(gnss_session_ack(&s, ack, 8, t + 150));
    CHECK(gnss_session_take_response(&s, &r) && r.status == SML_RESULT_NACK &&
          r.detail == SML_ERROR_REFUSED && r.info_code == 2 && r.refused == 1);

    // Sequence 2, never answered: NO_ANSWER after GNSS_SESSION_ACK_WAIT_MS.
    frame_length = mga_frame(0x06, 1, 4, 48, frame);
    length = assist_payload(0, 2, 2, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &ready, t + 200);
    gnss_session_written(&s, t + 210);
    gnss_session_service(&s, false, t + 210 + GNSS_SESSION_ACK_WAIT_MS - 1U);
    CHECK(!gnss_session_take_response(&s, &r));
    gnss_session_service(&s, false, t + 210 + GNSS_SESSION_ACK_WAIT_MS);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_NO_ANSWER &&
          r.unanswered == 1);

    // Sequence 3, expiring within the margin: skipped; 4 with no trusted time.
    length = assist_payload(0, 2, 3, 1791900000UL + GNSS_SESSION_EXPIRY_MARGIN, frame,
                            frame_length, payload);
    gnss_session_frame(&s, payload, length, &ready, t + 1300);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_EXPIRED && r.skipped == 1);
    context = ready;
    context.time_trusted = false;
    length = assist_payload(0, 2, 4, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &context, t + 1310);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_TIME && r.skipped == 2);

    // Sequence 5, END: accepted, closed, the summary once.
    frame_length = mga_frame(0x00, 5, 0, 20, frame);
    length = assist_payload(SML_ASSIST_END, 2, 5, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &ready, t + 1400);
    gnss_session_written(&s, t + 1400);
    ack_for(frame, true, ack);
    CHECK(gnss_session_ack(&s, ack, 8, t + 1450));
    CHECK(gnss_session_take_response(&s, &r) && r.status == SML_RESULT_ACK && r.accepted == 2 &&
          r.refused == 1 && r.unanswered == 1 && r.skipped == 2);
    CHECK(!s.open && !gnss_session_busy(&s) && s.kinds[GNSS_SESSION_GPS] == 1 &&
          s.kinds[GNSS_SESSION_PARAMETERS] == 1 && s.kinds[GNSS_SESSION_GALILEO] == 0);
    CHECK(gnss_session_take_closed(&s, t + 1450) && !gnss_session_take_closed(&s, t + 1460));
    // END repeated, its answer lost: the same answer, still closed.
    gnss_session_frame(&s, payload, length, &ready, t + 1500);
    CHECK(gnss_session_take_response(&s, &r) && r.status == SML_RESULT_ACK && r.sequence == 5 &&
          !s.open && s.previous_accepted == 2);
    gnss_session_print(&s, t + 1600);

    // BEGIN with no time aid yet: the aid first, whatever its answer (S-4).
    t += 10000;
    frame_length = mga_frame(0x00, 1, 7, 68, frame);
    context = ready;
    context.time_aided = false;
    length = assist_payload(SML_ASSIST_BEGIN, 9, 0, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &context, t);
    CHECK(s.step == GNSS_SESSION_NEEDS_AID && gnss_session_frame_due(&s, &due_length) == NULL &&
          s.accepted == 0 && s.skipped == 0);
    s.step = GNSS_SESSION_AIDING; // as gnss.c does once it has asked
    gnss_session_aided(&s, SML_AID_REFUSED, SML_AID_NOT_SENT);
    CHECK(gnss_session_frame_due(&s, &due_length) != NULL);
    gnss_session_written(&s, t + 900);
    CHECK(gnss_session_ack(&s, ack_for(frame, true, ack) ? ack : ack, 8, t + 950));
    CHECK(gnss_session_take_response(&s, &r) && r.status == SML_RESULT_ACK &&
          r.time_aid == SML_AID_REFUSED && r.position_aid == SML_AID_NOT_SENT);
    // Idle GNSS_SESSION_IDLE_MS: closed.
    gnss_session_service(&s, false, t + 950 + GNSS_SESSION_IDLE_MS - 1U);
    CHECK(s.open);
    gnss_session_service(&s, false, t + 950 + GNSS_SESSION_IDLE_MS);
    CHECK(!s.open && gnss_session_take_closed(&s, t + 950 + GNSS_SESSION_IDLE_MS));

    // A fix: the session closed at once (S-6), the next frame refused.
    t += 20000;
    length = assist_payload(SML_ASSIST_BEGIN, 10, 0, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &ready, t);
    gnss_session_written(&s, t);
    gnss_session_ack(&s, ack, 8, t + 10);
    gnss_session_take_response(&s, &r);
    gnss_session_service(&s, true, t + 20);
    CHECK(!s.open && gnss_session_take_closed(&s, t + 20));
    context = ready;
    context.fix = true;
    length = assist_payload(0, 10, 1, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &context, t + 30);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_STATE);

    // A frame held, never written (its aid never finished): given up.
    t += 20000;
    context = ready;
    context.time_aided = false;
    length = assist_payload(SML_ASSIST_BEGIN, 11, 0, until, frame, frame_length, payload);
    gnss_session_frame(&s, payload, length, &context, t);
    s.step = GNSS_SESSION_AIDING;
    gnss_session_service(&s, false, t + GNSS_SESSION_HOLD_MS - 1U);
    CHECK(!gnss_session_take_response(&s, &r));
    gnss_session_service(&s, false, t + GNSS_SESSION_HOLD_MS);
    CHECK(gnss_session_take_response(&s, &r) && r.detail == SML_ERROR_NO_ANSWER &&
          s.step == GNSS_SESSION_IDLE && s.open);

    // The hint: its MGA-INI POS_LLH answer, or none in GNSS_HINT_ACK_WAIT_MS.
    {
        uint8_t hint_ack[8] = {1, 0, 0, UBX_ID_MGA_INI, 0x01, 0, 0, 0};
        uint16_t token = 0;
        uint8_t status = 0;
        uint8_t detail = 0;

        gnss_session_init(&s);
        CHECK(!gnss_session_ack(&s, hint_ack, 8, t));
        gnss_session_hint_sent(&s, 77, SML_HINT_GEOIP, 47000, t);
        CHECK(!gnss_session_take_hint_answer(&s, &token, &status, &detail));
        CHECK(gnss_session_ack(&s, hint_ack, 8, t + 100));
        CHECK(gnss_session_take_hint_answer(&s, &token, &status, &detail) && token == 77 &&
              status == SML_RESULT_ACK && detail == SML_ERROR_NONE);
        gnss_session_hint_sent(&s, 78, SML_HINT_GNSS, 47000, t + 200);
        gnss_session_service(&s, false, t + 200 + GNSS_HINT_ACK_WAIT_MS);
        CHECK(gnss_session_take_hint_answer(&s, &token, &status, &detail) && token == 78 &&
              status == SML_RESULT_NACK && detail == SML_ERROR_NO_ANSWER);
        // The time aid's answer is not the hint's.
        gnss_session_hint_sent(&s, 79, SML_HINT_GEOIP, 47000, t + 300);
        hint_ack[4] = 0x10;
        CHECK(!gnss_session_ack(&s, hint_ack, 8, t + 310));
    }
}

// Through gnss.c against the simulated receiver: BEGIN sends the time first,
// frames reach the receiver, answers come back; the hint likewise.
static void test_session_live(void)
{
    const GnssState *g = gnss_state();
    SML_CMD_ASSIST_RESPONSE_PAYLOAD r;
    SML_CMD_POSITION_HINT_PAYLOAD hint;
    uint8_t frame[128];
    uint8_t payload[160];
    uint16_t frame_length;
    uint16_t length;
    uint32_t utc = 1791900100UL;
    uint32_t until;
    uint32_t times;

    printf("assistance: through gnss.c\n");
    boot_field_receiver(field_receiver());
    sim_set_locked(false);
    sim_set_mga_data_silent(false);
    // No time yet: TIME (the ESP waits for the clock).
    run_epochs(now + 3000U, &utc, 106);
    run_until(now + 500);
    until = utc + 3600U;
    frame_length = mga_frame(0x00, 1, 3, 68, frame);
    length = assist_payload(SML_ASSIST_BEGIN, 21, 0, until, frame, frame_length, payload);
    CHECK(g->assist.ackaid == GNSS_ACKAID_ON);
    CHECK(!g->assist.time_aided); // no aid yet: GNSS_AID_START_WAIT_MS not over
    times = sim_mga_received(1, NULL);
    gnss_cmd_assist(payload, length, now);
    // The time aid first (none accepted since start), then the frame.
    CHECK(g->session.step == GNSS_SESSION_NEEDS_AID || g->session.step == GNSS_SESSION_AIDING);
    run_epochs(now + 3000U, &utc, 106);
    CHECK(gnss_take_assist_response(&r) && r.status == SML_RESULT_ACK && r.token == 21 &&
          r.time_aid == SML_AID_ACCEPTED && r.position_aid == SML_AID_NOT_SENT &&
          sim_mga_data_received() == 1U);
    CHECK(sim_mga_received(1, NULL) == times + 1U && g->assist.time_aided);
    // Refused by the receiver; then one it never answers.
    sim_set_mga_refuse(true);
    frame_length = mga_frame(0x02, 1, 9, 76, frame);
    length = assist_payload(0, 21, 1, until, frame, frame_length, payload);
    gnss_cmd_assist(payload, length, now);
    run_epochs(now + 1000U, &utc, 106);
    CHECK(gnss_take_assist_response(&r) && r.detail == SML_ERROR_REFUSED && r.info_code == 2);
    sim_set_mga_refuse(false);
    sim_set_mga_data_silent(true);
    length = assist_payload(0, 21, 2, until, frame, frame_length, payload);
    gnss_cmd_assist(payload, length, now);
    run_epochs(now + GNSS_SESSION_ACK_WAIT_MS + 1000U, &utc, 106);
    CHECK(gnss_take_assist_response(&r) && r.detail == SML_ERROR_NO_ANSWER &&
          sim_mga_data_received() == 3U);
    sim_set_mga_data_silent(false);
    // END: closed, the summary printed, NAV-ORB polled after.
    {
        uint32_t polls = sim_orb_polls();
        length = assist_payload(SML_ASSIST_END, 21, 3, until, frame, frame_length, payload);
        gnss_cmd_assist(payload, length, now);
        run_epochs(now + 1000U, &utc, 106);
        CHECK(gnss_take_assist_response(&r) && r.status == SML_RESULT_ACK && r.accepted == 2 &&
              r.refused == 1 && r.unanswered == 1 && !g->session.open);
        run_epochs(now + GNSS_ORB_AFTER_SESSION_MS + 1000U, &utc, 106);
        CHECK(sim_orb_polls() == polls + 1U && g->assist.orb.why == GNSS_ORB_WHY_SESSION);
    }
    gnss_print(now, true);

    // The hint: no record, no fix: sent, answered. A record: STATE.
    memset(&hint, 0, sizeof hint);
    hint.latitude_e7 = 525000000;
    hint.longitude_e7 = -12000000;
    hint.accuracy_m = 47000;
    hint.token = 31;
    hint.source = SML_HINT_GEOIP;
    {
        uint16_t token = 0;
        uint8_t status = 0;
        uint8_t detail = 0;
        uint8_t ini[24];
        uint32_t positions = sim_mga_received(0, NULL);

        CHECK(gnss_position_hint(&hint, now) == SML_ERROR_NONE);
        CHECK(gnss_position_hint(&hint, now) == SML_ERROR_BUSY); // one at a time
        run_until(now + 300);
        CHECK(gnss_take_hint_answer(&token, &status, &detail) && token == 31 &&
              status == SML_RESULT_ACK);
        CHECK(sim_mga_received(0, ini) == positions + 1U);
        // WIRE: MGA-INI-POS_LLH: lat at 4, lon at 8, accuracy (cm) at 16.
        CHECK((int32_t)(ini[4] | ini[5] << 8 | ini[6] << 16 | (uint32_t)ini[7] << 24) == 525000000 &&
              (int32_t)(ini[8] | ini[9] << 8 | ini[10] << 16 | (uint32_t)ini[11] << 24) == -12000000 &&
              (ini[16] | ini[17] << 8 | ini[18] << 16 | (uint32_t)ini[19] << 24) ==
                  4700000UL + GNSS_AID_MOVE_M * 100UL); // the record's margin as well
        hint.source = 3;
        CHECK(gnss_position_hint(&hint, now) == SML_ERROR_ARGUMENT);
        hint.source = SML_HINT_GEOIP;
        hint.latitude_e7 = 900000001L;
        CHECK(gnss_position_hint(&hint, now) == SML_ERROR_ARGUMENT);
        hint.latitude_e7 = 525000000;
        {
            GnssPosition stored = position_of(516600000, -8400000);
            set_stored(&stored, true);
        }
        CHECK(gnss_position_hint(&hint, now) == SML_ERROR_STATE);
    }
    // A fix: nothing taken at all.
    sim_set_locked(true);
    run_epochs(now + 3000U, &utc, 106);
    length = assist_payload(SML_ASSIST_BEGIN, 22, 0, utc + 3600U, frame, frame_length, payload);
    gnss_cmd_assist(payload, length, now);
    CHECK(gnss_take_assist_response(&r) && r.detail == SML_ERROR_STATE);

    // GNSS-ORBITS and GNSS-RECEIVER as built for the ESP.
    {
        SML_GNSS_RECEIVER_PAYLOAD receiver;
        SML_GNSS_ORBITS_PAYLOAD orbits;
        gnss_report_receiver(&receiver);
        CHECK((receiver.flags & SML_RECEIVER_IDENTIFIED) != 0U &&
              (receiver.flags & SML_RECEIVER_ACK_AIDING) != 0U &&
              (receiver.flags & SML_RECEIVER_POSITION_RECORDED) != 0U && receiver.model[0] != 0);
        gnss_report_orbits(now, &orbits);
        CHECK((orbits.flags & SML_ORBITS_FIX) != 0U && (orbits.flags & SML_ORBITS_CURRENT) == 0U);
    }
}

int main(void)
{
    test_parser();
    test_encode();
    test_time_pulse_decode();
    test_epoch();
    test_service();
    test_leap_second(+1);
    test_leap_second(-1);
    test_mon_rf_decode();
    test_non_ubx_count();
    test_setup();
    test_reset();
    test_aid_encode();
    test_aid_answers();
    test_aid_record();
    test_aid_sending();
    test_orb_decode();
    test_ackaid();
    test_orb_polling();
    test_aid_time_later();
    test_session_checks();
    test_session_logic();
    test_session_live();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}

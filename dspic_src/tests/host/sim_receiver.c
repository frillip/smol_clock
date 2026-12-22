#include "sim_receiver.h"
#include "host_uart2.h"
#include "../../gnss/ubx_encode.h"
#include "../../gnss/ubx_parser.h"
#include "../../drivers/uart2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Real MON-VER payload from a NEO-M9N (etc/gnss_config.txt).
static const char mon_ver_hex[] =
    "45 58 54 20 43 4F 52 45 20 34 2E 30 34 20 28 37 66 38 39 66 37 29 00 00 00 00 00 00 00 00 "
    "30 30 31 39 30 30 30 30 00 00 52 4F 4D 20 42 41 53 45 20 30 78 31 31 38 42 32 30 36 30 00 "
    "00 00 00 00 00 00 00 00 00 00 46 57 56 45 52 3D 53 50 47 20 34 2E 30 34 00 00 00 00 00 00 "
    "00 00 00 00 00 00 00 00 00 00 50 52 4F 54 56 45 52 3D 33 32 2E 30 31 00 00 00 00 00 00 00 "
    "00 00 00 00 00 00 00 00 00 00 4D 4F 44 3D 4E 45 4F 2D 4D 39 4E 00 00 00 00 00 00 00 00 00 "
    "00 00 00 00 00 00 00 00 00 00 47 50 53 3B 47 4C 4F 3B 47 41 4C 3B 42 44 53 00 00 00 00 00 "
    "00 00 00 00 00 00 00 00 00 00 53 42 41 53 3B 51 5A 53 53 00 00 00 00 00 00 00 00 00 00 00 "
    "00 00 00 00 00 00 00 00 00 00";

#define MAX_KEYS 64
typedef struct
{
    uint32_t key;
    uint32_t value;
} KeyValue;
static KeyValue ram[MAX_KEYS];
static int key_count;
// What has been stored in the BBR and flash layers: the receiver builds
// its RAM layer from them at start.
static KeyValue bbr[MAX_KEYS], flash[MAX_KEYS];
static int bbr_count, flash_count;
static uint32_t cfg_frames;

static SimReceiverConfig cfg;
static uint32_t baud;
// The receiver's own framer: accepts any well-formed frame, including the
// zero-length polls and CFG messages the dsPIC parser deliberately ignores.
static uint8_t rx_buffer[1024];
static uint16_t rx_used;
static uint8_t last_layers;
static uint32_t flash_writes;
// Time runs on continuously in pps_utc; the UTC label of a second differs
// from it once a scheduled leap second has passed (see label_of).
static int64_t pps_utc;      // second the receiver is in, continuous
static int64_t pps_edge_utc; // UTC label of the last pulse actually output
static bool pps_edge_leap;   // ... which was an inserted 23:59:60
static int64_t leap_event;   // midnight after the scheduled leap second
static int8_t leap_change;   // 0: none scheduled
static GnssPpsReference pps;
static bool drop_next_pps;
static uint32_t pending_epoch_ms; // when the epoch messages go out
static bool epoch_pending;
static uint32_t epoch_counter;
static uint32_t pending_baud_switch;
static bool baud_switch_pending;
static int32_t last_pps_qerr_ps;          // qErr of the last pulse actually output
static int32_t epoch_mark_offset_ns = 37; // where our epoch edge lands, per the receiver
// CFG-RST: what was asked, and the fix's outage that follows.
static uint32_t resets;
static uint16_t last_reset_mask;
static uint8_t last_reset_mode;
static uint32_t reset_outage_ms;
// MGA-INI: what arrived, and the position NAV-POSLLH reports.
static uint32_t mga_count[2]; // [0] POS_LLH, [1] TIME_UTC
static uint8_t mga_last[2][24];
static int32_t position_lat_e7 = 516600000;
static int32_t position_lon_e7 = -8400000;
static uint32_t position_hacc_mm = 2500;
static bool mga_refuse;
static uint32_t mga_data_count; // MGA-GPS and the rest
static bool mga_data_silent;
// NAV-ORB: the database's blocks as the test sets them, sent when polled.
static uint8_t orb_blocks[170 * 6];
static uint8_t orb_count;
static bool orb_silent;
static uint32_t orb_polls;
static bool relock_pending;
static uint32_t relock_at_ms;
static uint32_t sim_now_ms;

// The receiver's quantisation error for the pulse at this UTC second: a
// deterministic sawtooth-like pattern, a few ns either way.
static int32_t qerr_for(int64_t utc)
{
    return (int32_t)((utc * 7919) % 8001) - 4000;
}


static KeyValue *find(uint32_t key)
{
    for (int i = 0; i < key_count; i++)
        if (ram[i].key == key)
            return &ram[i];
    return NULL;
}


static void set_key(uint32_t key, uint32_t value)
{
    KeyValue *kv = find(key);
    if (!kv)
    {
        kv = &ram[key_count++];
        kv->key = key;
    }
    kv->value = value;
}


static KeyValue *find_in(KeyValue *layer, int count, uint32_t key)
{
    for (int i = 0; i < count; i++)
        if (layer[i].key == key)
            return &layer[i];
    return NULL;
}


static void store_in(KeyValue *layer, int *count, uint32_t key, uint32_t value)
{
    KeyValue *kv = find_in(layer, *count, key);
    if (!kv)
    {
        kv = &layer[(*count)++];
        kv->key = key;
    }
    kv->value = value;
}


static bool key_known(uint32_t key)
{
    if (key == UBX_CFG_MSGOUT_TIM_TM2_UART1 && !cfg.supports_tim_tm2)
        return false;
    return find(key) != NULL;
}


// Sends a frame to the dsPIC: clean if the baud rates match, else noise
// with framing errors (what a UART sees at the wrong rate).
static void emit(uint8_t class_id, uint8_t message_id, const uint8_t *payload, uint16_t length)
{
    uint8_t frame[1100];
    uint16_t n = ubx_encode_frame(class_id, message_id, payload, length, frame, sizeof(frame));
    if (host_uart2_baud() == baud)
    {
        host_uart2_inject_rx(frame, n);
    }
    else
    {
        for (uint16_t i = 0; i < n; i++)
            frame[i] = (uint8_t)rand();
        host_uart2_inject_rx(frame, (uint16_t)(n / 3U));
        host_uart2_inject_error(UART2_RX_ERROR_FRAMING);
    }
}


static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}


static void put_u32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}


static void ack(bool ok, uint8_t message_id)
{
    uint8_t payload[2] = {UBX_CLASS_CFG, message_id};
    emit(UBX_CLASS_ACK, ok ? UBX_ID_ACK_ACK : UBX_ID_ACK_NAK, payload, 2);
}


static void handle_valset(const uint8_t *payload, uint16_t length)
{
    uint8_t layers = payload[1];
    const uint8_t *p = payload + 4, *end = payload + length;
    uint32_t new_baud = 0;

    last_layers = layers;
    if ((layers & UBX_CFG_LAYER_FLASH) && !cfg.has_flash)
    {
        ack(false, UBX_ID_CFG_VALSET);
        return;
    }
    // Validate everything first: VALSET is all-or-nothing.
    for (const uint8_t *q = p; q < end;)
    {
        uint32_t key =
            (uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24;
        uint8_t size = (uint8_t)UBX_CFG_KEY_VALUE_SIZE(key);
        if (!key_known(key) || size == 0)
        {
            ack(false, UBX_ID_CFG_VALSET);
            return;
        }
        q += 4 + size;
    }
    while (p < end)
    {
        uint32_t key =
            (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        uint8_t size = (uint8_t)UBX_CFG_KEY_VALUE_SIZE(key);
        uint32_t value = 0;
        for (int i = 0; i < size && i < 4; i++)
            value |= (uint32_t)p[4 + i] << (8 * i);
        if (key == cfg.unapplied_key && key != 0)
        {
            p += 4 + size; // ACKed, never applied
            continue;
        }
        if (layers & UBX_CFG_LAYER_BBR)
            store_in(bbr, &bbr_count, key, value);
        if (layers & UBX_CFG_LAYER_FLASH)
            store_in(flash, &flash_count, key, value);
        if ((layers & UBX_CFG_LAYER_RAM) == 0)
        {
            p += 4 + size; // not in force until the next start
            continue;
        }
        if (key == UBX_CFG_UART1_BAUDRATE)
            new_baud = value;
        else
            set_key(key, value);
        p += 4 + size;
    }
    if (layers & UBX_CFG_LAYER_FLASH)
        flash_writes++;
    if (new_baud && new_baud != baud)
    {
        set_key(UBX_CFG_UART1_BAUDRATE, new_baud);
        if (cfg.lose_baud_ack)
        {
            baud = new_baud;
            ack(true, UBX_ID_CFG_VALSET);
        }
        else
        {
            ack(true, UBX_ID_CFG_VALSET);
            pending_baud_switch = new_baud;
            baud_switch_pending = true;
        }
    }
    else
    {
        if (new_baud)
            set_key(UBX_CFG_UART1_BAUDRATE, new_baud);
        ack(true, UBX_ID_CFG_VALSET);
    }
}


static void handle_valget(const uint8_t *payload, uint16_t length)
{
    uint8_t out[600];
    uint16_t n = 4;
    out[0] = 1;
    out[1] = payload[1];
    out[2] = 0;
    out[3] = 0;
    for (const uint8_t *p = payload + 4; p < payload + length; p += 4)
    {
        uint32_t key =
            (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        uint8_t size = (uint8_t)UBX_CFG_KEY_VALUE_SIZE(key);
        KeyValue *kv = find(key);
        if (!key_known(key))
        {
            ack(false, UBX_ID_CFG_VALGET);
            return;
        }
        // The BBR and flash layers answer only for what is stored in them.
        if (payload[1] == UBX_CFG_GET_LAYER_BBR)
            kv = find_in(bbr, bbr_count, key);
        else if (payload[1] == UBX_CFG_GET_LAYER_FLASH)
        {
            if (!cfg.has_flash)
            {
                ack(false, UBX_ID_CFG_VALGET);
                return;
            }
            kv = find_in(flash, flash_count, key);
        }
        if (kv == NULL)
            continue;
        put_u32(out + n, key);
        n += 4;
        for (int i = 0; i < size; i++)
            out[n++] = (uint8_t)(kv->value >> (8 * i));
    }
    emit(UBX_CLASS_CFG, UBX_ID_CFG_VALGET, out, n);
    ack(true, UBX_ID_CFG_VALGET);
}


// CFG-RST, never acknowledged. A processor reset (modes 0x00, 0x01, 0x04)
// rebuilds the RAM layer from flash and BBR, so an unsaved setup is lost;
// a GNSS-only one (0x02) keeps it. Either way the fix goes for the outage
// set by sim_set_reset_outage_ms().
static void factory_defaults(void);
static uint32_t value_of(uint32_t key);
static void handle_reset(const uint8_t *payload)
{
    resets++;
    last_reset_mask = (uint16_t)(payload[0] | payload[1] << 8);
    last_reset_mode = payload[2];
    if (last_reset_mode != 0x02U && last_reset_mode != 0x08U && last_reset_mode != 0x09U)
    {
        factory_defaults();
        for (int i = 0; i < flash_count; i++)
            set_key(flash[i].key, flash[i].value);
        for (int i = 0; i < bbr_count; i++)
            set_key(bbr[i].key, bbr[i].value);
    }
    if (reset_outage_ms != 0U)
    {
        cfg.locked = false;
        relock_pending = true;
        relock_at_ms = sim_now_ms + reset_outage_ms;
    }
}


static void on_frame(uint8_t class_id, uint8_t message_id, const uint8_t *payload, uint16_t length,
                     uint32_t now_ms, void *context)
{
    (void)now_ms;
    (void)context;
    if (class_id == UBX_CLASS_MON && message_id == UBX_ID_MON_VER && length == 0)
    {
        uint8_t mv[300];
        uint16_t n = 0;
        for (const char *s = mon_ver_hex; *s;)
        {
            mv[n++] = (uint8_t)strtoul(s, (char **)&s, 16);
            while (*s == ' ')
                s++;
        }
        // Another module: its name in the MOD= extension, or none (a
        // relabelled module, its extension left out); another firmware.
        for (uint16_t i = 40; i + 30U <= n; i += 30)
        {
            if (cfg.module != NULL && memcmp(mv + i, "MOD=", 4) == 0)
            {
                if (cfg.module[0] == '\0')
                {
                    memmove(mv + i, mv + i + 30, (size_t)(n - i - 30U));
                    n = (uint16_t)(n - 30U);
                    i = (uint16_t)(i - 30U);
                    continue;
                }
                memset(mv + i + 4, 0, 26);
                memcpy(mv + i + 4, cfg.module, strlen(cfg.module));
            }
            if (cfg.firmware != NULL && memcmp(mv + i, "FWVER=", 6) == 0)
            {
                memset(mv + i + 6, 0, 24);
                memcpy(mv + i + 6, cfg.firmware, strlen(cfg.firmware));
            }
        }
        emit(UBX_CLASS_MON, UBX_ID_MON_VER, mv, n);
    }
    else if (class_id == UBX_CLASS_NAV && message_id == UBX_ID_NAV_ORB && length == 0)
    {
        uint8_t orb[8 + sizeof(orb_blocks)];

        orb_polls++;
        if (!orb_silent)
        {
            memset(orb, 0, 8);
            orb[4] = 1U;
            orb[5] = orb_count;
            memcpy(orb + 8, orb_blocks, (size_t)orb_count * 6U);
            emit(UBX_CLASS_NAV, UBX_ID_NAV_ORB, orb, (uint16_t)(8U + orb_count * 6U));
        }
    }
    else if (class_id == UBX_CLASS_MGA && length >= 4U &&
             (message_id == 0x00U || message_id == 0x02U || message_id == 0x03U ||
              message_id == 0x05U || message_id == 0x06U))
    {
        // MGA ephemeris and parameters: counted, answered as MGA-INI is.
        mga_data_count++;
        if (value_of(UBX_CFG_NAVSPG_ACKAIDING) && !mga_data_silent)
        {
            uint8_t answer[8] = {mga_refuse ? 0U : 1U, 0U, mga_refuse ? 2U : 0U, message_id,
                                 payload[0], payload[1], payload[2], payload[3]};
            emit(UBX_CLASS_MGA, UBX_ID_MGA_ACK, answer, 8);
        }
    }
    else if (class_id == UBX_CLASS_MGA && message_id == UBX_ID_MGA_INI &&
             (length == 20U || length == 24U))
    {
        int which = payload[0] == 0x01U ? 0 : payload[0] == 0x10U ? 1 : -1;

        if (which >= 0)
        {
            mga_count[which]++;
            memcpy(mga_last[which], payload, length);
            if (value_of(UBX_CFG_NAVSPG_ACKAIDING))
            {
                uint8_t answer[8] = {mga_refuse ? 0U : 1U, 0U, mga_refuse ? 2U : 0U,
                                     UBX_ID_MGA_INI, payload[0], payload[1], payload[2],
                                     payload[3]};
                emit(UBX_CLASS_MGA, UBX_ID_MGA_ACK, answer, 8);
            }
        }
    }
    else if (class_id == UBX_CLASS_CFG && message_id == 0x04U && length == 4U) // CFG-RST
    {
        handle_reset(payload);
    }
    else if (class_id == UBX_CLASS_CFG && message_id == UBX_ID_CFG_VALSET)
    {
        cfg_frames++;
        if (!cfg.ignores_cfg)
            handle_valset(payload, length);
    }
    else if (class_id == UBX_CLASS_CFG && message_id == UBX_ID_CFG_VALGET)
    {
        cfg_frames++;
        if (!cfg.ignores_cfg)
            handle_valget(payload, length);
    }
}


static void receiver_feed(uint8_t byte)
{
    if (rx_used == sizeof(rx_buffer))
        rx_used = 0;
    rx_buffer[rx_used++] = byte;
    for (;;)
    {
        while (rx_used > 0 && rx_buffer[0] != UBX_SYNC_CHAR_1)
        {
            memmove(rx_buffer, rx_buffer + 1, --rx_used);
        }
        if (rx_used < 2)
            return;
        if (rx_buffer[1] != UBX_SYNC_CHAR_2)
        {
            memmove(rx_buffer, rx_buffer + 1, --rx_used);
            continue;
        }
        if (rx_used < 6)
            return;
        uint16_t length = (uint16_t)(rx_buffer[4] | rx_buffer[5] << 8);
        if (length + 8U > sizeof(rx_buffer))
        {
            memmove(rx_buffer, rx_buffer + 1, --rx_used);
            continue;
        }
        if (rx_used < length + 8U)
            return;
        uint8_t a, b;
        ubx_checksum(rx_buffer + 2, (uint16_t)(length + 4U), &a, &b);
        if (a == rx_buffer[length + 6] && b == rx_buffer[length + 7])
        {
            on_frame(rx_buffer[2], rx_buffer[3], rx_buffer + 6, length, 0, NULL);
            rx_used = (uint16_t)(rx_used - (length + 8U));
            memmove(rx_buffer, rx_buffer + length + 8, rx_used);
        }
        else
        {
            memmove(rx_buffer, rx_buffer + 1, --rx_used);
        }
    }
}


static void factory_defaults(void)
{
    key_count = 0;
    // Factory defaults: UBX and NMEA on, no UBX messages.
    set_key(UBX_CFG_UART1_BAUDRATE, baud);
    set_key(UBX_CFG_UART1INPROT_UBX, 1);
    set_key(UBX_CFG_UART1INPROT_NMEA, 1);
    set_key(UBX_CFG_UART1INPROT_RTCM3X, 1);
    set_key(UBX_CFG_UART1OUTPROT_UBX, 1);
    set_key(UBX_CFG_UART1OUTPROT_NMEA, 1);
    set_key(UBX_CFG_RATE_MEAS, 1000);
    set_key(UBX_CFG_RATE_NAV, 1);
    set_key(UBX_CFG_RATE_TIMEREF, 1);
    set_key(UBX_CFG_NAVSPG_DYNMODEL, 0);
    set_key(UBX_CFG_MSGOUT_NAV_POSLLH_UART1, 0);
    set_key(UBX_CFG_MSGOUT_NAV_STATUS_UART1, 0);
    set_key(UBX_CFG_MSGOUT_NAV_TIMEUTC_UART1, 0);
    set_key(UBX_CFG_MSGOUT_NAV_CLOCK_UART1, 0);
    set_key(UBX_CFG_MSGOUT_NAV_TIMELS_UART1, 0);
    set_key(UBX_CFG_MSGOUT_NAV_EOE_UART1, 0);
    set_key(UBX_CFG_MSGOUT_TIM_TM2_UART1, 0);
    set_key(UBX_CFG_MSGOUT_TIM_TP_UART1, 0);
    set_key(UBX_CFG_TP_TP1_ENA, 1);
    set_key(UBX_CFG_TP_PULSE_DEF, 0);
    set_key(UBX_CFG_TP_PULSE_LENGTH_DEF, 1);
    set_key(UBX_CFG_TP_PERIOD_TP1, 1000000);
    set_key(UBX_CFG_TP_PERIOD_LOCK_TP1, 1000000);
    set_key(UBX_CFG_TP_LEN_TP1, 0);
    set_key(UBX_CFG_TP_LEN_LOCK_TP1, 100000);
    set_key(UBX_CFG_TP_SYNC_GNSS_TP1, 1);
    set_key(UBX_CFG_TP_USE_LOCKED_TP1, 1);
    set_key(UBX_CFG_TP_ALIGN_TO_TOW_TP1, 1);
    set_key(UBX_CFG_TP_POL_TP1, 1);
    set_key(UBX_CFG_TP_TIMEGRID_TP1, 0);
    set_key(UBX_CFG_TP_ANT_CABLEDELAY, 50);
    set_key(UBX_CFG_MSGOUT_MON_RF_UART1, 0);
    set_key(UBX_CFG_ITFM_ENABLE, 0);
    set_key(UBX_CFG_ITFM_ANTSETTING, 0);
    set_key(UBX_CFG_NAVSPG_ACKAIDING, 0);
}


void sim_init(const SimReceiverConfig *config, int64_t start_unix_seconds)
{
    cfg = *config;
    baud = cfg.initial_baud;
    factory_defaults();
    bbr_count = 0;
    flash_count = 0;
    cfg_frames = 0;
    rx_used = 0;
    last_layers = 0;
    flash_writes = 0;
    pps_utc = start_unix_seconds - 1;
    pps_edge_utc = 0;
    pps_edge_leap = false;
    leap_change = 0;
    memset(&pps, 0, sizeof(pps));
    drop_next_pps = false;
    epoch_pending = false;
    epoch_counter = 0;
    baud_switch_pending = false;
    resets = 0;
    last_reset_mask = 0;
    last_reset_mode = 0;
    reset_outage_ms = 0;
    memset(mga_count, 0, sizeof(mga_count));
    memset(mga_last, 0, sizeof(mga_last));
    position_lat_e7 = 516600000;
    position_lon_e7 = -8400000;
    position_hacc_mm = 2500;
    mga_refuse = false;
    mga_data_count = 0;
    mga_data_silent = false;
    orb_count = 0;
    orb_silent = false;
    orb_polls = 0;
    relock_pending = false;
}


static uint32_t value_of(uint32_t key)
{
    KeyValue *kv = find(key);
    return kv ? kv->value : 0;
}


static void civil_from_unix(int64_t t, UbxNavTimeutc *u)
{
    int64_t days = t / 86400, rem = t % 86400;
    // Hinnant civil_from_days
    int64_t z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9;
    u->year = (uint16_t)(y + (m <= 2));
    u->month = (uint8_t)m;
    u->day = (uint8_t)d;
    u->hour = (uint8_t)(rem / 3600);
    u->minute = (uint8_t)(rem % 3600 / 60);
    u->second = (uint8_t)(rem % 60);
}


// UTC label of continuous second t: an inserted second repeats E-1 as
// 23:59:60, a deleted one skips E-1.
static int64_t label_of(int64_t t, bool *leap)
{
    *leap = false;
    if (leap_change > 0 && t >= leap_event)
    {
        *leap = t == leap_event;
        return t - 1;
    }
    if (leap_change < 0 && t >= leap_event - 1)
    {
        return t + 1;
    }
    return t;
}


static void emit_epoch(void)
{
    uint8_t p[32];
    uint32_t tow = (uint32_t)((pps_utc + 18) % 604800) * 1000U;
    UbxNavTimeutc u;
    bool leap;
    int64_t label = label_of(pps_utc, &leap);
    civil_from_unix(label, &u);
    if (leap)
        u.second = 60;

    if (value_of(UBX_CFG_MSGOUT_NAV_POSLLH_UART1))
    {
        memset(p, 0, 28);
        put_u32(p, tow);
        put_u32(p + 4, (uint32_t)position_lon_e7);
        put_u32(p + 8, (uint32_t)position_lat_e7);
        put_u32(p + 12, 70000);
        put_u32(p + 16, 24000);
        put_u32(p + 20, position_hacc_mm);
        put_u32(p + 24, position_hacc_mm * 2U);
        emit(UBX_CLASS_NAV, UBX_ID_NAV_POSLLH, p, 28);
    }
    if (value_of(UBX_CFG_MSGOUT_NAV_STATUS_UART1))
    {
        memset(p, 0, 16);
        put_u32(p, tow);
        p[4] = cfg.locked ? UBX_FIX_3D : UBX_FIX_NONE;
        p[5] = cfg.locked ? 0x0D : 0;
        emit(UBX_CLASS_NAV, UBX_ID_NAV_STATUS, p, 16);
    }
    if (value_of(UBX_CFG_MSGOUT_NAV_TIMEUTC_UART1))
    {
        memset(p, 0, 20);
        put_u32(p, tow);
        put_u32(p + 4, 20);
        put_u32(p + 8, (uint32_t)-150);
        put_u16(p + 12, u.year);
        p[14] = u.month;
        p[15] = u.day;
        p[16] = u.hour;
        p[17] = u.minute;
        p[18] = u.second;
        p[19] = cfg.locked ? 0x37 : 0x00;
        emit(UBX_CLASS_NAV, UBX_ID_NAV_TIMEUTC, p, 20);
    }
    if (value_of(UBX_CFG_MSGOUT_NAV_CLOCK_UART1))
    {
        memset(p, 0, 20);
        put_u32(p, tow);
        put_u32(p + 4, 12345);
        emit(UBX_CLASS_NAV, UBX_ID_NAV_CLOCK, p, 20);
    }
    uint32_t ls_rate = value_of(UBX_CFG_MSGOUT_NAV_TIMELS_UART1);
    if (ls_rate && epoch_counter % ls_rate == 0)
    {
        memset(p, 0, 24);
        put_u32(p, tow);
        p[9] = 18;
        p[11] = 1;
        put_u32(p + 12, 3600);
        if (leap_change != 0)
        {
            // The scheduled event: counts down to it, then up from it.
            bool passed = pps_utc >= leap_event;
            p[9] = (uint8_t)(18 + (passed ? leap_change : 0));
            p[11] = (uint8_t)leap_change;
            put_u32(p + 12, (uint32_t)(int32_t)(leap_event - pps_utc));
        }
        p[23] = 0x03;
        emit(UBX_CLASS_NAV, UBX_ID_NAV_TIMELS, p, 24);
    }
    // NMEA, while its output is on: one sentence stands for them all.
    if (cfg.emits_nmea && value_of(UBX_CFG_UART1OUTPROT_NMEA))
    {
        static const char sentence[] =
            "$GNGGA,120000.00,5139.6000,N,00050.4000,W,1,12,0.80,45.0,M,47.0,M,,*6A\r\n";
        host_uart2_inject_rx((const uint8_t *)sentence, (uint16_t)(sizeof(sentence) - 1U));
    }
    // MON-RF at its rate: one block, L1, no supervisor; jamming known only
    // with the monitor on.
    uint32_t rf_rate = value_of(UBX_CFG_MSGOUT_MON_RF_UART1);
    if (rf_rate && epoch_counter % rf_rate == 0)
    {
        uint8_t rf[4 + 24];
        memset(rf, 0, sizeof rf);
        rf[1] = 1;
        rf[4] = 0;
        rf[5] = value_of(UBX_CFG_ITFM_ENABLE) ? UBX_RF_JAMMING_OK : UBX_RF_JAMMING_UNKNOWN;
        rf[6] = UBX_RF_ANT_DONTKNOW;
        rf[7] = UBX_RF_POWER_ON;
        put_u16(rf + 16, 87);   // noisePerMS, at 16 + n * 24
        put_u16(rf + 18, 4096); // agcCnt: 50 %
        rf[20] = 3;             // cwSuppression
        emit(UBX_CLASS_MON, UBX_ID_MON_RF, rf, sizeof rf);
    }
    // NAV-EOE closes the navigation messages of this epoch.
    if (value_of(UBX_CFG_MSGOUT_NAV_EOE_UART1))
    {
        put_u32(p, tow);
        emit(UBX_CLASS_NAV, UBX_ID_NAV_EOE, p, 4);
    }
    /* TIM-TM2: the clock's epoch output on EXTINT, inverted on the board, so
     * the receiver's falling edge is the epoch (this second, offset by the
     * clock's phase) and its rising edge the end of the 100 ms pulse. UTC
     * time base. */
    if (value_of(UBX_CFG_MSGOUT_TIM_TM2_UART1) && cfg.supports_tim_tm2)
    {
        int64_t second_ns = (pps_utc % 604800) * 1000000000LL;
        int64_t falling_ns = second_ns + epoch_mark_offset_ns;
        int64_t rising_ns = second_ns + 100000000LL + 2661;
        memset(p, 0, 28);
        p[0] = 0;
        p[1] = (uint8_t)(UBX_TM2_MODE_RUNNING | (UBX_TIMEBASE_UTC << UBX_TM2_TIMEBASE_SHIFT) |
                         UBX_TM2_UTC_AVAILABLE | (cfg.locked ? UBX_TM2_TIME_VALID : 0U) |
                         UBX_TM2_NEW_RISING_EDGE | UBX_TM2_NEW_FALLING_EDGE);
        put_u16(p + 2, (uint16_t)epoch_counter);
        put_u16(p + 4, 2440);
        put_u16(p + 6, 2440);
        put_u32(p + 8, (uint32_t)(rising_ns / 1000000));
        put_u32(p + 12, (uint32_t)(rising_ns % 1000000));
        put_u32(p + 16, (uint32_t)(falling_ns / 1000000));
        put_u32(p + 20, (uint32_t)(falling_ns % 1000000));
        put_u32(p + 24, 45);
        emit(UBX_CLASS_TIM, UBX_ID_TIM_TM2, p, 28);
    }
    // TIM-TP: the next pulse, sent with this epoch's solution. GNSS time
    // base, UTC available, qErr valid while locked. Not sent without a fix,
    // as a NEO-M9N (seen on .146 with the antenna off, 2026-12-13).
    if (value_of(UBX_CFG_MSGOUT_TIM_TP_UART1) && cfg.locked)
    {
        memset(p, 0, 16);
        put_u32(p, (tow + 1000U) % 604800000U);
        put_u32(p + 4, 0);
        put_u32(p + 8, (uint32_t)qerr_for(pps_utc + 1));
        put_u16(p + 12, 2440);
        p[14] =
            (uint8_t)(UBX_TP_FLAGS_UTC_AVAILABLE | (cfg.locked ? 0U : UBX_TP_FLAGS_QERR_INVALID));
        emit(UBX_CLASS_TIM, UBX_ID_TIM_TP, p, 16);
    }
    epoch_counter++;
}


void sim_step(uint32_t now_ms)
{
    uint8_t tx[1024];
    uint16_t n = host_uart2_take_tx(tx, sizeof(tx));

    if (!cfg.present)
        return;
    sim_now_ms = now_ms;
    if (relock_pending && now_ms >= relock_at_ms)
    {
        relock_pending = false;
        cfg.locked = true;
    }
    if (n > 0 && host_uart2_baud() == baud)
        for (uint16_t i = 0; i < n; i++)
            receiver_feed(tx[i]);
    if (baud_switch_pending)
    {
        baud = pending_baud_switch;
        baud_switch_pending = false;
    }

    if (now_ms % 1000U == 0U)
    {
        pps_utc++;
        if (cfg.locked && !drop_next_pps)
        {
            pps.sequence++;
            pps.observed_ms = now_ms;
            pps.valid = true;
            pps_edge_utc = label_of(pps_utc, &pps_edge_leap);
            last_pps_qerr_ps = qerr_for(pps_utc);
        }
        drop_next_pps = false;
        epoch_pending = true;
        pending_epoch_ms = now_ms + cfg.message_delay_ms;
    }
    if (epoch_pending && now_ms == pending_epoch_ms)
    {
        epoch_pending = false;
        emit_epoch();
    }
}


GnssPpsReference sim_pps_reference(void)
{
    return pps;
}


int64_t sim_utc_of_last_pps(void)
{
    return pps_edge_utc;
}


bool sim_leap_of_last_pps(void)
{
    return pps_edge_leap;
}


void sim_schedule_leap(int64_t event_utc, int8_t change)
{
    leap_event = event_utc;
    leap_change = change;
}


uint32_t sim_baud(void)
{
    return baud;
}


uint32_t sim_config_value(uint32_t key, bool *found)
{
    KeyValue *kv = find(key);
    if (found)
        *found = kv != NULL;
    return kv ? kv->value : 0;
}


uint32_t sim_layer_value(uint8_t layer, uint32_t key, bool *found)
{
    KeyValue *kv = layer == UBX_CFG_GET_LAYER_BBR     ? find_in(bbr, bbr_count, key)
                   : layer == UBX_CFG_GET_LAYER_FLASH ? find_in(flash, flash_count, key)
                                                      : find(key);
    if (found)
        *found = kv != NULL;
    return kv ? kv->value : 0;
}


uint32_t sim_cfg_frames(void)
{
    return cfg_frames;
}


uint8_t sim_last_layers(void)
{
    return last_layers;
}


uint32_t sim_flash_writes(void)
{
    return flash_writes;
}


void sim_set_locked(bool locked)
{
    cfg.locked = locked;
}


void sim_drop_next_pps(void)
{
    drop_next_pps = true;
}


int32_t sim_qerr_of_last_pps(void)
{
    return last_pps_qerr_ps;
}


void sim_set_epoch_mark_offset(int32_t offset_ns)
{
    epoch_mark_offset_ns = offset_ns;
}


void sim_set_message_rate(uint32_t key, uint32_t rate)
{
    set_key(key, rate);
}


uint32_t sim_mga_received(int which, uint8_t payload[24])
{
    if (payload != NULL)
        memcpy(payload, mga_last[which], 24);
    return mga_count[which];
}


void sim_set_position(int32_t lat_e7, int32_t lon_e7, uint32_t hacc_mm)
{
    position_lat_e7 = lat_e7;
    position_lon_e7 = lon_e7;
    position_hacc_mm = hacc_mm;
}


uint32_t sim_mga_data_received(void)
{
    return mga_data_count;
}


void sim_set_mga_data_silent(bool silent)
{
    mga_data_silent = silent;
}


void sim_set_mga_refuse(bool refuse)
{
    mga_refuse = refuse;
}


void sim_set_reset_outage_ms(uint32_t outage_ms)
{
    reset_outage_ms = outage_ms;
}


uint32_t sim_resets(uint16_t *mask, uint8_t *mode)
{
    if (mask != NULL)
        *mask = last_reset_mask;
    if (mode != NULL)
        *mode = last_reset_mode;
    return resets;
}


void sim_set_orb(const uint8_t *blocks, uint8_t count)
{
    if (count > sizeof(orb_blocks) / 6U)
        count = (uint8_t)(sizeof(orb_blocks) / 6U);
    memcpy(orb_blocks, blocks, (size_t)count * 6U);
    orb_count = count;
}


void sim_set_orb_silent(bool silent)
{
    orb_silent = silent;
}


uint32_t sim_orb_polls(void)
{
    return orb_polls;
}

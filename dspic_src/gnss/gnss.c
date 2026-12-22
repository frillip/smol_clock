#include "gnss.h"
#include <xc.h>
#include "../console/text.h"
#include "../drivers/uart2.h"
#include "../platform/time_ms.h"
#include <stddef.h>
#include <stdio.h>
#include "../platform/format.h" // our printf (format.h: the library's is slow)
#include <string.h>

// Static storage: the parser buffer alone is over 500 bytes, far too much
// for the dsPIC stack.
static GnssState gnss;
static UbxParser parser;
static uint32_t instruction_frequency_hz;
// PPS snapshot for the current gnss_service() call; read by the handler.
static GnssPpsReference service_pps;
// The setup's frames, built here: too big for the stack.
static UbxCfgMessage setup_frame;

// ---- Message routing -----------------------------------------------------

// Milliseconds from one time of week to another, across the week boundary.
static int32_t time_of_week_delta_ms(uint32_t from_ms, uint32_t to_ms)
{
    int32_t delta = (int32_t)(to_ms - from_ms);

    if (delta > (int32_t)(UBX_WEEK_MS / 2U))
    {
        delta -= (int32_t)UBX_WEEK_MS;
    }
    else if (delta < -(int32_t)(UBX_WEEK_MS / 2U))
    {
        delta += (int32_t)UBX_WEEK_MS;
    }
    return delta;
}


/* NAV-TIMELS gives the time to the next leap second event from its own time
 * of week. Placed against the UTC of the latest epoch (normally the same
 * time of week), that is the event as a UTC time, which must be a midnight.
 * Anything else is not trusted to count edges across. */
static void handle_leap_seconds(const uint8_t *payload, uint16_t length, uint32_t now_ms)
{
    const UbxNavTimels *leap = &gnss.leap_seconds;
    const GnssEpoch *epoch = gnss_epoch_latest(&gnss.epochs);
    int32_t to_event_s;

    if (!ubx_decode_nav_timels(payload, length, &gnss.leap_seconds))
    {
        return;
    }
    gnss.has_leap_seconds = true;
    gnss.leap_seconds_received_ms = now_ms;
    gnss.has_leap_event = false;
    if ((leap->validity_flags & UBX_TIMELS_VALID_TIME_TO_EVENT) == 0U ||
        leap->leap_second_change == 0 || epoch == NULL || !epoch->time_valid)
    {
        return;
    }
    // Seconds from the epoch to the event: a few months at most.
    to_event_s =
        leap->time_to_event_s +
        (int32_t)(time_of_week_delta_ms(epoch->time_of_week_ms, leap->time_of_week_ms) / 1000L);
    if (utc_leap_snap(epoch->utc_seconds + (uint32_t)to_event_s, GNSS_LEAP_EVENT_TOLERANCE_S,
                      &gnss.leap_event.event_utc))
    {
        gnss.leap_event.change = leap->leap_second_change;
        gnss.has_leap_event = true;
    }
}


static void handle_navigation(uint8_t message_id, const uint8_t *payload, uint16_t length,
                              uint32_t now_ms)
{
    switch (message_id)
    {
        case UBX_ID_NAV_STATUS:
        {
            UbxNavStatus status;
            if (ubx_decode_nav_status(payload, length, &status))
            {
                (void)gnss_epoch_add_status(&gnss.epochs, &status, now_ms, service_pps);
            }
            break;
        }
        case UBX_ID_NAV_TIMEUTC:
        {
            UbxNavTimeutc time_utc;
            if (ubx_decode_nav_timeutc(payload, length, &time_utc))
            {
                (void)gnss_epoch_add_time_utc(&gnss.epochs, &time_utc, now_ms, service_pps);
            }
            break;
        }
        case UBX_ID_NAV_CLOCK:
        {
            UbxNavClock clock;
            if (ubx_decode_nav_clock(payload, length, &clock))
            {
                gnss_epoch_add_clock(&gnss.epochs, &clock);
            }
            break;
        }
        case UBX_ID_NAV_POSLLH:
        {
            UbxNavPosllh position;
            if (ubx_decode_nav_posllh(payload, length, &position))
            {
                gnss_epoch_add_position(&gnss.epochs, &position);
            }
            break;
        }
        case UBX_ID_NAV_EOE:
        {
            UbxNavEoe end;
            if (ubx_decode_nav_eoe(payload, length, &end))
            {
                gnss_epoch_end(&gnss.epochs, &end);
            }
            break;
        }
        case UBX_ID_NAV_TIMELS: handle_leap_seconds(payload, length, now_ms); break;
        default: break;
    }
}


// TIM-TP describes the next pulse: the edge after the latest one captured,
// provided that edge is recent enough to be this second's.
static void handle_time_pulse(const uint8_t *payload, uint16_t length, uint32_t now_ms)
{
    GnssTimePulse *pulse = &gnss.time_pulse;

    if (!ubx_decode_tim_tp(payload, length, &pulse->message))
    {
        return;
    }
    gnss.has_time_pulse = true;
    pulse->received_ms = now_ms;
    pulse->associated = service_pps.valid && !time_ms_has_elapsed(now_ms, service_pps.observed_ms,
                                                                  GNSS_PPS_ASSOCIATION_WINDOW_MS);
    pulse->pps_sequence = service_pps.sequence + 1U;
    if (!pulse->associated)
    {
        gnss.time_pulses_unassociated++;
    }
}


// Nanoseconds from the nearest whole second, from a time of week in ms and
// the sub-millisecond part in ns.
static int32_t offset_from_second_ns(uint32_t time_of_week_ms, uint32_t sub_ms_ns)
{
    int32_t offset_ns = (int32_t)(time_of_week_ms % 1000U) * 1000000L + (int32_t)sub_ms_ns;

    if (offset_ns >= 500000000L)
    {
        offset_ns -= 1000000000L;
    }
    return offset_ns;
}


// The epoch edge of a time mark, as ns from the nearest whole second of the
// receiver's time base. False if the mark holds no new, time-valid epoch edge
// on an aligned time base (the receiver's own one is not aligned to any second).
static bool epoch_edge_offset(const UbxTimTm2 *mark, int32_t *offset_ns)
{
    uint8_t timebase = (uint8_t)((mark->flags & UBX_TM2_TIMEBASE_MASK) >> UBX_TM2_TIMEBASE_SHIFT);
#if GNSS_TIME_MARK_EPOCH_EDGE_FALLING
    const uint8_t new_edge = UBX_TM2_NEW_FALLING_EDGE;
    uint32_t edge_ms = mark->falling_time_of_week_ms;
    uint32_t edge_sub_ns = mark->falling_sub_ms_ns;
#else
    const uint8_t new_edge = UBX_TM2_NEW_RISING_EDGE;
    uint32_t edge_ms = mark->rising_time_of_week_ms;
    uint32_t edge_sub_ns = mark->rising_sub_ms_ns;
#endif

    if ((mark->flags & UBX_TM2_TIME_VALID) == 0U || (mark->flags & new_edge) == 0U ||
        timebase == UBX_TIMEBASE_RECEIVER || edge_sub_ns >= 1000000UL)
    {
        return false;
    }
    *offset_ns = offset_from_second_ns(edge_ms, edge_sub_ns);
    return true;
}


static bool within_mark_window(int32_t offset_ns)
{
    return offset_ns <= GNSS_TIME_MARK_WINDOW_NS && offset_ns >= -GNSS_TIME_MARK_WINDOW_NS;
}


// MON-RF: kept for "gnss -v", to explain a receiver's verdict, never to make
// one.
static void handle_rf(const uint8_t *payload, uint16_t length, uint32_t now_ms)
{
    if (ubx_decode_mon_rf(payload, length, &gnss.rf))
    {
        gnss.has_rf = true;
        gnss.rf_received_ms = now_ms;
    }
}


// TIM-TM2 is kept whatever it holds, for diagnostics. A new epoch edge far
// from the second is not the epoch (V2: an ad-hoc display latch pulse).
static void handle_time_mark(const uint8_t *payload, uint16_t length, uint32_t now_ms)
{
    int32_t offset_ns;

    if (!ubx_decode_tim_tm2(payload, length, &gnss.time_mark))
    {
        return;
    }
    gnss.has_time_mark = true;
    gnss.time_mark_received_ms = now_ms;
    if (epoch_edge_offset(&gnss.time_mark, &offset_ns) && !within_mark_window(offset_ns))
    {
        gnss.time_marks_out_of_window++;
    }
}


static void handle_message(uint8_t class_id, uint8_t message_id, const uint8_t *payload,
                           uint16_t length, uint32_t now_ms, void *context)
{
    (void)context;
    gnss.frame_seen = true;
    gnss.last_frame_ms = now_ms;
    gnss_watch_message(&gnss.watch, class_id, message_id, now_ms);

    if (gnss_detect_handle(&gnss.detection, class_id, message_id, payload, length, now_ms) ||
        gnss_setup_handle(&gnss.setup, class_id, message_id, payload, length, now_ms) ||
        gnss_assist_handle(&gnss.assist, class_id, message_id, payload, length,
                           gnss_has_fix(now_ms), now_ms))
    {
        return;
    }
    if (class_id == UBX_CLASS_NAV)
    {
        handle_navigation(message_id, payload, length, now_ms);
    }
    else if (class_id == UBX_CLASS_TIM && message_id == UBX_ID_TIM_TP)
    {
        handle_time_pulse(payload, length, now_ms);
    }
    else if (class_id == UBX_CLASS_TIM && message_id == UBX_ID_TIM_TM2)
    {
        handle_time_mark(payload, length, now_ms);
    }
    else if (class_id == UBX_CLASS_MON && message_id == UBX_ID_MON_RF)
    {
        handle_rf(payload, length, now_ms);
    }
    else if (class_id == UBX_CLASS_MGA && message_id == UBX_ID_MGA_ACK)
    {
        (void)gnss_aid_ack(&gnss.aid, payload, length);
    }
}


// STEPS: the setup's next frame, if one is due and the TX ring takes it
// whole; otherwise tried again next service.
static void service_setup(uint32_t now_ms)
{
    if (gnss_setup_frame(&gnss.setup, &setup_frame) &&
        uart2_tx_write(setup_frame.frame, setup_frame.frame_length))
    {
        gnss_setup_sent(&gnss.setup, now_ms);
    }
    gnss_setup_service(&gnss.setup, now_ms);
}


// The receiver identified afresh: ACK-aiding checked. Lost: forgotten.
// Then the check's frame and any NAV-ORB poll due, each only if the TX ring
// takes it whole; otherwise tried again next service.
static void service_assist(uint32_t now_ms)
{
    bool identified =
        gnss.detection.state == GNSS_DETECTION_CONFIRMED && gnss_is_present(now_ms);
    uint8_t frame[GNSS_ACKAID_FRAME_MAX];
    uint16_t length;

    if (identified && !gnss.assist_identified)
    {
        gnss_assist_identified(&gnss.assist,
                               gnss_setup_family(gnss.detection.identity.module_name,
                                                 gnss.detection.identity.firmware_version));
    }
    else if (!identified && gnss.assist_identified)
    {
        gnss_assist_lost(&gnss.assist);
    }
    gnss.assist_identified = identified;
    if (identified && !gnss.setup.busy)
    {
        length = gnss_assist_ackaid_frame(&gnss.assist, frame);
        if (length != 0U && uart2_tx_write(frame, length))
        {
            gnss_assist_ackaid_sent(&gnss.assist, now_ms);
        }
    }
    if (identified && gnss_assist_orb_due(&gnss.assist, now_ms))
    {
        gnss_assist_orb_frame(frame);
        if (uart2_tx_write(frame, UBX_POLL_FRAME_LENGTH))
        {
            gnss_assist_orb_sent(&gnss.assist, now_ms);
        }
    }
    gnss_assist_service(&gnss.assist, identified, gnss_has_fix(now_ms), gnss.aid.time_accepts,
                        now_ms);
    gnss_assist_report(&gnss.assist, now_ms);
}


// ---- Link management -----------------------------------------------------

// (Re)starts UART2 at the given baud with an empty parser and polls for the
// receiver.
static void start_link(uint32_t baud, uint32_t now_ms)
{
    gnss.baud = baud;
    (void)uart2_init(instruction_frequency_hz, baud);
    ubx_parser_reset(&parser);
    gnss_detect_start(&gnss.detection, now_ms);
}


// A receiver that was talking and has gone quiet may have a wedged UART or
// parser state: restart both. Rate-limited, and harmless if it is absent.
static void recover_silent_link(uint32_t now_ms)
{
    if (!gnss.frame_seen ||
        !time_ms_has_elapsed(now_ms, gnss.last_frame_ms, GNSS_LINK_RECOVERY_MS) ||
        (gnss.link_recoveries > 0U &&
         !time_ms_has_elapsed(now_ms, gnss.last_recovery_ms, GNSS_LINK_RECOVERY_MS)))
    {
        return;
    }
    gnss.link_recoveries++;
    gnss.last_recovery_ms = now_ms;
    ubx_parser_discontinuity(&parser);
    start_link(gnss.baud, now_ms);
}


// ---- Public interface ----------------------------------------------------
void gnss_init(uint32_t instruction_hz, uint32_t now_ms)
{
    memset(&gnss, 0, sizeof(gnss));
    instruction_frequency_hz = instruction_hz;
    ubx_parser_init(&parser, handle_message, NULL);
    gnss_epoch_init(&gnss.epochs);
    gnss_setup_init(&gnss.setup);
    gnss_watch_init(&gnss.watch, now_ms);
    gnss_reset_init(&gnss.reset);
    gnss_aid_init(&gnss.aid);
    gnss_assist_init(&gnss.assist);

    IPC7bits.U2RXIP = GNSS_INTERRUPT_PRIORITY;
    IPC7bits.U2TXIP = GNSS_INTERRUPT_PRIORITY;
    IPC16bits.U2EIP = GNSS_INTERRUPT_PRIORITY;
    start_link(GNSS_OPERATING_BAUD, now_ms);
}


void gnss_service(uint32_t now_ms, GnssPpsReference pps)
{
    service_pps = pps;
    (void)ubx_parser_service(&parser, now_ms, 0U);
    gnss_detect_service(&gnss.detection, now_ms);
    service_setup(now_ms);
    service_assist(now_ms);
    {
        const GnssEpoch *epoch = gnss_fresh_epoch(now_ms);
        GnssResetEvent event;

        gnss_watch_service(&gnss.watch, gnss_is_present(now_ms), epoch != NULL && epoch->time_valid,
                           parser.stats.non_ubx_bytes, now_ms);
        // Rare, and asked for: printf will do.
        event = gnss_reset_service(&gnss.reset, epoch != NULL && epoch->fix_ok && epoch->time_valid,
                                   now_ms);
        gnss_reset_print_event(&gnss.reset, event, now_ms);
        if (gnss_aid_service(&gnss.aid, gnss.detection.state == GNSS_DETECTION_CONFIRMED,
                             gnss_has_fix(now_ms), now_ms))
        {
            gnss_aid_print_answers(&gnss.aid);
        }
        // Each epoch's position once, for the record.
        if (epoch != NULL && (!gnss.aid_checked || epoch->time_of_week_ms != gnss.aid_checked_tow_ms))
        {
            GnssPosition record;

            gnss.aid_checked = true;
            gnss.aid_checked_tow_ms = epoch->time_of_week_ms;
            if (gnss_aid_position_check(&gnss.aid, epoch, epoch->time_valid, epoch->utc_seconds,
                                        &record))
            {
                gnss.record.position = record;
                gnss.record.automatic = gnss.aid.automatic;
                gnss.record_pending = true;
            }
        }
    }
    recover_silent_link(now_ms);
}


void gnss_set_aid_record(const GnssAidRecord *record)
{
    gnss_aid_set_stored(&gnss.aid, &record->position);
    gnss_aid_set_automatic(&gnss.aid, record->automatic);
}


bool gnss_take_aid_record(GnssAidRecord *record)
{
    if (!gnss.record_pending)
    {
        return false;
    }
    gnss.record_pending = false;
    *record = gnss.record;
    return true;
}


// The record as it now stands, for the store.
static void record_changed(void)
{
    gnss.record.position = gnss.aid.stored;
    gnss.record.automatic = gnss.aid.automatic;
    gnss.record_pending = true;
}


void gnss_aid_epoch(const GnssAidClock *clock, uint32_t now_ms)
{
    uint8_t position_frame[GNSS_AID_POS_FRAME_LENGTH];
    uint8_t time_frame[GNSS_AID_TIME_FRAME_LENGTH];
    bool fix = gnss_has_fix(now_ms);
    bool send_position;
    bool send_time;
    uint32_t accuracy_ns = 0U;
    int8_t gps_minus_utc = 0;
    int8_t leap;

    if (!gnss_aid_due(&gnss.aid, fix, now_ms) || gnss.setup.busy || !gnss_is_present(now_ms) ||
        gnss.detection.state != GNSS_DETECTION_CONFIRMED)
    {
        return; // not now: kept for a later epoch
    }
    send_time = clock->time_known && !clock->leap_second &&
                gnss_aid_time_accuracy(clock->bound_valid, clock->bound_ns, &accuracy_ns);
    leap = gnss_aid_leap_seconds(clock->tai_known, clock->tai_minus_utc_s,
                                 gnss_leap_seconds(now_ms, &gps_minus_utc), gps_minus_utc);
    if (gnss.aid.time_pending && !gnss.aid.requested)
    {
        // The start's or a reset's time, now known: alone.
        if (!send_time ||
            gnss_aid_encode_time(clock->utc_seconds, accuracy_ns, leap,
                                 GNSS_TIME_MARK_EPOCH_EDGE_FALLING != 0, time_frame) == 0U ||
            !uart2_tx_write(time_frame, GNSS_AID_TIME_FRAME_LENGTH))
        {
            return; // not yet: kept for a later epoch, until GNSS_AID_TIME_WAIT_MS
        }
        gnss_aid_time_sent(&gnss.aid, clock->utc_seconds, accuracy_ns, leap, now_ms);
        printf("GNSS aiding %s: sent the time, now known\r\n", gnss_aid_why_name(gnss.aid.why));
        return;
    }
    send_position = gnss.aid.stored.valid;
    if (!send_position && !send_time && gnss.aid.why != GNSS_AID_WHY_COMMAND)
    {
        gnss_aid_wait_for_time(&gnss.aid, now_ms);
        printf("GNSS aiding %s: no position recorded; the time follows once known\r\n",
               gnss_aid_why_name(gnss.aid.why));
        return;
    }
    if (!send_position && !send_time)
    {
        gnss_aid_nothing(&gnss.aid);
        printf("GNSS aiding %s: nothing to send (no position recorded, the time not known)\r\n",
               gnss_aid_why_name(gnss.aid.why));
        return;
    }
    // WIRE: the position first, then the time: both well within the second,
    // the time naming the edge just passed (flag last).
    send_position = send_position &&
                    gnss_aid_encode_position(&gnss.aid.stored, position_frame) != 0U &&
                    uart2_tx_write(position_frame, GNSS_AID_POS_FRAME_LENGTH);
    send_time = send_time &&
                gnss_aid_encode_time(clock->utc_seconds, accuracy_ns, leap,
                                     GNSS_TIME_MARK_EPOCH_EDGE_FALLING != 0, time_frame) != 0U &&
                uart2_tx_write(time_frame, GNSS_AID_TIME_FRAME_LENGTH);
    if (!send_position && !send_time)
    {
        return; // the TX ring full: the next epoch
    }
    gnss_aid_sent(&gnss.aid, send_position, send_time, clock->utc_seconds, accuracy_ns, leap, fix,
                  now_ms);
    printf("GNSS aiding %s: sent %s%s%s%s\r\n", gnss_aid_why_name(gnss.aid.why),
           send_position ? "the position" : "", send_position && send_time ? " and " : "",
           send_time ? "the time" : "",
           !send_time && gnss.aid.why != GNSS_AID_WHY_COMMAND ? "; the time follows once known"
                                                              : "");
    if (!send_time && gnss.aid.why != GNSS_AID_WHY_COMMAND)
    {
        gnss_aid_wait_for_time(&gnss.aid, now_ms);
    }
}


GnssSetupResult gnss_aid_command(GnssAidCommand command, uint32_t now_ms)
{
    switch (command)
    {
        case GNSS_AID_SEND:
            if (gnss.setup.busy)
            {
                return GNSS_SETUP_BUSY;
            }
            if (!gnss_is_present(now_ms) || gnss.detection.state != GNSS_DETECTION_CONFIRMED)
            {
                return GNSS_SETUP_NO_RECEIVER;
            }
            gnss_aid_request(&gnss.aid, GNSS_AID_WHY_COMMAND, now_ms);
            printf("GNSS aiding: at the next epoch%s\r\n",
                   gnss_has_fix(now_ms) ? " (the receiver has a fix: sent all the same)" : "");
            break;
        case GNSS_AID_ON:
        case GNSS_AID_OFF:
            if (gnss.aid.automatic != (command == GNSS_AID_ON))
            {
                gnss_aid_set_automatic(&gnss.aid, command == GNSS_AID_ON);
                record_changed(); // FLASH: only on a change
            }
            printf("GNSS aiding at start and after a reset: %s\r\n",
                   command == GNSS_AID_ON ? "ON" : "OFF");
            break;
        case GNSS_AID_FORGET:
            if (gnss_aid_forget(&gnss.aid))
            {
                record_changed();
                printf("GNSS position forgotten: recorded again at the next good fix\r\n");
            }
            else
            {
                printf("GNSS position: none recorded\r\n");
            }
            break;
        default: return GNSS_SETUP_UNSUPPORTED;
    }
    return GNSS_SETUP_OK;
}


// MON-VER's module name, or, without one, what setup takes the receiver for.
static void print_receiver_name(void)
{
    const UbxMonVer *identity = &gnss.detection.identity;

    if (identity->module_name[0] != '\0')
    {
        printf("%s", identity->module_name);
        return;
    }
    printf("(no MOD=, %s)",
           gnss_setup_family(NULL, identity->firmware_version) == GNSS_FAMILY_M9
               ? "M9 by firmware"
               : "not recognised");
}


GnssSetupResult gnss_setup_command(GnssSetupOperation operation, uint32_t now_ms)
{
    if (gnss.setup.busy || gnss_assist_busy(&gnss.assist))
    {
        return GNSS_SETUP_BUSY;
    }
    if (!gnss_is_present(now_ms) || gnss.detection.state != GNSS_DETECTION_CONFIRMED)
    {
        return GNSS_SETUP_NO_RECEIVER;
    }
    {
        const UbxMonVer *identity = &gnss.detection.identity;
        GnssSetupResult result = gnss_setup_start(&gnss.setup, operation, identity->module_name,
                                                  identity->firmware_version, now_ms);

        if (result == GNSS_SETUP_UNSUPPORTED)
        {
            printf("GNSS: receiver not supported for setup (%s%s, FW %s)\r\n",
                   identity->module_name[0] != '\0' ? identity->module_name : "no MOD=",
                   identity->module_name[0] != '\0' ? "" : " in MON-VER",
                   identity->firmware_version);
        }
        return result;
    }
}


GnssSetupResult gnss_orb_command(uint32_t now_ms)
{
    if (!gnss_is_present(now_ms) || gnss.detection.state != GNSS_DETECTION_CONFIRMED)
    {
        return GNSS_SETUP_NO_RECEIVER;
    }
    gnss_assist_orb_command(&gnss.assist, now_ms);
    printf("GNSS orbits: NAV-ORB polled\r\n");
    return GNSS_SETUP_OK;
}


GnssSetupResult gnss_reset_command(GnssResetKind kind, uint32_t now_ms)
{
    uint8_t frame[GNSS_RESET_FRAME_LENGTH];

    if (kind >= GNSS_RESET_KIND_COUNT)
    {
        return GNSS_SETUP_UNSUPPORTED;
    }
    if (gnss.setup.busy)
    {
        return GNSS_SETUP_BUSY; // its answers would stop with the receiver
    }
    if (!gnss_is_present(now_ms) || gnss.detection.state != GNSS_DETECTION_CONFIRMED)
    {
        return GNSS_SETUP_NO_RECEIVER;
    }
    if (gnss_reset_encode(kind, frame) == 0U || !uart2_tx_write(frame, GNSS_RESET_FRAME_LENGTH))
    {
        return GNSS_SETUP_BUSY;
    }
    gnss_reset_sent(&gnss.reset, kind, now_ms);
    printf("GNSS reset %s: sent (CFG-RST, GNSS only); the fix is watched\r\n",
           gnss_reset_kind_name(kind));
    if (gnss.aid.automatic)
    {
        gnss_aid_request(&gnss.aid, GNSS_AID_WHY_RESET, now_ms);
    }
    return GNSS_SETUP_OK;
}


bool gnss_setup_done(GnssSetupResult *result)
{
    return gnss_setup_collect(&gnss.setup, result);
}


void gnss_setup_report(void)
{
    gnss_setup_print(&gnss.setup);
}


const GnssState *gnss_state(void)
{
    return &gnss;
}


void gnss_parser_stats(UbxParserStats *destination)
{
    if (destination != NULL)
    {
        *destination = parser.stats;
    }
}


bool gnss_is_present(uint32_t now_ms)
{
    return gnss.frame_seen &&
           !time_ms_has_elapsed(now_ms, gnss.last_frame_ms, GNSS_LINK_SILENCE_MS);
}


const GnssEpoch *gnss_fresh_epoch(uint32_t now_ms)
{
    const GnssEpoch *epoch = gnss_epoch_latest(&gnss.epochs);

    if (epoch == NULL || time_ms_has_elapsed(now_ms, epoch->completed_ms, GNSS_EPOCH_MAX_AGE_MS))
    {
        return NULL;
    }
    return epoch;
}


bool gnss_has_fix(uint32_t now_ms)
{
    const GnssEpoch *epoch = gnss_fresh_epoch(now_ms);
    return epoch != NULL && epoch->fix_ok;
}


bool gnss_utc_at_pps(uint32_t pps_sequence, uint32_t now_ms, uint32_t *utc_seconds,
                     bool *leap_second)
{
    const GnssEpoch *epoch = gnss_fresh_epoch(now_ms);
    uint32_t edges_since_label;
    UtcLeap leap;
    bool leap_known;

    if (epoch == NULL || !epoch->time_valid || !epoch->pps_associated || utc_seconds == NULL)
    {
        return false;
    }
    edges_since_label = pps_sequence - epoch->pps_sequence; // wraps safely
    if (edges_since_label >= GNSS_EPOCH_FAIL_S)
    {
        return false;
    }
    leap_known = gnss_leap_event(now_ms, &leap);
    *utc_seconds = utc_advance(epoch->utc_seconds, epoch->leap_second, edges_since_label,
                               leap_known ? &leap : NULL, leap_second);
    return true;
}


bool gnss_leap_event(uint32_t now_ms, UtcLeap *leap)
{
    if (!gnss.has_leap_seconds || !gnss.has_leap_event ||
        time_ms_has_elapsed(now_ms, gnss.leap_seconds_received_ms, GNSS_TIMELS_MAX_AGE_MS))
    {
        return false;
    }
    if (leap != NULL)
    {
        *leap = gnss.leap_event;
    }
    return true;
}


bool gnss_leap_pending(uint32_t now_ms, int8_t *change, int32_t *seconds_to_event)
{
    const UbxNavTimels *leap = &gnss.leap_seconds;

    if (!gnss.has_leap_seconds ||
        time_ms_has_elapsed(now_ms, gnss.leap_seconds_received_ms, GNSS_TIMELS_MAX_AGE_MS) ||
        (leap->validity_flags & UBX_TIMELS_VALID_TIME_TO_EVENT) == 0U ||
        leap->leap_second_change == 0 || leap->time_to_event_s < 0)
    {
        return false;
    }
    if (change != NULL)
    {
        *change = leap->leap_second_change;
    }
    if (seconds_to_event != NULL)
    {
        // Count down from the time the message was received.
        uint32_t elapsed_s = time_ms_elapsed(now_ms, gnss.leap_seconds_received_ms) / 1000U;
        *seconds_to_event = leap->time_to_event_s - (int32_t)elapsed_s;
    }
    return true;
}


bool gnss_leap_seconds(uint32_t now_ms, int8_t *gps_minus_utc_s)
{
    if (!gnss.has_leap_seconds ||
        time_ms_has_elapsed(now_ms, gnss.leap_seconds_received_ms, GNSS_TIMELS_MAX_AGE_MS) ||
        (gnss.leap_seconds.validity_flags & UBX_TIMELS_VALID_CURRENT_LS) == 0U)
    {
        return false;
    }
    if (gps_minus_utc_s != NULL)
    {
        *gps_minus_utc_s = gnss.leap_seconds.current_leap_seconds;
    }
    return true;
}


bool gnss_mark_offset(uint32_t now_ms, int32_t *offset_ns, uint32_t *accuracy_ns)
{
    int32_t offset;

    if (!gnss.has_time_mark ||
        time_ms_has_elapsed(now_ms, gnss.time_mark_received_ms, GNSS_TIME_MARK_MAX_AGE_MS) ||
        !epoch_edge_offset(&gnss.time_mark, &offset) || !within_mark_window(offset))
    {
        return false;
    }
    if (offset_ns != NULL)
    {
        *offset_ns = offset;
    }
    if (accuracy_ns != NULL)
    {
        *accuracy_ns = gnss.time_mark.accuracy_ns;
    }
    return true;
}


bool gnss_time_pulse(uint32_t pps_sequence, const UbxTimTp **time_pulse)
{
    const GnssTimePulse *pulse = &gnss.time_pulse;

    if (!gnss.has_time_pulse || !pulse->associated || pulse->pps_sequence != pps_sequence ||
        (pulse->message.flags & UBX_TP_FLAGS_QERR_INVALID) != 0U)
    {
        return false;
    }
    if (time_pulse != NULL)
    {
        *time_pulse = &pulse->message;
    }
    return true;
}


// ---- Diagnostics ---------------------------------------------------------
static const char *fix_type_name(uint8_t fix_type)
{
    switch (fix_type)
    {
        case UBX_FIX_NONE: return "NO_FIX";
        case UBX_FIX_DR_ONLY: return "DR";
        case UBX_FIX_2D: return "2D";
        case UBX_FIX_3D: return "3D";
        case UBX_FIX_GNSS_DR: return "GNSS+DR";
        case UBX_FIX_TIME_ONLY: return "TIME_ONLY";
        default: return "?";
    }
}


static void print_epoch(const GnssEpoch *epoch, uint32_t now_ms)
{
    const UbxNavTimeutc *utc = &epoch->time_utc;

    printf("Epoch ToW %lu, %lums ago%s\r\n", (unsigned long)epoch->time_of_week_ms,
           (unsigned long)time_ms_elapsed(now_ms, epoch->completed_ms),
           epoch->ended ? ", ended" : "");
    printf("UTC: %04u-%02u-%02uT%02u:%02u:%02uZ %+ldns acc %luns%s\r\n", utc->year, utc->month,
           utc->day, utc->hour, utc->minute, utc->second, (long)utc->fractional_second_ns,
           (unsigned long)utc->time_accuracy_ns, epoch->leap_second ? " LEAP" : "");
    printf("Fix: %s ok %u, time valid %u, PPS %s (seq %lu)\r\n",
           fix_type_name(epoch->status.fix_type), epoch->fix_ok, epoch->time_valid,
           epoch->pps_associated ? "labelled" : "unlabelled", (unsigned long)epoch->pps_sequence);
    if (epoch->has_clock)
    {
        printf("Clock: bias %ldns drift %ldns/s acc %luns fAcc %lups/s\r\n",
               (long)epoch->clock.clock_bias_ns, (long)epoch->clock.clock_drift_ns_per_s,
               (unsigned long)epoch->clock.time_accuracy_ns,
               (unsigned long)epoch->clock.frequency_accuracy_ps_per_s);
    }
    if (epoch->has_position)
    {
        printf("Position: lat %ld lon %ld (1e-7 deg) MSL %ldmm hAcc %lumm\r\n",
               (long)epoch->position.latitude_e7, (long)epoch->position.longitude_e7,
               (long)epoch->position.height_msl_mm,
               (unsigned long)epoch->position.horizontal_accuracy_mm);
    }
}


// Messages the receiver sends that the clock does not use: candidates to
// disable on the receiver.
static void print_unexpected(const UbxParserStats *stats)
{
    uint16_t index;

    if (stats->unexpected_frames == 0U)
    {
        return;
    }
    printf("Unused messages (%lu):", (unsigned long)stats->unexpected_frames);
    for (index = 0; index < UBX_PARSER_UNEXPECTED_KINDS; index++)
    {
        const UbxUnexpectedMessage *entry = &stats->unexpected[index];
        if (entry->count != 0U)
        {
            printf(" %02X-%02X len %u x%lu", entry->class_id, entry->message_id, entry->length,
                   (unsigned long)entry->count);
        }
    }
    if (stats->unexpected_other != 0U)
    {
        printf(" others x%lu", (unsigned long)stats->unexpected_other);
    }
    printf("\r\n");
}


static const char *rf_antenna_name(uint8_t status)
{
    static const char *const names[] = {"INIT", "DONTKNOW", "OK", "SHORT", "OPEN"};
    return status < sizeof(names) / sizeof(names[0]) ? names[status] : "?";
}


static const char *rf_power_name(uint8_t power)
{
    static const char *const names[] = {"OFF", "ON", "DONTKNOW"};
    return power < sizeof(names) / sizeof(names[0]) ? names[power] : "?";
}


static const char *rf_jamming_name(uint8_t jamming)
{
    static const char *const names[] = {"unknown", "OK", "WARNING", "CRITICAL"};
    return names[jamming & UBX_RF_JAMMING_MASK];
}


// MON-RF, a line per band. AGC as a percentage of the full gain, to 0.1 %.
static void print_rf(uint32_t now_ms)
{
    uint8_t index;

    if (!gnss.has_rf)
    {
        return;
    }
    for (index = 0; index < gnss.rf.block_count && index < UBX_MON_RF_MAX_BLOCKS; index++)
    {
        const UbxMonRfBlock *block = &gnss.rf.blocks[index];
        uint32_t agc_permille = ((uint32_t)block->agc_count * 1000UL + UBX_RF_AGC_FULL_SCALE / 2U) /
                                UBX_RF_AGC_FULL_SCALE;

        printf(
            "RF %s: antenna %s, power %s, noise %u, AGC %lu.%lu%%, CW %u, jamming %s, %lus ago\r\n",
            block->block_id == 0U ? "L1" : "L2/L5", rf_antenna_name(block->antenna_status),
            rf_power_name(block->antenna_power), block->noise_per_ms,
            (unsigned long)(agc_permille / 10UL), (unsigned long)(agc_permille % 10UL),
            block->cw_suppression, rf_jamming_name(block->jamming),
            (unsigned long)(time_ms_elapsed(now_ms, gnss.rf_received_ms) / 1000UL));
    }
}


// Degrees from 1e-7 degrees, to 7 places.
static void print_degrees(int32_t e7)
{
    uint32_t magnitude = e7 < 0 ? (uint32_t)(-(e7 + 1)) + 1U : (uint32_t)e7;

    printf("%s%lu.%07lu", e7 < 0 ? "-" : "", (unsigned long)(magnitude / 10000000UL),
           (unsigned long)(magnitude % 10000000UL));
}


// The receiver, its fix and time, where it is, and leap seconds.
static void print_brief(uint32_t now_ms)
{
    const GnssEpoch *epoch = gnss_epoch_latest(&gnss.epochs);
    UtcLeap leap;
    int8_t gps_minus_utc;

    printf("GNSS: ");
    if (!gnss_is_present(now_ms))
    {
        printf("SILENT\r\n");
        return;
    }
    if (gnss.detection.state == GNSS_DETECTION_CONFIRMED)
    {
        print_receiver_name();
        printf(" (FW %s, PROTVER %s)", gnss.detection.identity.firmware_version,
               gnss.detection.identity.protocol_version);
    }
    else
    {
        printf("unidentified, %lu baud", (unsigned long)gnss.baud);
    }
    if (epoch == NULL)
    {
        printf(", no solution\r\n");
        return;
    }
    printf(", %s%s, time %s, tAcc %lu ns", fix_type_name(epoch->status.fix_type),
           epoch->fix_ok ? " OK" : "", epoch->time_valid ? "VALID" : "INVALID",
           (unsigned long)epoch->time_utc.time_accuracy_ns);
    if (time_ms_elapsed(now_ms, epoch->completed_ms) > 3000UL)
    {
        printf(", %lu s old",
               (unsigned long)(time_ms_elapsed(now_ms, epoch->completed_ms) / 1000UL));
    }
    printf("\r\n");
    if (epoch->has_position)
    {
        printf("  Position: ");
        print_degrees(epoch->position.latitude_e7);
        printf(", ");
        print_degrees(epoch->position.longitude_e7);
        printf(", %ld m MSL, hAcc %lu m\r\n", (long)(epoch->position.height_msl_mm / 1000L),
               (unsigned long)((epoch->position.horizontal_accuracy_mm + 500UL) / 1000UL));
    }
    if (gnss_leap_seconds(now_ms, &gps_minus_utc))
    {
        printf("  Leap: GPS-UTC %d s", gps_minus_utc);
        if (gnss_leap_event(now_ms, &leap) && leap.change != 0)
        {
            printf(", %+d before ", leap.change);
            utc_print(leap.event_utc);
        }
        printf("\r\n");
    }
}


void gnss_print(uint32_t now_ms, bool verbose)
{
    const GnssEpoch *epoch = gnss_epoch_latest(&gnss.epochs);
    UbxParserStats stats = parser.stats;
    int8_t change;
    int32_t seconds_to_event;

    print_brief(now_ms);
    if (!verbose)
    {
        return;
    }
    printf("Link: %s at %lu baud, %lu recoveries\r\n",
           gnss_is_present(now_ms) ? "present" : "silent", (unsigned long)gnss.baud,
           (unsigned long)gnss.link_recoveries);
    gnss_watch_print(&gnss.watch, now_ms);
    gnss_reset_print(&gnss.reset, now_ms);
    gnss_aid_print(&gnss.aid, now_ms);
    gnss_assist_print(&gnss.assist, now_ms);
    print_rf(now_ms);
    if (gnss.detection.state == GNSS_DETECTION_CONFIRMED)
    {
        printf("Receiver: ");
        print_receiver_name();
        printf(", FW %s, PROTVER %s\r\n", gnss.detection.identity.firmware_version,
               gnss.detection.identity.protocol_version);
    }
    if (epoch != NULL)
    {
        print_epoch(epoch, now_ms);
    }
    else
    {
        printf("No epoch yet\r\n");
    }
    if (gnss.has_leap_seconds)
    {
        printf("Leap seconds: GPS-UTC %d", gnss.leap_seconds.current_leap_seconds);
        if (gnss_leap_pending(now_ms, &change, &seconds_to_event))
        {
            printf(", %+d in %lds", change, (long)seconds_to_event);
        }
        printf("\r\n");
    }
    if (gnss.has_time_pulse)
    {
        printf("Time pulse: next ToW %lu, qErr %ldps%s, for edge %lu%s; %lu unassociated\r\n",
               (unsigned long)gnss.time_pulse.message.time_of_week_ms,
               (long)gnss.time_pulse.message.quantisation_error_ps,
               (gnss.time_pulse.message.flags & UBX_TP_FLAGS_QERR_INVALID) ? " (invalid)" : "",
               (unsigned long)gnss.time_pulse.pps_sequence,
               gnss.time_pulse.associated ? "" : " (unassociated)",
               (unsigned long)gnss.time_pulses_unassociated);
    }
    if (gnss.has_time_mark)
    {
        const UbxTimTm2 *mark = &gnss.time_mark;
        int32_t epoch_offset_ns;
        uint32_t accuracy_ns;

        // ToW printed as seconds: whole ms / 1000, then ms and ns as 9 digits.
        printf("Time mark: rise ToW %lu.%03lu%06lus%s, fall ToW %lu.%03lu%06lus%s, acc %luns, "
               "%lums ago\r\n",
               (unsigned long)(mark->rising_time_of_week_ms / 1000U),
               (unsigned long)(mark->rising_time_of_week_ms % 1000U),
               (unsigned long)mark->rising_sub_ms_ns,
               (mark->flags & UBX_TM2_NEW_RISING_EDGE) ? " new" : "",
               (unsigned long)(mark->falling_time_of_week_ms / 1000U),
               (unsigned long)(mark->falling_time_of_week_ms % 1000U),
               (unsigned long)mark->falling_sub_ms_ns,
               (mark->flags & UBX_TM2_NEW_FALLING_EDGE) ? " new" : "",
               (unsigned long)mark->accuracy_ns,
               (unsigned long)time_ms_elapsed(now_ms, gnss.time_mark_received_ms));
        if (gnss_mark_offset(now_ms, &epoch_offset_ns, &accuracy_ns))
        {
            printf("Epoch edge per receiver: %+ldns from the second (acc %luns)\r\n",
                   (long)epoch_offset_ns, (unsigned long)accuracy_ns);
        }
        printf("Time marks outside the epoch window: %lu\r\n",
               (unsigned long)gnss.time_marks_out_of_window);
    }
    printf("Epochs: %lu published, %lu abandoned, %lu unlabelled, %lu invalid\r\n",
           (unsigned long)gnss.epochs.stats.published, (unsigned long)gnss.epochs.stats.abandoned,
           (unsigned long)gnss.epochs.stats.unassociated,
           (unsigned long)gnss.epochs.stats.invalid_time);
    printf("UBX: %lu valid, %lu cksum err, %lu false sync, %lu timeouts, %lu discont., "
           "%lu non-UBX bytes\r\n",
           (unsigned long)stats.valid_frames, (unsigned long)stats.checksum_errors,
           (unsigned long)stats.false_syncs, (unsigned long)stats.timeouts,
           (unsigned long)stats.discontinuities, (unsigned long)stats.non_ubx_bytes);
    if (stats.false_syncs != 0U)
    {
        printf("Last false sync: class 0x%02X id 0x%02X length %u\r\n", stats.last_false_sync_class,
               stats.last_false_sync_id, stats.last_false_sync_length);
    }
    print_unexpected(&stats);
}


void gnss_print_edge(uint32_t pps_sequence, uint32_t now_ms)
{
    const GnssEpoch *epoch = gnss_fresh_epoch(now_ms);
    const UbxTimTp *pulse;
    uint32_t utc;
    bool leap_second;
    int8_t leap;
    int32_t mark_offset_ns;
    uint32_t mark_accuracy_ns;
    TextLine line;

    // Every epoch: built with the fast formatter, not printf (see text.h).
    text_start(&line);
    text_str(&line, "      GNSS:");
    if (!gnss_is_present(now_ms))
    {
        text_str(&line, " silent\r\n");
        text_send(&line);
        return;
    }
    if (gnss_utc_at_pps(pps_sequence, now_ms, &utc, &leap_second))
    {
        text_str(&line, " UTC ");
        text_u32(&line, utc, 0, ' ');
        text_str(&line, leap_second ? " (23:59:60)" : "");
    }
    else
    {
        text_str(&line, " UTC ?");
    }
    if (epoch != NULL)
    {
        text_str(&line, " fix ");
        text_str(&line, fix_type_name(epoch->status.fix_type));
        text_str(&line, epoch->fix_ok ? "" : " (not ok)");
        text_str(&line, " tAcc ");
        text_u32(&line, epoch->time_utc.time_accuracy_ns, 0, ' ');
        text_str(&line, "ns");
    }
    if (gnss_leap_seconds(now_ms, &leap))
    {
        text_str(&line, " LS ");
        text_i32(&line, leap, 0, false);
    }
    if (gnss_time_pulse(pps_sequence, &pulse))
    {
        text_str(&line, " qErr ");
        text_i32(&line, pulse->quantisation_error_ps, 0, false);
        text_str(&line, "ps");
    }
    if (gnss_mark_offset(now_ms, &mark_offset_ns, &mark_accuracy_ns))
    {
        text_str(&line, " TM2 ");
        text_i32(&line, mark_offset_ns, 0, true);
        text_str(&line, "ns");
    }
    text_str(&line, "\r\n");
    text_send(&line);
}

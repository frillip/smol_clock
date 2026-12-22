#include "gnss_session.h"
#include "../platform/time_ms.h"
#include "../platform/utc.h"
#include <stddef.h>
#include <stdio.h>
#include "../platform/format.h" // our printf (format.h: the library's is slow)
#include <string.h>

// WIRE: MGA message IDs (UBX-21022436 3.13) and the payload's first byte,
// its type: 1 an ephemeris, else a parameter set (UTC 5, iono 6, time
// offset 3; GLONASS time offset 3).
#define MGA_ID_GPS            0x00U
#define MGA_ID_GALILEO        0x02U
#define MGA_ID_BEIDOU         0x03U
#define MGA_ID_QZSS           0x05U
#define MGA_ID_GLONASS        0x06U
#define MGA_TYPE_EPHEMERIS    0x01U
#define MGA_ACK_PAYLOAD_START 4U // MGA-ACK-DATA0: msgPayloadStart, 4 bytes at offset 4
#define MGA_INI_TYPE_POS_LLH  0x01U

void gnss_session_init(GnssSession *session)
{
    memset(session, 0, sizeof(*session));
}


uint8_t gnss_session_check_frame(const uint8_t *frame, uint16_t length, GnssSessionKind *kind)
{
    uint8_t a = 0;
    uint8_t b = 0;
    uint16_t index;
    uint16_t declared;

    if (length < UBX_FRAME_OVERHEAD || length > SML_ASSIST_FRAME_MAX)
    {
        return length > SML_ASSIST_FRAME_MAX ? SML_ERROR_ARGUMENT : SML_ERROR_LENGTH;
    }
    declared = (uint16_t)(frame[4] | (uint16_t)frame[5] << 8);
    if (declared != length - UBX_FRAME_OVERHEAD)
    {
        return SML_ERROR_LENGTH;
    }
    if (frame[0] != UBX_SYNC_CHAR_1 || frame[1] != UBX_SYNC_CHAR_2)
    {
        return SML_ERROR_ARGUMENT;
    }
    for (index = 2; index < length - 2U; index++)
    {
        a = (uint8_t)(a + frame[index]);
        b = (uint8_t)(b + a);
    }
    if (a != frame[length - 2U] || b != frame[length - 1U])
    {
        return SML_ERROR_CRC;
    }
    if (frame[2] != UBX_CLASS_MGA || declared == 0U)
    {
        return SML_ERROR_ARGUMENT;
    }
    switch (frame[3])
    {
        case MGA_ID_GPS: *kind = GNSS_SESSION_GPS; break;
        case MGA_ID_GALILEO: *kind = GNSS_SESSION_GALILEO; break;
        case MGA_ID_BEIDOU: *kind = GNSS_SESSION_BEIDOU; break;
        case MGA_ID_QZSS: *kind = GNSS_SESSION_QZSS; break;
        case MGA_ID_GLONASS: *kind = GNSS_SESSION_GLONASS; break;
        default: return SML_ERROR_ARGUMENT; // INI, ACK, DBD and the rest: never
    }
    if (frame[UBX_HEADER_LENGTH] != MGA_TYPE_EPHEMERIS)
    {
        *kind = GNSS_SESSION_PARAMETERS;
    }
    return SML_ERROR_NONE;
}


// The answer, now. keep: it moved the session on (a frame finished or
// skipped), so a retransmission gets it again; a refusal that moved nothing
// is worked out afresh each time.
static void answer(GnssSession *session, uint16_t token, uint16_t sequence, uint8_t status,
                   uint8_t detail, uint8_t info_code, bool begin, bool keep)
{
    SML_CMD_ASSIST_RESPONSE_PAYLOAD *response = &session->response;

    memset(response, 0, sizeof(*response));
    response->status = status;
    response->detail = detail;
    response->token = token;
    response->sequence = sequence;
    response->info_code = info_code;
    if (begin)
    {
        response->time_aid = session->time_aid;
        response->position_aid = session->position_aid;
    }
    response->accepted = session->accepted;
    response->refused = session->refused;
    response->unanswered = session->unanswered;
    response->skipped = session->skipped;
    session->response_ready = true;
    if (keep)
    {
        session->last = *response;
        session->have_last = true;
    }
}


static void close_session(GnssSession *session, uint32_t now_ms)
{
    if (!session->open)
    {
        return;
    }
    session->open = false;
    session->closed = true;
    session->have_previous = true;
    session->previous_accepted = session->accepted;
    session->previous_refused = session->refused;
    session->previous_unanswered = session->unanswered;
    session->previous_skipped = session->skipped;
    session->previous_ms = time_ms_elapsed(now_ms, session->opened_ms);
    session->previous_closed_ms = now_ms;
}


// The frame's answer is in (or overdue): counted by kind, answered.
static void finish_frame(GnssSession *session, uint8_t status, uint8_t detail, uint8_t info_code,
                         uint32_t now_ms)
{
    GnssSessionKind kind = GNSS_SESSION_PARAMETERS;
    bool begin = (session->flags & SML_ASSIST_BEGIN) != 0U;

    (void)gnss_session_check_frame(session->frame, session->frame_length, &kind);
    if (status == SML_RESULT_ACK)
    {
        session->accepted++;
        session->kinds[kind]++;
        session->frames_accepted++;
    }
    else if (detail == SML_ERROR_REFUSED)
    {
        session->refused++;
    }
    else
    {
        session->unanswered++;
    }
    session->step = GNSS_SESSION_IDLE;
    session->activity_ms = now_ms;
    answer(session, session->token, session->sequence, status, detail, info_code, begin, true);
    if ((session->flags & SML_ASSIST_END) != 0U)
    {
        close_session(session, now_ms);
    }
}


void gnss_session_frame(GnssSession *session, const uint8_t *payload, uint16_t payload_length,
                        const GnssSessionContext *context, uint32_t now_ms)
{
    SML_CMD_ASSIST_HEADER header;
    const uint8_t *frame = payload + SML_CMD_ASSIST_HEADER_BYTES;
    uint16_t frame_length;
    GnssSessionKind kind;
    bool begin;
    uint8_t error;

    if (payload_length < SML_CMD_ASSIST_HEADER_BYTES)
    {
        return; // no header, no token to answer with
    }
    // WIRE: big-endian, as every SML field (sml.c).
    header.flags = (uint16_t)((uint16_t)payload[0] << 8 | payload[1]);
    header.token = (uint16_t)((uint16_t)payload[2] << 8 | payload[3]);
    header.sequence = (uint16_t)((uint16_t)payload[4] << 8 | payload[5]);
    header.reserved = (uint16_t)((uint16_t)payload[6] << 8 | payload[7]);
    header.valid_until = (uint32_t)payload[8] << 24 | (uint32_t)payload[9] << 16 |
                         (uint32_t)payload[10] << 8 | payload[11];
    frame_length = (uint16_t)(payload_length - SML_CMD_ASSIST_HEADER_BYTES);
    begin = (header.flags & SML_ASSIST_BEGIN) != 0U;
    session->frames++;

    // A retransmission of the last answered: the same answer, nothing written.
    if (session->have_last && header.token == session->last.token &&
        header.sequence == session->last.sequence)
    {
        session->response = session->last;
        session->response_ready = true;
        return;
    }
    // One in hand already, this one or another: the ESP waits for its answer.
    if (session->step != GNSS_SESSION_IDLE)
    {
        if (!(session->open && header.token == session->token &&
              header.sequence == session->sequence))
        {
            answer(session, header.token, header.sequence, SML_RESULT_NACK, SML_ERROR_BUSY, 0U,
                   false, false);
        }
        return;
    }
    // 1, 2: length and the frame itself.
    if ((header.flags & (uint16_t) ~(SML_ASSIST_BEGIN | SML_ASSIST_END)) != 0U ||
        header.reserved != 0U)
    {
        error = SML_ERROR_ARGUMENT;
    }
    else
    {
        error = gnss_session_check_frame(frame, frame_length, &kind);
    }
    // 3: the session.
    if (error == SML_ERROR_NONE)
    {
        if (begin)
        {
            if (session->open && header.token != session->token)
            {
                error = SML_ERROR_BUSY;
            }
            else if (header.sequence != 0U)
            {
                error = SML_ERROR_ARGUMENT;
            }
        }
        else if (!session->open || header.token != session->token ||
                 header.sequence != session->next_sequence)
        {
            error = SML_ERROR_STATE;
        }
    }
    // 4: the receiver.
    if (error == SML_ERROR_NONE)
    {
        if (!context->identified || context->fix || !context->ack_aiding)
        {
            error = SML_ERROR_STATE;
        }
        else if (context->busy)
        {
            error = SML_ERROR_BUSY;
        }
    }
    if (error == SML_ERROR_NONE && begin)
    {
        // A new session: counts from nothing.
        uint32_t sessions = session->sessions + 1U;

        session->open = true;
        session->token = header.token;
        session->opened_ms = now_ms;
        session->accepted = 0;
        session->refused = 0;
        session->unanswered = 0;
        session->skipped = 0;
        memset(session->kinds, 0, sizeof(session->kinds));
        session->time_aid = SML_AID_NOT_SENT;
        session->position_aid = SML_AID_NOT_SENT;
        session->have_last = false;
        session->sessions = sessions;
    }
    // 5, 6: the time and the window. Counted as skipped within a session.
    if (error == SML_ERROR_NONE)
    {
        if (!context->time_trusted)
        {
            error = SML_ERROR_TIME;
        }
        else if ((uint64_t)context->utc_seconds + GNSS_SESSION_EXPIRY_MARGIN >= header.valid_until)
        {
            error = SML_ERROR_EXPIRED;
        }
        if (error != SML_ERROR_NONE)
        {
            session->skipped++;
            session->next_sequence = (uint16_t)(header.sequence + 1U);
            session->activity_ms = now_ms;
            answer(session, header.token, header.sequence, SML_RESULT_NACK, error, 0U, begin, true);
            if ((header.flags & SML_ASSIST_END) != 0U)
            {
                close_session(session, now_ms);
            }
            return;
        }
    }
    if (error != SML_ERROR_NONE)
    {
        answer(session, header.token, header.sequence, SML_RESULT_NACK, error, 0U, false, false);
        return;
    }
    // Writable: held until written.
    memcpy(session->frame, frame, frame_length);
    session->frame_length = frame_length;
    session->sequence = header.sequence;
    session->flags = header.flags;
    session->next_sequence = (uint16_t)(header.sequence + 1U);
    session->activity_ms = now_ms;
    session->step = begin && !context->time_aided ? GNSS_SESSION_NEEDS_AID : GNSS_SESSION_TO_WRITE;
}


void gnss_session_aided(GnssSession *session, uint8_t time_aid, uint8_t position_aid)
{
    session->time_aid = time_aid;
    session->position_aid = position_aid;
    if (session->step == GNSS_SESSION_NEEDS_AID || session->step == GNSS_SESSION_AIDING)
    {
        session->step = GNSS_SESSION_TO_WRITE; // S-4: whatever the answers
    }
}


const uint8_t *gnss_session_frame_due(const GnssSession *session, uint16_t *length)
{
    if (session->step != GNSS_SESSION_TO_WRITE)
    {
        return NULL;
    }
    *length = session->frame_length;
    return session->frame;
}


void gnss_session_written(GnssSession *session, uint32_t now_ms)
{
    session->step = GNSS_SESSION_AWAITING;
    session->sent_ms = now_ms;
}


bool gnss_session_ack(GnssSession *session, const uint8_t *payload, uint16_t length,
                      uint32_t now_ms)
{
    // WIRE: MGA-ACK-DATA0: type U1 (1 used, 0 not), version U1, infoCode U1,
    // msgId U1, msgPayloadStart U1[4].
    if (length != UBX_MGA_ACK_LENGTH)
    {
        return false;
    }
    if (session->step == GNSS_SESSION_AWAITING && payload[3] == session->frame[3] &&
        memcmp(payload + MGA_ACK_PAYLOAD_START, session->frame + UBX_HEADER_LENGTH, 4U) == 0)
    {
        if (payload[0] == 1U)
        {
            finish_frame(session, SML_RESULT_ACK, SML_ERROR_NONE, 0U, now_ms);
        }
        else
        {
            finish_frame(session, SML_RESULT_NACK, SML_ERROR_REFUSED, payload[2], now_ms);
        }
        return true;
    }
    if (session->hint_awaiting && payload[3] == UBX_ID_MGA_INI &&
        payload[MGA_ACK_PAYLOAD_START] == MGA_INI_TYPE_POS_LLH)
    {
        session->hint_awaiting = false;
        session->hint_answer_ready = true;
        session->hint_status = payload[0] == 1U ? SML_RESULT_ACK : SML_RESULT_NACK;
        session->hint_detail = payload[0] == 1U ? SML_ERROR_NONE : SML_ERROR_REFUSED;
        printf("GNSS position hint (%s, +/-%lu km): %s\r\n",
               session->hint_source == SML_HINT_GEOIP ? "GeoIP" : "an earlier fix",
               (unsigned long)(session->hint_accuracy_m / 1000UL),
               payload[0] == 1U ? "accepted" : "refused");
        return true;
    }
    return false;
}


void gnss_session_service(GnssSession *session, bool fix, uint32_t now_ms)
{
    if (session->step == GNSS_SESSION_AWAITING &&
        time_ms_has_elapsed(now_ms, session->sent_ms, GNSS_SESSION_ACK_WAIT_MS))
    {
        finish_frame(session, SML_RESULT_NACK, SML_ERROR_NO_ANSWER, 0U, now_ms);
    }
    else if (session->step != GNSS_SESSION_IDLE && session->step != GNSS_SESSION_AWAITING &&
             time_ms_has_elapsed(now_ms, session->activity_ms, GNSS_SESSION_HOLD_MS))
    {
        // Never written: the receiver went, or its aid never finished.
        finish_frame(session, SML_RESULT_NACK, SML_ERROR_NO_ANSWER, 0U, now_ms);
    }
    if (session->open && session->step == GNSS_SESSION_IDLE &&
        (fix || time_ms_has_elapsed(now_ms, session->activity_ms, GNSS_SESSION_IDLE_MS)))
    {
        close_session(session, now_ms); // S-6: a fix, and it is left to itself
    }
    if (session->hint_awaiting &&
        time_ms_has_elapsed(now_ms, session->hint_sent_ms, GNSS_HINT_ACK_WAIT_MS))
    {
        session->hint_awaiting = false;
        session->hint_answer_ready = true;
        session->hint_status = SML_RESULT_NACK;
        session->hint_detail = SML_ERROR_NO_ANSWER;
        printf("GNSS position hint: no answer\r\n");
    }
}


bool gnss_session_take_response(GnssSession *session, SML_CMD_ASSIST_RESPONSE_PAYLOAD *response)
{
    if (!session->response_ready)
    {
        return false;
    }
    session->response_ready = false;
    *response = session->response;
    return true;
}


const char *gnss_session_kind_name(GnssSessionKind kind)
{
    static const char *const names[GNSS_SESSION_KINDS] = {"GPS",  "Galileo", "BeiDou",
                                                          "QZSS", "GLONASS", "parameters"};
    return kind < GNSS_SESSION_KINDS ? names[kind] : "?";
}


static void print_counts(uint16_t accepted, uint16_t refused, uint16_t unanswered, uint16_t skipped)
{
    printf("%u accepted, %u refused, %u unanswered, %u skipped", accepted, refused, unanswered,
           skipped);
}


bool gnss_session_take_closed(GnssSession *session, uint32_t now_ms)
{
    uint8_t kind;

    (void)now_ms;
    if (!session->closed)
    {
        return false;
    }
    session->closed = false;
    printf("GNSS assistance: ");
    print_counts(session->accepted, session->refused, session->unanswered, session->skipped);
    printf(" in %lu.%lu s (", (unsigned long)(session->previous_ms / 1000UL),
           (unsigned long)(session->previous_ms % 1000UL / 100UL));
    for (kind = 0; kind < GNSS_SESSION_KINDS; kind++)
    {
        printf("%s%s %u", kind != 0U ? ", " : "", gnss_session_kind_name((GnssSessionKind)kind),
               session->kinds[kind]);
    }
    printf(")\r\n");
    return true;
}


bool gnss_session_busy(const GnssSession *session)
{
    return session->open || session->step != GNSS_SESSION_IDLE;
}


void gnss_session_hint_sent(GnssSession *session, uint16_t token, uint8_t source,
                            uint32_t accuracy_m, uint32_t now_ms)
{
    session->hint_awaiting = true;
    session->hint_token = token;
    session->hint_source = source;
    session->hint_accuracy_m = accuracy_m;
    session->hint_sent_ms = now_ms;
    session->hints++;
}


bool gnss_session_take_hint_answer(GnssSession *session, uint16_t *token, uint8_t *status,
                                   uint8_t *detail)
{
    if (!session->hint_answer_ready)
    {
        return false;
    }
    session->hint_answer_ready = false;
    *token = session->hint_token;
    *status = session->hint_status;
    *detail = session->hint_detail;
    return true;
}


void gnss_session_print(const GnssSession *session, uint32_t now_ms)
{
    if (session->sessions == 0U && session->hints == 0U && session->frames == 0U)
    {
        return; // the ESP has sent nothing: nothing to say
    }
    printf("GNSS assistance: %lu sessions, %lu frames, %lu accepted, %lu hints",
           (unsigned long)session->sessions, (unsigned long)session->frames,
           (unsigned long)session->frames_accepted, (unsigned long)session->hints);
    if (session->open)
    {
        printf("; a session open, ");
        print_counts(session->accepted, session->refused, session->unanswered, session->skipped);
    }
    else if (session->have_previous)
    {
        printf("; the last ");
        utc_print_duration(time_ms_elapsed(now_ms, session->previous_closed_ms) / 1000UL);
        printf(" ago, ");
        print_counts(session->previous_accepted, session->previous_refused,
                     session->previous_unanswered, session->previous_skipped);
    }
    printf("\r\n");
}

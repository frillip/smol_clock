#include "assist_session.h"

#include <string.h>

#include "../pic/sml/sml_proto.h"
#include "lib/assist_plan.h"

_Static_assert(SML_CMD_ASSIST_HEADER_BYTES == 12U, "CMD-ASSIST's header");

void assist_session_start(AssistSession *session, const AssistStore *store, const uint16_t *order,
                          uint16_t count, uint16_t token, uint32_t now_ms)
{
    memset(session, 0, sizeof(*session));
    if (count > ASSIST_STORE_CAPACITY)
    {
        count = ASSIST_STORE_CAPACITY;
    }
    session->store = store;
    memcpy(session->order, order, count * sizeof(order[0]));
    session->count = count;
    session->token = token;
    session->started_ms = now_ms;
    session->state = ASSIST_SESSION_RUNNING;
}


static void finish(AssistSession *session, AssistSessionEnd end, uint16_t detail, uint32_t now_ms)
{
    session->state = ASSIST_SESSION_ENDED;
    session->end = end;
    session->end_detail = detail;
    session->ended_ms = now_ms;
    session->awaiting = false;
}


static const AssistItem *item_at(const AssistSession *session, uint16_t position)
{
    return session->store->items[session->order[position]];
}


// From position on, the first item still usable; count if none.
static uint16_t next_usable(const AssistSession *session, uint16_t position, uint32_t utc_now)
{
    while (position < session->count && !assist_item_usable(item_at(session, position), utc_now))
    {
        position++;
    }
    return position;
}


static void put16(uint8_t *at, uint16_t value)
{
    at[0] = (uint8_t)(value >> 8); // WIRE: SML is big-endian
    at[1] = (uint8_t)value;
}


static void put32(uint8_t *at, uint32_t value)
{
    put16(at, (uint16_t)(value >> 16));
    put16(at + 2, (uint16_t)value);
}


const uint8_t *assist_session_due(AssistSession *session, uint32_t utc_now, uint32_t now_ms,
                                  uint16_t *length)
{
    const AssistItem *item;
    uint16_t usable;
    uint16_t flags = 0;

    if (session->state != ASSIST_SESSION_RUNNING)
    {
        return NULL;
    }
    if (session->awaiting)
    {
        uint32_t wait = session->begun ? ASSIST_FRAME_WAIT_MS : ASSIST_BEGIN_WAIT_MS;

        if (!session->resend_now && now_ms - session->sent_ms < wait)
        {
            return NULL;
        }
        if (!session->resend_now)
        {
            if (session->resends == ASSIST_RESENDS)
            {
                finish(session, ASSIST_END_LINK, 0, now_ms);
                return NULL;
            }
            session->resends++;
        }
        session->resend_now = false;
        session->sent_ms = now_ms;
        session->messages++;
        *length = session->payload_length;
        return session->payload;
    }
    usable = next_usable(session, session->next, utc_now);
    session->skipped_here = (uint16_t)(session->skipped_here + (usable - session->next));
    session->next = usable;
    if (usable == session->count)
    {
        // Nothing left: after frames, done (the PIC closes after 10 s idle
        // if END never went); before any, there was nothing to send.
        finish(session, session->begun ? ASSIST_END_COMPLETE : ASSIST_END_NOTHING, 0, now_ms);
        return NULL;
    }
    item = item_at(session, usable);
    if (!session->begun)
    {
        flags |= SML_ASSIST_BEGIN;
        session->sequence = 0;
    }
    session->in_hand_end = next_usable(session, (uint16_t)(usable + 1U), utc_now) == session->count;
    if (session->in_hand_end)
    {
        flags |= SML_ASSIST_END;
    }
    put16(&session->payload[0], flags);
    put16(&session->payload[2], session->token);
    put16(&session->payload[4], session->sequence);
    put16(&session->payload[6], 0);
    put32(&session->payload[8], item->valid_until);
    memcpy(&session->payload[SML_CMD_ASSIST_HEADER_BYTES], item->frame, item->length);
    session->payload_length = (uint16_t)(SML_CMD_ASSIST_HEADER_BYTES + item->length);
    session->awaiting = true;
    session->resends = 0;
    session->sent_ms = now_ms;
    session->messages++;
    *length = session->payload_length;
    return session->payload;
}


static void advance(AssistSession *session, uint32_t now_ms)
{
    session->begun = true;
    session->awaiting = false;
    session->crc_retries = 0;
    session->sequence++;
    session->next++;
    if (session->in_hand_end)
    {
        finish(session, ASSIST_END_COMPLETE, 0, now_ms);
    }
}


bool assist_session_answer(AssistSession *session, const SML_CMD_ASSIST_RESPONSE_PAYLOAD *answer,
                           uint32_t now_ms)
{
    if (session->state != ASSIST_SESSION_RUNNING || !session->awaiting ||
        answer->token != session->token || answer->sequence != session->sequence)
    {
        return false; // a stale answer (a repeat's twin), or someone else's
    }
    session->last = *answer;
    session->have_last = true;
    if (!session->begun)
    {
        session->time_aid = answer->time_aid;
        session->position_aid = answer->position_aid;
    }
    if (answer->status == SML_RESULT_ACK || answer->detail == SML_ERROR_REFUSED ||
        answer->detail == SML_ERROR_EXPIRED)
    {
        session->no_answer_run = 0;
        advance(session, now_ms);
        return true;
    }
    if (answer->detail == SML_ERROR_NO_ANSWER)
    {
        if (++session->no_answer_run == ASSIST_NO_ANSWER_RUN)
        {
            finish(session, ASSIST_END_NO_ANSWER, SML_ERROR_NO_ANSWER, now_ms);
            return true;
        }
        advance(session, now_ms);
        return true;
    }
    if (answer->detail == SML_ERROR_CRC && session->crc_retries == 0U)
    {
        // Damaged on the way (the PIC checks the UBX checksum): once more.
        session->crc_retries++;
        session->resend_now = true;
        return true;
    }
    finish(session, ASSIST_END_REFUSED, answer->detail, now_ms);
    return true;
}


void assist_session_cancel(AssistSession *session, uint16_t why, uint32_t now_ms)
{
    if (session->state == ASSIST_SESSION_RUNNING)
    {
        finish(session, ASSIST_END_CANCELLED, why, now_ms);
    }
}


bool assist_session_running(const AssistSession *session)
{
    return session->state == ASSIST_SESSION_RUNNING;
}


const char *assist_session_end_name(AssistSessionEnd end)
{
    switch (end)
    {
        case ASSIST_END_NONE: return "NONE";
        case ASSIST_END_COMPLETE: return "COMPLETE";
        case ASSIST_END_NOTHING: return "NOTHING";
        case ASSIST_END_REFUSED: return "REFUSED";
        case ASSIST_END_NO_ANSWER: return "NO_ANSWER";
        case ASSIST_END_LINK: return "LINK";
        case ASSIST_END_CANCELLED: return "CANCELLED";
        default: return "?";
    }
}

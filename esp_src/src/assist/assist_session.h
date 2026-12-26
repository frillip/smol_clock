#ifndef ASSIST_SESSION_H
#define ASSIST_SESSION_H

/*
 * One assistance session from the ESP's end (portable, host-tested): the
 * planned frames sent to the PIC one CMD-ASSIST at a time, each waiting for
 * its CMD-ASSIST-RESPONSE (SML_PROTOCOL.md, CMD-ASSIST: "The ESP").
 *
 *   - Before each frame its window is checked again by our UTC; one no
 *     longer usable is left out (skipped here). BEGIN goes on the first
 *     frame sent, END on the last usable one.
 *   - ACK, REFUSED, EXPIRED: the next frame. NO_ANSWER: the next, stopping
 *     after ASSIST_NO_ANSWER_RUN in a row. CRC: the same frame once more,
 *     then stop. Anything else (STATE, BUSY, TIME, ARGUMENT, LENGTH,
 *     UNSUPPORTED): stop. STATE once the receiver has a fix is how a session
 *     that worked usually ends.
 *   - No answer within ASSIST_BEGIN_WAIT_MS for BEGIN (the PIC may send its
 *     time aid first) or ASSIST_FRAME_WAIT_MS for others: the same message
 *     again, ASSIST_RESENDS times, then stop. The PIC answers a repeat with
 *     its stored answer and writes nothing twice.
 */

#include <stdbool.h>
#include <stdint.h>

#include "lib/assist_store.h"

#ifdef __cplusplus
extern "C"
{
#endif

#include "../pic/sml/sml_proto.h"

#define ASSIST_BEGIN_WAIT_MS 8000U // > the PIC's GNSS_SESSION_HOLD_MS (6 s)
#define ASSIST_FRAME_WAIT_MS 2000U // > its 1 s for the receiver's MGA-ACK
#define ASSIST_RESENDS       3U
#define ASSIST_NO_ANSWER_RUN 3U

    typedef enum
    {
        ASSIST_SESSION_IDLE,
        ASSIST_SESSION_RUNNING,
        ASSIST_SESSION_ENDED,
    } AssistSessionState;

    typedef enum
    {
        ASSIST_END_NONE,
        ASSIST_END_COMPLETE,  // END answered, or nothing left usable after a frame
        ASSIST_END_NOTHING,   // nothing usable to send at all
        ASSIST_END_REFUSED,   // the PIC stopped it (end_detail: SML_ERROR_*)
        ASSIST_END_NO_ANSWER, // the receiver answered none of ASSIST_NO_ANSWER_RUN in a row
        ASSIST_END_LINK,      // the PIC answered nothing, resends included
        ASSIST_END_CANCELLED, // assist_session_cancel (end_detail: the caller's reason)
    } AssistSessionEnd;

    typedef struct
    {
        AssistSessionState state;
        const AssistStore *store;
        uint16_t order[ASSIST_STORE_CAPACITY];
        uint16_t count;
        uint16_t next; // position in order of the frame in hand, or the next
        uint16_t token;
        uint16_t sequence;
        bool begun;    // BEGIN sent and answered
        bool awaiting; // a message sent, its answer not yet in
        bool resend_now;
        bool in_hand_end; // the message in hand carries END
        uint8_t resends;
        uint8_t crc_retries;
        uint8_t no_answer_run;
        uint8_t payload[SML_CMD_ASSIST_HEADER_BYTES + ASSIST_FRAME_MAX];
        uint16_t payload_length;
        uint32_t sent_ms;
        // How it went.
        uint32_t started_ms;
        uint32_t ended_ms;
        AssistSessionEnd end;
        uint16_t end_detail;
        uint16_t messages;                    // CMD-ASSIST sent, repeats included
        uint16_t skipped_here;                // left out by our UTC
        SML_CMD_ASSIST_RESPONSE_PAYLOAD last; // the last answer taken
        bool have_last;
        uint8_t time_aid; // BEGIN's answer: SML_AID_*
        uint8_t position_aid;
    } AssistSession;

    void assist_session_start(AssistSession *session, const AssistStore *store,
                              const uint16_t *order, uint16_t count, uint16_t token,
                              uint32_t now_ms);
    // The CMD-ASSIST payload to send now (a new frame, or the one in hand again
    // after a timeout), else NULL. May end the session (nothing left, the PIC
    // silent).
    const uint8_t *assist_session_due(AssistSession *session, uint32_t utc_now, uint32_t now_ms,
                                      uint16_t *length);
    // A CMD-ASSIST-RESPONSE: taken if it answers the message in hand.
    bool assist_session_answer(AssistSession *session,
                               const SML_CMD_ASSIST_RESPONSE_PAYLOAD *answer, uint32_t now_ms);
    void assist_session_cancel(AssistSession *session, uint16_t why, uint32_t now_ms);
    bool assist_session_running(const AssistSession *session);
    const char *assist_session_end_name(AssistSessionEnd end);

#ifdef __cplusplus
}
#endif

#endif // ASSIST_SESSION_H

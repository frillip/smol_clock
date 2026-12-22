/*
 * Assistance from the ESP (SML CMD-ASSIST, 2.17): sessions of UBX-MGA frames
 * written to the receiver one at a time, each answered once the receiver has
 * (MGA-ACK) or after GNSS_SESSION_ACK_WAIT_MS. And the position hint
 * (CMD-POSITION-HINT): a coarse position for a receiver with none.
 *
 * TRUST: everything here comes from the ESP. Only MGA ephemeris and
 * parameter messages of GPS, Galileo, BeiDou, QZSS and GLONASS get through:
 * never MGA-INI (the PIC sends its own time and position), MGA-ACK, MGA-DBD,
 * or anything outside class 0x13. Nothing here can configure, reset or
 * retime the receiver.
 *
 * Order of the checks, the first failure answering at once (SML 2.17):
 * length, the frame, the session, the receiver, the time, the window.
 *
 * Pure logic for the host tests: gnss.c moves the bytes, gives the context,
 * and sends the time and position first when a session begins without an
 * accepted time aid.
 */
#ifndef GNSS_SESSION_H
#define GNSS_SESSION_H
#include <stdint.h>
#include <stdbool.h>
#include "../../common/sml_proto.h"
#include "ubx_proto.h"

#define GNSS_SESSION_ACK_WAIT_MS   1000U  // for each frame's MGA-ACK
#define GNSS_SESSION_IDLE_MS       10000U // no message: the session closes
#define GNSS_SESSION_EXPIRY_MARGIN 60U    // s: refused this close to valid_until
#define GNSS_HINT_ACK_WAIT_MS      3000U
// A frame held, not yet written (its time aid, or the ring, or setup, in the
// way): given up as unanswered after this.
#define GNSS_SESSION_HOLD_MS       6000U // > GNSS_AID_ACK_WAIT_MS + an epoch

// What gnss.c knows when a frame arrives.
typedef struct
{
    bool identified;
    bool fix;
    bool busy;            // setup, config or a reset being watched
    bool ack_aiding;      // ACK-aiding on (gnss_assist.h)
    bool time_trusted;    // the PIC would send its time now
    bool time_aided;      // a time aid accepted since the receiver last started
    uint32_t utc_seconds; // the PIC's UTC, valid with time_trusted
} GnssSessionContext;

// Frames accepted per kind, for the summary.
typedef enum
{
    GNSS_SESSION_GPS,
    GNSS_SESSION_GALILEO,
    GNSS_SESSION_BEIDOU,
    GNSS_SESSION_QZSS,
    GNSS_SESSION_GLONASS,
    GNSS_SESSION_PARAMETERS, // UTC, iono, time offsets
    GNSS_SESSION_KINDS
} GnssSessionKind;

typedef enum
{
    GNSS_SESSION_IDLE,      // nothing held
    GNSS_SESSION_NEEDS_AID, // BEGIN without an accepted time aid: gnss.c sends one first
    GNSS_SESSION_AIDING,    // waiting for it to be answered
    GNSS_SESSION_TO_WRITE,  // a frame to write when the TX ring takes it
    GNSS_SESSION_AWAITING,  // written, its MGA-ACK awaited
} GnssSessionStep;

typedef struct
{
    // The session.
    bool open;
    uint16_t token;
    uint16_t next_sequence;
    uint32_t opened_ms;
    uint32_t activity_ms;
    uint16_t accepted;
    uint16_t refused;
    uint16_t unanswered;
    uint16_t skipped;
    uint16_t kinds[GNSS_SESSION_KINDS];
    uint8_t time_aid; // SML_AID_*, for the BEGIN's answer
    uint8_t position_aid;

    // The frame in hand.
    GnssSessionStep step;
    uint8_t frame[SML_ASSIST_FRAME_MAX];
    uint16_t frame_length;
    uint16_t sequence;
    uint16_t flags;
    uint32_t sent_ms;

    // The answer to send (gnss_session_take_response), and the last one,
    // for a retransmission.
    bool response_ready;
    SML_CMD_ASSIST_RESPONSE_PAYLOAD response;
    bool have_last;
    SML_CMD_ASSIST_RESPONSE_PAYLOAD last;

    // A session just closed: its summary to print, a NAV-ORB poll to follow.
    bool closed;

    // The position hint.
    bool hint_awaiting;
    uint16_t hint_token;
    uint32_t hint_sent_ms;
    uint32_t hint_accuracy_m;
    uint8_t hint_source;
    bool hint_answer_ready;
    uint8_t hint_status; // SML_RESULT_*
    uint8_t hint_detail; // SML_ERROR_*

    // Since start.
    uint32_t sessions;
    uint32_t frames;
    uint32_t frames_accepted;
    uint32_t hints;
    // The last session closed, for "gnss -v".
    bool have_previous;
    uint16_t previous_accepted;
    uint16_t previous_refused;
    uint16_t previous_unanswered;
    uint16_t previous_skipped;
    uint32_t previous_ms; // how long it took
    uint32_t previous_closed_ms;
} GnssSession;

void gnss_session_init(GnssSession *session);
/* A CMD-ASSIST from the ESP: payload as received (the 12-byte header, then the
 * frame), payload_length bytes. Answered at once (a check failed, or a
 * retransmission) or later; the answer appears in gnss_session_take_response. */
void gnss_session_frame(GnssSession *session, const uint8_t *payload, uint16_t payload_length,
                        const GnssSessionContext *context, uint32_t now_ms);
// BEGIN's time aid, once answered (SML_AID_*): the frame may now be written.
void gnss_session_aided(GnssSession *session, uint8_t time_aid, uint8_t position_aid);
// The frame to write now, or NULL; then gnss_session_written once in the ring.
const uint8_t *gnss_session_frame_due(const GnssSession *session, uint16_t *length);
void gnss_session_written(GnssSession *session, uint32_t now_ms);
// MGA-ACK-DATA0 from the receiver: true if it answers our frame or our hint.
bool gnss_session_ack(GnssSession *session, const uint8_t *payload, uint16_t length,
                      uint32_t now_ms);
// Every pass: answers overdue, an idle session closed, or one with a fix.
void gnss_session_service(GnssSession *session, bool fix, uint32_t now_ms);
bool gnss_session_take_response(GnssSession *session, SML_CMD_ASSIST_RESPONSE_PAYLOAD *response);
// A session closed since the last call: true once, its summary printed.
bool gnss_session_take_closed(GnssSession *session, uint32_t now_ms);
bool gnss_session_busy(const GnssSession *session);

// The hint was written (gnss.c checked and sent it): its answer awaited.
void gnss_session_hint_sent(GnssSession *session, uint16_t token, uint8_t source,
                            uint32_t accuracy_m, uint32_t now_ms);
bool gnss_session_take_hint_answer(GnssSession *session, uint16_t *token, uint8_t *status,
                                   uint8_t *detail);

// TRUST: the checks on a frame from the ESP, alone, for the tests: 0 if
// writable, else SML_ERROR_*. kind receives its kind.
uint8_t gnss_session_check_frame(const uint8_t *frame, uint16_t length, GnssSessionKind *kind);
const char *gnss_session_kind_name(GnssSessionKind kind);
// "gnss -v": the last session and the counts since start.
void gnss_session_print(const GnssSession *session, uint32_t now_ms);

#endif

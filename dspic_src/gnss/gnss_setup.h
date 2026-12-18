/*
 * The receiver's configuration, as the clock needs it: read, compared, set
 * and saved, on command. Three operations, from the console through the ESP
 * (SML_USER_GNSS):
 *
 *   setup   read the items from the RAM layer, set the ones that differ in
 *           the RAM layer only, read them back. A power cycle undoes it.
 *   save    set every item in the RAM, BBR and flash layers, read each layer
 *           back. Only these items are written: not a save-everything, so
 *           whatever else is in RAM stays where it is.
 *   config  read the items and a few more (time pulse, rate, model) from the
 *           RAM layer: printed, nothing changed.
 *
 * The receiver must already talk UBX at the clock's baud: finding it at
 * another baud, and a factory receiver's 38400 baud NMEA, are for a later
 * "gnss provision".
 *
 * Items are logical ("NAV-EOE on UART1"), with a key per receiver family,
 * the family taken from MON-VER's module name. A family whose keys have not
 * been checked against its own interface description is refused, not
 * guessed at: the NEO-F10N and NEO-F10T for now (V3).
 *
 * Also here: the watch behind "gnss -v": which of the messages the setup
 * enables have not arrived lately, and whether anything but UBX arrives.
 * It sends nothing to the receiver.
 *
 * Pure logic, for the host tests: frames are built into the caller's
 * UbxCfgMessage and the receiver's answers handed in; gnss.c moves the bytes.
 */
#ifndef GNSS_SETUP_H
#define GNSS_SETUP_H
#include <stdint.h>
#include <stdbool.h>
#include "ubx_encode.h"

// An answer not in by then ends the operation (the ESP waits 5 s from the
// ACCEPTED for the final answer: at most four steps of this).
#define GNSS_SETUP_STEP_TIMEOUT_MS 1000U

typedef enum
{
    GNSS_FAMILY_UNKNOWN,
    GNSS_FAMILY_M9,  // NEO-M9N (V2, V3), SPG 4.04
    GNSS_FAMILY_F10, // NEO-F10N, NEO-F10T (V3): keys not verified yet
    GNSS_FAMILY_COUNT
} GnssFamily;

typedef enum
{
    GNSS_SETUP_SETUP,
    GNSS_SETUP_SAVE,
    GNSS_SETUP_CONFIG,
    GNSS_SETUP_OPERATION_COUNT
} GnssSetupOperation;

// Why an operation could not start, or how it ended.
typedef enum
{
    GNSS_SETUP_OK,
    GNSS_SETUP_BUSY,         // one at a time
    GNSS_SETUP_NO_RECEIVER,  // silent, or not identified (MON-VER) yet
    GNSS_SETUP_UNSUPPORTED,  // family unknown, or its keys not verified
    GNSS_SETUP_REFUSED,      // the receiver NAKed a read or a write
    GNSS_SETUP_NO_ANSWER,    // nothing within GNSS_SETUP_STEP_TIMEOUT_MS
    GNSS_SETUP_MALFORMED,    // a CFG-VALGET answer that did not parse
    GNSS_SETUP_NOT_AS_SET,   // read back, an item is not what was set
    GNSS_SETUP_FLASH_REFUSED // save: the flash layer NAKed; RAM and BBR set
} GnssSetupResult;

// Item flags.
#define GNSS_ITEM_OPTIONAL    0x01U // set, but "gnss -v" does not ask for it
#define GNSS_ITEM_REPORT_ONLY 0x02U // read by "gnss config" only, never set
// Sent only while the receiver's time is valid: "gnss -v" judges it only then.
#define GNSS_ITEM_NEEDS_TIME 0x04U

typedef struct
{
    const char *name;
    uint32_t keys[GNSS_FAMILY_COUNT]; // 0: none for that family (or unverified)
    uint32_t value;                   // what setup sets
    uint32_t minimum;                 // accepted as it is, from here ...
    uint32_t maximum;                 // ... to here
    uint8_t message_class;            // the message it enables, for the watch;
    uint8_t message_id;               // 0, 0: not a message
    uint8_t flags;                    // GNSS_ITEM_*
} GnssSetupItem;

#define GNSS_SETUP_ITEMS 27U

// What was read of one item. The read bits say which layers answered for it.
#define GNSS_READ_BEFORE 0x01U // RAM, before anything was set
#define GNSS_READ_RAM    0x02U // RAM, after setting
#define GNSS_READ_BBR    0x04U
#define GNSS_READ_FLASH  0x08U

typedef struct
{
    uint32_t before;
    uint32_t ram;
    uint32_t bbr;
    uint32_t flash;
    uint8_t read; // GNSS_READ_*
    bool written; // in the VALSET sent
} GnssItemState;

// STEPS: an operation runs over many gnss_service() passes: a frame out,
// its answer in, the next phase.
typedef struct
{
    bool busy;
    bool finished; // an outcome not yet collected
    GnssSetupOperation operation;
    GnssFamily family;
    char module[16]; // MON-VER's module name, for the report

    uint8_t plan[5]; // the phases, in order
    uint8_t plan_length;
    uint8_t phase;    // index into plan
    bool frame_due;   // the phase's frame is to be sent
    uint8_t awaiting; // UBX_ID_CFG_VALSET or _VALGET once sent
    uint32_t sent_ms;
    uint8_t write_layers; // UBX_CFG_LAYER_* of the VALSET in this phase
    bool flash_refused;

    GnssSetupResult result;
    GnssItemState items[GNSS_SETUP_ITEMS];
} GnssSetup;

const GnssSetupItem *gnss_setup_item(uint8_t index);
// From MON-VER's module name ("NEO-M9N", "NEO-F10T", ...). Without one
// (no MOD= extension: seen on a relabelled module, 2026-12-18), from the
// firmware: "SPG 4.xx" is the M9's (V2's NEO-M9N runs SPG 4.04). F10 only
// by name, its keys not verified yet.
GnssFamily gnss_setup_family(const char *module_name, const char *firmware_version);
const char *gnss_setup_result_name(GnssSetupResult result);

void gnss_setup_init(GnssSetup *setup);
// Starts an operation for the receiver MON-VER described. GNSS_SETUP_OK, or
// why not (BUSY, NO_RECEIVER for neither a name nor a firmware, UNSUPPORTED
// for a family not known from them).
GnssSetupResult gnss_setup_start(GnssSetup *setup, GnssSetupOperation operation,
                                 const char *module_name, const char *firmware_version,
                                 uint32_t now_ms);
// The frame due now, built into message: false if none is due. The caller
// sends it, then calls gnss_setup_sent(); a frame the UART could not take
// is built again on the next call.
bool gnss_setup_frame(GnssSetup *setup, UbxCfgMessage *message);
void gnss_setup_sent(GnssSetup *setup, uint32_t now_ms);
// A message from the receiver. True if it was the answer awaited (a
// CFG-VALGET, or an ACK or NAK of CFG-VALSET or CFG-VALGET): consumed.
bool gnss_setup_handle(GnssSetup *setup, uint8_t class_id, uint8_t message_id,
                       const uint8_t *payload, uint16_t length, uint32_t now_ms);
// Ends an operation whose answer is overdue.
void gnss_setup_service(GnssSetup *setup, uint32_t now_ms);
// An operation has ended and its outcome is not collected: true once, with
// the result.
bool gnss_setup_collect(GnssSetup *setup, GnssSetupResult *result);
// The report of the operation last run, for the console.
void gnss_setup_print(const GnssSetup *setup);

/* ---- The watch: "gnss -v" ----------------------------------------------
 * A message the setup enables is missing if it has not arrived for three of
 * its periods (its item's maximum rate, in epochs of a second), counted from
 * when the receiver last started talking, or for GNSS_ITEM_NEEDS_TIME items
 * from when its time last became valid. Non-UBX bytes are counted over
 * windows of GNSS_WATCH_WINDOW_MS. */
#define GNSS_WATCH_WINDOW_MS     10000U
#define GNSS_WATCH_NON_UBX_LIMIT 64U // more than this in a window: NMEA on

typedef struct
{
    uint32_t seen_ms[GNSS_SETUP_ITEMS];
    uint32_t seen; // bit per item: arrived since talking
    bool talking;
    uint32_t talking_since_ms;
    bool timed; // the receiver's time valid (the latest epoch's)
    uint32_t timed_since_ms;
    uint32_t window_start_ms;
    uint32_t window_start_bytes;  // the parser's non_ubx_bytes then
    uint32_t non_ubx_last_window; // in the last complete window
} GnssWatch;

void gnss_watch_init(GnssWatch *watch, uint32_t now_ms);
// Every frame the parser dispatches.
void gnss_watch_message(GnssWatch *watch, uint8_t class_id, uint8_t message_id, uint32_t now_ms);
// Every service: talking = frames arriving (gnss_is_present), timed = the
// receiver's time valid, and the parser's non_ubx_bytes count.
void gnss_watch_service(GnssWatch *watch, bool talking, bool timed, uint32_t non_ubx_bytes,
                        uint32_t now_ms);
bool gnss_watch_missing(const GnssWatch *watch, uint8_t index, uint32_t now_ms);
// One line: what is missing and whether NMEA arrives, and the prompt to
// run "gnss setup"; or that all is there.
void gnss_watch_print(const GnssWatch *watch, uint32_t now_ms);

#endif

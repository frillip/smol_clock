#include "gnss_setup.h"
#include "ubx_decode.h"
#include "../platform/time_ms.h"
#include <stddef.h>
#include <stdio.h>
#include "../platform/format.h" // our printf (format.h: the library's is slow)
#include <string.h>

// ---- The items ---------------------------------------------------------------
/*
 * Keys per family: { M9, F10 }. The M9 keys are from the M9 SPG 4.04
 * interface description (UBX-21022436), most also in etc/gnss_config.txt's
 * dump of a V2 NEO-M9N. The F10 column stays 0 until each key is checked
 * against the F10 interface descriptions; until then the F10s are refused.
 *
 * Rates are in navigation epochs (1 s): 1 for what the epoch assembler and
 * the PPS labelling need every second, 10 for what changes slowly. NAV-TIMELS
 * at any rate up to 10 is kept as it is (GNSS_TIMELS_MAX_AGE_MS is 30 s).
 */
#define M9(key)         \
    {                   \
        0UL, (key), 0UL \
    }
#define MSG(class_id, message_id) (class_id), (message_id)
#define NOT_A_MESSAGE             0U, 0U

static const GnssSetupItem items[GNSS_SETUP_ITEMS] = {
    // The messages the clock uses, on UART1.
    {"NAV-STATUS", M9(UBX_CFG_MSGOUT_NAV_STATUS_UART1), 1U, 1U, 1U,
     MSG(UBX_CLASS_NAV, UBX_ID_NAV_STATUS), 0U},
    {"NAV-TIMEUTC", M9(UBX_CFG_MSGOUT_NAV_TIMEUTC_UART1), 1U, 1U, 1U,
     MSG(UBX_CLASS_NAV, UBX_ID_NAV_TIMEUTC), 0U},
    {"NAV-CLOCK", M9(UBX_CFG_MSGOUT_NAV_CLOCK_UART1), 1U, 1U, 1U,
     MSG(UBX_CLASS_NAV, UBX_ID_NAV_CLOCK), 0U},
    {"NAV-POSLLH", M9(UBX_CFG_MSGOUT_NAV_POSLLH_UART1), 1U, 1U, 1U,
     MSG(UBX_CLASS_NAV, UBX_ID_NAV_POSLLH), 0U},
    {"NAV-TIMELS", M9(UBX_CFG_MSGOUT_NAV_TIMELS_UART1), 10U, 1U, 10U,
     MSG(UBX_CLASS_NAV, UBX_ID_NAV_TIMELS), 0U},
    {"NAV-EOE", M9(UBX_CFG_MSGOUT_NAV_EOE_UART1), 1U, 1U, 1U, MSG(UBX_CLASS_NAV, UBX_ID_NAV_EOE),
     0U},
    // Not sent without a fix (seen on .146, antenna off, 2026-12-13).
    {"TIM-TP", M9(UBX_CFG_MSGOUT_TIM_TP_UART1), 1U, 1U, 1U, MSG(UBX_CLASS_TIM, UBX_ID_TIM_TP),
     GNSS_ITEM_NEEDS_TIME},
    {"TIM-TM2", M9(UBX_CFG_MSGOUT_TIM_TM2_UART1), 1U, 1U, 1U, MSG(UBX_CLASS_TIM, UBX_ID_TIM_TM2),
     0U},
    // Diagnostics: set, but its absence is not a problem.
    {"MON-RF", M9(UBX_CFG_MSGOUT_MON_RF_UART1), 10U, 1U, 10U, MSG(UBX_CLASS_MON, UBX_ID_MON_RF),
     GNSS_ITEM_OPTIONAL},
    // NMEA off on UART1: the protocol, so every sentence whatever its rate.
    {"NMEA output", M9(UBX_CFG_UART1OUTPROT_NMEA), 0U, 0U, 0U, NOT_A_MESSAGE, 0U},
    // MON-RF's jamming state is 0 (unknown) with the monitor off.
    {"Jamming monitor", M9(UBX_CFG_ITFM_ENABLE), 1U, 1U, 1U, NOT_A_MESSAGE, 0U},
    // The jamming monitor told the antenna is active (2): every V2 and V3 clock has one.
    {"Antenna setting (ITFM)", M9(UBX_CFG_ITFM_ANTSETTING), 2U, 2U, 2U, NOT_A_MESSAGE, 0U},
    // MGA-ACK for the aiding sent (gnss_aid.h): without it, "no answer".
    {"Aiding answered (ACKAIDING)", M9(UBX_CFG_NAVSPG_ACKAIDING), 1U, 1U, 1U, NOT_A_MESSAGE, 0U},

    // "gnss config" only: read and printed, never set.
    {"UART1 baud", M9(UBX_CFG_UART1_BAUDRATE), 0U, 0U, 0U, NOT_A_MESSAGE, GNSS_ITEM_REPORT_ONLY},
    {"UBX output", M9(UBX_CFG_UART1OUTPROT_UBX), 0U, 0U, 0U, NOT_A_MESSAGE, GNSS_ITEM_REPORT_ONLY},
    {"UBX input", M9(UBX_CFG_UART1INPROT_UBX), 0U, 0U, 0U, NOT_A_MESSAGE, GNSS_ITEM_REPORT_ONLY},
    {"Measurement ms", M9(UBX_CFG_RATE_MEAS), 0U, 0U, 0U, NOT_A_MESSAGE, GNSS_ITEM_REPORT_ONLY},
    {"Measurements/solution", M9(UBX_CFG_RATE_NAV), 0U, 0U, 0U, NOT_A_MESSAGE,
     GNSS_ITEM_REPORT_ONLY},
    {"Time reference", M9(UBX_CFG_RATE_TIMEREF), 0U, 0U, 0U, NOT_A_MESSAGE, GNSS_ITEM_REPORT_ONLY},
    {"Dynamic model", M9(UBX_CFG_NAVSPG_DYNMODEL), 0U, 0U, 0U, NOT_A_MESSAGE,
     GNSS_ITEM_REPORT_ONLY},
    {"TP1 enabled", M9(UBX_CFG_TP_TP1_ENA), 0U, 0U, 0U, NOT_A_MESSAGE, GNSS_ITEM_REPORT_ONLY},
    {"TP1 period locked us", M9(UBX_CFG_TP_PERIOD_LOCK_TP1), 0U, 0U, 0U, NOT_A_MESSAGE,
     GNSS_ITEM_REPORT_ONLY},
    {"TP1 length locked us", M9(UBX_CFG_TP_LEN_LOCK_TP1), 0U, 0U, 0U, NOT_A_MESSAGE,
     GNSS_ITEM_REPORT_ONLY},
    {"TP1 time grid", M9(UBX_CFG_TP_TIMEGRID_TP1), 0U, 0U, 0U, NOT_A_MESSAGE,
     GNSS_ITEM_REPORT_ONLY},
    {"TP1 rising edge", M9(UBX_CFG_TP_POL_TP1), 0U, 0U, 0U, NOT_A_MESSAGE, GNSS_ITEM_REPORT_ONLY},
    {"TP1 aligned to TOW", M9(UBX_CFG_TP_ALIGN_TO_TOW_TP1), 0U, 0U, 0U, NOT_A_MESSAGE,
     GNSS_ITEM_REPORT_ONLY},
    {"Antenna cable delay ns", M9(UBX_CFG_TP_ANT_CABLEDELAY), 0U, 0U, 0U, NOT_A_MESSAGE,
     GNSS_ITEM_REPORT_ONLY},

};

#undef M9
#undef MSG
#undef NOT_A_MESSAGE

// The watch keeps one bit per item.
typedef char gnss_setup_items_fit_the_watch[(GNSS_SETUP_ITEMS <= 32U) ? 1 : -1];

static bool is_report_only(uint8_t index)
{
    return (items[index].flags & GNSS_ITEM_REPORT_ONLY) != 0U;
}


static bool accepted(uint8_t index, uint32_t value)
{
    return value >= items[index].minimum && value <= items[index].maximum;
}


// The item this key is, for the family; GNSS_SETUP_ITEMS if none.
static uint8_t find_key(GnssFamily family, uint32_t key)
{
    uint8_t index;

    for (index = 0; index < GNSS_SETUP_ITEMS; index++)
    {
        if (items[index].keys[family] == key)
        {
            return index;
        }
    }
    return GNSS_SETUP_ITEMS;
}


const GnssSetupItem *gnss_setup_item(uint8_t index)
{
    return index < GNSS_SETUP_ITEMS ? &items[index] : NULL;
}


GnssFamily gnss_setup_family(const char *module_name, const char *firmware_version)
{
    if (module_name != NULL && module_name[0] != '\0')
    {
        if (strstr(module_name, "-M9") != NULL)
        {
            return GNSS_FAMILY_M9;
        }
        if (strstr(module_name, "-F10") != NULL)
        {
            return GNSS_FAMILY_F10;
        }
        return GNSS_FAMILY_UNKNOWN; // named, and not one we know: not guessed
    }
    if (firmware_version != NULL && strncmp(firmware_version, "SPG 4.", 6) == 0)
    {
        return GNSS_FAMILY_M9;
    }
    return GNSS_FAMILY_UNKNOWN;
}


// Every item the operation touches has a key for the family.
static bool family_supported(GnssFamily family, GnssSetupOperation operation)
{
    uint8_t index;

    if (family == GNSS_FAMILY_UNKNOWN)
    {
        return false;
    }
    for (index = 0; index < GNSS_SETUP_ITEMS; index++)
    {
        if ((operation == GNSS_SETUP_CONFIG || !is_report_only(index)) &&
            items[index].keys[family] == 0UL)
        {
            return false;
        }
    }
    return true;
}


const char *gnss_setup_result_name(GnssSetupResult result)
{
    static const char *const names[] = {"done",
                                        "busy: one at a time",
                                        "no receiver identified",
                                        "this receiver's keys are not known",
                                        "the receiver refused it (NAK)",
                                        "no answer from the receiver",
                                        "an answer that did not parse",
                                        "read back, not as set",
                                        "the flash layer refused it: set in RAM and BBR only"};

    return (unsigned)result < sizeof(names) / sizeof(names[0]) ? names[result] : "?";
}


// ---- Phases ------------------------------------------------------------------
typedef enum
{
    PHASE_READ_BEFORE, // VALGET RAM: what the receiver has
    PHASE_WRITE,       // VALSET: setup, the differing items in RAM; save, all in all layers
    PHASE_READ_RAM,    // VALGET RAM again: what it has now
    PHASE_READ_BBR,
    PHASE_READ_FLASH
} Phase;

static void plan_phases(GnssSetup *setup)
{
    uint8_t length = 0;

    switch (setup->operation)
    {
        case GNSS_SETUP_SETUP:
            // The write and the read back are added once the read shows a
            // difference (see read_answered).
            setup->plan[length++] = PHASE_READ_BEFORE;
            break;
        case GNSS_SETUP_SAVE:
            setup->plan[length++] = PHASE_WRITE;
            setup->plan[length++] = PHASE_READ_RAM;
            setup->plan[length++] = PHASE_READ_BBR;
            setup->plan[length++] = PHASE_READ_FLASH;
            setup->write_layers = UBX_CFG_LAYER_RAM | UBX_CFG_LAYER_BBR | UBX_CFG_LAYER_FLASH;
            break;
        default: setup->plan[length++] = PHASE_READ_BEFORE; break;
    }
    setup->plan_length = length;
}


static Phase current_phase(const GnssSetup *setup)
{
    return (Phase)setup->plan[setup->phase];
}


static void finish(GnssSetup *setup, GnssSetupResult result)
{
    setup->busy = false;
    setup->finished = true;
    setup->result = result;
    setup->frame_due = false;
    setup->awaiting = 0U;
}


// The phase done: the next one's frame is due, or the operation is over.
static void next_phase(GnssSetup *setup)
{
    setup->awaiting = 0U;
    setup->phase++;
    if (setup->phase >= setup->plan_length)
    {
        finish(setup, GNSS_SETUP_OK);
        return;
    }
    setup->frame_due = true;
}


void gnss_setup_init(GnssSetup *setup)
{
    memset(setup, 0, sizeof(*setup));
}


GnssSetupResult gnss_setup_start(GnssSetup *setup, GnssSetupOperation operation,
                                 const char *module_name, const char *firmware_version,
                                 uint32_t now_ms)
{
    bool named = module_name != NULL && module_name[0] != '\0';

    GnssFamily family;

    (void)now_ms;
    if (setup->busy)
    {
        return GNSS_SETUP_BUSY;
    }
    if (operation >= GNSS_SETUP_OPERATION_COUNT)
    {
        return GNSS_SETUP_UNSUPPORTED;
    }
    if (!named && (firmware_version == NULL || firmware_version[0] == '\0'))
    {
        return GNSS_SETUP_NO_RECEIVER;
    }
    family = gnss_setup_family(module_name, firmware_version);
    if (!family_supported(family, operation))
    {
        return GNSS_SETUP_UNSUPPORTED;
    }
    memset(setup, 0, sizeof(*setup));
    setup->operation = operation;
    setup->family = family;
    // For the report: the name, else what it was taken for.
    strncpy(setup->module, named ? module_name : "M9 by firmware", sizeof(setup->module) - 1U);
    plan_phases(setup);
    setup->busy = true;
    setup->frame_due = true;
    return GNSS_SETUP_OK;
}


// ---- Frames ------------------------------------------------------------------

// The item takes part in this operation.
static bool in_operation(const GnssSetup *setup, uint8_t index)
{
    return setup->operation == GNSS_SETUP_CONFIG || !is_report_only(index);
}


static bool build_read(const GnssSetup *setup, UbxCfgMessage *message, uint8_t layer)
{
    uint8_t index;

    ubx_encode_valget_begin(message, layer);
    for (index = 0; index < GNSS_SETUP_ITEMS; index++)
    {
        // The read back after a setup is of what was written.
        if (in_operation(setup, index) &&
            (current_phase(setup) != PHASE_READ_RAM || setup->operation != GNSS_SETUP_SETUP ||
             setup->items[index].written))
        {
            (void)ubx_encode_valget_add(message, items[index].keys[setup->family]);
        }
    }
    return ubx_encode_cfg_finish(message);
}


static bool build_write(GnssSetup *setup, UbxCfgMessage *message)
{
    uint8_t index;

    ubx_encode_valset_begin(message, setup->write_layers);
    for (index = 0; index < GNSS_SETUP_ITEMS; index++)
    {
        if (!in_operation(setup, index))
        {
            continue;
        }
        if (setup->operation == GNSS_SETUP_SAVE || !accepted(index, setup->items[index].before))
        {
            // FLASH: on a save this goes to the receiver's flash. Only on
            // command: never from a timer or a start.
            (void)ubx_encode_valset_add(message, items[index].keys[setup->family],
                                        items[index].value);
            setup->items[index].written = true;
        }
    }
    return ubx_encode_cfg_finish(message);
}


bool gnss_setup_frame(GnssSetup *setup, UbxCfgMessage *message)
{
    if (!setup->busy || !setup->frame_due || message == NULL)
    {
        return false;
    }
    switch (current_phase(setup))
    {
        case PHASE_READ_BEFORE:
        case PHASE_READ_RAM: return build_read(setup, message, UBX_CFG_GET_LAYER_RAM);
        case PHASE_READ_BBR: return build_read(setup, message, UBX_CFG_GET_LAYER_BBR);
        case PHASE_READ_FLASH: return build_read(setup, message, UBX_CFG_GET_LAYER_FLASH);
        case PHASE_WRITE: return build_write(setup, message);
        default: return false;
    }
}


void gnss_setup_sent(GnssSetup *setup, uint32_t now_ms)
{
    if (!setup->busy || !setup->frame_due)
    {
        return;
    }
    setup->frame_due = false;
    setup->sent_ms = now_ms;
    setup->awaiting = current_phase(setup) == PHASE_WRITE ? UBX_ID_CFG_VALSET : UBX_ID_CFG_VALGET;
}


// ---- Answers -----------------------------------------------------------------

static uint8_t read_bit(Phase phase)
{
    switch (phase)
    {
        case PHASE_READ_BEFORE: return GNSS_READ_BEFORE;
        case PHASE_READ_RAM: return GNSS_READ_RAM;
        case PHASE_READ_BBR: return GNSS_READ_BBR;
        default: return GNSS_READ_FLASH;
    }
}


static void store(GnssItemState *state, uint8_t bit, uint32_t value)
{
    state->read |= bit;
    switch (bit)
    {
        case GNSS_READ_BEFORE: state->before = value; break;
        case GNSS_READ_RAM: state->ram = value; break;
        case GNSS_READ_BBR: state->bbr = value; break;
        default: state->flash = value; break;
    }
}


// After the first read of a setup: the items to set, if any.
static void plan_setup_write(GnssSetup *setup)
{
    uint8_t index;

    for (index = 0; index < GNSS_SETUP_ITEMS; index++)
    {
        if (!is_report_only(index) && !accepted(index, setup->items[index].before))
        {
            setup->plan[setup->plan_length++] = PHASE_WRITE;
            setup->plan[setup->plan_length++] = PHASE_READ_RAM;
            setup->write_layers = UBX_CFG_LAYER_RAM;
            return;
        }
    }
}


// Read back after a write: every written item as set, in that layer.
static bool as_set(const GnssSetup *setup, uint8_t bit)
{
    uint8_t index;

    for (index = 0; index < GNSS_SETUP_ITEMS; index++)
    {
        const GnssItemState *state = &setup->items[index];
        uint32_t value = bit == GNSS_READ_RAM   ? state->ram
                         : bit == GNSS_READ_BBR ? state->bbr
                                                : state->flash;

        if (state->written && ((state->read & bit) == 0U || value != items[index].value))
        {
            return false;
        }
    }
    return true;
}


/* TRUST: a CFG-VALGET from the receiver. Keys that are not ours are passed
 * over; a key the read asked for and the answer left out stays unread (the
 * BBR and flash layers hold only what was stored in them). A malformed
 * answer ends the operation. */
static void read_answered(GnssSetup *setup, const uint8_t *payload, uint16_t length)
{
    Phase phase = current_phase(setup);
    uint8_t bit = read_bit(phase);
    UbxCfgValueReader reader;
    UbxCfgValue value;
    UbxCfgReadResult step;

    if (!ubx_decode_valget_open(payload, length, &reader))
    {
        finish(setup, GNSS_SETUP_MALFORMED);
        return;
    }
    while ((step = ubx_decode_valget_next(&reader, &value)) == UBX_CFG_READ_ITEM)
    {
        uint8_t index = find_key(setup->family, value.key);

        if (index < GNSS_SETUP_ITEMS)
        {
            store(&setup->items[index], bit, value.value);
        }
    }
    if (step != UBX_CFG_READ_END)
    {
        finish(setup, GNSS_SETUP_MALFORMED);
        return;
    }
    if (phase == PHASE_READ_BEFORE && setup->operation == GNSS_SETUP_SETUP)
    {
        plan_setup_write(setup);
    }
    if (phase != PHASE_READ_BEFORE && !as_set(setup, bit))
    {
        finish(setup, GNSS_SETUP_NOT_AS_SET);
        return;
    }
    next_phase(setup);
}


// The flash layer refused a save: the same again in RAM and BBR, and the
// flash read dropped from the plan. The outcome says so whatever follows.
static void drop_flash(GnssSetup *setup)
{
    setup->flash_refused = true;
    setup->write_layers = UBX_CFG_LAYER_RAM | UBX_CFG_LAYER_BBR;
    if (setup->plan_length > 0U && setup->plan[setup->plan_length - 1U] == PHASE_READ_FLASH)
    {
        setup->plan_length--;
    }
    setup->awaiting = 0U;
    setup->frame_due = true; // this phase again
}


bool gnss_setup_handle(GnssSetup *setup, uint8_t class_id, uint8_t message_id,
                       const uint8_t *payload, uint16_t length, uint32_t now_ms)
{
    UbxAck ack;

    (void)now_ms;
    if (!setup->busy || setup->awaiting == 0U)
    {
        return false;
    }
    if (class_id == UBX_CLASS_CFG && message_id == UBX_ID_CFG_VALGET &&
        setup->awaiting == UBX_ID_CFG_VALGET)
    {
        read_answered(setup, payload, length);
        return true;
    }
    // ACK or NAK of what was sent. A VALGET's answer is followed by an
    // ACK-ACK of it: by then the next phase awaits something else, and it
    // is passed over.
    if (class_id != UBX_CLASS_ACK || !ubx_decode_ack(payload, length, &ack) ||
        ack.class_id != UBX_CLASS_CFG || ack.message_id != setup->awaiting)
    {
        return false;
    }
    if (message_id == UBX_ID_ACK_ACK)
    {
        if (setup->awaiting == UBX_ID_CFG_VALSET)
        {
            next_phase(setup);
        }
        return true; // an ACK of a VALGET: its answer is what counts
    }
    if (setup->awaiting == UBX_ID_CFG_VALSET && (setup->write_layers & UBX_CFG_LAYER_FLASH) != 0U)
    {
        drop_flash(setup);
        return true;
    }
    finish(setup, GNSS_SETUP_REFUSED);
    return true;
}


void gnss_setup_service(GnssSetup *setup, uint32_t now_ms)
{
    if (setup->busy && setup->awaiting != 0U &&
        time_ms_has_elapsed(now_ms, setup->sent_ms, GNSS_SETUP_STEP_TIMEOUT_MS))
    {
        finish(setup, GNSS_SETUP_NO_ANSWER);
    }
}


bool gnss_setup_collect(GnssSetup *setup, GnssSetupResult *result)
{
    if (!setup->finished)
    {
        return false;
    }
    setup->finished = false;
    // A save that ended well but without the flash layer is not a success.
    if (setup->result == GNSS_SETUP_OK && setup->flash_refused)
    {
        setup->result = GNSS_SETUP_FLASH_REFUSED;
    }
    if (result != NULL)
    {
        *result = setup->result;
    }
    return true;
}


// ---- The report --------------------------------------------------------------
static const char *const operation_names[] = {"setup", "setup save", "config"};

static void print_value(uint8_t index, uint32_t value)
{
    // The cable delay is the one signed (I2) item.
    if (items[index].keys[GNSS_FAMILY_M9] == UBX_CFG_TP_ANT_CABLEDELAY)
    {
        printf("%d", (int)(int16_t)(uint16_t)value);
        return;
    }
    printf("%lu", (unsigned long)value);
}


// setup: was -> now, and the verdict.
static void print_setup_item(const GnssSetup *setup, uint8_t index)
{
    const GnssItemState *state = &setup->items[index];

    printf("  %-22s ", items[index].name);
    if ((state->read & GNSS_READ_BEFORE) == 0U)
    {
        printf("not read\r\n");
        return;
    }
    print_value(index, state->before);
    if (!state->written)
    {
        printf("  ok\r\n");
        return;
    }
    printf(" -> ");
    if ((state->read & GNSS_READ_RAM) == 0U)
    {
        printf("%lu  not read back\r\n", (unsigned long)items[index].value);
        return;
    }
    print_value(index, state->ram);
    printf(state->ram == items[index].value ? "  set\r\n" : "  NOT SET\r\n");
}


// save: what each layer holds now.
static void print_save_item(const GnssSetup *setup, uint8_t index)
{
    const GnssItemState *state = &setup->items[index];
    static const uint8_t bits[3] = {GNSS_READ_RAM, GNSS_READ_BBR, GNSS_READ_FLASH};
    uint8_t layer;
    bool all = true;

    printf("  %-22s", items[index].name);
    for (layer = 0; layer < 3U; layer++)
    {
        uint32_t value = layer == 0U ? state->ram : layer == 1U ? state->bbr : state->flash;

        if (layer == 2U && setup->flash_refused)
        {
            printf("      -");
            continue;
        }
        if ((state->read & bits[layer]) == 0U)
        {
            printf("      ?");
            all = false;
            continue;
        }
        printf(" %6lu", (unsigned long)value);
        all = all && value == items[index].value;
    }
    printf(all ? "  ok\r\n" : "  NOT AS SET\r\n");
}


void gnss_setup_print(const GnssSetup *setup)
{
    uint8_t index;
    uint8_t changed = 0;

    printf("GNSS %s: %s", operation_names[setup->operation], setup->module);
    if (setup->operation == GNSS_SETUP_SAVE)
    {
        printf(", RAM BBR flash");
    }
    else
    {
        printf(", RAM layer");
    }
    printf("\r\n");
    for (index = 0; index < GNSS_SETUP_ITEMS; index++)
    {
        if (!in_operation(setup, index))
        {
            continue;
        }
        if (setup->operation == GNSS_SETUP_SAVE)
        {
            print_save_item(setup, index);
        }
        else if (setup->operation == GNSS_SETUP_SETUP)
        {
            print_setup_item(setup, index);
            changed = (uint8_t)(changed + (setup->items[index].written ? 1U : 0U));
        }
        else
        {
            printf("  %-22s ", items[index].name);
            if ((setup->items[index].read & GNSS_READ_BEFORE) == 0U)
            {
                printf("not read\r\n");
                continue;
            }
            print_value(index, setup->items[index].before);
            printf(is_report_only(index) || accepted(index, setup->items[index].before)
                       ? "\r\n"
                       : "  (gnss setup would set it)\r\n");
        }
    }
    if (setup->result != GNSS_SETUP_OK && setup->result != GNSS_SETUP_FLASH_REFUSED)
    {
        printf("Failed: %s\r\n", gnss_setup_result_name(setup->result));
        return;
    }
    if (setup->operation == GNSS_SETUP_SETUP)
    {
        if (changed == 0U)
        {
            printf("Nothing to set.\r\n");
        }
        else
        {
            printf("%u set in RAM only: a power cycle undoes it. \"gnss setup save\" keeps it.\r\n",
                   changed);
        }
    }
    else if (setup->operation == GNSS_SETUP_SAVE)
    {
        printf(setup->flash_refused ? "Saved in BBR only: the flash layer refused it.\r\n"
                                    : "Saved in BBR and flash.\r\n");
    }
}


// ---- The watch ---------------------------------------------------------------

static bool is_watched(uint8_t index)
{
    return items[index].message_class != 0U && (items[index].flags & GNSS_ITEM_OPTIONAL) == 0U;
}


// Three periods at the item's slowest accepted rate, epochs of 1 s.
static uint32_t missing_after_ms(uint8_t index)
{
    return 3000UL * (items[index].maximum != 0U ? items[index].maximum : 1U);
}


void gnss_watch_init(GnssWatch *watch, uint32_t now_ms)
{
    memset(watch, 0, sizeof(*watch));
    watch->window_start_ms = now_ms;
}


void gnss_watch_message(GnssWatch *watch, uint8_t class_id, uint8_t message_id, uint32_t now_ms)
{
    uint8_t index;

    for (index = 0; index < GNSS_SETUP_ITEMS; index++)
    {
        if (items[index].message_class == class_id && items[index].message_id == message_id &&
            items[index].message_class != 0U)
        {
            watch->seen_ms[index] = now_ms;
            watch->seen |= 1UL << index;
        }
    }
}


void gnss_watch_service(GnssWatch *watch, bool talking, bool timed, uint32_t non_ubx_bytes,
                        uint32_t now_ms)
{
    if (talking && !watch->talking)
    {
        watch->talking_since_ms = now_ms; // nothing is missing until it has had time
    }
    watch->talking = talking;
    if (timed && !watch->timed)
    {
        watch->timed_since_ms = now_ms;
    }
    watch->timed = timed;
    if (time_ms_has_elapsed(now_ms, watch->window_start_ms, GNSS_WATCH_WINDOW_MS))
    {
        watch->non_ubx_last_window = non_ubx_bytes - watch->window_start_bytes;
        watch->window_start_bytes = non_ubx_bytes;
        watch->window_start_ms = now_ms;
    }
}


bool gnss_watch_missing(const GnssWatch *watch, uint8_t index, uint32_t now_ms)
{
    uint32_t after_ms;

    if (index >= GNSS_SETUP_ITEMS || !is_watched(index) || !watch->talking)
    {
        return false;
    }
    after_ms = missing_after_ms(index);
    if (!time_ms_has_elapsed(now_ms, watch->talking_since_ms, after_ms))
    {
        return false; // too soon to tell
    }
    if ((items[index].flags & GNSS_ITEM_NEEDS_TIME) != 0U &&
        (!watch->timed || !time_ms_has_elapsed(now_ms, watch->timed_since_ms, after_ms)))
    {
        return false; // not sent without a valid time: nothing to judge
    }
    return (watch->seen & (1UL << index)) == 0UL ||
           time_ms_has_elapsed(now_ms, watch->seen_ms[index], after_ms);
}


void gnss_watch_print(const GnssWatch *watch, uint32_t now_ms)
{
    uint8_t index;
    bool missing = false;
    bool nmea = watch->talking && watch->non_ubx_last_window > GNSS_WATCH_NON_UBX_LIMIT;

    if (!watch->talking)
    {
        return;
    }
    printf("Setup:");
    for (index = 0; index < GNSS_SETUP_ITEMS; index++)
    {
        if (gnss_watch_missing(watch, index, now_ms))
        {
            printf("%s %s", missing ? "," : " missing", items[index].name);
            missing = true;
        }
    }
    if (nmea)
    {
        printf("%s %lu non-UBX bytes in %u s (NMEA on?)", missing ? ";" : "",
               (unsigned long)watch->non_ubx_last_window, GNSS_WATCH_WINDOW_MS / 1000U);
    }
    if (missing || nmea)
    {
        printf(": run \"gnss setup\"\r\n");
        return;
    }
    printf(" the messages the clock uses arrive, no NMEA\r\n");
}

// Simulated u-blox receiver for host tests: answers MON-VER, CFG-VALSET and
// CFG-VALGET (RAM, BBR and flash layers apart, as a NEO-M9N keeps them),
// models baud mismatch on the UART, and emits navigation epochs, PPS edges,
// MON-RF and NMEA once configured to.
#ifndef SIM_RECEIVER_H
#define SIM_RECEIVER_H
#include <stdint.h>
#include <stdbool.h>
#include "../../gnss/gnss_epoch.h"

typedef struct
{
    bool present;
    uint32_t initial_baud;
    bool has_flash;            // else VALSET to the flash layer is NAKed
    bool supports_tim_tm2;     // else the TIM-TM2 MSGOUT key is unknown
    bool locked;               // PPS and valid time
    bool lose_baud_ack;        // switch baud before sending the ACK
    uint32_t message_delay_ms; // epoch messages after the PPS edge
    // Beyond these, zero unless set:
    bool emits_nmea;        // an NMEA sentence each epoch while NMEA output is on
    bool ignores_cfg;       // never answers CFG-VALSET or CFG-VALGET
    uint32_t unapplied_key; // a key VALSET ACKs but never changes
    const char *module;     // MON-VER's module name; NULL: NEO-M9N; "": no MOD= at all
    const char *firmware;   // MON-VER's FWVER=; NULL: SPG 4.04
} SimReceiverConfig;

void sim_init(const SimReceiverConfig *config, int64_t start_unix_seconds);
// Advances the simulation to now_ms (1 ms steps). Exchanges bytes with the
// host UART stand-in.
void sim_step(uint32_t now_ms);
GnssPpsReference sim_pps_reference(void);
// UTC second of the most recent PPS edge actually output.
int64_t sim_utc_of_last_pps(void);
// ... and whether it was an inserted leap second (23:59:60).
bool sim_leap_of_last_pps(void);
// Leap second at the end of the UTC day before event_utc (a midnight):
// +1 inserts 23:59:60, -1 deletes 23:59:59. Announced in NAV-TIMELS.
void sim_schedule_leap(int64_t event_utc, int8_t change);
uint32_t sim_baud(void);
uint32_t sim_config_value(uint32_t key, bool *found);
// A layer's value (UBX_CFG_GET_LAYER_*): found false if not stored there.
uint32_t sim_layer_value(uint8_t layer, uint32_t key, bool *found);
// CFG frames the receiver has been sent, VALSET and VALGET.
uint32_t sim_cfg_frames(void);
uint8_t sim_last_layers(void);
uint32_t sim_flash_writes(void);
// Test controls.
void sim_set_locked(bool locked);
void sim_drop_next_pps(void);
// qErr the receiver reported (in TIM-TP) for the last pulse it output.
int32_t sim_qerr_of_last_pps(void);
// Where the receiver sees the clock's epoch edge (TIM-TM2), ns from the second.
void sim_set_epoch_mark_offset(int32_t offset_ns);
// CFG-RST: the fix goes for this long after each (0: not at all).
void sim_set_reset_outage_ms(uint32_t outage_ms);
// CFG-RSTs received, and the last one's navBbrMask and resetMode.
uint32_t sim_resets(uint16_t *mask, uint8_t *mode);
// As a provisioned receiver: set a CFG-MSGOUT rate directly.
void sim_set_message_rate(uint32_t key, uint32_t rate);
// MGA-INI received: which 0 POS_LLH, 1 TIME_UTC; the count, and the last
// payload (24 bytes, POS_LLH's 20 then zeros) if payload is not NULL.
uint32_t sim_mga_received(int which, uint8_t payload[24]);
// What NAV-POSLLH reports from now on.
void sim_set_position(int32_t lat_e7, int32_t lon_e7, uint32_t hacc_mm);
// MGA-ACK answers "not accepted" (infoCode 2).
void sim_set_mga_refuse(bool refuse);
// MGA ephemeris and parameter frames received (GPS, Galileo, BeiDou, QZSS,
// GLONASS); silent: not answered with MGA-ACK.
uint32_t sim_mga_data_received(void);
void sim_set_mga_data_silent(bool silent);
// NAV-ORB, when polled: these count blocks of 6 bytes (gnssId, svId,
// svFlag, eph, alm, otherOrb). None until set. Silent: no answer at all.
void sim_set_orb(const uint8_t *blocks, uint8_t count);
void sim_set_orb_silent(bool silent);
uint32_t sim_orb_polls(void);

#endif

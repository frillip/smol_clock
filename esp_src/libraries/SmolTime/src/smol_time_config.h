/*
 * What the NTP client (smol_time_client.h) is told: the servers, how often to poll, and
 * the corrections. Where these are kept is the sketch's business.
 */
#ifndef SMOL_TIME_CONFIG_H
#define SMOL_TIME_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "smol_time_compensation.h"
#include "smol_time_network.h"

#define SMOL_TIME_SERVERS   4   // set by name; server 0, DHCP's, is besides
#define SMOL_TIME_HOST_SIZE 104 // a server's name, with the NUL

// The longest poll interval, s.
#define SMOL_TIME_INTERVAL_MIN 128
#define SMOL_TIME_INTERVAL_MAX 86400

#define SMOL_TIME_ASYMMETRY_MAX_US 10000
#define SMOL_TIME_OFFSET_MAX_US    10000

// The server DHCP offers (option 42), as server 0: left out, one server among
// the others, or followed alone while it agrees with them.
typedef enum
{
    SMOL_TIME_DHCP_DISABLED = 0,
    SMOL_TIME_DHCP_ENABLED = 1,
    SMOL_TIME_DHCP_PREFERRED = 2,
} SmolTimeDhcpMode;

// As declared, before anything is set: no servers, the longest poll 512 s, no
// PPS and no compensation.
typedef struct SmolTimeConfig
{
    // Servers 1 to SMOL_TIME_SERVERS, by name or address; NULL or "" for none.
    // Copied: the strings need not outlive the call.
    const char *server[SMOL_TIME_SERVERS] = {};
    SmolTimeDhcpMode dhcp = SMOL_TIME_DHCP_DISABLED;
    uint32_t interval_s = 512; // the longest poll interval: each server's adapts up to it
    // Added to every sample's offset (UTC - local), us, + = the clock later:
    // for the ESP's own end of every path.
    int32_t asymmetry_us = 0;
    // The same on top for one server's path, by server number, 0 DHCP's.
    int32_t offset_us[SMOL_TIME_SERVERS + 1] = {};
    // Read at the start only (smol_time_client_init()):
    // The pin for a pulse on every UTC second (smol_time_pps.h), -1 for none. Its
    // edges are what smol_time_client_take_edge() reports.
    int pps_pin = -1;
    // What corrects the clock between polls (smol_time_compensation.h), NULL for
    // nothing. Not copied: it must stay as it is.
    const SmolTimeCompensation *compensation = NULL;
    // How servers are found (smol_time_network.h), NULL for the built-in, which
    // has no DHCP server. Not copied: it must stay as it is.
    const SmolTimeNetwork *network = NULL;
} SmolTimeConfig;

#endif // SMOL_TIME_CONFIG_H

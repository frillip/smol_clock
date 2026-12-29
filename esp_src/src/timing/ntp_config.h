/*
 * What the NTP client (ntp.h) is told: the servers, how often to poll, and
 * the corrections. It knows nothing of where these are kept: the clock's
 * settings are turned into one by settings/ntp_settings.h.
 */
#ifndef NTP_CONFIG_H
#define NTP_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ntp_compensation.h"

#define NTP_SERVERS   4   // set by name; server 0, DHCP's, is besides
#define NTP_HOST_SIZE 104 // a server's name, with the NUL

// The longest poll interval, s.
#define NTP_INTERVAL_MIN 128
#define NTP_INTERVAL_MAX 86400

#define NTP_ASYMMETRY_MAX_US 10000
#define NTP_OFFSET_MAX_US    10000

// The server DHCP offers (option 42), as server 0: left out, one server among
// the others, or followed alone while it agrees with them.
typedef enum
{
    NTP_DHCP_DISABLED = 0,
    NTP_DHCP_ENABLED = 1,
    NTP_DHCP_PREFERRED = 2,
} NtpDhcpMode;

// As declared, before anything is set: no servers, the longest poll 512 s, no
// PPS and no compensation.
typedef struct NtpConfig
{
    // Servers 1 to NTP_SERVERS, by name or address; NULL or "" for none.
    // Copied: the strings need not outlive the call.
    const char *server[NTP_SERVERS] = {};
    NtpDhcpMode dhcp = NTP_DHCP_DISABLED;
    uint32_t interval_s = 512; // the longest poll interval: each server's adapts up to it
    // Added to every sample's offset (UTC - local), us, + = the clock later:
    // for the ESP's own end of every path.
    int32_t asymmetry_us = 0;
    // The same on top for one server's path, by server number, 0 DHCP's.
    int32_t offset_us[NTP_SERVERS + 1] = {};
    // Read at the start only (ntp_init()):
    // The pin for a pulse on every UTC second (pps_output.h), -1 for none. Its
    // edges are what ntp_take_edge() reports.
    int pps_pin = -1;
    // What corrects the clock between polls (ntp_compensation.h), NULL for
    // nothing. Not copied: it must stay as it is.
    const NtpCompensation *compensation = NULL;
} NtpConfig;

#endif // NTP_CONFIG_H

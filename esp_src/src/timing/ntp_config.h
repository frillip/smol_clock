/*
 * What the NTP client (ntp.h) is told: the servers, how often to poll, and
 * the corrections. It knows nothing of where these are kept: the clock's
 * settings are turned into one by settings/ntp_settings.h.
 */
#ifndef NTP_CONFIG_H
#define NTP_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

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

typedef struct
{
    // Servers 1 to NTP_SERVERS, by name or address; NULL or "" for none.
    // Copied: the strings need not outlive the call.
    const char *server[NTP_SERVERS];
    NtpDhcpMode dhcp;
    uint32_t interval_s; // the longest poll interval: each server's adapts up to it
    // Added to every sample's offset (UTC - local), us, + = the clock later:
    // for the ESP's own end of every path.
    int32_t asymmetry_us;
    // The same on top for one server's path, by server number, 0 DHCP's.
    int32_t offset_us[NTP_SERVERS + 1];
    // The crystal's temperature compensation (temp_comp.h): on or off, and the
    // coefficient set by hand, ppb/C, or TEMP_COMP_NOT_SET.
    bool temp_comp;
    int32_t temp_comp_ppb_per_c;
    // What it learnt before, and from how many estimates (0: nothing). Read
    // at the start only: from then on it is what ntp_take_learnt() gives.
    int32_t temp_comp_learnt_ppb_per_c;
    int32_t temp_comp_learnt_estimates;
} NtpConfig;

#endif // NTP_CONFIG_H

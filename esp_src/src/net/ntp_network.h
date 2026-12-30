/*
 * How the clock's NTP client finds its servers (SmolTime's smol_time_network.h):
 * as HTTPS does (net_connect.h), so that each learns from the other which of IPv6
 * and IPv4 works, and with the server DHCP offers (dhcp_ntp.h).
 */
#ifndef NTP_NETWORK_H
#define NTP_NETWORK_H

#include <smol_time_network.h>

extern const SmolTimeNetwork ntp_network;

#endif // NTP_NETWORK_H

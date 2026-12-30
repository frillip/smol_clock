/*
 * How the NTP client finds its servers: a set of functions, so that a sketch that
 * already chooses between IPv6 and IPv4, or knows of a server of its own, can say
 * so (SmolTimeConfig network). None given, smol_time_network_builtin serves: the
 * name looked up by lwIP, IPv6 first while there is a global IPv6 address, and no
 * DHCP server.
 *
 * To change only some of it, start from a copy of the built-in:
 *
 *   static SmolTimeNetwork network = smol_time_network_builtin;
 *   network.dhcp_server = my_dhcp_server;
 *   config.network = &network;
 */
#ifndef SMOL_TIME_NETWORK_H
#define SMOL_TIME_NETWORK_H

#include <Arduino.h>
#include <stdbool.h>

#define SMOL_TIME_ADDRESSES 2 // the most for one name: one per family

typedef struct
{
    // host's addresses in the order to try them, host a name or an address:
    // the count, 0 if none. Called in the client's own task, so it may block, and
    // must be safe beside whatever else the sketch does. Never NULL.
    int (*resolve)(const char *host, IPAddress addresses[SMOL_TIME_ADDRESSES], void *context);
    // The rest are called from smol_time_client_service(), so should be quick, and
    // may be NULL.
    // How a poll of address went: worked is false if nothing came back at all.
    void (*note_result)(const IPAddress &address, bool worked, void *context);
    // True while an IPv6 address is expected but not there yet. The first poll on a
    // link waits for it, 15 s at most: started on IPv4, the frequency would be learnt on
    // one path and continued on another. NULL: no waiting.
    bool (*ipv6_pending)(void *context);
    // The NTP server DHCP offers now, false if none. NULL: there is no server 0,
    // whatever SmolTimeConfig dhcp says.
    bool (*dhcp_server)(IPAddress *address, void *context);
    void *context; // passed to each
} SmolTimeNetwork;

extern const SmolTimeNetwork smol_time_network_builtin;

#endif // SMOL_TIME_NETWORK_H

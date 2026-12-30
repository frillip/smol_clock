/*
 * NTP client: one poll is a burst of SMOL_TIME_REQUEST_BURST exchanges with the
 * server, SMOL_TIME_REQUEST_SPACING_MS apart, run in its own task so the network
 * never blocks the main loop. The exchange with the shortest round trip is
 * the poll's sample (the least queueing, so the least asymmetry).
 *
 * The server's name is looked up here too, as a job of its own
 * (smol_time_request_resolve), so a slow or unanswered DNS query never holds up
 * the main loop either: both families, the preferred first (smol_time_network.h);
 * smol_time_client.cpp polls the preferred family's address, and the other's if that
 * one never answers. (Until esp32 core 3.3.13, Network.hostByName(), used
 * by HTTPClient in the loop task, called lwIP's dns_clear_cache() without
 * the TCPIP core lock, aborting a query pending here: lwIP asserted, the
 * ESP restarted. Every lookup was in the loop task to avoid it. Fixed by
 * arduino-esp32 #13092, which takes the lock.)
 *
 * T1 and T4 are esp_timer microseconds, as close to the wire as lwIP lets
 * them be (2026-11-11, was around sendto and recvfrom): T1 once udp_sendto
 * has handed the request to the Wi-Fi driver, T4 in lwIP's own task as the
 * reply arrives, before the client task is woken. The requests carry DSCP
 * EF, so Wi-Fi with WMM queues them ahead of bulk traffic.
 */
#ifndef SMOL_TIME_REQUEST_H
#define SMOL_TIME_REQUEST_H

#include <stdbool.h>
#include <stdint.h>

#include "smol_time_clock.h"
#include "smol_time_network.h"
#include "smol_time_packet.h"

#define SMOL_TIME_REQUEST_BURST      4
#define SMOL_TIME_REQUEST_SPACING_MS 2000
#define SMOL_TIME_REQUEST_TIMEOUT_MS 1000
#define SMOL_TIME_REQUEST_DSCP       46 // EF, expedited forwarding (TOS 0xB8)

typedef struct
{
    bool ok;               // at least one good exchange
    SmolTimeClockSample sample; // the best one
    uint8_t replies;       // good exchanges in the burst
    bool dns_failed;       // set by the caller (smol_time_client.cpp)
    SmolTimeReplyResult last_result;
    // The server's identity (smol_time_packet.h) at the burst's first good reply
    // and its last: two servers are compared at whichever were nearest.
    SmolTimeIdentity first;
    SmolTimeIdentity last;
    char kiss[5];     // kiss code, if the server sent one
    char address[48]; // the server's address as used: 192.0.2.10, 2001:db8::123
} SmolTimePollResult;

// A server's address: IPv4 (the first 4 bytes, network order) or IPv6 (16
// bytes, and the zone of a link-local one).
typedef struct
{
    bool ipv6;
    uint8_t bytes[16];
    uint8_t zone;
} SmolTimeAddress;

typedef struct
{
    uint32_t polls;
    uint32_t good_polls;
    uint32_t exchanges;
    uint32_t timeouts;
    uint32_t rejected[SMOL_TIME_REPLY_COUNT];
} SmolTimeRequestStats;

// The task, looking names up by network's resolve, which must stay as it is.
void smol_time_request_init(const SmolTimeNetwork *network);
// Starts a poll of the server at address unless one is running. False if
// one is running.
bool smol_time_request_poll(const SmolTimeAddress *address);
bool smol_time_request_busy(void);
// Starts a lookup of host's addresses (SmolTimeNetwork resolve) unless a poll or lookup
// is running. False if one is (or host is too long).
bool smol_time_request_resolve(const char *host);
// A finished lookup's addresses, once, the preferred first; count 0 if the
// name did not resolve.
bool smol_time_request_take_addresses(IPAddress addresses[SMOL_TIME_ADDRESSES], int *count);
// The result of a finished poll, once.
bool smol_time_request_take(SmolTimePollResult *result);
const SmolTimeRequestStats *smol_time_request_stats(void);

#endif // SMOL_TIME_REQUEST_H

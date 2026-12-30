#include "ntp_network.h"

#include "dhcp_ntp.h"
#include "net_connect.h"

static_assert(NET_ADDRESSES == SMOL_TIME_ADDRESSES, "net_resolve() fills the client's array");

static int resolve(const char *host, IPAddress addresses[SMOL_TIME_ADDRESSES], void *)
{
    return net_resolve(host, addresses);
}

static void note_result(const IPAddress &address, bool worked, void *)
{
    net_note_result(address, worked);
}

static bool ipv6_pending(void *)
{
    return net_ipv6_allowed() && !net_ipv6_ready();
}

static bool dhcp_server(IPAddress *address, void *)
{
    return dhcp_ntp_server(address);
}

const SmolTimeNetwork ntp_network = {resolve, note_result, ipv6_pending, dhcp_server, NULL};

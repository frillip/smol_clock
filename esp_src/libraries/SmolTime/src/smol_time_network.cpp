#include "smol_time_network.h"

#include <esp_netif.h>
#include <lwip/netdb.h>
#include <string.h>

// One family's address for host, if it has one.
static bool look_up(const char *host, int family, IPAddress *address)
{
    struct addrinfo hints;
    struct addrinfo *found = NULL;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;
    if (lwip_getaddrinfo(host, NULL, &hints, &found) != 0 || found == NULL)
    {
        return false;
    }
    if (family == AF_INET6)
    {
        const struct sockaddr_in6 *six = (const struct sockaddr_in6 *)found->ai_addr;

        *address = IPAddress(IPv6, six->sin6_addr.s6_addr, (uint8_t)six->sin6_scope_id);
    }
    else
    {
        const struct sockaddr_in *four = (const struct sockaddr_in *)found->ai_addr;

        *address = IPAddress(four->sin_addr.s_addr);
    }
    lwip_freeaddrinfo(found);
    return true;
}

// Without a global IPv6 address of our own, IPv6 servers could not be reached.
static bool have_global_ipv6(void)
{
    esp_netif_t *netif = esp_netif_get_default_netif();
    esp_ip6_addr_t address;

    return netif != NULL && esp_netif_get_ip6_global(netif, &address) == ESP_OK;
}

static int resolve(const char *host, IPAddress addresses[SMOL_TIME_ADDRESSES], void *context)
{
    int count = 0;

    (void)context;
    if (addresses[0].fromString(host))
    {
        return 1; // an address already
    }
    if (have_global_ipv6() && look_up(host, AF_INET6, &addresses[count]))
    {
        count++;
    }
    if (look_up(host, AF_INET, &addresses[count]))
    {
        count++;
    }
    return count;
}

const SmolTimeNetwork smol_time_network_builtin = {resolve, NULL, NULL, NULL, NULL};

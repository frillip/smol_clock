/*
 * smol_time_network_builtin: what a name resolves to, with and without a global
 * IPv6 address of our own.
 */
#include <stdio.h>
#include <string.h>

#include <esp_netif.h>
#include <lwip/netdb.h>
#include <smol_time_network.h>

static int failures, checks;
#define CHECK(cond)                                          \
    do                                                       \
    {                                                        \
        checks++;                                            \
        if (!(cond))                                         \
        {                                                    \
            failures++;                                      \
            printf("  FAIL line %d: %s\n", __LINE__, #cond); \
        }                                                    \
    } while (0)

// ---- lwIP and the interface --------------------------------------------------------

static bool global_ipv6;
static bool has_ipv6; // the name has an address of each family
static bool has_ipv4;
static int lookups;
static int unfreed;

esp_netif_t *esp_netif_get_default_netif(void)
{
    static esp_netif_t interface;

    return &interface;
}

esp_err_t esp_netif_get_ip6_global(esp_netif_t *, esp_ip6_addr_t *)
{
    return global_ipv6 ? ESP_OK : ESP_FAIL;
}

int lwip_getaddrinfo(const char *, const char *, const struct addrinfo *hints,
                     struct addrinfo **result)
{
    static struct sockaddr_in four;
    static struct sockaddr_in6 six;
    static struct addrinfo found;

    lookups++;
    if (!(hints->ai_family == AF_INET6 ? has_ipv6 : has_ipv4))
    {
        return EAI_NONAME;
    }
    four.sin_addr.s_addr = htonl(0xC0000209); // 192.0.2.9
    six.sin6_addr.s6_addr[0] = 0x20;
    six.sin6_addr.s6_addr[15] = 9;
    found.ai_addr =
        hints->ai_family == AF_INET6 ? (struct sockaddr *)&six : (struct sockaddr *)&four;
    *result = &found;
    unfreed++;
    return 0;
}

void lwip_freeaddrinfo(struct addrinfo *)
{
    unfreed--;
}

int main(void)
{
    const SmolTimeNetwork *network = &smol_time_network_builtin;
    IPAddress addresses[SMOL_TIME_ADDRESSES];

    printf("Built in: a lookup, and nothing else\n");
    CHECK(network->resolve != NULL && network->note_result == NULL &&
          network->ipv6_pending == NULL && network->dhcp_server == NULL);

    printf("An address is itself, without a lookup\n");
    CHECK(network->resolve("192.0.2.7", addresses, NULL) == 1 && lookups == 0);
    CHECK(addresses[0] == IPAddress(IPv4, 7));

    printf("Both families: IPv6 first, but only with a global address of our own\n");
    has_ipv4 = has_ipv6 = true;
    CHECK(network->resolve("both.example", addresses, NULL) == 1 &&
          addresses[0] == IPAddress(IPv4, 9));
    CHECK(lookups == 1); // IPv6 not even asked for
    global_ipv6 = true;
    CHECK(network->resolve("both.example", addresses, NULL) == 2 && addresses[0].type() == IPv6 &&
          addresses[0][15] == 9 && addresses[1] == IPAddress(IPv4, 9));

    printf("One family, or neither\n");
    has_ipv6 = false;
    CHECK(network->resolve("four.example", addresses, NULL) == 1 &&
          addresses[0] == IPAddress(IPv4, 9));
    has_ipv4 = false;
    has_ipv6 = true;
    CHECK(network->resolve("six.example", addresses, NULL) == 1 && addresses[0].type() == IPv6);
    has_ipv6 = false;
    CHECK(network->resolve("none.example", addresses, NULL) == 0);
    CHECK(unfreed == 0);

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

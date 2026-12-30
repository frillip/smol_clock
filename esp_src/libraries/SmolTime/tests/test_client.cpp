/*
 * The client by itself, as a sketch uses it: SmolTime.h, a struct and two calls.
 * It is linked with the library's own files only, and fakes for the two that need
 * the ESP32's network stack and timer (smol_time_request, smol_time_pps). How it
 * chooses and combines servers over days is tested in Smol Clock (tests/ntp).
 */
#include <stdio.h>
#include <string.h>

#include <SmolTime.h>
#include <esp_netif.h>
#include <lwip/netdb.h>
#include <smol_time_pps.h>
#include <smol_time_request.h>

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

uint32_t fake_millis;
int64_t fake_now_us = 1000000;
static const int64_t TRUTH_US = 1800000000LL * 1000000; // UTC - local

int fake_settimeofday(const struct timeval *, const void *)
{
    return 0;
}

// ---- The request task: answers at once ------------------------------------------------

static const SmolTimeNetwork *network; // as given to it
static SmolTimeRequestStats stats;
static SmolTimePollResult result;
static bool have_result;
static IPAddress looked_up[SMOL_TIME_ADDRESSES];
static int looked_up_count;
static bool have_addresses;
static uint32_t polls[10]; // by the address's last byte
static bool silent[10];

void smol_time_request_init(const SmolTimeNetwork *lookups)
{
    network = lookups;
}

bool smol_time_request_poll(const SmolTimeAddress *address)
{
    uint8_t last = address->bytes[address->ipv6 ? 15 : 3];

    result = SmolTimePollResult();
    polls[last]++;
    if (!silent[last])
    {
        result.ok = true;
        result.sample.local_us = fake_now_us;
        result.sample.offset_us = TRUTH_US;
        result.sample.delay_us = 2000;
        result.sample.stratum = 1;
    }
    have_result = true;
    return true;
}

bool smol_time_request_busy(void)
{
    return false;
}

bool smol_time_request_resolve(const char *host)
{
    looked_up_count = network->resolve(host, looked_up, network->context);
    have_addresses = true;
    return true;
}

bool smol_time_request_take_addresses(IPAddress addresses[SMOL_TIME_ADDRESSES], int *count)
{
    bool ready = have_addresses;

    for (int index = 0; index < looked_up_count; index++)
    {
        addresses[index] = looked_up[index];
    }
    *count = looked_up_count;
    have_addresses = false;
    return ready;
}

bool smol_time_request_take(SmolTimePollResult *destination)
{
    bool ready = have_result;

    *destination = result;
    have_result = false;
    return ready;
}

const SmolTimeRequestStats *smol_time_request_stats(void)
{
    return &stats;
}

// lwIP, for the built-in lookup: given addresses only here.
esp_netif_t *esp_netif_get_default_netif(void)
{
    return NULL;
}

esp_err_t esp_netif_get_ip6_global(esp_netif_t *, esp_ip6_addr_t *)
{
    return ESP_FAIL;
}

int lwip_getaddrinfo(const char *, const char *, const struct addrinfo *, struct addrinfo **)
{
    return EAI_NONAME;
}

void lwip_freeaddrinfo(struct addrinfo *)
{
}

// ---- The PPS: not run -----------------------------------------------------------------

bool smol_time_pps_init(int)
{
    return true;
}

void smol_time_pps_start(int64_t, int32_t)
{
}

void smol_time_pps_plan(int64_t, int32_t)
{
}

bool smol_time_pps_take(SmolTimePpsEdge *)
{
    return false;
}

// ---- A sketch's own functions ---------------------------------------------------------

static int own_context;
static bool contexts_right = true;
static bool pending;
static bool offered;
static int noted_worked, noted_failed;

// two.example has 2001:db8::3, then 192.0.2.4.
static int own_resolve(const char *, IPAddress addresses[SMOL_TIME_ADDRESSES], void *context)
{
    contexts_right = contexts_right && context == &own_context;
    addresses[0] = IPAddress(IPv6, 3);
    addresses[1] = IPAddress(IPv4, 4);
    return 2;
}

static void own_note(const IPAddress &, bool worked, void *context)
{
    contexts_right = contexts_right && context == &own_context;
    (worked ? noted_worked : noted_failed)++;
}

static bool own_pending(void *context)
{
    contexts_right = contexts_right && context == &own_context;
    return pending;
}

static bool own_dhcp(IPAddress *address, void *context)
{
    contexts_right = contexts_right && context == &own_context;
    *address = IPAddress(IPv4, 5);
    return offered;
}

// ---- Running it -----------------------------------------------------------------------

static SmolTimeClient client;

static void run_s(int seconds)
{
    for (int second = 0; second < seconds; second++)
    {
        fake_now_us += 1000000;
        fake_millis += 1000;
        smol_time_client_service(&client, true);
        smol_time_client_service(&client, true); // the result, taken
    }
}

int main(void)
{
    SmolTimeConfig config;
    SmolTimeStatus status;
    SmolTimeSourceStatus source;
    uint32_t utc;

    printf("One server by address, everything else as declared\n");
    config.server[0] = "192.0.2.1";
    CHECK(smol_time_client_init(&client, &config));
    CHECK(network == &smol_time_network_builtin);
    CHECK(!smol_time_client_utc_now(&client, &utc));
    run_s(3);
    CHECK(polls[1] == 1 && smol_time_client_is_synced(&client));
    CHECK(smol_time_client_utc_now(&client, &utc) &&
          utc == (uint32_t)((fake_now_us + TRUTH_US) / 1000000));

    printf("DHCP's server asked for, with nothing to say what it is: there is no server 0\n");
    config.dhcp = SMOL_TIME_DHCP_PREFERRED;
    CHECK(smol_time_client_configure(&client, &config));
    run_s(3);
    smol_time_client_status(&client, &status);
    CHECK(status.servers == 1 && !smol_time_client_source_status(&client, 0, &source));

    printf("Functions without a lookup are refused\n");
    SmolTimeNetwork own = smol_time_network_builtin;
    own.resolve = NULL;
    config.network = &own;
    CHECK(!smol_time_client_init(&client, &config));

    printf("A sketch's own: the first poll waits for IPv6, 15 s at most\n");
    own = {own_resolve, own_note, own_pending, own_dhcp, &own_context};
    config.server[0] = "two.example";
    CHECK(smol_time_client_init(&client, &config) && network == &own);
    smol_time_client_service(&client, false); // the link down, then up
    pending = true;
    run_s(14);
    CHECK(polls[3] == 0);
    run_s(4);
    CHECK(polls[3] == 1 && noted_worked == 1 && noted_failed == 0);

    printf("... DHCP's server once there is one\n");
    CHECK(polls[5] == 0);
    offered = true;
    run_s(3);
    CHECK(polls[5] == 1 && smol_time_client_source_status(&client, 0, &source));

    printf("... and the other family when one is silent, both noted\n");
    silent[3] = true;
    noted_worked = noted_failed = 0;
    offered = false;
    run_s(200);
    CHECK(polls[4] >= 1 && noted_failed >= 1 && noted_worked >= 1);
    CHECK(contexts_right);

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

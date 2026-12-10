#include "net_connect.h"

#include <WiFi.h>
#include <lwip/netdb.h>
#include <string.h>

#include "../util/time_text.h"
#include "../version.h"

enum
{
    FAMILY_IPV6 = 0,
    FAMILY_IPV4,
    FAMILIES
};

typedef struct
{
    bool failed;
    uint32_t failed_ms;
    uint32_t failures;
} Family;

static Family families[FAMILIES];
// Lookups run in the NTP client's task as well as the loop's (both read and
// clear the holds; the loop notes results): a few words, under a spinlock.
static portMUX_TYPE families_lock = portMUX_INITIALIZER_UNLOCKED;

static int family_of(const IPAddress &address)
{
    return address.type() == IPv6 ? FAMILY_IPV6 : FAMILY_IPV4;
}


static bool held(int family)
{
    Family *state = &families[family];

    if (state->failed && millis() - state->failed_ms >= NET_FAMILY_HOLD_MS)
    {
        state->failed = false;
    }
    return state->failed;
}


// IPv6 first, unless it failed lately and IPv4 has not failed since.
static bool prefer_ipv6(void)
{
    bool prefer;

    portENTER_CRITICAL(&families_lock);
    prefer = !held(FAMILY_IPV6) ||
             (held(FAMILY_IPV4) &&
              (int32_t)(families[FAMILY_IPV4].failed_ms - families[FAMILY_IPV6].failed_ms) > 0);
    portEXIT_CRITICAL(&families_lock);
    return prefer;
}


// One family's address for host, if it has one.
static bool lookup(const char *host, int family, IPAddress *address)
{
    struct addrinfo hints;
    struct addrinfo *result = NULL;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = family == FAMILY_IPV6 ? AF_INET6 : AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (lwip_getaddrinfo(host, "0", &hints, &result) != 0 || result == NULL)
    {
        return false;
    }
    if (result->ai_family == AF_INET6)
    {
        const struct sockaddr_in6 *six = (const struct sockaddr_in6 *)result->ai_addr;
        *address = IPAddress(IPv6, six->sin6_addr.s6_addr, (uint8_t)six->sin6_scope_id);
    }
    else
    {
        const struct sockaddr_in *four = (const struct sockaddr_in *)result->ai_addr;
        *address = IPAddress(four->sin_addr.s_addr);
    }
    lwip_freeaddrinfo(result);
    return true;
}


// The wifi ipv6 setting (net_set_ipv6_allowed).
static volatile bool ipv6_allowed = true;


int net_resolve(const char *host, IPAddress addresses[NET_ADDRESSES])
{
    IPAddress ipv6;
    IPAddress ipv4;
    bool have_ipv6;
    bool have_ipv4;
    int count = 0;

    // A literal, IPv6 bracketed or not.
    if (host[0] == '[')
    {
        char literal[48];
        size_t length = strcspn(host + 1, "]");

        if (host[1 + length] == ']' && host[2 + length] == '\0' && length < sizeof(literal))
        {
            memcpy(literal, host + 1, length);
            literal[length] = '\0';
            if (addresses[0].fromString(literal) && addresses[0].type() == IPv6)
            {
                return ipv6_allowed ? 1 : 0;
            }
        }
        return 0;
    }
    if (addresses[0].fromString(host))
    {
        // An IPv6 literal with IPv6 off: no address.
        return addresses[0].type() == IPv6 && !ipv6_allowed ? 0 : 1;
    }
    // Without a global IPv6 address of our own, IPv6 could not be reached.
    have_ipv6 = net_ipv6_ready() && lookup(host, FAMILY_IPV6, &ipv6);
    have_ipv4 = lookup(host, FAMILY_IPV4, &ipv4);
    if (have_ipv6 && (prefer_ipv6() || !have_ipv4))
    {
        addresses[count++] = ipv6;
        have_ipv6 = false;
    }
    if (have_ipv4)
    {
        addresses[count++] = ipv4;
    }
    if (have_ipv6)
    {
        addresses[count++] = ipv6;
    }
    return count;
}


void net_set_ipv6_allowed(bool allowed)
{
    ipv6_allowed = allowed;
}


bool net_ipv6_allowed(void)
{
    return ipv6_allowed;
}


bool net_ipv6_ready(void)
{
    return ipv6_allowed && WiFi.STA.hasGlobalIPv6();
}


void net_note_result(const IPAddress &address, bool worked)
{
    Family *state = &families[family_of(address)];
    uint32_t now = millis();

    portENTER_CRITICAL(&families_lock);
    if (worked)
    {
        state->failed = false;
    }
    else
    {
        state->failed = true;
        state->failed_ms = now;
        state->failures++;
    }
    portEXIT_CRITICAL(&families_lock);
}


// The host and port of url: scheme://host[:port]/..., host a name, an IPv4
// literal or a bracketed IPv6 one. False if it is none of those.
static bool parse_url(const char *url, char *host, size_t size, uint16_t *port, bool *secure)
{
    const char *start;
    const char *end;
    const char *colon = NULL;
    size_t length;

    if (strncmp(url, "https://", 8) == 0)
    {
        *secure = true;
        *port = 443;
        start = url + 8;
    }
    else if (strncmp(url, "http://", 7) == 0)
    {
        *secure = false;
        *port = 80;
        start = url + 7;
    }
    else
    {
        return false;
    }
    if (*start == '[')
    {
        start++;
        end = strchr(start, ']');
        if (end == NULL)
        {
            return false;
        }
        if (end[1] == ':')
        {
            colon = end + 1;
        }
    }
    else
    {
        end = start + strcspn(start, ":/?#");
        if (*end == ':')
        {
            colon = end;
        }
    }
    length = (size_t)(end - start);
    if (length == 0 || length >= size)
    {
        return false;
    }
    memcpy(host, start, length);
    host[length] = '\0';
    if (colon != NULL)
    {
        long value = strtol(colon + 1, NULL, 10);
        if (value <= 0 || value > 65535)
        {
            return false;
        }
        *port = (uint16_t)value;
    }
    return true;
}


bool net_http_connect(NetworkClientSecure &secure, NetworkClient &plain, const char *url,
                      const char *ca, uint32_t timeout_ms, IPAddress *used, NetTiming *timing)
{
    IPAddress addresses[NET_ADDRESSES];
    NetTiming unused;
    char host[128];
    uint16_t port;
    bool tls;
    int count;
    int index;
    uint32_t mark;

    if (timing == NULL)
    {
        timing = &unused;
    }
    *timing = NetTiming(); // not memset: IPAddress has a vtable
    timing->have = true;
    timing->started_ms = millis();
    if (!parse_url(url, host, sizeof(host), &port, &tls))
    {
        return false;
    }
    count = net_resolve(host, addresses);
    timing->dns_ms = millis() - timing->started_ms;
    for (index = 0; index < count; index++)
    {
        bool connected;

        mark = millis();
        if (tls)
        {
            secure.setCACert(ca);
            secure.setConnectionTimeout(timeout_ms);
            // The host name for SNI and the certificate, whichever address.
            connected = secure.connect(addresses[index], port, host, ca, NULL, NULL) == 1;
            if (!connected)
            {
                timing->tls_text[index][0] = '\0';
                timing->tls_error[index] =
                    secure.lastError(timing->tls_text[index], sizeof(timing->tls_text[index]));
            }
        }
        else
        {
            connected = plain.connect(addresses[index], port, (int32_t)timeout_ms) == 1;
        }
        timing->address[index] = addresses[index];
        timing->connect_ms[index] = millis() - mark;
        timing->connected[index] = connected;
        timing->tried = (uint8_t)(index + 1);
        // Only the connection counts against a family: a server that then
        // refuses the request would refuse it on either.
        net_note_result(addresses[index], connected);
        if (connected)
        {
            *used = addresses[index];
            return true;
        }
    }
    return false;
}


static void print_ms(Stream *output, uint32_t ms)
{
    char text[TIME_NS_TEXT];

    time_format_ns(text, (int64_t)ms * 1000000, false);
    output->print(text);
}


void net_timing_end(NetTiming *timing)
{
    timing->total_ms = millis() - timing->started_ms;
}


void net_timing_print(Stream *output, const NetTiming *timing)
{
    output->printf("DNS ");
    print_ms(output, timing->dns_ms);
    for (int index = 0; index < timing->tried; index++)
    {
        output->printf(", %s ", timing->address[index].toString().c_str());
        if (!timing->connected[index])
        {
            output->printf("failed after ");
        }
        print_ms(output, timing->connect_ms[index]);
        if (!timing->connected[index] && timing->tls_error[index] != 0)
        {
            int code = timing->tls_error[index];

            output->printf(" (TLS %s0x%04X: %s)", code < 0 ? "-" : "",
                           (unsigned)(code < 0 ? -code : code), timing->tls_text[index]);
        }
    }
    if (timing->tried == 0)
    {
        output->printf(", no address");
    }
    else if (!timing->connected[timing->tried - 1] && timing->heap_largest != 0)
    {
        output->printf(", heap %lu B free, largest block %lu B",
                       (unsigned long)timing->heap_free, (unsigned long)timing->heap_largest);
    }
    if (timing->requested)
    {
        output->printf(", request ");
        print_ms(output, timing->request_ms);
    }
    if (timing->read_body)
    {
        output->printf(", body ");
        print_ms(output, timing->body_ms);
        output->printf(" (%lu B)", (unsigned long)timing->body_bytes);
    }
    output->printf(", ");
    print_ms(output, timing->total_ms);
    output->printf(" in all\n");
}


String net_url_host(const char *host)
{
    IPAddress literal;

    if (host[0] != '[' && literal.fromString(host) && literal.type() == IPv6)
    {
        return String("[") + host + "]";
    }
    return String(host);
}


void net_connect_print(Stream *output)
{
    static const char *const names[FAMILIES] = {"IPv6", "IPv4"};
    int family;

    Family copy[FAMILIES];
    bool is_held[FAMILIES];

    if (!ipv6_allowed)
    {
        output->printf("Prefer: IPv4 only (wifi ipv6 off)\n");
        return;
    }
    output->printf("Prefer: %s first", prefer_ipv6() ? "IPv6" : "IPv4");
    portENTER_CRITICAL(&families_lock);
    for (family = 0; family < FAMILIES; family++)
    {
        is_held[family] = held(family);
        copy[family] = families[family];
    }
    portEXIT_CRITICAL(&families_lock);
    for (family = 0; family < FAMILIES; family++)
    {
        if (is_held[family])
        {
            output->printf("; %s failed ", names[family]);
            time_print_duration(output, (millis() - copy[family].failed_ms) / 1000U);
            output->printf(" ago");
        }
        if (copy[family].failures != 0)
        {
            output->printf("; %s %lu failures", names[family],
                           (unsigned long)copy[family].failures);
        }
    }
    output->printf("\n");
}


void net_http_get(const char *url, const char *ca, uint32_t timeout_ms, int only_status,
                  HttpSink sink, void *context, NetGet *get, NetTiming *timing)
{
    NetworkClientSecure secure;
    NetworkClient plain;
    NetworkClient *client;
    HttpResponse response;
    IPAddress address;
    char request[512];
    uint8_t buffer[512];
    uint32_t mark;
    uint32_t last;
    HttpResponseResult state = HTTP_RESPONSE_MORE;

    *get = NetGet();
    get->result = NET_GET_BAD_URL;
    if (!http_request_build(url, ESP_USER_AGENT_STRING, request, sizeof(request)))
    {
        if (timing != NULL)
        {
            *timing = NetTiming();
        }
        return;
    }
    secure.setCACert(ca);
    if (!net_http_connect(secure, plain, url, ca, timeout_ms, &address, timing))
    {
        get->result = NET_GET_NO_CONNECTION;
        return;
    }
    get->have_address = true;
    get->address = address;
    client = strncmp(url, "https://", 8) == 0 ? (NetworkClient *)&secure : &plain;
    mark = millis();
    size_t length = strlen(request);
    if (client->write((const uint8_t *)request, length) != length)
    {
        client->stop();
        get->result = NET_GET_SEND_FAILED;
        return;
    }
    if (timing != NULL)
    {
        timing->requested = true;
    }
    http_response_start(&response, sink, context);
    response.only_status = only_status;
    last = millis();
    for (;;)
    {
        int available = client->available();

        if (available > 0)
        {
            int got = client->read(buffer, available < (int)sizeof(buffer) ? (size_t)available
                                                                           : sizeof(buffer));
            if (got > 0)
            {
                bool had_headers = response.headers_done;
                size_t used;

                state = http_response_feed(&response, buffer, (size_t)got, &used);
                last = millis();
                if (!had_headers && response.headers_done && timing != NULL)
                {
                    timing->request_ms = last - mark;
                    mark = last;
                }
                if (state != HTTP_RESPONSE_MORE)
                {
                    break;
                }
                continue;
            }
        }
        if (!client->connected())
        {
            state = http_response_closed(&response);
            break;
        }
        if (millis() - last > timeout_ms)
        {
            break; // state still MORE: a timeout
        }
        delay(2);
    }
    client->stop();
    get->status = response.status > 0 ? response.status : 0;
    get->body_bytes = response.body_bytes;
    if (timing != NULL)
    {
        if (response.headers_done)
        {
            timing->read_body = true;
            timing->body_ms = millis() - mark;
            timing->body_bytes = (uint32_t)response.body_bytes;
        }
        else
        {
            timing->request_ms = millis() - mark;
        }
    }
    switch (state)
    {
        case HTTP_RESPONSE_DONE: get->result = NET_GET_OK; break;
        case HTTP_RESPONSE_MORE: get->result = NET_GET_TIMEOUT; break;
        case HTTP_RESPONSE_SINK: get->result = NET_GET_SINK; break;
        default:
            get->result = NET_GET_RESPONSE;
            get->response = state;
            break;
    }
}


void net_get_describe(const NetGet *get, char *text, size_t size)
{
    switch (get->result)
    {
        case NET_GET_OK: snprintf(text, size, "HTTP %d", get->status); break;
        case NET_GET_BAD_URL: snprintf(text, size, "bad URL"); break;
        case NET_GET_NO_CONNECTION: snprintf(text, size, "no connection"); break;
        case NET_GET_SEND_FAILED: snprintf(text, size, "request not sent"); break;
        case NET_GET_TIMEOUT:
            snprintf(text, size, get->status != 0 ? "timed out in the body" : "no answer");
            break;
        case NET_GET_RESPONSE:
            snprintf(text, size, "%s", http_response_name(get->response));
            break;
        case NET_GET_SINK: snprintf(text, size, "write failed"); break;
        case NET_GET_CLOCK: snprintf(text, size, "the clock is not set yet"); break;
        default: snprintf(text, size, "?"); break;
    }
}

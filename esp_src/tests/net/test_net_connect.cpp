/*
 * Dual-stack fallback (src/net/net_connect.cpp) against a table resolver and
 * stand-in clients: the order addresses are tried in, IPv6 only with a
 * global address of our own, a failed family held back for an hour (and
 * given back once the other fails too), literals (IPv6 bracketed or not)
 * and URLs.
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/net/net_connect.h"
#include <WiFi.h>
#include <lwip/netdb.h>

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

uint32_t fake_millis = 1000;
FakeWiFi WiFi;
std::vector<std::string> fake_reachable;
std::vector<std::string> fake_tried;
std::string fake_sni;
uint16_t fake_port;
uint32_t fake_connect_fail_ms;
std::string fake_request;
std::string fake_response;
size_t fake_piece;
bool fake_server_closes = true;
uint32_t fake_response_wait_ms;

static bool collect(void *context, const uint8_t *data, size_t length)
{
    ((std::string *)context)->append((const char *)data, length);
    return true;
}


static bool refuse(void *, const uint8_t *, size_t)
{
    return false;
}
uint32_t fake_connect_ok_ms;
static uint32_t fake_lookup_ms; // each lookup's cost

// The names: dual has both, four only IPv4, six only IPv6.
static const struct
{
    const char *name;
    const char *ipv6;
    const char *ipv4;
} names[] = {
    {"dual.example", "2001:db8::1", "192.0.2.1"},
    {"four.example", NULL, "192.0.2.4"},
    {"six.example", "2001:db8::6", NULL},
};
static int lookups;

int lwip_getaddrinfo(const char *name, const char *service, const struct addrinfo *hints,
                     struct addrinfo **result)
{
    (void)service;
    lookups++;
    fake_millis += fake_lookup_ms;
    for (const auto &entry : names)
    {
        if (strcmp(entry.name, name) != 0)
            continue;
        const char *address = hints->ai_family == AF_INET6 ? entry.ipv6 : entry.ipv4;
        if (address == NULL)
            return EAI_NONAME;
        struct addrinfo *info = (struct addrinfo *)calloc(1, sizeof(*info));
        if (hints->ai_family == AF_INET6)
        {
            struct sockaddr_in6 *six = (struct sockaddr_in6 *)calloc(1, sizeof(*six));
            six->sin6_family = AF_INET6;
            strncpy((char *)six->sin6_addr.s6_addr, address, 15); // the stub's text
            info->ai_family = AF_INET6;
            info->ai_addr = (struct sockaddr *)six;
        }
        else
        {
            struct sockaddr_in *four = (struct sockaddr_in *)calloc(1, sizeof(*four));
            four->sin_family = AF_INET;
            inet_pton(AF_INET, address, &four->sin_addr);
            info->ai_family = AF_INET;
            info->ai_addr = (struct sockaddr *)four;
        }
        *result = info;
        return 0;
    }
    return EAI_NONAME;
}


void lwip_freeaddrinfo(struct addrinfo *info)
{
    free(info->ai_addr);
    free(info);
}


static std::string order(const char *host)
{
    IPAddress addresses[NET_ADDRESSES];
    int count = net_resolve(host, addresses);
    std::string text;

    for (int i = 0; i < count; i++)
        text += std::string(i ? " " : "") + addresses[i].toString().c_str();
    return text;
}


static bool connect_url(const char *url, IPAddress *used)
{
    NetworkClientSecure secure;
    NetworkClient plain;

    fake_tried.clear();
    return net_http_connect(secure, plain, url, "CA", 1000, used);
}


static std::string tried(void)
{
    std::string text;
    for (size_t i = 0; i < fake_tried.size(); i++)
        text += std::string(i ? " " : "") + fake_tried[i];
    return text;
}


int main(void)
{
    IPAddress used;
    Stream out;

    printf("Order\n");
    CHECK(order("dual.example") == "2001:db8::1 192.0.2.1");
    CHECK(order("four.example") == "192.0.2.4");
    CHECK(order("six.example") == "2001:db8::6");
    CHECK(order("none.example") == "");
    CHECK(order("192.0.2.9") == "192.0.2.9" && order("2001:db8::9") == "2001:db8::9");
    // An IPv6 literal may be bracketed, as in a URL; nothing else may.
    CHECK(order("[2001:db8::9]") == "2001:db8::9");
    CHECK(order("[192.0.2.9]") == "" && order("[2001:db8::9") == "" && order("[dual.example]") == "");
    WiFi.STA.global_ipv6 = false; // no global IPv6 address: IPv6 unreachable
    CHECK(order("dual.example") == "192.0.2.1" && order("six.example") == "");
    WiFi.STA.global_ipv6 = true;
    // IPv6 off (wifi ipv6 off): IPv4 only, at once, whatever the interface
    // has; an IPv6 literal gives no address.
    CHECK(net_ipv6_allowed());
    net_set_ipv6_allowed(false);
    CHECK(!net_ipv6_ready() && !net_ipv6_allowed());
    CHECK(order("dual.example") == "192.0.2.1" && order("six.example") == "");
    CHECK(order("2001:db8::9") == "" && order("[2001:db8::9]") == "" && order("192.0.2.9") == "192.0.2.9");
    {
        Stream off;

        net_connect_print(&off);
        CHECK(off.out == "Prefer: IPv4 only (wifi ipv6 off)\n");
    }
    net_set_ipv6_allowed(true);
    CHECK(net_ipv6_ready() && order("dual.example") == "2001:db8::1 192.0.2.1");

    printf("Fallback\n");
    fake_reachable = {"192.0.2.1"}; // IPv6 does not route
    CHECK(connect_url("https://dual.example/path", &used));
    CHECK(tried() == "2001:db8::1 192.0.2.1" && used.toString() == "192.0.2.1");
    CHECK(fake_sni == "dual.example" && fake_port == 443);
    // IPv6 is now held back: IPv4 first, for an hour.
    CHECK(order("dual.example") == "192.0.2.1 2001:db8::1");
    CHECK(connect_url("https://dual.example/", &used) && tried() == "192.0.2.1");
    fake_millis += NET_FAMILY_HOLD_MS - 1000U;
    CHECK(order("dual.example") == "192.0.2.1 2001:db8::1");
    fake_millis += 1000U;
    CHECK(order("dual.example") == "2001:db8::1 192.0.2.1");
    // IPv6 fails again; then IPv4 fails too, later: IPv6 back in front.
    CHECK(connect_url("https://dual.example/", &used) && tried() == "2001:db8::1 192.0.2.1");
    fake_millis += 5000U;
    fake_reachable = {"2001:db8::1"};
    CHECK(connect_url("https://dual.example/", &used) && tried() == "192.0.2.1 2001:db8::1");
    CHECK(used.toString() == "2001:db8::1");
    CHECK(order("dual.example") == "2001:db8::1 192.0.2.1");
    // IPv4 down, IPv6 up: the other way round works too.
    CHECK(connect_url("https://dual.example/", &used) && tried() == "2001:db8::1");
    fake_reachable = {};
    CHECK(!connect_url("https://dual.example/", &used) && tried() == "2001:db8::1 192.0.2.1");
    // Only an NTP poll's word: no reply on IPv4 holds IPv4 back.
    fake_millis += NET_FAMILY_HOLD_MS;
    IPAddress four;
    four.fromString("192.0.2.1");
    net_note_result(four, false);
    CHECK(order("dual.example") == "2001:db8::1 192.0.2.1");
    IPAddress six;
    six.fromString("2001:db8::1");
    net_note_result(six, false);
    CHECK(order("dual.example") == "192.0.2.1 2001:db8::1"); // IPv6 failed last
    net_note_result(four, true);
    CHECK(order("dual.example") == "192.0.2.1 2001:db8::1");
    net_connect_print(&out);
    printf("  %s", out.out.c_str());

    printf("URLs\n");
    fake_millis += NET_FAMILY_HOLD_MS;
    fake_reachable = {"192.0.2.1", "2001:db8::9", "192.0.2.9"};
    CHECK(connect_url("http://dual.example:8080/x", &used) && fake_port == 8080 && fake_sni == "");
    CHECK(connect_url("https://[2001:db8::9]:8443/x", &used) && tried() == "2001:db8::9" &&
          fake_port == 8443 && fake_sni == "2001:db8::9");
    CHECK(connect_url("https://192.0.2.9/x", &used) && tried() == "192.0.2.9");
    CHECK(!connect_url("ftp://dual.example/", &used) && tried() == "");
    CHECK(!connect_url("https:///x", &used) && !connect_url("https://[2001:db8::9/x", &used));
    CHECK(!connect_url("https://dual.example:0/", &used));
    CHECK(strcmp(net_url_host("2001:db8::9").c_str(), "[2001:db8::9]") == 0);
    CHECK(strcmp(net_url_host("dual.example").c_str(), "dual.example") == 0);
    CHECK(strcmp(net_url_host("192.0.2.9").c_str(), "192.0.2.9") == 0);

    printf("Timing: each part of a request\n");
    {
        NetworkClientSecure secure;
        NetworkClient plain;
        NetTiming timing;
        Stream text;

        fake_millis += 2 * NET_FAMILY_HOLD_MS; // nothing held
        fake_reachable = {"192.0.2.1"};        // IPv6 times out
        fake_lookup_ms = 12;
        fake_connect_fail_ms = 8000;
        fake_connect_ok_ms = 1412;
        CHECK(net_http_connect(secure, plain, "https://dual.example/", "CA", 8000, &used,
                               &timing));
        CHECK(timing.have && timing.dns_ms == 24 && timing.tried == 2);
        CHECK(!timing.connected[0] && timing.connect_ms[0] == 8000 &&
              timing.address[0].toString() == "2001:db8::1");
        CHECK(timing.connected[1] && timing.connect_ms[1] == 1412);
        // The caller's parts.
        timing.requested = true;
        timing.request_ms = 312;
        timing.read_body = true;
        timing.body_ms = 4812;
        timing.body_bytes = 2481;
        fake_millis += 312 + 4812;
        net_timing_end(&timing);
        CHECK(timing.total_ms == 24 + 8000 + 1412 + 312 + 4812);
        net_timing_print(&text, &timing);
        printf("  %s", text.out.c_str());
        CHECK(text.out == "DNS 24.00 ms, 2001:db8::1 failed after 8.000 s, 192.0.2.1 1.412 s, "
                          "request 312.0 ms, body 4.812 s (2481 B), 14.56 s in all\n");

        // A name that does not resolve: the lookup only.
        text.out.clear();
        CHECK(!net_http_connect(secure, plain, "https://none.example/", "CA", 8000, &used,
                                &timing));
        net_timing_end(&timing);
        net_timing_print(&text, &timing);
        printf("  %s", text.out.c_str());
        CHECK(text.out == "DNS 24.00 ms, no address, 24.00 ms in all\n");

        // A handshake refused: its TLS error shown with the address.
        text.out.clear();
        fake_reachable = {};
        fake_connect_fail_ms = 41;
        fake_tls_error = -0x2700;
        fake_tls_text = "X509 - Certificate verification failed, e.g. CRL, CA or signature check failed";
        CHECK(!net_http_connect(secure, plain, "https://dual.example/", "CA", 8000, &used,
                                &timing));
        net_timing_end(&timing);
        net_timing_print(&text, &timing);
        printf("  %s", text.out.c_str());
        CHECK(timing.tls_error[0] == -0x2700 && timing.tls_error[1] == -0x2700);
        CHECK(text.out.find("heap") == std::string::npos); // not known
        timing.heap_free = 61234;
        timing.heap_largest = 15348;
        text.out.clear();
        net_timing_print(&text, &timing);
        CHECK(text.out.find(", heap 61234 B free, largest block 15348 B, 106.0 ms in all\n") !=
              std::string::npos);
        CHECK(text.out.find("192.0.2.1 failed after 41.00 ms (TLS -0x2700: X509 - Certificate "
                            "verification failed, e.g. CRL, CA or signatu)") !=
              std::string::npos);
        fake_tls_error = 0;
        fake_lookup_ms = 0;
        fake_connect_fail_ms = 0;
        fake_connect_ok_ms = 0;
    }

    printf("GET without HTTPClient: the request at once, the response as it comes\n");
    {
        NetGet get;
        NetTiming timing;
        std::string body;
        char why[48];
        uint32_t started;

        fake_millis += 2 * NET_FAMILY_HOLD_MS;
        fake_reachable = {"192.0.2.1"};
        fake_connect_fail_ms = 8000;
        fake_connect_ok_ms = 1400;
        fake_response = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello";
        fake_piece = 3;
        fake_response_wait_ms = 50;
        fake_server_closes = true;
        net_http_get("https://dual.example/tz?lat=1", "CA", 8000, 0, collect, &body, &get, &timing);
        CHECK(get.result == NET_GET_OK && get.status == 200 && body == "hello" &&
              get.body_bytes == 5);
        CHECK(fake_request.rfind("GET /tz?lat=1 HTTP/1.1\r\nHost: dual.example\r\n", 0) == 0 &&
              fake_request.find("Connection: close\r\n\r\n") != std::string::npos);
        CHECK(get.have_address && get.address.toString() == "192.0.2.1" &&
              fake_sni == "dual.example");
        CHECK(timing.requested && timing.request_ms >= 50 &&
              timing.read_body && timing.body_bytes == 5);
        net_get_describe(&get, why, sizeof why);
        CHECK(strcmp(why, "HTTP 200") == 0);

        printf("  chunked, read whole\n");
        body.clear();
        fake_response = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n";
        fake_piece = 0;
        net_http_get("https://dual.example/", "CA", 8000, 0, collect, &body, &get, &timing);
        CHECK(get.result == NET_GET_OK && body == "abc");

        printf("  silent server: a timeout, after the headers and before\n");
        body.clear();
        fake_response = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc";
        fake_server_closes = false;
        started = fake_millis;
        net_http_get("https://dual.example/", "CA", 8000, 0, collect, &body, &get, &timing);
        net_get_describe(&get, why, sizeof why);
        CHECK(get.result == NET_GET_TIMEOUT && get.status == 200 && body == "abc" &&
              strcmp(why, "timed out in the body") == 0);
        // IPv6 failed just before, so IPv4 first: its connect, then 8 s of silence.
        CHECK(fake_millis - started >= 1400 + 8000 && fake_millis - started < 1400 + 8100);
        fake_response = "";
        net_http_get("https://dual.example/", "CA", 8000, 0, collect, &body, &get, &timing);
        net_get_describe(&get, why, sizeof why);
        CHECK(get.result == NET_GET_TIMEOUT && strcmp(why, "no answer") == 0);
        // Not tried before the clock is set (the network task's).
        get.result = NET_GET_CLOCK;
        net_get_describe(&get, why, sizeof why);
        CHECK(strcmp(why, "the clock is not set yet") == 0);

        printf("  only a 200's body: a 404's never reaches the sink\n");
        body.clear();
        fake_response = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\n\r\nnot found";
        net_http_get("https://dual.example/", "CA", 8000, 200, collect, &body, &get, &timing);
        CHECK(get.result == NET_GET_OK && get.status == 404 && body.empty());
        fake_response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
        net_http_get("https://dual.example/", "CA", 8000, 200, collect, &body, &get, &timing);
        CHECK(get.result == NET_GET_OK && get.status == 200 && body == "ok");

        printf("  cut short, refused by the sink, no connection, a bad URL\n");
        fake_server_closes = true;
        fake_response = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc";
        net_http_get("https://dual.example/", "CA", 8000, 0, collect, &body, &get, &timing);
        net_get_describe(&get, why, sizeof why);
        CHECK(get.result == NET_GET_RESPONSE && strcmp(why, "malformed response") == 0);
        fake_response = "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabc";
        net_http_get("https://dual.example/", "CA", 8000, 0, refuse, NULL, &get, &timing);
        CHECK(get.result == NET_GET_SINK);
        fake_reachable = {};
        net_http_get("https://dual.example/", "CA", 8000, 0, collect, &body, &get, &timing);
        CHECK(get.result == NET_GET_NO_CONNECTION && !get.have_address);
        net_http_get("ftp://dual.example/", "CA", 8000, 0, collect, &body, &get, &timing);
        CHECK(get.result == NET_GET_BAD_URL);
        fake_connect_fail_ms = 0;
        fake_connect_ok_ms = 0;
        fake_response_wait_ms = 0;
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

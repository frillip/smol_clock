/*
 * Dual-stack connections with fallback, as any dual-stack host makes them:
 * a name's IPv6 and IPv4 addresses are tried in turn, the preferred family
 * first, so a network whose IPv6 (or IPv4) does not route still works.
 *
 * IPv6 is preferred while there is a global IPv6 address (Wi-Fi's SLAAC),
 * unless an IPv6 connection or NTP poll failed within NET_FAMILY_HOLD_MS
 * and IPv4 has not failed since: then IPv4 goes first. A success clears its
 * family's failure. NTP and HTTP(S) share what is learnt, so a broken
 * family costs one timeout an hour, not one per request.
 *
 * Names are resolved here, one family at a time (lwip_getaddrinfo), by the
 * loop task (HTTP) and the NTP client's task (smol_time_request.h).
 */
#ifndef NET_CONNECT_H
#define NET_CONNECT_H

#include <Arduino.h>

#include "http_response.h"
#include <NetworkClientSecure.h>
#include <stdint.h>

#define NET_ADDRESSES      2                      // one per family
#define NET_FAMILY_HOLD_MS (60UL * 60UL * 1000UL) // 1 h
#define NET_TLS_TEXT       64                     // a TLS error's text, kept
#define NET_CLOCK_SET_S    1767225600UL           // 2026-01-01: before it, the clock is not set

// host's addresses in the order to try them: a literal as it is (IPv6
// bracketed or not), else its
// IPv6 address (only with a global IPv6 address of our own) and its IPv4
// address, preferred family first. The count, 0 if none resolved.
int net_resolve(const char *host, IPAddress addresses[NET_ADDRESSES]);

// The clock has a global IPv6 address (SLAAC done): until it has, names
// resolve to IPv4 only.
bool net_ipv6_ready(void);
// IPv6 allowed (the wifi ipv6 setting; on until set): off, nothing is
// looked up or tried over IPv6 and net_ipv6_ready() is false, at once,
// whatever addresses the interface still has until it reconnects.
void net_set_ipv6_allowed(bool allowed);
bool net_ipv6_allowed(void);

// How a connection or poll to address went: a failure holds its family back.
void net_note_result(const IPAddress &address, bool worked);

/*
 * How long a request's parts took, for finding where HTTPS stalls (tz -v,
 * the update messages): the lookup, each address tried (the TCP connect,
 * and for https the TLS handshake with it: the core does both in one
 * call), the request to its status line and headers, and the body.
 * net_http_connect fills the first parts; the caller the rest.
 */
typedef struct
{
    bool have;
    uint32_t started_ms;
    uint32_t dns_ms;
    uint8_t tried; // addresses tried
    IPAddress address[NET_ADDRESSES];
    uint32_t connect_ms[NET_ADDRESSES];
    bool connected[NET_ADDRESSES];
    // Why a secure connection failed: mbedTLS's error (negative; or the
    // socket's, as the core reports it) and its text, cut short. 0: none
    // reported (a plain connection, or a timeout).
    int tls_error[NET_ADDRESSES];
    char tls_text[NET_ADDRESSES][NET_TLS_TEXT];
    // The heap as the request began (the network task fills them), shown
    // when no address connected: a handshake needs some 40 KB, ~17 KB of it
    // in one block. 0: not known.
    uint32_t heap_free;
    uint32_t heap_largest;
    bool requested;      // the request was sent
    uint32_t request_ms; // sent to the status line and headers read
    bool read_body;
    uint32_t body_ms;
    uint32_t body_bytes;
    uint32_t total_ms;
} NetTiming;

// timing's parts on one line: "DNS 12 ms, 2001:db8::1 failed after 8.000 s,
// 192.0.2.1 1.412 s, request 312 ms, body 4.812 s (2481 B), 14.55 s in all".
// A failed secure connection with its TLS error: "192.0.2.1 failed after
// 41.00 ms (TLS -0x2700: X509 - Certificate verification failed, ...)".
void net_timing_print(Stream *output, const NetTiming *timing);
// The time since timing started, as its total.
void net_timing_end(NetTiming *timing);

/*
 * A GET of url, whole, without HTTPClient (stage 2 of moving HTTPS off
 * loop(), 2026-11-25): connected as net_http_connect does (each address in
 * the preferred order, TLS verified against ca for the URL's host name),
 * then the request (http_response.h) written at once, before anything is
 * read: a TLS connection left idle after its handshake was dropped at the
 * first availability check, so HTTPClient connected again by name, a
 * second handshake every time (2026-11-24/25, IPv4 and IPv6 alike). The
 * response is read as it arrives, the body to sink. timeout_ms is for the
 * connection and for each wait for more of the response. Blocks for the
 * whole request: run it in the network task (net_task.h).
 */
typedef enum
{
    NET_GET_OK,            // a whole response (any status: see status)
    NET_GET_BAD_URL,
    NET_GET_NO_CONNECTION, // no address, or none connected
    NET_GET_SEND_FAILED,
    NET_GET_TIMEOUT,       // nothing more for timeout_ms
    NET_GET_RESPONSE,      // malformed, cut short, a line too long
    NET_GET_SINK,          // the sink refused the body
    NET_GET_CLOCK,         // not tried: the clock is not set, so TLS could not check dates
} NetGetResult;

typedef struct
{
    NetGetResult result;
    HttpResponseResult response; // with NET_GET_RESPONSE
    int status;                  // the HTTP status, once read (else 0)
    uint64_t body_bytes;
    bool have_address;
    IPAddress address; // connected to
} NetGet;

// only_status: not 0, a response with another status ends after its
// headers, the sink never called (NET_GET_OK; status says which).
//
// TLS checks a certificate's dates against the system clock (time()):
// before it is set (NET_CLOCK_SET_S), every handshake fails as
// certificate verification (-0x2700). The network task does not try then
// (NET_GET_CLOCK), and net_task_start() sets the clock from the PIC's time
// when NTP has not (net_task.cpp).
void net_http_get(const char *url, const char *ca, uint32_t timeout_ms, int only_status,
                  HttpSink sink, void *context, NetGet *get, NetTiming *timing);
// Why a GET failed, or "HTTP <status>", in text.
void net_get_describe(const NetGet *get, char *text, size_t size);

// Connects for a GET of url (http:// or https://, a name, an IPv4 literal
// or a bracketed IPv6 one, an optional port) by the first of its addresses
// that answers: secure, verified against ca for the URL's host name, or
// plain. Then http.begin() on the same client and url reuses the
// connection. used: the address connected to. False if none answered.
bool net_http_connect(NetworkClientSecure &secure, NetworkClient &plain, const char *url,
                      const char *ca, uint32_t timeout_ms, IPAddress *used,
                      NetTiming *timing = NULL);

// host as it goes in a URL: an IPv6 literal in brackets, anything else as
// it is.
String net_url_host(const char *host);

// A family's state, for wifi -v: IPv6 or IPv4, whether held back, and how
// long ago it last failed (0 if not).
void net_connect_print(Stream *output);

#endif // NET_CONNECT_H

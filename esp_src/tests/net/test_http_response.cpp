// http_response: HTTP/1.1 responses fed as they might arrive, a byte at a
// time and whole, by Content-Length, chunked, and until closed.
#include <stdio.h>
#include <string.h>

#include <string>

#include "../../src/net/http_response.h"

static int failures, checks;

#define CHECK(cond)                                                          \
    do                                                                       \
    {                                                                        \
        checks++;                                                            \
        if (!(cond))                                                         \
        {                                                                    \
            failures++;                                                      \
            printf("  FAIL line %d: %s\n", __LINE__, #cond);                 \
        }                                                                    \
    } while (0)

static bool collect(void *context, const uint8_t *data, size_t length)
{
    ((std::string *)context)->append((const char *)data, length);
    return true;
}


static bool refuse(void *, const uint8_t *, size_t)
{
    return false;
}


typedef struct
{
    HttpResponseResult result;
    int status;
    std::string body;
    size_t used;   // of the whole text
    bool closed;   // the result came from http_response_closed
} Outcome;

// The text fed in pieces of step bytes (0: all at once), then closed if
// close and it still wants more.
static Outcome run(const std::string &text, size_t step, bool close)
{
    HttpResponse response;
    Outcome outcome;
    size_t at = 0;

    outcome.result = HTTP_RESPONSE_MORE;
    outcome.closed = false;
    http_response_start(&response, collect, &outcome.body);
    while (at < text.size() && outcome.result == HTTP_RESPONSE_MORE)
    {
        size_t length = step == 0 || at + step > text.size() ? text.size() - at : step;
        size_t used = 0;

        outcome.result =
            http_response_feed(&response, (const uint8_t *)text.data() + at, length, &used);
        at += used;
    }
    if (outcome.result == HTTP_RESPONSE_MORE && close)
    {
        outcome.result = http_response_closed(&response);
        outcome.closed = true;
    }
    outcome.status = response.status;
    outcome.used = at;
    return outcome;
}


// Every way of cutting the text up gives the same.
static bool same_every_way(const std::string &text, bool close, HttpResponseResult result,
                           int status, const std::string &body)
{
    for (size_t step = 0; step <= 7; step++)
    {
        Outcome outcome = run(text, step, close);

        if (outcome.result != result || outcome.status != status || outcome.body != body)
        {
            printf("  step %zu: %s, %d, \"%s\"\n", step, http_response_name(outcome.result),
                   outcome.status, outcome.body.c_str());
            return false;
        }
    }
    return true;
}


int main(void)
{
    printf("http_response: HTTP/1.1 responses as they arrive\n");

    printf("  Content-Length\n");
    CHECK(same_every_way("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                         "Content-Length: 11\r\n\r\n{\"a\": true}",
                         false, HTTP_RESPONSE_DONE, 200, "{\"a\": true}"));
    // Bytes after the body are not the response's.
    {
        Outcome outcome = run("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nokEXTRA", 0, false);
        CHECK(outcome.result == HTTP_RESPONSE_DONE && outcome.body == "ok" &&
              outcome.used == 40);
    }
    CHECK(same_every_way("HTTP/1.1 200 OK\r\ncontent-length:   0  \r\n\r\n", false,
                         HTTP_RESPONSE_DONE, 200, ""));
    CHECK(same_every_way("HTTP/1.0 404 Not Found\r\nContent-Length: 9\r\n\r\nnot found", false,
                         HTTP_RESPONSE_DONE, 404, "not found"));
    // Bare LF line ends too.
    CHECK(same_every_way("HTTP/1.1 200 OK\nContent-Length: 3\n\nabc", false, HTTP_RESPONSE_DONE,
                         200, "abc"));
    // Cut short: the connection closed before the length.
    CHECK(same_every_way("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc", true,
                         HTTP_RESPONSE_BAD, 200, "abc"));

    printf("  chunked\n");
    CHECK(same_every_way("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                         "5\r\nhello\r\n7;ext=1\r\n, world\r\n0\r\nX-Trailer: dropped\r\n\r\n",
                         false, HTTP_RESPONSE_DONE, 200, "hello, world"));
    CHECK(same_every_way("HTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked\r\nContent-Length: 99\r\n"
                         "\r\nA\r\n0123456789\r\n0\r\n\r\n",
                         false, HTTP_RESPONSE_DONE, 200, "0123456789"));
    CHECK(same_every_way("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhelloX\r\n",
                         false, HTTP_RESPONSE_BAD, 200, "hello"));
    CHECK(same_every_way("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n", false,
                         HTTP_RESPONSE_BAD, 200, ""));
    CHECK(same_every_way("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhel", true,
                         HTTP_RESPONSE_BAD, 200, "hel"));

    printf("  until the connection closes\n");
    CHECK(same_every_way("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nall of it", true,
                         HTTP_RESPONSE_DONE, 200, "all of it"));

    printf("  no body, and 100 Continue\n");
    CHECK(same_every_way("HTTP/1.1 304 Not Modified\r\nContent-Length: 50\r\n\r\n", false,
                         HTTP_RESPONSE_DONE, 304, ""));
    CHECK(same_every_way("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
                         "\r\nok",
                         false, HTTP_RESPONSE_DONE, 200, "ok"));

    printf("  only a given status's body\n");
    {
        HttpResponse response;
        std::string body;
        const char *text = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\n\r\nnot found";
        size_t used;

        http_response_start(&response, collect, &body);
        response.only_status = 200;
        CHECK(http_response_feed(&response, (const uint8_t *)text, strlen(text), &used) ==
                  HTTP_RESPONSE_DONE &&
              response.status == 404 && body.empty() && used == strlen(text) - 9);
    }

    printf("  refused\n");
    CHECK(same_every_way("SSH-2.0-OpenSSH_9.6\r\n", false, HTTP_RESPONSE_BAD, -1, ""));
    CHECK(same_every_way("HTTP/2 200\r\n\r\n", false, HTTP_RESPONSE_BAD, -1, ""));
    CHECK(same_every_way("HTTP/1.1 20 OK\r\n\r\n", false, HTTP_RESPONSE_BAD, -1, ""));
    CHECK(same_every_way("HTTP/1.1 200 OK\r\nContent-Length: 1x\r\n\r\n", false,
                         HTTP_RESPONSE_BAD, 200, ""));
    CHECK(same_every_way("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 3\r\n\r\n",
                         false, HTTP_RESPONSE_BAD, 200, ""));
    CHECK(same_every_way("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n", false,
                         HTTP_RESPONSE_BAD, 200, ""));
    CHECK(same_every_way("HTTP/1.1 200 OK\r\nX-Long: " + std::string(600, 'x') + "\r\n\r\n",
                         false, HTTP_RESPONSE_TOO_LONG, 200, ""));
    // Nothing at all before the close.
    CHECK(same_every_way("", true, HTTP_RESPONSE_BAD, 0, ""));

    printf("  a sink that refuses\n");
    {
        HttpResponse response;
        const char *text = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ndata";
        size_t used;

        http_response_start(&response, refuse, NULL);
        CHECK(http_response_feed(&response, (const uint8_t *)text, strlen(text), &used) ==
              HTTP_RESPONSE_SINK);
    }

    printf("  the request\n");
    {
        char request[256];

        CHECK(http_request_build("https://rubidium.darksky.io/smol_clock/api/v1/tzinfo?lat=51.5"
                                 "&lon=-0.1",
                                 "SMOL CLOCK V2/0.3.79", request, sizeof request));
        CHECK(strcmp(request, "GET /smol_clock/api/v1/tzinfo?lat=51.5&lon=-0.1 HTTP/1.1\r\n"
                              "Host: rubidium.darksky.io\r\n"
                              "User-Agent: SMOL CLOCK V2/0.3.79\r\n"
                              "Accept-Encoding: identity\r\n"
                              "Connection: close\r\n\r\n") == 0);
        CHECK(http_request_build("http://[2001:db8::1]:8080?x=1#frag", "a", request,
                                 sizeof request));
        CHECK(strncmp(request, "GET /?x=1 HTTP/1.1\r\nHost: [2001:db8::1]:8080\r\n", 46) == 0);
        CHECK(http_request_build("https://example.com", "a", request, sizeof request) &&
              strncmp(request, "GET / HTTP/1.1\r\n", 16) == 0);
        CHECK(!http_request_build("ftp://example.com/", "a", request, sizeof request));
        CHECK(!http_request_build("https:///path", "a", request, sizeof request));
        CHECK(!http_request_build("https://example.com/", "a", request, 40)); // does not fit
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

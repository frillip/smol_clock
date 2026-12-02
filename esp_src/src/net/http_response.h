#ifndef HTTP_RESPONSE_H
#define HTTP_RESPONSE_H

/*
 * An HTTP/1.1 response, read as its bytes arrive (portable, host-tested):
 * the status line, the headers, then the body by Content-Length, chunked
 * transfer coding, or until the connection closes. http_get.cpp feeds it
 * what each read returns; the body goes to a sink as it comes, so a
 * download never needs to be held whole.
 *
 * Only what a GET of ours needs: no 1xx responses but 100 skipped, no
 * trailers kept (read and dropped), header lines up to
 * HTTP_RESPONSE_LINE_BYTES, and no content codings (the request asks for
 * identity).
 */

#include <stddef.h>
#include <stdint.h>

#define HTTP_RESPONSE_LINE_BYTES 512

typedef enum
{
    HTTP_RESPONSE_MORE,     // give it more
    HTTP_RESPONSE_DONE,     // the whole response read
    HTTP_RESPONSE_BAD,      // not HTTP/1.x, or malformed
    HTTP_RESPONSE_TOO_LONG, // a line over HTTP_RESPONSE_LINE_BYTES
    HTTP_RESPONSE_SINK,     // the sink refused the body
} HttpResponseResult;

// Body bytes as they come; false stops the read (HTTP_RESPONSE_SINK).
typedef bool (*HttpSink)(void *context, const uint8_t *data, size_t length);

typedef enum
{
    HTTP_STATE_STATUS,
    HTTP_STATE_HEADERS,
    HTTP_STATE_BODY,       // Content-Length or until closed
    HTTP_STATE_CHUNK_SIZE, // chunked: the size line
    HTTP_STATE_CHUNK_DATA,
    HTTP_STATE_CHUNK_END,  // the CRLF after a chunk's data
    HTTP_STATE_TRAILERS,
    HTTP_STATE_DONE,
} HttpState;

typedef struct
{
    HttpState state;
    int status;             // the status code, once read
    bool chunked;
    bool have_length;
    uint64_t length;        // Content-Length
    uint64_t left;          // of the body, or of the chunk
    uint64_t body_bytes;    // given to the sink
    bool headers_done;      // the status line and headers read
    HttpSink sink;
    void *context;
    // Not 0: a response with another status ends after its headers, its
    // body never given to the sink (a download must not write an error
    // page into flash).
    int only_status;
    char line[HTTP_RESPONSE_LINE_BYTES];
    size_t line_length;
} HttpResponse;

void http_response_start(HttpResponse *response, HttpSink sink, void *context);
// The next bytes read from the connection; *used how many it took (the rest
// is beyond the response).
HttpResponseResult http_response_feed(HttpResponse *response, const uint8_t *data, size_t length,
                                      size_t *used);
// The connection closed: DONE if a body read until close ends here, BAD if
// the response was cut short.
HttpResponseResult http_response_closed(HttpResponse *response);
const char *http_response_name(HttpResponseResult result);

// The GET request for url (http[s]://authority/path?query): the Host
// header is the URL's authority as written (an IPv6 literal bracketed, any
// port kept), the body asked for without content coding, and the
// connection closed after it. False if url is not http(s) or it does not
// fit size.
bool http_request_build(const char *url, const char *user_agent, char *request, size_t size);

#endif // HTTP_RESPONSE_H

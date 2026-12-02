#include "http_response.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


void http_response_start(HttpResponse *response, HttpSink sink, void *context)
{
    memset(response, 0, sizeof(*response));
    response->state = HTTP_STATE_STATUS;
    response->sink = sink;
    response->context = context;
}


// "HTTP/1.1 200 OK": the code, or -1.
static int status_of(const char *line)
{
    if (strncmp(line, "HTTP/1.", 7) != 0 || !isdigit((unsigned char)line[7]) || line[8] != ' ')
    {
        return -1;
    }
    for (int index = 9; index < 12; index++)
    {
        if (!isdigit((unsigned char)line[index]))
        {
            return -1;
        }
    }
    if (line[12] != '\0' && line[12] != ' ')
    {
        return -1;
    }
    return (line[9] - '0') * 100 + (line[10] - '0') * 10 + (line[11] - '0');
}


// The header's value if line is that header (name matched without case),
// leading spaces skipped; else NULL.
static const char *header_value(const char *line, const char *name)
{
    size_t length = strlen(name);

    if (strncasecmp(line, name, length) != 0 || line[length] != ':')
    {
        return NULL;
    }
    line += length + 1;
    while (*line == ' ' || *line == '\t')
    {
        line++;
    }
    return line;
}


// Decimal digits only, up to 18 of them; false otherwise.
static bool read_decimal(const char *text, uint64_t *value)
{
    uint64_t total = 0;
    int digits = 0;

    while (*text == ' ' || *text == '\t')
    {
        text++;
    }
    while (isdigit((unsigned char)*text))
    {
        if (++digits > 18)
        {
            return false;
        }
        total = total * 10 + (uint64_t)(*text++ - '0');
    }
    while (*text == ' ' || *text == '\t')
    {
        text++;
    }
    if (digits == 0 || *text != '\0')
    {
        return false;
    }
    *value = total;
    return true;
}


// A chunk size line: hex digits, then optional extensions after ';'.
static bool read_chunk_size(const char *text, uint64_t *value)
{
    uint64_t total = 0;
    int digits = 0;

    while (isxdigit((unsigned char)*text))
    {
        if (++digits > 15)
        {
            return false;
        }
        int digit = isdigit((unsigned char)*text) ? *text - '0' : (tolower(*text) - 'a' + 10);
        total = total * 16 + (uint64_t)digit;
        text++;
    }
    while (*text == ' ' || *text == '\t')
    {
        text++;
    }
    if (digits == 0 || (*text != '\0' && *text != ';'))
    {
        return false;
    }
    *value = total;
    return true;
}


// A complete line (CRLF taken off) in its state.
static HttpResponseResult take_line(HttpResponse *response, const char *line)
{
    switch (response->state)
    {
        case HTTP_STATE_STATUS:
            response->status = status_of(line);
            if (response->status < 0)
            {
                return HTTP_RESPONSE_BAD;
            }
            response->state = HTTP_STATE_HEADERS;
            return HTTP_RESPONSE_MORE;

        case HTTP_STATE_HEADERS:
        {
            const char *value;

            if (line[0] != '\0')
            {
                if ((value = header_value(line, "Content-Length")) != NULL)
                {
                    uint64_t length;

                    if (!read_decimal(value, &length) ||
                        (response->have_length && length != response->length))
                    {
                        return HTTP_RESPONSE_BAD;
                    }
                    response->have_length = true;
                    response->length = length;
                }
                else if ((value = header_value(line, "Transfer-Encoding")) != NULL)
                {
                    // Only chunked is ever sent to us without a coding asked for.
                    if (strcasecmp(value, "chunked") != 0)
                    {
                        return HTTP_RESPONSE_BAD;
                    }
                    response->chunked = true;
                }
                return HTTP_RESPONSE_MORE;
            }
            if (response->status == 100)
            {
                // 100 Continue: another status line follows.
                response->state = HTTP_STATE_STATUS;
                response->have_length = false;
                response->chunked = false;
                return HTTP_RESPONSE_MORE;
            }
            response->headers_done = true;
            if (response->status == 204 || response->status == 304 ||
                (response->only_status != 0 && response->status != response->only_status))
            {
                response->state = HTTP_STATE_DONE;
                return HTTP_RESPONSE_DONE;
            }
            if (response->chunked)
            {
                // Chunked wins over a length (RFC 9112 6.3).
                response->state = HTTP_STATE_CHUNK_SIZE;
                return HTTP_RESPONSE_MORE;
            }
            response->state = HTTP_STATE_BODY;
            response->left = response->length;
            if (response->have_length && response->length == 0)
            {
                response->state = HTTP_STATE_DONE;
                return HTTP_RESPONSE_DONE;
            }
            return HTTP_RESPONSE_MORE;
        }

        case HTTP_STATE_CHUNK_SIZE:
            if (!read_chunk_size(line, &response->left))
            {
                return HTTP_RESPONSE_BAD;
            }
            response->state =
                response->left == 0 ? HTTP_STATE_TRAILERS : HTTP_STATE_CHUNK_DATA;
            return HTTP_RESPONSE_MORE;

        case HTTP_STATE_CHUNK_END:
            if (line[0] != '\0')
            {
                return HTTP_RESPONSE_BAD;
            }
            response->state = HTTP_STATE_CHUNK_SIZE;
            return HTTP_RESPONSE_MORE;

        case HTTP_STATE_TRAILERS:
            if (line[0] == '\0')
            {
                response->state = HTTP_STATE_DONE;
                return HTTP_RESPONSE_DONE;
            }
            return HTTP_RESPONSE_MORE; // a trailer: dropped

        default: return HTTP_RESPONSE_BAD;
    }
}


static bool line_state(HttpState state)
{
    return state == HTTP_STATE_STATUS || state == HTTP_STATE_HEADERS ||
           state == HTTP_STATE_CHUNK_SIZE || state == HTTP_STATE_CHUNK_END ||
           state == HTTP_STATE_TRAILERS;
}


HttpResponseResult http_response_feed(HttpResponse *response, const uint8_t *data, size_t length,
                                      size_t *used)
{
    size_t at = 0;
    HttpResponseResult result = HTTP_RESPONSE_MORE;

    while (at < length && result == HTTP_RESPONSE_MORE)
    {
        if (response->state == HTTP_STATE_DONE)
        {
            result = HTTP_RESPONSE_DONE;
            break;
        }
        if (line_state(response->state))
        {
            uint8_t byte = data[at++];

            if (byte == '\n')
            {
                if (response->line_length > 0 &&
                    response->line[response->line_length - 1] == '\r')
                {
                    response->line_length--;
                }
                response->line[response->line_length] = '\0';
                response->line_length = 0;
                result = take_line(response, response->line);
            }
            else if (response->line_length + 1 >= sizeof(response->line))
            {
                result = HTTP_RESPONSE_TOO_LONG;
            }
            else
            {
                response->line[response->line_length++] = (char)byte;
            }
            continue;
        }
        // Body bytes: as many as this state takes.
        size_t take = length - at;
        bool counted = response->state == HTTP_STATE_CHUNK_DATA ||
                       (response->state == HTTP_STATE_BODY && response->have_length);

        if (counted && take > response->left)
        {
            take = (size_t)response->left;
        }
        if (take > 0 && response->sink != NULL &&
            !response->sink(response->context, data + at, take))
        {
            result = HTTP_RESPONSE_SINK;
            break;
        }
        at += take;
        response->body_bytes += take;
        if (counted)
        {
            response->left -= take;
            if (response->left == 0)
            {
                if (response->state == HTTP_STATE_CHUNK_DATA)
                {
                    response->state = HTTP_STATE_CHUNK_END;
                }
                else
                {
                    response->state = HTTP_STATE_DONE;
                    result = HTTP_RESPONSE_DONE;
                }
            }
        }
    }
    if (result == HTTP_RESPONSE_MORE && response->state == HTTP_STATE_DONE)
    {
        result = HTTP_RESPONSE_DONE;
    }
    *used = at;
    return result;
}


HttpResponseResult http_response_closed(HttpResponse *response)
{
    if (response->state == HTTP_STATE_DONE ||
        (response->state == HTTP_STATE_BODY && !response->have_length))
    {
        response->state = HTTP_STATE_DONE;
        return HTTP_RESPONSE_DONE;
    }
    return HTTP_RESPONSE_BAD;
}


const char *http_response_name(HttpResponseResult result)
{
    switch (result)
    {
        case HTTP_RESPONSE_MORE: return "incomplete";
        case HTTP_RESPONSE_DONE: return "done";
        case HTTP_RESPONSE_BAD: return "malformed response";
        case HTTP_RESPONSE_TOO_LONG: return "header line too long";
        case HTTP_RESPONSE_SINK: return "write failed";
        default: return "?";
    }
}


bool http_request_build(const char *url, const char *user_agent, char *request, size_t size)
{
    const char *authority;
    size_t authority_length;
    const char *path;
    int written;

    if (strncmp(url, "https://", 8) == 0)
    {
        authority = url + 8;
    }
    else if (strncmp(url, "http://", 7) == 0)
    {
        authority = url + 7;
    }
    else
    {
        return false;
    }
    authority_length = strcspn(authority, "/?#");
    if (authority_length == 0)
    {
        return false;
    }
    path = authority + authority_length;
    // The fragment is the client's alone.
    size_t path_length = strcspn(path, "#");
    written = snprintf(request, size,
                       "GET %s%.*s HTTP/1.1\r\n"
                       "Host: %.*s\r\n"
                       "User-Agent: %s\r\n"
                       "Accept-Encoding: identity\r\n"
                       "Connection: close\r\n"
                       "\r\n",
                       *path == '/' ? "" : "/", (int)path_length, path, (int)authority_length,
                       authority, user_agent);
    return written > 0 && (size_t)written < size;
}

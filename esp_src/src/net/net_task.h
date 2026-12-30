#ifndef NET_TASK_H
#define NET_TASK_H

/*
 * The network task: every HTTP(S) request, one at a time, off loop()
 * (stage 2 of moving HTTPS off the loop, 2026-11-25). A TLS handshake
 * takes the ESP32 about 2.4 s and a slow server or DNS longer; in loop()
 * that held up the console, SML and Telnet for 5 to 14 s at a time.
 *
 * loop() hands it a job (net_task_start) and goes on; the job's owner takes
 * the result on a later pass (net_task_take) by the id it was given, so
 * tzinfo and the updater never take each other's. Two kinds of job:
 *
 *   - body: the response's body kept, up to max_body bytes, and handed back
 *     (tzinfo's lookups, the update manifest);
 *   - stream: the body given to sink as it comes, in this task (the
 *     updater's downloads, to the OTA partition or picfw). The sink must
 *     touch nothing loop() uses meanwhile; net_task_progress() tells loop()
 *     how far it has got.
 *
 * DNS is done here too (net_resolve, net_connect.h): since esp32 core
 * 3.3.13 a lookup in a task of its own is safe (smol_time_request.h).
 */

#include <stddef.h>
#include <stdint.h>

#include "http_response.h"
#include "net_connect.h"
#include "net_task_status.h"

#define NET_TASK_URL_BYTES 320

typedef struct
{
    char url[NET_TASK_URL_BYTES];
    const char *ca;      // the CA to verify https against (static: kept to the end)
    uint32_t timeout_ms; // for the connection, and each wait for more response
    int only_status;     // not 0: the body only with this status (net_http_get)
    size_t max_body;     // a body job: kept up to this; 0 for a stream job
    HttpSink sink;       // a stream job: called in the task
    void *context;
} NetJob;

typedef struct
{
    uint32_t id;
    NetGet get;
    NetTiming timing;
    // A body job's body, NUL-terminated (malloc'd: net_task_release). A
    // longer body ends the job as NET_GET_SINK.
    char *body;
    size_t body_length;
} NetResult;

void net_task_init(void);
// Starts a job unless one is running, or its result has not been taken yet (false).
// *id: to take its result by. It must be taken, wanted or not: until then no other
// job can start.
bool net_task_start(const NetJob *job, uint32_t *id);
// The system clock is set well enough for certificates' dates (after
// NET_CLOCK_SET_S), set from the PIC's time first if it is not: NTP, or the
// PIC's time from GNSS, NTP or its RTC, after an ESP restart alone. A job
// with a CA started before then fails NET_GET_CLOCK without trying, so the
// callers wait for this rather than fail and back off (tzinfo, updater).
bool net_task_clock_ready(void);
// A finished job's result, once, if it is id's.
bool net_task_take(uint32_t id, NetResult *result);
void net_task_release(NetResult *result);
// The running job's body bytes so far (a download's progress).
uint32_t net_task_progress(void);

#endif // NET_TASK_H

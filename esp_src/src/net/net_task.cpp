#include "net_task.h"

#include <Arduino.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "../timing/esp_time.h"

/*
 * Core 0, priority 1, just above its idle task (2026-11-25, measured on the
 * clock: the handshake 2.43 s in loop(), 3.88 s on core 1 sharing with
 * loop(), which never waits; 5.63 s on core 0 at the idle priority, where
 * the idle task, which does not step aside in this build, shared it tick
 * for tick). Core 0 otherwise runs Wi-Fi and lwIP, far above, so they still
 * come first and loop() keeps core 1 to itself.
 *
 * The task watchdog watches core 0's idle task (restarting the ESP after
 * 5 s without it: the core's sdkconfig), so this task must not keep it out
 * that long. It never does: the core's handshake loop waits 2 ticks after
 * every step that needs the network (ssl_client.cpp, vTaskDelay(2)), and
 * net_http_get's read loop 2 ms whenever nothing has arrived, so the idle
 * task runs between every round trip; the longest stretch without is one
 * handshake step's arithmetic, about a second.
 *
 * The stack: 6.3 KB used at most by tzinfo's lookups (esp -v); room kept for
 * the updater's downloads. net_task_stack_free() shows what is left.
 */
#define TASK_STACK_BYTES 12288
#define TASK_PRIORITY    1
#define TASK_CORE        0

static TaskHandle_t task;
// Shared with the task: each read and written under lock. The job is read
// by the task only while busy; the result by loop() only once ready.
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static bool busy;
static bool ready;
static uint32_t next_id;
static NetJob job;
static NetResult result;
// 32 bits, so loop() never reads it half written.
static volatile uint32_t progress;

// A body job's buffer starts at this and doubles as the body arrives, up to
// the job's max_body: allocated only once the connection is up. Taking
// max_body (16 KB for the manifest) before connecting left too little
// contiguous heap for mbedTLS on a clock whose heap was fragmented: every
// handshake failed within ~25 ms, while tz lookups (8 KB) still connected
// (2026-12-04, the NTP-only clock).
#define BODY_FIRST_BYTES 1024U

typedef struct
{
    char *buffer;
    size_t length;
    size_t capacity;
    size_t limit;  // a body job's max_body
    HttpSink sink; // a stream job's
    void *context;
} Collect;

// Every job's body goes through here: kept (body job) or passed on (stream
// job), counted for net_task_progress().
static bool take_body(void *context, const uint8_t *data, size_t length)
{
    Collect *collect = (Collect *)context;

    progress += (uint32_t)length;
    if (collect->sink != NULL)
    {
        return collect->sink(collect->context, data, length);
    }
    if (collect->length + length > collect->limit)
    {
        return false;
    }
    if (collect->length + length > collect->capacity)
    {
        size_t capacity = collect->capacity != 0 ? collect->capacity : BODY_FIRST_BYTES;
        char *grown;

        while (capacity < collect->length + length)
        {
            capacity *= 2;
        }
        capacity = capacity < collect->limit ? capacity : collect->limit;
        grown = (char *)realloc(collect->buffer, capacity + 1);
        if (grown == NULL)
        {
            return false; // the old buffer kept, freed with the result
        }
        collect->buffer = grown;
        collect->capacity = capacity;
    }
    memcpy(collect->buffer + collect->length, data, length);
    collect->length += length;
    return true;
}


static void net_task(void *)
{
    for (;;)
    {
        NetResult done;
        Collect collect;
        uint32_t heap_free;
        uint32_t heap_largest;

        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        memset(&collect, 0, sizeof(collect));
        done = NetResult();
        done.id = result.id;
        progress = 0;
        if (job.max_body > 0)
        {
            collect.limit = job.max_body;
        }
        else
        {
            collect.sink = job.sink;
            collect.context = job.context;
        }
        heap_free = ESP.getFreeHeap();
        heap_largest = ESP.getMaxAllocHeap();
        if (job.ca != NULL && time(NULL) < (time_t)NET_CLOCK_SET_S)
        {
            done.get.result = NET_GET_CLOCK; // not tried: it could only fail
        }
        else
        {
            net_http_get(job.url, job.ca, job.timeout_ms, job.only_status, take_body, &collect,
                         &done.get, &done.timing);
        }
        net_timing_end(&done.timing);
        // The heap as the connection began: shown when it failed.
        done.timing.heap_free = heap_free;
        done.timing.heap_largest = heap_largest;
        if (job.max_body > 0 && collect.buffer == NULL)
        {
            collect.buffer = (char *)malloc(1); // an empty body, as before
        }
        if (collect.buffer != NULL)
        {
            collect.buffer[collect.length] = '\0';
            done.body = collect.buffer;
            done.body_length = collect.length;
        }
        portENTER_CRITICAL(&lock);
        result = done;
        ready = true;
        busy = false; // with the result, never before it
        portEXIT_CRITICAL(&lock);
    }
}


void net_task_init(void)
{
    xTaskCreatePinnedToCore(net_task, "net", TASK_STACK_BYTES, NULL, TASK_PRIORITY, &task,
                            TASK_CORE);
}


// Certificates' dates need the system clock: NTP sets it (smol_time_client.cpp), but a
// GNSS clock's first time-zone lookup comes before NTP's first poll, and
// failed certificate verification (2026-12-09). Set from the PIC's time
// then; whole seconds do for dates.
static void set_clock_for_tls(void)
{
    uint32_t utc;
    struct timeval value;

    if (time(NULL) >= (time_t)NET_CLOCK_SET_S || !esp_time_utc_now(&utc))
    {
        return;
    }
    value.tv_sec = (time_t)utc;
    value.tv_usec = 0;
    settimeofday(&value, NULL);
}


bool net_task_clock_ready(void)
{
    set_clock_for_tls();
    return time(NULL) >= (time_t)NET_CLOCK_SET_S;
}


bool net_task_start(const NetJob *given, uint32_t *id)
{
    if (task == NULL)
    {
        return false;
    }
    set_clock_for_tls();
    portENTER_CRITICAL(&lock);
    // A result not yet taken is as busy as a running job: starting over it
    // threw it away, and its owner waited for it ever after (an automatic
    // update, downloaded but never finished, 2026-12-29).
    if (busy || ready)
    {
        portEXIT_CRITICAL(&lock);
        return false;
    }
    busy = true;
    job = *given;
    *id = ++next_id == 0 ? ++next_id : next_id;
    result = NetResult();
    result.id = *id;
    portEXIT_CRITICAL(&lock);
    xTaskNotifyGive(task);
    return true;
}


bool net_task_busy(void)
{
    bool now;

    portENTER_CRITICAL(&lock);
    now = busy || ready;
    portEXIT_CRITICAL(&lock);
    return now;
}


bool net_task_take(uint32_t id, NetResult *taken)
{
    bool mine;

    portENTER_CRITICAL(&lock);
    mine = ready && result.id == id;
    if (mine)
    {
        *taken = result;
        result.body = NULL; // the taker's now
        ready = false;
    }
    portEXIT_CRITICAL(&lock);
    return mine;
}


void net_task_release(NetResult *taken)
{
    free(taken->body);
    taken->body = NULL;
    taken->body_length = 0;
}


uint32_t net_task_progress(void)
{
    return progress;
}


uint32_t net_task_stack_free(void)
{
    return task != NULL ? (uint32_t)uxTaskGetStackHighWaterMark(task) : 0;
}

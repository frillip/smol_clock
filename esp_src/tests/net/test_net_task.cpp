/*
 * The network task (src/net/net_task.cpp) and its users: a result
 * reaches its owner however soon another wants to start a job.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Arduino.h>

// What of FreeRTOS and the ESP the task uses: the test runs it, a job at a time.
typedef void *TaskHandle_t;
#define pdTRUE        1
#define portMAX_DELAY 0xFFFFFFFFU
struct NoMoreJobs
{
};
static void (*task_function)(void *);
static int notified;
static void xTaskNotifyGive(TaskHandle_t) { notified++; }
static void ulTaskNotifyTake(int, uint32_t)
{
    if (notified == 0)
    {
        throw NoMoreJobs();
    }
    notified--;
}
static void xTaskCreatePinnedToCore(void (*function)(void *), const char *, int, void *, int,
                                    TaskHandle_t *task, int)
{
    task_function = function;
    *task = (void *)function;
}
static uint32_t uxTaskGetStackHighWaterMark(TaskHandle_t) { return 5000; }
static struct
{
    uint32_t getFreeHeap() { return 100000; }
    uint32_t getMaxAllocHeap() { return 50000; }
} ESP;

#include "../../src/net/net_task.cpp"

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
bool esp_time_utc_now(uint32_t *) { return false; }
void net_timing_end(NetTiming *) {}

// The body is the URL.
void net_http_get(const char *url, const char *, uint32_t, int, HttpSink sink, void *context,
                  NetGet *get, NetTiming *)
{
    get->status = 200;
    sink(context, (const uint8_t *)url, strlen(url));
}

static void run_task(void)
{
    try
    {
        task_function(NULL);
    }
    catch (const NoMoreJobs &)
    {
    }
}

static NetJob body_job(const char *url)
{
    NetJob job = NetJob();

    snprintf(job.url, sizeof(job.url), "%s", url);
    job.max_body = 100;
    return job;
}

static size_t streamed;
static bool stream_sink(void *, const uint8_t *, size_t length)
{
    streamed += length;
    return true;
}

int main(void)
{
    NetJob download = NetJob(), lookup = body_job("lookup");
    NetResult done;
    uint32_t download_id = 0, lookup_id = 0;

    printf("A download ends with a time-zone lookup waiting for the task\n");
    snprintf(download.url, sizeof(download.url), "image");
    download.sink = stream_sink;
    CHECK(!net_task_start(&download, &download_id)); // no task yet
    net_task_init();
    CHECK(!net_task_busy() && net_task_start(&download, &download_id));
    CHECK(net_task_busy() && !net_task_start(&lookup, &lookup_id));
    run_task();
    CHECK(streamed == 5);
    // loop() comes to tzinfo first, then the updater.
    CHECK(net_task_busy());
    CHECK(!net_task_start(&lookup, &lookup_id));
    CHECK(!net_task_take(download_id + 1, &done)); // not another's
    CHECK(net_task_take(download_id, &done) && done.id == download_id && done.get.status == 200);
    net_task_release(&done);
    CHECK(!net_task_take(download_id, &done)); // once
    CHECK(!net_task_busy());

    printf("Then the lookup's turn, and its result is as safe\n");
    CHECK(net_task_start(&lookup, &lookup_id) && lookup_id != download_id);
    run_task();
    CHECK(!net_task_start(&download, &download_id));
    CHECK(net_task_take(lookup_id, &done) && done.body != NULL && strcmp(done.body, "lookup") == 0);
    net_task_release(&done);
    CHECK(done.body == NULL && net_task_start(&download, &download_id));
    run_task();
    CHECK(net_task_take(download_id, &done));
    net_task_release(&done);

    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

#include "watchdog.h"

#include <Arduino.h>
#include <esp_attr.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <stdio.h>

#include "loop_timing.h"

// Left as it was by a restart (not by a power cut: then it is noise, and
// its check fails).
RTC_NOINIT_ATTR static LoopBreadcrumb breadcrumb;

static char reset_text[96] = "task watchdog";
static bool running;

void watchdog_note_reset(void)
{
    char service[LOOP_TIMING_SERVICE_NAME];
    char detail[LOOP_TIMING_DETAIL];

    if (esp_reset_reason() == ESP_RST_TASK_WDT &&
        loop_timing_breadcrumb_read(&breadcrumb, service, detail))
    {
        snprintf(reset_text, sizeof(reset_text), "task watchdog (in %s%s%s)", service,
                 detail[0] != '\0' ? ": " : "", detail);
    }
    loop_timing_keep(&breadcrumb);
}


void watchdog_start(void)
{
    esp_task_wdt_config_t config = {
        .timeout_ms = WATCHDOG_TIMEOUT_MS,
        .idle_core_mask = 1U << 0, // core 0's idle task, as the core has it
        .trigger_panic = true,
    };

    // The core starts it (5 s, core 0's idle task); started here if not.
    esp_err_t result = esp_task_wdt_reconfigure(&config);

    if (result == ESP_ERR_INVALID_STATE)
    {
        result = esp_task_wdt_init(&config);
    }
    if (result != ESP_OK)
    {
        Serial.printf("Watchdog: could not be set up\n");
        return;
    }
    enableLoopWDT(); // fed by the core before every loop()
    running = true;
}


const char *watchdog_reset_text(void)
{
    return reset_text;
}


bool watchdog_running(void)
{
    return running;
}

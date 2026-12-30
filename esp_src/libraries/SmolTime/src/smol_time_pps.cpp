#include "smol_time_pps.h"

#include <Arduino.h>
#include <driver/gpio.h>
#include <driver/gptimer.h>
#include <esp_timer.h>
#include <soc/gpio_reg.h>
#include <soc/soc_caps.h>

#include "smol_time_pps_edge_slot.h"

#define SECOND_US   1000000LL
#define MIN_LEAD_US 2000LL // an alarm closer than this is too late to arm
// The rising edge is armed this much early, from the latencies measured: an
// average over about 16 edges, of those under LEAD_MAX_US (a late one, the
// interrupt held off, is not the usual).
#define LEAD_WEIGHT 16
#define LEAD_MAX_US 30

static gptimer_handle_t timer; // NULL until smol_time_pps_init()
// The pin, as the registers that raise and lower it.
static volatile uint32_t *set_register;
static volatile uint32_t *clear_register;
static uint32_t pin_mask;
static int64_t count_offset_us; // local time - timer count
static portMUX_TYPE output_lock = portMUX_INITIALIZER_UNLOCKED;
static bool running;
static bool high;
static uint64_t last_rise_count;
static bool plan_fresh;
static uint64_t plan_rise_count;
static int32_t period_adjust_q16;
static int32_t adjust_remainder_q16;
static int32_t lead_q4; // the rising edge's lead, 1/16 us
static int32_t lead_us; // ... as armed
static SmolTimePpsStats output_stats;

static SmolTimePpsEdgeSlot output_edge = SMOL_TIME_PPS_EDGE_SLOT;

static void IRAM_ATTR arm(uint64_t count)
{
    gptimer_alarm_config_t alarm = {};

    alarm.alarm_count = count;
    gptimer_set_alarm_action(timer, &alarm);
}

// The next rising edge after a falling one at now_count, as intended (the
// alarm goes lead_us before it).
static uint64_t IRAM_ATTR next_rise(uint64_t now_count)
{
    uint64_t rise;

    if (plan_fresh)
    {
        rise = plan_rise_count;
        plan_fresh = false;
        output_stats.planned++;
    }
    else
    {
        int32_t whole;

        adjust_remainder_q16 += period_adjust_q16;
        whole = adjust_remainder_q16 >> 16;
        adjust_remainder_q16 -= whole * 65536;
        rise = last_rise_count + SECOND_US + whole;
        output_stats.extrapolated++;
    }
    while (rise < now_count + MIN_LEAD_US + (uint64_t)lead_us)
    {
        rise += SECOND_US;
        output_stats.late_plans++;
    }
    return rise;
}

// The latest latency into the lead's average.
static void IRAM_ATTR learn_lead(int32_t latency_us)
{
    if (latency_us < 0 || latency_us >= LEAD_MAX_US)
    {
        return;
    }
    if (lead_q4 == 0)
    {
        lead_q4 = latency_us * 16;
    }
    else
    {
        lead_q4 += (latency_us * 16 - lead_q4) / LEAD_WEIGHT;
    }
}

static bool IRAM_ATTR on_alarm(gptimer_handle_t handle, const gptimer_alarm_event_data_t *event,
                               void *context)
{
    (void)handle;
    (void)context;
    if (!high)
    {
        *set_register = pin_mask;
        int64_t now = esp_timer_get_time();
        uint64_t intended = event->alarm_value + (uint64_t)lead_us;
        // The edge against the alarm, as before: what the lead is learnt from.
        int32_t latency = (int32_t)(now - (int64_t)event->alarm_value - count_offset_us);

        smol_time_pps_edge_record(&output_edge, now);
        high = true;
        last_rise_count = intended;
        output_stats.latency_us = latency;
        if (latency > output_stats.latency_max_us)
        {
            output_stats.latency_max_us = latency;
        }
        learn_lead(latency);
        output_stats.lead_us = lead_us;
        arm(intended + SMOL_TIME_PPS_PULSE_US);
    }
    else
    {
        *clear_register = pin_mask;
        high = false;
        portENTER_CRITICAL_ISR(&output_lock);
        lead_us = (lead_q4 + 8) / 16;
        arm(next_rise(event->count_value) - (uint64_t)lead_us);
        portEXIT_CRITICAL_ISR(&output_lock);
    }
    return false;
}

// local - count, from reads either side of the count.
static void measure_offset(void)
{
    uint64_t count;
    int64_t before;
    int64_t after;

    portENTER_CRITICAL(&output_lock);
    before = esp_timer_get_time();
    gptimer_get_raw_count(timer, &count);
    after = esp_timer_get_time();
    portEXIT_CRITICAL(&output_lock);
    count_offset_us = before + (after - before) / 2 - (int64_t)count;
}

static void use_pin(int pin)
{
    set_register = (volatile uint32_t *)(uintptr_t)GPIO_OUT_W1TS_REG;
    clear_register = (volatile uint32_t *)(uintptr_t)GPIO_OUT_W1TC_REG;
    pin_mask = 1UL << (pin % 32);
#if SOC_GPIO_PIN_COUNT > 32
    if (pin >= 32)
    {
        set_register = (volatile uint32_t *)(uintptr_t)GPIO_OUT1_W1TS_REG;
        clear_register = (volatile uint32_t *)(uintptr_t)GPIO_OUT1_W1TC_REG;
    }
#endif
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
}

bool smol_time_pps_init(int pin)
{
    gptimer_config_t config = {};
    gptimer_event_callbacks_t callbacks = {};

    if (pin < 0 || pin >= SOC_GPIO_PIN_COUNT || !GPIO_IS_VALID_OUTPUT_GPIO(pin))
    {
        return false;
    }
    if (timer != NULL)
    {
        // Started before: the same timer, on the pin given now.
        smol_time_pps_stop();
        use_pin(pin);
        return true;
    }
    config.clk_src = GPTIMER_CLK_SRC_DEFAULT;
    config.direction = GPTIMER_COUNT_UP;
    config.resolution_hz = 1000000;
    config.intr_priority = 1; // below edge captures, which may be at up to 3
    if (gptimer_new_timer(&config, &timer) != ESP_OK)
    {
        timer = NULL; // none free
        return false;
    }
    use_pin(pin);
    callbacks.on_alarm = on_alarm;
    ESP_ERROR_CHECK(gptimer_register_event_callbacks(timer, &callbacks, NULL));
    ESP_ERROR_CHECK(gptimer_enable(timer));
    ESP_ERROR_CHECK(gptimer_start(timer));
    measure_offset();
    return true;
}

void smol_time_pps_start(int64_t first_rise_local_us, int32_t adjust_q16)
{
    uint64_t now;
    uint64_t rise = (uint64_t)(first_rise_local_us - count_offset_us);

    if (timer == NULL)
    {
        return;
    }
    if (running)
    {
        smol_time_pps_plan(first_rise_local_us, adjust_q16);
        return;
    }
    gptimer_get_raw_count(timer, &now);
    while (rise < now + MIN_LEAD_US + (uint64_t)lead_us)
    {
        rise += SECOND_US;
    }
    portENTER_CRITICAL(&output_lock);
    period_adjust_q16 = adjust_q16;
    adjust_remainder_q16 = 0;
    plan_fresh = false;
    high = false;
    running = true;
    *clear_register = pin_mask;
    arm(rise - (uint64_t)lead_us);
    portEXIT_CRITICAL(&output_lock);
}

void smol_time_pps_plan(int64_t next_rise_local_us, int32_t adjust_q16)
{
    portENTER_CRITICAL(&output_lock);
    plan_rise_count = (uint64_t)(next_rise_local_us - count_offset_us);
    plan_fresh = true;
    period_adjust_q16 = adjust_q16;
    portEXIT_CRITICAL(&output_lock);
}

void smol_time_pps_stop(void)
{
    if (timer == NULL)
    {
        return;
    }
    portENTER_CRITICAL(&output_lock);
    gptimer_set_alarm_action(timer, NULL);
    running = false;
    high = false;
    *clear_register = pin_mask;
    portEXIT_CRITICAL(&output_lock);
}

bool smol_time_pps_running(void)
{
    return running;
}

bool smol_time_pps_take(SmolTimePpsEdge *edge)
{
    return smol_time_pps_edge_take(&output_edge, edge, true);
}

const SmolTimePpsStats *smol_time_pps_stats(void)
{
    return &output_stats;
}

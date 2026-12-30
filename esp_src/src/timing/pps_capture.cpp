#include "pps_capture.h"

#include <Arduino.h>
#include <driver/gpio.h>
#include <esp_intr_alloc.h>
#include <esp_timer.h>

#include "../board.h"
#include <smol_time_pps_edge_slot.h>

static SmolTimePpsEdgeSlot pic_edge = SMOL_TIME_PPS_EDGE_SLOT;
static SmolTimePpsEdgeSlot gnss_edge = SMOL_TIME_PPS_EDGE_SLOT;

static void IRAM_ATTR on_pic_epoch(void *argument)
{
    (void)argument;
    smol_time_pps_edge_record(&pic_edge, esp_timer_get_time());
}

static void IRAM_ATTR on_gnss_pps(void *argument)
{
    (void)argument;
    smol_time_pps_edge_record(&gnss_edge, esp_timer_get_time());
}

/*
 * The two inputs' interrupts at level 3, above the gptimer's (level 1, set
 * in smol_time_pps_init()), so they preempt the output's interrupt: at the same level
 * an input edge in the ~28 us of the rising edge's work waited for its end,
 * and while NTP was 0 to 28 us ahead every second's PIC epoch read +28 us
 * (flats at exactly 28 in ntp gnss -v). Only the few us of that work's
 * critical sections still hold them off. The GPIO interrupt service is
 * installed here, before anything else attaches one (attachInterrupt()
 * installs it at its own level if first, and later accepts this one); in
 * IRAM, as are both handlers, so a flash write does not hold them either.
 */
void pps_capture_init(void)
{
    esp_err_t installed = gpio_install_isr_service(ESP_INTR_FLAG_IRAM | ESP_INTR_FLAG_LEVEL3);

    if (installed != ESP_OK)
    {
        // Installed already, at whatever level: the inputs still work.
        Serial.printf("PPS: GPIO interrupts installed before PPS (%s): input edges may be held off\n",
                      esp_err_to_name(installed));
    }
    pinMode(BOARD_PIC_EPOCH_PIN, INPUT);
    gpio_set_intr_type((gpio_num_t)BOARD_PIC_EPOCH_PIN, GPIO_INTR_POSEDGE);
    ESP_ERROR_CHECK(gpio_isr_handler_add((gpio_num_t)BOARD_PIC_EPOCH_PIN, on_pic_epoch, NULL));
    pinMode(BOARD_GNSS_PPS_PIN, INPUT);
    gpio_set_intr_type((gpio_num_t)BOARD_GNSS_PPS_PIN, GPIO_INTR_POSEDGE);
    ESP_ERROR_CHECK(gpio_isr_handler_add((gpio_num_t)BOARD_GNSS_PPS_PIN, on_gnss_pps, NULL));
    gpio_intr_enable((gpio_num_t)BOARD_PIC_EPOCH_PIN);
    gpio_intr_enable((gpio_num_t)BOARD_GNSS_PPS_PIN);
}

bool pps_pic_take(SmolTimePpsEdge *edge)
{
    return smol_time_pps_edge_take(&pic_edge, edge, true);
}

bool pps_pic_latest(SmolTimePpsEdge *edge)
{
    return smol_time_pps_edge_take(&pic_edge, edge, false);
}

bool pps_gnss_take(SmolTimePpsEdge *edge)
{
    return smol_time_pps_edge_take(&gnss_edge, edge, true);
}

bool pps_gnss_latest(SmolTimePpsEdge *edge)
{
    return smol_time_pps_edge_take(&gnss_edge, edge, false);
}

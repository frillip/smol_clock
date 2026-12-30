/*
 * The ESP PPS: a 100 ms pulse on a pin whose rising edge is the NTP clock's UTC
 * second, made by a 1 MHz gptimer alarm. The timer and esp_timer count the same
 * crystal, so a local time (esp_timer) maps to a timer count by a fixed offset
 * measured at start. One output: it has a hardware timer of its own.
 *
 * Optional: until smol_time_pps_init() nothing here does anything, and there are
 * no edges.
 *
 * The output runs itself: at each falling edge the interrupt arms the next
 * rising edge, at the time the loop planned with smol_time_pps_plan() if it did,
 * or else one second on, corrected for frequency. So a busy loop (an HTTP
 * request, an OTA check) does not lose a second; it only delays corrections.
 * The edge time recorded is esp_timer read in the interrupt just after the
 * pin is set, so interrupt latency is measured, not hidden. The rising edge
 * is armed early by the average latency (lead_us), so the pin rises on the
 * second rather than 4-6 us after it; latency_us is still measured against
 * the alarm.
 */
#ifndef SMOL_TIME_PPS_H
#define SMOL_TIME_PPS_H

#include <stdbool.h>
#include <stdint.h>

#include "smol_time_pps_edge.h"

#define SMOL_TIME_PPS_PULSE_US 100000

typedef struct
{
    uint32_t planned;      // rising edges at a time the loop planned
    uint32_t extrapolated; // ... that ran on by themselves
    uint32_t late_plans;   // plans already in the past, skipped a second
    int32_t latency_us;    // latest edge: recorded time minus the alarm time
    int32_t latency_max_us;
    int32_t lead_us; // how early the rising edge is armed
} SmolTimePpsStats;

// The pin, low, and the timer. False if the pin cannot be an output, or no timer
// is free. Again with another pin: moved there, stopped.
bool smol_time_pps_init(int pin);
// Starts the output with a rising edge at first_rise_local_us (or the second
// after, if that is too close), or re-plans a running one.
void smol_time_pps_start(int64_t first_rise_local_us, int32_t period_adjust_q16);
// The next rising edge. Call within SMOL_TIME_PPS_PULSE_US of the previous one.
void smol_time_pps_plan(int64_t next_rise_local_us, int32_t period_adjust_q16);
void smol_time_pps_stop(void);
bool smol_time_pps_running(void);
// Each edge once, as it happened.
bool smol_time_pps_take(SmolTimePpsEdge *edge);
const SmolTimePpsStats *smol_time_pps_stats(void);

#endif // SMOL_TIME_PPS_H

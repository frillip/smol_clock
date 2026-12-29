/*
 * The clock's edge inputs, timed in local microseconds (esp_timer) in their
 * interrupts:
 *
 *   PIC epoch    GPIO27 rising edge.
 *   GNSS PPS     GPIO18 rising edge (only with the solder jumpers fitted).
 *
 * The ESP's own PPS is the NTP client's (pps_output.h).
 */
#ifndef PPS_CAPTURE_H
#define PPS_CAPTURE_H

#include <stdbool.h>

#include "pps_edge.h"

// Before anything else attaches a GPIO interrupt.
void pps_capture_init(void);

// _take: each edge once. _latest: the latest, however often asked for.
bool pps_pic_take(PpsEdge *edge);
bool pps_pic_latest(PpsEdge *edge);
bool pps_gnss_take(PpsEdge *edge);
bool pps_gnss_latest(PpsEdge *edge);

#endif // PPS_CAPTURE_H

// A hardware edge, timed in its interrupt.
#ifndef SMOL_TIME_PPS_EDGE_H
#define SMOL_TIME_PPS_EDGE_H

#include <stdint.h>

typedef struct
{
    int64_t local_us;  // when the edge happened (esp_timer)
    uint32_t sequence; // edges since start
} SmolTimePpsEdge;

#endif // SMOL_TIME_PPS_EDGE_H

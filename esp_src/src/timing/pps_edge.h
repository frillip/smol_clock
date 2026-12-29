// A hardware edge, timed in its interrupt.
#ifndef PPS_EDGE_H
#define PPS_EDGE_H

#include <stdint.h>

typedef struct
{
    int64_t local_us;  // when the edge happened (esp_timer)
    uint32_t sequence; // edges since start
} PpsEdge;

#endif // PPS_EDGE_H

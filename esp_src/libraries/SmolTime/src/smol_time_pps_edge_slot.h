// An edge (smol_time_pps_edge.h) handed from its interrupt to the loop.
#ifndef SMOL_TIME_PPS_EDGE_SLOT_H
#define SMOL_TIME_PPS_EDGE_SLOT_H

#include <Arduino.h>
#include <stdbool.h>
#include <stdint.h>

#include "smol_time_pps_edge.h"

typedef struct
{
    portMUX_TYPE lock;
    volatile int64_t local_us;
    volatile uint32_t sequence;
    uint32_t taken;
} SmolTimePpsEdgeSlot;

#define SMOL_TIME_PPS_EDGE_SLOT               \
    {                                         \
        portMUX_INITIALIZER_UNLOCKED, 0, 0, 0 \
    }

// Inlined always, so that it is in IRAM wherever its interrupt is.
static inline __attribute__((always_inline)) void
smol_time_pps_edge_record(SmolTimePpsEdgeSlot *slot, int64_t local_us)
{
    portENTER_CRITICAL_ISR(&slot->lock);
    slot->local_us = local_us;
    slot->sequence = slot->sequence + 1;
    portEXIT_CRITICAL_ISR(&slot->lock);
}

// The latest edge; with only_new, once. False if there is none.
static inline bool smol_time_pps_edge_take(SmolTimePpsEdgeSlot *slot, SmolTimePpsEdge *edge,
                                           bool only_new)
{
    portENTER_CRITICAL(&slot->lock);
    edge->local_us = slot->local_us;
    edge->sequence = slot->sequence;
    portEXIT_CRITICAL(&slot->lock);
    if (edge->sequence == 0)
    {
        return false;
    }
    if (only_new)
    {
        if (edge->sequence == slot->taken)
        {
            return false;
        }
        slot->taken = edge->sequence;
    }
    return true;
}

#endif // SMOL_TIME_PPS_EDGE_SLOT_H

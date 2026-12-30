#include "update_time.h"

#define HOUR_S 3600U
#define DAY_S  86400U

uint32_t update_time_start_s(uint32_t hour, uint32_t clock_id)
{
    // Not the ID as a fraction of the hour: MACs are given out in order, so clocks
    // made together share its first bytes and would run seconds apart. Multiplied
    // by 2^32 / the golden ratio, IDs that follow each other fall far apart.
    uint32_t mixed = clock_id * 0x9E3779B1U;

    return hour * HOUR_S + (uint32_t)(((uint64_t)mixed * HOUR_S) >> 32);
}


bool update_time_due(uint32_t local, uint32_t start_s, uint32_t *day)
{
    *day = (local - start_s) / DAY_S;
    return (local - start_s) % DAY_S < HOUR_S;
}


uint32_t update_time_quiet_s(uint32_t local, uint32_t start_s)
{
    uint32_t into_s = (local - start_s + UPDATE_QUIET_S) % DAY_S;

    return into_s < 2U * UPDATE_QUIET_S ? 2U * UPDATE_QUIET_S - into_s : 0U;
}

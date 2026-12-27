#include "tzinfo_schedule.h"

#include <stddef.h>
#include <string.h>

const char *tzinfo_source_name(uint8_t source)
{
    switch (source)
    {
        case TZINFO_SOURCE_NONE: return "none";
        case TZINFO_SOURCE_CACHE: return "cache";
        case TZINFO_SOURCE_GEOIP: return "GeoIP";
        case TZINFO_SOURCE_GNSS: return "GNSS";
        case TZINFO_SOURCE_PINNED: return "pinned";
        default: return "?";
    }
}


const TzinfoEntry *tzinfo_schedule_entry_at(const TzinfoSchedule *schedule, uint32_t utc_now)
{
    uint8_t index = 0;

    if (!schedule->valid || schedule->count == 0U)
    {
        return NULL;
    }
    // EPOCH: an entry is in force from its own second.
    while (index + 1U < schedule->count && schedule->entries[index + 1U].utc_seconds <= utc_now)
    {
        index++;
    }
    return &schedule->entries[index];
}


const TzinfoEntry *tzinfo_schedule_next(const TzinfoSchedule *schedule, uint32_t utc_now)
{
    uint8_t index;

    if (!schedule->valid)
    {
        return NULL;
    }
    for (index = 1; index < schedule->count; index++)
    {
        if (schedule->entries[index].utc_seconds > utc_now)
        {
            return &schedule->entries[index];
        }
    }
    return NULL;
}


int32_t tzinfo_entry_offset(const TzinfoEntry *entry)
{
    return entry->base_offset_s + (entry->dst_active ? entry->dst_offset_s : 0);
}


bool tzinfo_schedule_covers(const TzinfoSchedule *schedule, uint32_t utc_now)
{
    return schedule->valid && schedule->count != 0U &&
           utc_now >= schedule->entries[0].utc_seconds &&
           (schedule->horizon_end_utc == TZINFO_FOREVER || utc_now < schedule->horizon_end_utc);
}


bool tzinfo_schedule_due(const TzinfoSchedule *schedule, uint32_t utc_now)
{
    return utc_now >= schedule->refresh_utc || !tzinfo_schedule_covers(schedule, utc_now);
}


bool tzinfo_schedule_same(const TzinfoSchedule *a, const TzinfoSchedule *b)
{
    uint8_t index;

    if (a->valid != b->valid || a->source != b->source || a->ambiguous != b->ambiguous ||
        a->count != b->count || a->horizon_end_utc != b->horizon_end_utc ||
        strcmp(a->zone, b->zone) != 0 || strcmp(a->posix, b->posix) != 0)
    {
        return false;
    }
    for (index = 0; index < a->count; index++)
    {
        const TzinfoEntry *x = &a->entries[index];
        const TzinfoEntry *y = &b->entries[index];

        if (x->utc_seconds != y->utc_seconds || x->base_offset_s != y->base_offset_s ||
            x->dst_offset_s != y->dst_offset_s || x->dst_active != y->dst_active)
        {
            return false;
        }
    }
    return true;
}

#include "assist_plan.h"

#include <string.h>


bool assist_orbits_held(const SML_GNSS_ORBITS_PAYLOAD *orbits, uint8_t system, uint8_t sv)
{
    uint32_t word;
    unsigned bit;

    if (sv == 0U)
    {
        return false;
    }
    bit = (unsigned)sv - 1U;
    switch (system)
    {
        case ASSIST_SYSTEM_GPS: word = orbits->gps; break;
        case ASSIST_SYSTEM_GLONASS: word = orbits->glonass; break;
        case ASSIST_SYSTEM_QZSS: word = orbits->qzss; break;
        case ASSIST_SYSTEM_GALILEO:
            word = bit < 32U ? orbits->galileo_low : orbits->galileo_high;
            break;
        case ASSIST_SYSTEM_BEIDOU:
            word = bit < 32U ? orbits->beidou_low : orbits->beidou_high;
            break;
        default: return false;
    }
    if (bit >= 32U)
    {
        bit -= 32U;
        if (bit >= 32U || system == ASSIST_SYSTEM_GPS || system == ASSIST_SYSTEM_GLONASS ||
            system == ASSIST_SYSTEM_QZSS)
        {
            return false;
        }
    }
    return (word >> bit & 1U) != 0U;
}


bool assist_item_usable(const AssistItem *item, uint32_t utc_now)
{
    return item->valid_from <= utc_now && (uint64_t)utc_now + ASSIST_MARGIN_S <= item->valid_until;
}


static unsigned popcount32(uint32_t word)
{
    unsigned count = 0;

    for (; word != 0U; word &= word - 1U)
    {
        count++;
    }
    return count;
}


uint16_t assist_plan(const AssistStore *store, const SML_GNSS_ORBITS_PAYLOAD *orbits,
                     uint32_t utc_now, uint16_t *order, uint16_t max, AssistPlanCounts *counts)
{
    uint16_t taken = 0;
    uint16_t ephemerides = 0;
    uint8_t system;
    uint8_t kind;
    uint16_t index;

    memset(counts, 0, sizeof(*counts));
    if (orbits != NULL)
    {
        counts->held[ASSIST_SYSTEM_GPS] = (uint16_t)popcount32(orbits->gps);
        counts->held[ASSIST_SYSTEM_GALILEO] =
            (uint16_t)(popcount32(orbits->galileo_low) + popcount32(orbits->galileo_high));
        counts->held[ASSIST_SYSTEM_BEIDOU] =
            (uint16_t)(popcount32(orbits->beidou_low) + popcount32(orbits->beidou_high));
        counts->held[ASSIST_SYSTEM_QZSS] = (uint16_t)popcount32(orbits->qzss);
        counts->held[ASSIST_SYSTEM_GLONASS] = (uint16_t)popcount32(orbits->glonass);
    }
    for (index = 0; index < store->count; index++)
    {
        const AssistItem *item = store->items[index];

        if (!assist_item_usable(item, utc_now))
        {
            counts->expired++;
        }
        else if (item->kind == ASSIST_KIND_EPHEMERIS && item->system < ASSIST_SYSTEMS)
        {
            counts->have[item->system]++;
        }
    }
    // In injection order: a pass over the store per system and kind, then
    // that run sorted by svId (insertion: a run is at most ~40).
    for (system = 0; system < ASSIST_SYSTEMS; system++)
    {
        for (kind = 0; kind < ASSIST_KINDS; kind++)
        {
            uint16_t run = taken;
            uint16_t at;

            for (index = 0; index < store->count; index++)
            {
                const AssistItem *item = store->items[index];

                if (item->system != system || item->kind != kind ||
                    !assist_item_usable(item, utc_now))
                {
                    continue;
                }
                if (kind == ASSIST_KIND_EPHEMERIS)
                {
                    if (orbits != NULL && assist_orbits_held(orbits, system, item->sv))
                    {
                        continue;
                    }
                    counts->send[system]++;
                    ephemerides++;
                }
                else
                {
                    counts->parameters++;
                }
                if (taken < max)
                {
                    order[taken++] = index;
                }
            }
            for (at = (uint16_t)(run + 1U); at < taken; at++)
            {
                uint16_t moving = order[at];
                uint16_t to = at;

                while (to > run && store->items[order[to - 1U]]->sv > store->items[moving]->sv)
                {
                    order[to] = order[to - 1U];
                    to--;
                }
                order[to] = moving;
            }
        }
    }
    return ephemerides != 0U ? taken : 0U;
}

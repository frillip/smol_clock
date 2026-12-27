#include "tz_state.h"

#include <string.h>

// WIRE: the core's sources and its room are the clock's SML ones, so a
// schedule's source goes to the PIC as it is.
static_assert(TZINFO_SOURCE_NONE == SML_TZ_SOURCE_NONE &&
                  TZINFO_SOURCE_CACHE == SML_TZ_SOURCE_CACHE &&
                  TZINFO_SOURCE_GEOIP == SML_TZ_SOURCE_GEOIP &&
                  TZINFO_SOURCE_GNSS == SML_TZ_SOURCE_GNSS &&
                  TZINFO_SOURCE_PINNED == SML_TZ_SOURCE_PINNED,
              "TZ-STATE's source values");
static_assert(TZINFO_SCHEDULE_CHANGES == SML_TZ_TRANSITION_MAX, "TZ-STATE's entries");

static void put_entry(const TzinfoEntry *entry, SML_TZ_ENTRY *wire)
{
    wire->utc_seconds = entry->utc_seconds;
    wire->base_offset_s = entry->base_offset_s;
    wire->dst_offset_s = entry->dst_offset_s;
    wire->flags = entry->dst_active ? SML_TZ_ENTRY_DST_ACTIVE : 0;
    wire->reserved = 0;
}

void tz_state_from_schedule(const TzinfoSchedule *schedule, bool have_now, uint32_t utc_now,
                            SML_TZ_STATE_PAYLOAD *state)
{
    const TzinfoEntry *now;
    const TzinfoEntry *end;
    const TzinfoEntry *entry;

    memset(state, 0, sizeof(*state));
    // Without the time, the first: the state in force when the server answered.
    now = tzinfo_schedule_entry_at(schedule, have_now ? utc_now : 0U);
    if (now == NULL)
    {
        return; // VALID clear: the PIC keeps what it has
    }
    state->flags = SML_TZ_VALID | (schedule->ambiguous ? SML_TZ_AMBIGUOUS : 0);
    state->source = schedule->source;
    state->issued_utc = schedule->generated_utc;
    state->horizon_end_utc = schedule->horizon_end_utc;
    put_entry(now, &state->current);
    end = &schedule->entries[schedule->count];
    for (entry = now + 1; entry < end; entry++)
    {
        put_entry(entry, &state->next[state->count++]);
    }
}

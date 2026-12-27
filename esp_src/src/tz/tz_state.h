/*
 * SML-TZ-STATE from the schedule held (lib/tzinfo_schedule.h). Portable, so
 * the host tests can run it.
 *
 * Built at a known UTC time, entries already in force move into `current`,
 * so the PIC always gets the most future entries that fit.
 */
#ifndef TZ_STATE_H
#define TZ_STATE_H

#include <stdbool.h>
#include <stdint.h>

extern "C"
{
#include "../pic/sml/sml_proto.h"
}

#include "lib/tzinfo_schedule.h"

// have_now: utc_now is known, so entries already in force are folded into
// current. A schedule that is not valid gives a state with VALID clear.
void tz_state_from_schedule(const TzinfoSchedule *schedule, bool have_now, uint32_t utc_now,
                            SML_TZ_STATE_PAYLOAD *state);

#endif // TZ_STATE_H

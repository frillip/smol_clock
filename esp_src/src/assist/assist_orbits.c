#include "assist_orbits.h"

#include <string.h>

// The core's limits and families are the clock's SML ones.
_Static_assert(ASSIST_FRAME_MAX == SML_ASSIST_FRAME_MAX, "the PIC's frame limit");
_Static_assert(ASSIST_FAMILY_UNKNOWN == SML_GNSS_FAMILY_UNKNOWN && ASSIST_FAMILY_M9 == SML_GNSS_FAMILY_M9 &&
                   ASSIST_FAMILY_F10 == SML_GNSS_FAMILY_F10 && ASSIST_FAMILY_F9 == SML_GNSS_FAMILY_F9,
               "GNSS-RECEIVER's family values");

void assist_held_from_orbits(const SML_GNSS_ORBITS_PAYLOAD *orbits, AssistHeld *held)
{
    memset(held, 0, sizeof(*held));
    held->sv[ASSIST_SYSTEM_GPS] = orbits->gps;
    held->sv[ASSIST_SYSTEM_GALILEO] = (uint64_t)orbits->galileo_low | (uint64_t)(orbits->galileo_high & 0xFU) << 32;
    held->sv[ASSIST_SYSTEM_BEIDOU] = (uint64_t)orbits->beidou_low | (uint64_t)(orbits->beidou_high & 0x7FFFFFFFU)
                                                                        << 32;
    held->sv[ASSIST_SYSTEM_QZSS] = orbits->qzss;
    held->sv[ASSIST_SYSTEM_GLONASS] = orbits->glonass;
}

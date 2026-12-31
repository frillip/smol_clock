#ifndef ASSIST_ORBITS_H
#define ASSIST_ORBITS_H

/*
 * GNSS-ORBITS (SML, from the PIC) as SmolAssist's AssistHeld: what the
 * receiver holds, for assist_plan. The clock's only link between SML and the
 * library (libraries/SmolAssist), which knows nothing of SML.
 */

#include <SmolAssist.h>

#include "../pic/sml/sml_proto.h"

#ifdef __cplusplus
extern "C"
{
#endif

    // The satellites whose bits are set (GPS bit n-1 for svId n, Galileo and
    // BeiDou 33 and up in their high words, GLONASS by slot).
    void assist_held_from_orbits(const SML_GNSS_ORBITS_PAYLOAD *orbits, AssistHeld *held);

#ifdef __cplusplus
}
#endif

#endif // ASSIST_ORBITS_H

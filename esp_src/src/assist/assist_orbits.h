#ifndef ASSIST_ORBITS_H
#define ASSIST_ORBITS_H

/*
 * GNSS-ORBITS (SML, from the PIC) as client_c's AssistHeld: what the
 * receiver holds, for assist_plan. The clock's only link between SML and the
 * synced core in lib/ (smol_assist client_c, tools/sync_common.py), which
 * knows nothing of SML.
 */

#include "../pic/sml/sml_proto.h"
#include "lib/assist_plan.h"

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

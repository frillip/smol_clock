#ifndef ASSIST_PLAN_H
#define ASSIST_PLAN_H

/*
 * What to send the receiver from the store (portable, host-tested): the
 * difference between what the ESP holds and what GNSS-ORBITS says the
 * receiver holds, in the API's injection order.
 *
 *   - Only items valid now by our UTC and for ASSIST_MARGIN_S more (the
 *     API's obligation: 10 min). The PIC checks the window again by its own
 *     UTC, with its own margin.
 *   - Every parameter set (UTC, time offsets, iono: NAV-ORB does not report
 *     them), and each ephemeris whose satellite's bit is clear in
 *     GNSS-ORBITS. Without GNSS-ORBITS (NULL), every ephemeris.
 *   - No ephemeris to send: nothing at all. Parameters alone are not worth
 *     a session: a receiver holding every ephemeris in view has them.
 *   - Order: GPS, Galileo, BeiDou, QZSS, GLONASS; within each, UTC, time
 *     offset, iono, then ephemerides by svId.
 */

#include <stdbool.h>
#include <stdint.h>

#include "assist_store.h"

#ifdef __cplusplus
extern "C"
{
#endif

#include "../pic/sml/sml_proto.h"

#define ASSIST_MARGIN_S 600U // an item must stay valid this long

    typedef struct
    {
        uint16_t held[ASSIST_SYSTEMS]; // bits set in GNSS-ORBITS
        uint16_t have[ASSIST_SYSTEMS]; // ephemerides in the store, usable now
        uint16_t send[ASSIST_SYSTEMS]; // ... of those, to send
        uint16_t parameters;           // parameter sets to send
        uint16_t expired;              // items in the store no longer usable
    } AssistPlanCounts;

    // The satellite's bit in GNSS-ORBITS (GPS bit n-1 for svId n, and so on).
    bool assist_orbits_held(const SML_GNSS_ORBITS_PAYLOAD *orbits, uint8_t system, uint8_t sv);
    // Valid now and for ASSIST_MARGIN_S more.
    bool assist_item_usable(const AssistItem *item, uint32_t utc_now);
    // The items to send, as indices into store->items, at most max. Returns how
    // many; counts filled whatever it returns.
    uint16_t assist_plan(const AssistStore *store, const SML_GNSS_ORBITS_PAYLOAD *orbits,
                         uint32_t utc_now, uint16_t *order, uint16_t max, AssistPlanCounts *counts);

#ifdef __cplusplus
}
#endif

#endif // ASSIST_PLAN_H

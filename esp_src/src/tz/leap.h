/*
 * SML-TIME-LEAP: the leap second in force, sent to the PIC.
 *
 * Sources, in order (tz_leap_choose()):
 *   1. GNSS: the PIC's own receiver (TIME-GNSS leap fields, from
 *      UBX-NAV-TIMELS), held after the receiver is lost, which is when the
 *      PIC needs it: its synchroniser uses TIME-LEAP whenever its selected
 *      source announces none.
 *   2. SERVER: the tzinfo response's leap object (lib/tzinfo_leap.h), only
 *      with the file valid, its hash right and its expiry ahead.
 * When both are there and differ, GNSS is used and an event line says so,
 * once per difference.
 *
 * Once the event has passed (by the ESP's clock) the held GNSS data is
 * rolled on: TAI-UTC takes the new value and nothing is pending. The
 * server's is rolled on as it is read (tz_leap_payload()).
 * Sent on change and every 10 min, to a PIC in SML mode.
 */
#ifndef LEAP_H
#define LEAP_H

#include <Arduino.h>

void leap_service(void);
void leap_print(Stream *output, bool verbose);

#endif // LEAP_H

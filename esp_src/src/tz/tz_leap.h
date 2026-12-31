/*
 * SML-TIME-LEAP from the tzinfo server's leap seconds, and the choice
 * between them and the PIC's GNSS receiver. Portable (no Arduino), so the
 * host tests can run it.
 *
 * TRUST: the server's data is used only as SmolTzinfo's tzinfo_leap.h allows (its
 * file valid, its hash right, its expiry ahead of the ESP's clock), and only
 * when the GNSS receiver has given nothing: GNSS is the clock's own
 * reference, the server a fallback.
 */
#ifndef TZ_LEAP_H
#define TZ_LEAP_H

#include <stdbool.h>
#include <stdint.h>

#include <SmolTzinfo.h>

extern "C"
{
#include "../pic/sml/sml_proto.h"
}

// The server's data as TIME-LEAP at utc_now; zeroed unless TZINFO_LEAP_USABLE.
TzinfoLeapUse tz_leap_payload(const TzinfoLeap *leap, uint32_t utc_now,
                              SML_TIME_LEAP_PAYLOAD *payload);

// GNSS (may be NULL: none held) or else the server (NULL: not usable).
// *disagree: both given and they differ in TAI-UTC, or both announce a
// change and the changes differ. A change only one announces is not a
// disagreement: the receiver announces one months later than the file.
void tz_leap_choose(const SML_TIME_LEAP_PAYLOAD *gnss, const SML_TIME_LEAP_PAYLOAD *server,
                    SML_TIME_LEAP_PAYLOAD *chosen, bool *disagree);

#endif // TZ_LEAP_H

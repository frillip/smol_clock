/*
 * The NTP client's PPS edges (timing/ntp_status.h) as the PIC's messages:
 * TIME-NTP, labelling the edge, and TIME-ESP, what the clock follows.
 */
#ifndef NTP_REPORT_H
#define NTP_REPORT_H

#include <stdbool.h>

extern "C"
{
#include "sml/sml.h"
}

// After each ESP PPS edge: the TIME-NTP labelling it. True once per edge.
bool ntp_take_report(SML_TIME_NTP_PAYLOAD *payload);
// The TIME-ESP built with it (sent after it): what the clock follows, how
// often that has changed, and the crystal (sml_proto.h).
void ntp_esp_report(SML_TIME_ESP_PAYLOAD *payload);
// ntp pic on|off: TIME-NTP (and TIME-ESP) sent to the PIC, or not, so the
// PIC loses NTP while the ESP keeps it: a holdover test, measured as the
// PIC's epoch against the ESP's NTP time (pic_report_epoch_vs_ntp). Not
// saved; on at every start. Off, ntp_take_report() still takes each edge
// but returns false.
void ntp_set_pic_report(bool send);
bool ntp_pic_report(void);

#endif // NTP_REPORT_H

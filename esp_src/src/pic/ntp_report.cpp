#include "ntp_report.h"

#include <string.h>

#include "../settings/ntp_settings.h"
#include "../timing/temp_comp.h"

#define PPS_SYNC_LIMIT_NS 1000000 // phase within which the edge marks its second

static_assert(SMOL_TIME_CLOCK_GENTLE_PPM == SML_NTP_GENTLE_SLEW_PPM,
              "what the PIC takes as gentle");

static SML_TIME_ESP_PAYLOAD esp_report;
static bool withheld; // ntp pic off: a test aid, not saved

static int16_t clamp16(int64_t value)
{
    return value > INT16_MAX ? INT16_MAX : value < INT16_MIN ? INT16_MIN : (int16_t)value;
}

static int32_t clamp32(int64_t value)
{
    return value > INT32_MAX ? INT32_MAX : value < INT32_MIN ? INT32_MIN : (int32_t)value;
}

static uint8_t change_code(SmolTimeChange change)
{
    switch (change)
    {
        case SMOL_TIME_CHANGE_FOLLOWED: return SML_ESP_CHANGE_FOLLOWED;
        case SMOL_TIME_CHANGE_ADDRESS: return SML_ESP_CHANGE_ADDRESS;
        case SMOL_TIME_CHANGE_RESTART: return SML_ESP_CHANGE_RESTART;
        case SMOL_TIME_CHANGE_COMBINED: return SML_ESP_CHANGE_COMBINED;
        case SMOL_TIME_CHANGE_STEP: return SML_ESP_CHANGE_STEP;
        case SMOL_TIME_CHANGE_SETTING: return SML_ESP_CHANGE_SETTING;
        case SMOL_TIME_CHANGE_NONE: break;
    }
    return SML_ESP_CHANGE_NONE;
}

static uint8_t lock_code(SmolTimeLock lock)
{
    switch (lock)
    {
        case SMOL_TIME_LOCK_ACQUIRING: return SML_LOCK_ACQUIRING;
        case SMOL_TIME_LOCK_LOCKED: return SML_LOCK_LOCKED;
        case SMOL_TIME_LOCK_HOLDOVER: return SML_LOCK_HOLDOVER;
        case SMOL_TIME_LOCK_FREE_RUNNING: break;
    }
    return SML_LOCK_FREE_RUNNING;
}

static void build_esp_report(const SmolTimeEdge *edge, SML_TIME_ESP_PAYLOAD *report)
{
    const TempCompStatus *comp = temp_comp_status();

    memset(report, 0, sizeof(*report));
    report->pps_sequence = edge->sequence;
    report->followed = SML_ESP_FOLLOWED_NONE;
    if (edge->followed >= 0)
    {
        report->flags |= SML_ESP_FOLLOWING;
        report->followed = (uint8_t)edge->followed;
    }
    if (edge->disagree)
    {
        report->flags |= SML_ESP_DISAGREE;
    }
    if (edge->split)
    {
        report->flags |= SML_ESP_SPLIT;
    }
    if (edge->frequency_known)
    {
        report->flags |= SML_ESP_FREQUENCY_VALID;
    }
    report->combined = edge->combined;
    report->usable = edge->usable;
    report->change_cause = change_code(edge->change);
    report->reference_changes = (uint16_t)edge->reference_changes;
    report->reference_changed_utc = edge->reference_changed_utc;
    // Both + = local slow here; + = fast on the wire, as TIME-NTP's.
    report->crystal_ppb = clamp32(-((int64_t)edge->frequency_ppb + edge->compensation_ppb));
    report->tcomp_ppb = clamp32(-edge->compensation_ppb);
    if (comp->enabled)
    {
        report->flags |= SML_ESP_TCOMP_ON;
    }
    if (comp->state == TEMP_COMP_ACTIVE)
    {
        report->flags |= SML_ESP_TCOMP_ACTIVE;
    }
    report->tcomp_ppb_per_c = clamp16(comp->ppb_per_c);
    report->tcomp_reference_centic = comp->reference_known ? clamp16(comp->reference_centic) : 0;
    report->tcomp_source = comp->source == TEMP_COMP_LEARNT ? SML_ESP_TCOMP_LEARNT
                           : comp->source == TEMP_COMP_SET  ? SML_ESP_TCOMP_SET
                                                            : SML_ESP_TCOMP_DEFAULT;
}

static void build_report(const SmolTimeEdge *edge, SML_TIME_NTP_PAYLOAD *report)
{
    int64_t age_ms = edge->update_age_us / 1000;

    memset(report, 0, sizeof(*report));
    report->flags = SML_NTP_TIME_VALID;
    if (edge->uncertainty_ns != UINT32_MAX)
    {
        report->flags |= SML_NTP_UNCERTAINTY_VALID;
    }
    if (edge->updated)
    {
        report->flags |= SML_NTP_UPDATE_VALID;
    }
    if (edge->phase_ns < PPS_SYNC_LIMIT_NS && edge->phase_ns > -PPS_SYNC_LIMIT_NS)
    {
        report->flags |= SML_NTP_PPS_SYNC | SML_NTP_SCHEDULER_SYNC;
    }
    if (edge->correcting)
    {
        report->flags |= SML_NTP_CORRECTING;
    }
    report->source = edge->synced ? SML_SOURCE_NTP : SML_SOURCE_ESP;
    report->lock_state = lock_code(edge->lock);
    report->utc_seconds = edge->utc_seconds;
    report->utc_phase_ns = edge->phase_ns;
    report->uncertainty_ns = edge->uncertainty_ns;
    report->pps_sequence = edge->sequence;
    report->last_update_utc = edge->last_update_utc;
    report->update_age_ms = age_ms > 65535 ? 65535 : (uint16_t)(age_ms < 0 ? 0 : age_ms);
    report->update_interval_s = edge->interval_s;
    report->round_trip_us = (uint32_t)edge->round_trip_us;
    report->last_offset_us = (int32_t)edge->last_offset_us;
    // Positive: the ESP's clock runs fast.
    report->frequency_estimate_ppt = -edge->frequency_ppb * 1000;
}

bool ntp_take_report(SML_TIME_NTP_PAYLOAD *payload)
{
    SmolTimeEdge edge;

    if (!smol_time_client_take_edge(&clock_ntp, &edge))
    {
        return false;
    }
    build_report(&edge, payload);
    build_esp_report(&edge, &esp_report);
    return !withheld;
}

void ntp_esp_report(SML_TIME_ESP_PAYLOAD *payload)
{
    *payload = esp_report;
}

void ntp_set_pic_report(bool send)
{
    withheld = !send;
}

bool ntp_pic_report(void)
{
    return !withheld;
}

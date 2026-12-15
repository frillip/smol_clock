#include "tz_schedule.h"

#include <ArduinoJson.h>
#include <string.h>

#define SERVER_ENTRIES_MAX 64 // more than any server sends; protects the parse

static bool read_u32(JsonVariantConst value, uint32_t *out)
{
    if (!value.is<int64_t>())
    {
        return false;
    }
    int64_t number = value.as<int64_t>();
    if (number < 0 || number > (int64_t)UINT32_MAX)
    {
        return false;
    }
    *out = (uint32_t)number;
    return true;
}


// One state object: {"transition_utc", "offset", "dst_offset", "dst"}.
static TzParseResult read_entry(JsonVariantConst object, TzEntry *entry)
{
    int64_t base;
    int64_t dst;

    if (!object.is<JsonObjectConst>() || !read_u32(object["transition_utc"], &entry->utc_seconds) ||
        !object["offset"].is<int64_t>() || !object["dst_offset"].is<int64_t>() ||
        !object["dst"].is<bool>())
    {
        return TZ_PARSE_FIELD;
    }
    base = object["offset"].as<int64_t>();
    dst = object["dst_offset"].as<int64_t>();
    if (base < -TZ_SCHEDULE_OFFSET_MAX || base > TZ_SCHEDULE_OFFSET_MAX || dst < INT16_MIN ||
        dst > INT16_MAX)
    {
        return TZ_PARSE_RANGE;
    }
    entry->base_offset_s = (int32_t)base;
    entry->dst_offset_s = (int16_t)dst;
    entry->dst_active = object["dst"].as<bool>();
    return TZ_PARSE_OK;
}


// A string field into a fixed buffer: false if missing, or too long when
// too_long_is_error (else stored empty).
static bool read_text(JsonVariantConst value, char *out, size_t size, bool too_long_is_error)
{
    const char *text = value.as<const char *>();

    out[0] = '\0';
    if (text == NULL)
    {
        return false;
    }
    if (strlen(text) >= size)
    {
        return !too_long_is_error;
    }
    strlcpy(out, text, size);
    return true;
}


static bool read_i16(JsonVariantConst value, int16_t *out)
{
    if (!value.is<int64_t>())
    {
        return false;
    }
    int64_t number = value.as<int64_t>();
    if (number < INT16_MIN || number > INT16_MAX)
    {
        return false;
    }
    *out = (int16_t)number;
    return true;
}


// The leap object (tz_leap.h). null: present false, which is no error.
static TzParseResult read_leap(JsonVariantConst object, TzLeap *leap)
{
    memset(leap, 0, sizeof(*leap));
    if (object.isNull())
    {
        return TZ_PARSE_OK;
    }
    if (!object.is<JsonObjectConst>() || !object["file_valid"].is<bool>() ||
        !object["hash_valid"].is<bool>())
    {
        return TZ_PARSE_LEAP;
    }
    leap->file_valid = object["file_valid"].as<bool>();
    leap->hash_valid = object["hash_valid"].as<bool>();
    // An invalid file may lack any of these: then it is unusable, no error.
    leap->have_dtai =
        read_i16(object["dtai"], &leap->dtai) && read_u32(object["since"], &leap->since_utc);
    (void)read_u32(object["issued"], &leap->issued_utc);
    if (!read_u32(object["expires"], &leap->expires_utc))
    {
        leap->file_valid = false; // nothing to judge it by
    }
    JsonVariantConst next = object["next"];
    if (!next.isNull())
    {
        if (!next.is<JsonObjectConst>() || !read_u32(next["utc"], &leap->next_utc) ||
            !read_i16(next["dtai"], &leap->next_dtai))
        {
            return TZ_PARSE_LEAP;
        }
        leap->have_next = true;
    }
    leap->present = true;
    return TZ_PARSE_OK;
}


static uint8_t source_from(const char *source)
{
    return strcmp(source, "gnss") == 0     ? SML_TZ_SOURCE_GNSS
           : strcmp(source, "geoip") == 0  ? SML_TZ_SOURCE_GEOIP
           : strcmp(source, "pinned") == 0 ? SML_TZ_SOURCE_PINNED
                                           : SML_TZ_SOURCE_NONE;
}


TzParseResult tz_schedule_parse_v1(const char *json, size_t length, TzSchedule *schedule,
                                   TzLeap *leap, char *error, size_t error_size)
{
    JsonDocument document;
    TzEntry entry;
    TzParseResult result;
    size_t index;
    size_t future;
    uint32_t previous;
    uint32_t server_horizon;

    memset(schedule, 0, sizeof(*schedule));
    memset(leap, 0, sizeof(*leap));
    if (error_size != 0)
    {
        error[0] = '\0';
    }
    if (deserializeJson(document, json, length) != DeserializationError::Ok ||
        !document.is<JsonObjectConst>())
    {
        return TZ_PARSE_JSON;
    }
    if (document["error"].is<JsonObjectConst>())
    {
        const char *code = document["error"]["code"] | "?";
        const char *message = document["error"]["message"] | "";

        snprintf(error, error_size, "%s: %s", code, message);
        return TZ_PARSE_SERVER_ERROR;
    }
    // WIRE: v1 since December 2026 has the zone in a tz object; the layout
    // before it (zone, current, next at the top) is refused as a version.
    JsonObjectConst tz = document["tz"].as<JsonObjectConst>();
    if (document["version"].as<int>() != 1 || tz.isNull())
    {
        return TZ_PARSE_VERSION;
    }
    JsonArrayConst current = tz["current"].as<JsonArrayConst>();
    JsonArrayConst next = tz["next"].as<JsonArrayConst>();
    const char *source = document["source"].as<const char *>();

    if (current.isNull() || current.size() < 1 || next.isNull() || source == NULL ||
        !read_text(tz["zone"], schedule->zone, sizeof(schedule->zone), true) ||
        !read_u32(document["generated"], &schedule->generated_utc) ||
        !read_u32(document["refresh_after"], &schedule->refresh_utc) ||
        !read_u32(tz["horizon_end"], &server_horizon) || !tz["ambiguous"].is<bool>() ||
        !tz["geoip_mismatch"].is<bool>() || next.size() > SERVER_ENTRIES_MAX)
    {
        return TZ_PARSE_FIELD;
    }
    result = read_entry(current[0], &schedule->entries[0]);
    if (result != TZ_PARSE_OK)
    {
        return result;
    }
    schedule->count = 1;
    future = next.size();
    previous = schedule->entries[0].utc_seconds;
    schedule->horizon_end_utc = server_horizon;
    for (index = 0; index < future; index++)
    {
        result = read_entry(next[index], &entry);
        if (result != TZ_PARSE_OK)
        {
            return result;
        }
        if (entry.utc_seconds <= previous)
        {
            return TZ_PARSE_ORDER;
        }
        previous = entry.utc_seconds;
        if (index < SML_TZ_TRANSITION_MAX)
        {
            schedule->entries[schedule->count++] = entry;
        }
        else if (index == SML_TZ_TRANSITION_MAX)
        {
            schedule->horizon_end_utc = entry.utc_seconds; // the first one left out
        }
    }
    if (server_horizon <= previous)
    {
        return TZ_PARSE_ORDER; // the horizon must follow every entry sent
    }
    schedule->ambiguous = tz["ambiguous"].as<bool>();
    schedule->geoip_mismatch = tz["geoip_mismatch"].as<bool>();
    if (schedule->geoip_mismatch)
    {
        (void)read_text(tz["geoip_zone"], schedule->geoip_zone, sizeof(schedule->geoip_zone),
                        false);
    }
    // A rule too long to keep is dropped: it is only a fallback.
    if (!read_text(tz["posix"], schedule->posix, sizeof(schedule->posix), false))
    {
        return TZ_PARSE_FIELD;
    }
    JsonObjectConst location = document["location"].as<JsonObjectConst>();
    if (!location.isNull() && location["lat"].is<float>() && location["lon"].is<float>())
    {
        schedule->have_location = true;
        schedule->lat = location["lat"].as<float>();
        schedule->lon = location["lon"].as<float>();
        (void)read_u32(location["radius_m"], &schedule->radius_m);
    }
    (void)read_text(document["data"]["tzdata"], schedule->tzdata, sizeof(schedule->tzdata), false);
    (void)read_text(document["data"]["boundary"], schedule->boundary, sizeof(schedule->boundary),
                    false);
    result = read_leap(document["leap"], leap);
    if (result != TZ_PARSE_OK)
    {
        return result;
    }
    schedule->source = source_from(source);
    schedule->valid = schedule->source != SML_TZ_SOURCE_NONE;
    return schedule->valid ? TZ_PARSE_OK : TZ_PARSE_FIELD;
}


const char *tz_parse_name(TzParseResult result)
{
    static const char *const names[TZ_PARSE_COUNT] = {"ok",
                                                      "not JSON",
                                                      "server error",
                                                      "wrong version",
                                                      "missing field",
                                                      "offset out of range",
                                                      "transitions out of order",
                                                      "leap object malformed"};

    return result < TZ_PARSE_COUNT ? names[result] : "?";
}


const TzEntry *tz_schedule_entry_at(const TzSchedule *schedule, uint32_t utc_seconds)
{
    uint8_t index = 0;

    while (index + 1 < schedule->count && schedule->entries[index + 1].utc_seconds <= utc_seconds)
    {
        index++;
    }
    return &schedule->entries[index];
}


int32_t tz_entry_offset(const TzEntry *entry)
{
    return entry->base_offset_s + (entry->dst_active ? entry->dst_offset_s : 0);
}


static void put_entry(const TzEntry *entry, SML_TZ_ENTRY *wire)
{
    wire->utc_seconds = entry->utc_seconds;
    wire->base_offset_s = entry->base_offset_s;
    wire->dst_offset_s = entry->dst_offset_s;
    wire->flags = entry->dst_active ? SML_TZ_ENTRY_DST_ACTIVE : 0;
    wire->reserved = 0;
}


void tz_schedule_state(const TzSchedule *schedule, bool have_now, uint32_t utc_now,
                       SML_TZ_STATE_PAYLOAD *state)
{
    uint8_t first = 0;
    uint8_t index;

    memset(state, 0, sizeof(*state));
    if (!schedule->valid || schedule->count == 0)
    {
        return; // VALID clear: the PIC keeps what it has
    }
    if (have_now)
    {
        first = (uint8_t)(tz_schedule_entry_at(schedule, utc_now) - schedule->entries);
    }
    state->flags = SML_TZ_VALID | (schedule->ambiguous ? SML_TZ_AMBIGUOUS : 0);
    state->source = schedule->source;
    state->issued_utc = schedule->generated_utc;
    state->horizon_end_utc = schedule->horizon_end_utc;
    state->subsecond_offset_ns = schedule->subsecond_offset_ns;
    put_entry(&schedule->entries[first], &state->current);
    for (index = (uint8_t)(first + 1); index < schedule->count; index++)
    {
        put_entry(&schedule->entries[index], &state->next[state->count++]);
    }
}


bool tz_schedule_same(const TzSchedule *a, const TzSchedule *b)
{
    uint8_t index;

    if (a->valid != b->valid || a->source != b->source || a->ambiguous != b->ambiguous ||
        a->count != b->count || a->horizon_end_utc != b->horizon_end_utc ||
        a->subsecond_offset_ns != b->subsecond_offset_ns || strcmp(a->zone, b->zone) != 0 ||
        strcmp(a->posix, b->posix) != 0)
    {
        return false;
    }
    for (index = 0; index < a->count; index++)
    {
        const TzEntry *x = &a->entries[index];
        const TzEntry *y = &b->entries[index];

        if (x->utc_seconds != y->utc_seconds || x->base_offset_s != y->base_offset_s ||
            x->dst_offset_s != y->dst_offset_s || x->dst_active != y->dst_active)
        {
            return false;
        }
    }
    return true;
}

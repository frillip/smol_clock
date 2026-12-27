#include "tzinfo_request.h"

#include <string.h>

#include "tzinfo_schedule.h"

#define LAT_MAX_E7 INT32_C(900000000)
#define LON_MAX_E7 INT32_C(1800000000)

// One step of the last decimal place kept, in 1e-7 degrees.
static int32_t step_e7(uint8_t decimals)
{
    int32_t step = 10;

    for (; decimals < TZINFO_DECIMALS_MAX; decimals++)
    {
        step *= 10;
    }
    return step;
}


static int32_t round_e7(int32_t value, int32_t step)
{
    int64_t magnitude = value < 0 ? -(int64_t)value : value;
    int64_t rounded = (magnitude + step / 2) / step * step;

    return (int32_t)(value < 0 ? -rounded : rounded);
}


static bool in_range(int32_t lat_e7, int32_t lon_e7)
{
    return lat_e7 >= -LAT_MAX_E7 && lat_e7 <= LAT_MAX_E7 && lon_e7 >= -LON_MAX_E7 &&
           lon_e7 <= LON_MAX_E7;
}


bool tzinfo_place_from(TzinfoPlace *place, int32_t lat_e7, int32_t lon_e7, uint8_t decimals)
{
    int32_t step;

    memset(place, 0, sizeof(*place));
    if (!in_range(lat_e7, lon_e7) || decimals > TZINFO_DECIMALS_MAX)
    {
        return false;
    }
    step = step_e7(decimals);
    place->lat_e7 = round_e7(lat_e7, step);
    place->lon_e7 = round_e7(lon_e7, step);
    place->decimals = decimals;
    return true;
}


bool tzinfo_place_left(const TzinfoPlace *place, int32_t lat_e7, int32_t lon_e7)
{
    int64_t step = step_e7(place->decimals);
    int64_t lat = (int64_t)lat_e7 - place->lat_e7;
    int64_t lon = (int64_t)lon_e7 - place->lon_e7;

    lat = lat < 0 ? -lat : lat;
    lon = lon < 0 ? -lon : lon;
    if (lon > LON_MAX_E7)
    {
        lon = 2 * (int64_t)LON_MAX_E7 - lon; // across the 180 degree meridian
    }
    return lat > step || lon > step;
}


// Appends to out, whose used bytes are *used; size once it does not fit.
static void put(char *out, size_t size, size_t *used, const char *text)
{
    size_t length = strlen(text);

    if (*used >= size || length >= size - *used)
    {
        *used = size;
        return;
    }
    memcpy(out + *used, text, length + 1U);
    *used += length;
}


// The length, or 0 and "" if anything did not fit.
static size_t finished(char *out, size_t size, size_t used)
{
    if (used < size)
    {
        return used;
    }
    if (size != 0U)
    {
        out[0] = '\0';
    }
    return 0;
}


// A rounded value as "51.18", "-0.1", "52": exactly the digits kept.
static void put_degrees(char *out, size_t size, size_t *used, int32_t value, uint8_t decimals)
{
    char text[13]; // "-180.000000" and its NUL, with room
    char *at = text + sizeof(text) - 1;
    uint32_t magnitude = value < 0 ? 0U - (uint32_t)value : (uint32_t)value;
    uint8_t digit = 0;

    *at = '\0';
    magnitude /= (uint32_t)step_e7(decimals);
    do
    {
        if (digit == decimals && decimals != 0U)
        {
            *--at = '.';
        }
        *--at = (char)('0' + magnitude % 10U);
        magnitude /= 10U;
        digit++;
    } while (magnitude != 0U || digit <= decimals);
    if (value < 0)
    {
        *--at = '-';
    }
    put(out, size, used, at);
}


size_t tzinfo_query_place(char *out, size_t size, const TzinfoPlace *place)
{
    char decimals[2] = {(char)('0' + place->decimals), '\0'};
    size_t used = 0;

    // Refused rather than sent wrong, if the place was not made by place_from().
    if (!in_range(place->lat_e7, place->lon_e7) || place->decimals > TZINFO_DECIMALS_MAX)
    {
        return finished(out, size, size);
    }
    put(out, size, &used, "?lat=");
    put_degrees(out, size, &used, place->lat_e7, place->decimals);
    put(out, size, &used, "&lon=");
    put_degrees(out, size, &used, place->lon_e7, place->decimals);
    // WIRE: prec, so the service knows the rounding cell exactly.
    put(out, size, &used, "&prec=");
    put(out, size, &used, decimals);
    return finished(out, size, used);
}


bool tzinfo_zone_name_valid(const char *zone)
{
    size_t length = 0;

    for (; zone[length] != '\0'; length++)
    {
        char c = zone[length];

        if (length == TZINFO_ZONE_BYTES - 1U ||
            !((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '/' || c == '_' || c == '+' || c == '-'))
        {
            return false;
        }
    }
    return length != 0U;
}


size_t tzinfo_query_zone(char *out, size_t size, const char *zone)
{
    size_t used = 0;

    if (!tzinfo_zone_name_valid(zone))
    {
        return finished(out, size, size);
    }
    put(out, size, &used, "?zone=");
    for (; *zone != '\0'; zone++)
    {
        char one[2] = {*zone, '\0'};

        // WIRE: of the characters a name may have, only + needs escaping
        // (Etc/GMT+12): in a query it would mean a space.
        put(out, size, &used, *zone == '+' ? "%2B" : one);
    }
    return finished(out, size, used);
}

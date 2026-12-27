#ifndef TZINFO_REQUEST_H
#define TZINFO_REQUEST_H

/*
 * What to ask smol_tzinfo (portable C, host-tested; smol_tzinfo client_c):
 * the query that follows ".../api/v1/tzinfo". Three ways to ask:
 *   - by position: tzinfo_place_from(), then tzinfo_query_place();
 *   - by zone name: tzinfo_query_zone();
 *   - by the caller's address (GeoIP): no query at all.
 *
 * TRUST: the rounding is what keeps a position private, so a query is made
 * only from a rounded place, never from the position itself.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define TZINFO_QUERY_BYTES  72 // room for either query, its NUL included
#define TZINFO_DECIMALS_MAX 6

    // A position as it is sent: rounded to decimals places (2 is about 1 km).
    typedef struct
    {
        int32_t lat_e7; // degrees x 10^7
        int32_t lon_e7;
        uint8_t decimals;
    } TzinfoPlace;

    // False if a coordinate or decimals is out of range.
    bool tzinfo_place_from(TzinfoPlace *place, int32_t lat_e7, int32_t lon_e7, uint8_t decimals);
    // A position more than a whole rounding step from the place last asked
    // about (half a step of hysteresis: one on a rounding edge does not flap).
    bool tzinfo_place_left(const TzinfoPlace *place, int32_t lat_e7, int32_t lon_e7);

    // "?lat=51.18&lon=-1.83&prec=2". Its length; 0, and "", if it does not fit.
    size_t tzinfo_query_place(char *out, size_t size, const TzinfoPlace *place);
    // "?zone=Europe/London", a + in it escaped. 0 also if it cannot be a name.
    size_t tzinfo_query_zone(char *out, size_t size, const char *zone);
    // 1 to TZINFO_ZONE_BYTES - 1 of A-Z a-z 0-9 / _ + -. Whether the zone
    // exists, only the service knows.
    bool tzinfo_zone_name_valid(const char *zone);

#ifdef __cplusplus
}
#endif

#endif // TZINFO_REQUEST_H

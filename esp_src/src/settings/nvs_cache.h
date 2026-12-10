/*
 * The cache partition: a second NVS partition (partitions.csv) for what may
 * be lost without harm, because it is fetched or learnt again: GNSS aiding
 * data, time zone data cached from the server and the like. Never settings,
 * which stay in the default nvs partition, so a full or damaged cache can
 * never stop a settings save.
 *
 * Used through Preferences with the partition named:
 *   store.begin("namespace", false, NVS_CACHE_PARTITION);
 * only once nvs_cache_ready(). An image on the older table has no cache
 * partition: everything that would use it does without, and the ESP says
 * so (it needs flashing once over USB).
 */
#ifndef NVS_CACHE_H
#define NVS_CACHE_H

#include <Arduino.h>

#define NVS_CACHE_PARTITION "cache"

// At start-up, before anything uses it: initialises the partition. Unusable
// (a new layout, or no free pages): erased and initialised again, being a
// cache. Missing: says so on output.
void nvs_cache_init(Stream *output);
bool nvs_cache_ready(void);

// "NVS:      nvs 227 of 630 entries used (36 %), 8 namespaces; cache 0 of 1638
// (0 %), 0 namespaces": both partitions' use, for esp -v.
void nvs_print_usage(Stream *output);

#endif // NVS_CACHE_H

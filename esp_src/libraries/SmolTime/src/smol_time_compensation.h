/*
 * A correction to the NTP client's clock (smol_time_client.h) from something that
 * knows how the crystal runs between polls: its temperature, say. Given to the
 * client in its configuration. Without one, which is the default, the clock runs on
 * the servers alone and none of this is linked in.
 *
 * The correction is a phase, us, added to UTC - local: the samples have it
 * taken off before they reach the servers' lines and the clock model, and the
 * clock's UTC has it added back, so those see only what it does not explain. It
 * must be continuous: what it knows may change its rate from then on, never the
 * phase so far.
 *
 * Every call is given context, whatever the compensation wants it to be, and is
 * made from the client's own calls, never from an interrupt.
 */
#ifndef SMOL_TIME_COMPENSATION_H
#define SMOL_TIME_COMPENSATION_H

#include <stdbool.h>
#include <stdint.h>

typedef struct
{
    void *context;
    // The correction at local_us, which may be a little in the past (a
    // sample's midpoint), us.
    int64_t (*correction_us)(void *context, int64_t local_us);
    // Its rate now, ppb, + = local slow.
    int64_t (*rate_ppb)(void *context);
    // Whether it is correcting now: the crystal is then taken to be steady
    // enough for no short line to be used.
    bool (*active)(void *context);
    // A good sample of the server followed, to learn from: its offset (UTC -
    // local) before any correction, and round trip, us. NULL if not wanted.
    void (*sample)(void *context, int64_t local_us, int64_t offset_us, int64_t delay_us,
                   int server);
    // The longest it wants between polls now, s, and why, a constant text; 0
    // for no wish. NULL if it never has one.
    uint32_t (*longest_poll_s)(void *context, int64_t local_us, const char **reason);
} SmolTimeCompensation;

#endif // SMOL_TIME_COMPENSATION_H

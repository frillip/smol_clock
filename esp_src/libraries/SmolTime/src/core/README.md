# SmolTime's statistics

The part of [SmolTime](../../README.md) with the mathematics in it, usable by itself: nothing here needs an ESP32 or an Arduino.

A small C99 library for a clock that polls one to five NTP servers and has a crystal that drifts. It turns noisy
polls into one time and one frequency, says how far each can be trusted, and decides how often to ask.

It allocates nothing, does no input or output, and keeps no state of its own. MIT licence.

| | What it does |
| --- | --- |
| `smol_time_line` | One server. Fits a line through its recent polls: offset, frequency, and bounds on both |
| `smol_time_combine` | Several servers. One offset, one frequency and a frequency bound from those that agree |
| `smol_time_poll` | How often to ask a server: seldom while its line predicts well, often when it does not |

It does not send or read NTP packets, decide which servers agree, or steer a clock. Those are the caller's.

## Using it

Copy `src/core/` into the project. The headers work from C99 and from C++11.

```c
#include "smol_time_combine.h"
#include "smol_time_line.h"
#include "smol_time_poll.h"

static SmolTimeLine    lines[3];
static SmolTimePoll    polls[3];
static SmolTimeCombine combine;

void start(void)
{
    smol_time_combine_reset(&combine);
    for (int i = 0; i < 3; i++)
    {
        smol_time_line_reset(&lines[i]);
        smol_time_poll_reset(&polls[i], 128, 512);          // shortest and longest, s
    }
}

// Server i has answered. Returns the seconds to wait before asking it again.
uint32_t answered(int i, int64_t local_us, int64_t offset_us, uint32_t delay_us, uint32_t server_error_us)
{
    SmolTimeLineSample sample = {local_us, offset_us, delay_us, server_error_us};
    smol_time_poll_update(&polls[i], &lines[i], &sample);   // first: it compares the sample with the prediction
    smol_time_line_add(&lines[i], &sample);
    return smol_time_poll_interval_s(&polls[i]);
}

// The time now, as UTC - local. `agrees`, `followed` and `majority` come from the caller's own selection, which can
// use smol_time_line_offset_at() +- smol_time_line_distance_us() as each server's interval.
bool now(int64_t local_us, const bool agrees[3], int followed, bool majority, SmolTimeCombineResult *result)
{
    SmolTimeCombineInput input = {0};
    for (int i = 0; i < 3; i++)
    {
        input.lines[i] = &lines[i];
        input.agrees[i] = agrees[i];
    }
    input.followed = followed;
    input.majority = majority;
    input.local_us = local_us;
    return smol_time_combine_update(&combine, &input, result);
}
```

**Things to know**

- `smol_time_poll_update` goes *before* `smol_time_line_add`.
- `local_us` is a timer that is never adjusted, taken at the exchange's midpoint. `offset_us` is UTC - local, and may be
  as large as a Unix time in microseconds.
- The frequency bound covers noise and *not* the crystal's movement. Add an allowance for that.
- Give near servers the same poll limits. One polled much less often than another looks better than it is while the
  crystal moves.
- If the clock knows that its temperature is moving, cut the longest interval with `smol_time_poll_set_limits`, and put
  it back afterwards. It is the best help it can give.
- Call `smol_time_combine_forget` when the server in a slot is replaced.
- Call it all from one task, or lock around it.

The headers here describe every function.

## What it needs

Measured on Espressif's emulated ESP32, which counts instructions and not cycles:

| | State | Stack | Instructions, at most |
| --- | --- | --- | --- |
| `smol_time_line_add` | 1248 bytes a server | 2.2 KB | 2.5 million |
| `smol_time_combine_update` | 5 bytes | 80 bytes | 41 000 |
| `smol_time_poll_update` | 32 bytes a server | 80 bytes | 7 000 |

About 7 KB of code, besides the mathematics library. `smol_time_line_add` is called once a poll, and 2.5 million
instructions are over 10 ms at 240 MHz: more on a real chip, which has not been measured. Do not call it from
anything that cannot wait.

## How well it does

All three together, in simulation (`tests/core/sim_clock.c`), against polling every server every 128 s. Errors are us RMS after the first
hour, on a crystal that moves 0.2 ppm in 6 hours.

| Servers | Every 128 s | This library | Following one server | Polls saved |
| --- | --- | --- | --- | --- |
| 1 LAN, 3 Internet | 240 | 259 | 259 | 71 % |
| 2 LAN, 3 Internet | 165 | 187 | 265 | 70 % |
| 5 Internet | 796 | 858 | 1211 | 71 % |

Those are simulations. On a real ESP32 it has run in [Smol Clock](https://github.com/frillip/smol_clock) since
2026-12-28: see [SmolTime's README](../../README.md).

**Known limits**

- A path that shifts for a few polls pulls the frequency, by up to about 480 ppb for two or three polls.
- The distance holds the true time only while the server is honest and the crystal's mean rate stays within 1 ppm of its
  recent average. A crystal heated by 5 ppm in five minutes can be outside it until the next poll.
- A lasting difference between the two directions of a path cannot be seen from inside.
- A server whose clock is set while it is polled can, rarely and for some minutes, pull the answer by milliseconds.

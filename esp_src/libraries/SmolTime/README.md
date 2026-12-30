# SmolTime

_An NTP client for the ESP32 that would like to know how wrong it is._

SmolTime polls up to five NTP servers, works out which to believe, and keeps a clock from them. Corrections are slewed
in gently, and the clock is only stepped when it is far out. It learns how fast the ESP32's crystal runs, so the time
stays good between polls, and it says how far out that time may be. Given a pin, it makes a pulse on every UTC second.

It comes from [Smol Clock](https://github.com/frillip/smol_clock), which runs on it. MIT licence.

- **Servers are judged on their own paths.** Each has its own line through its recent samples, its own error and its own
  poll interval. Those that agree and are good enough are combined; those that do not are left out.
- **It asks seldom.** A server is polled every 128 s at first, and less often, up to a limit you set, while its answers
  are what was expected.
- **IPv4 and IPv6,** with a fall back from one to the other.
- **Your `loop()` is never held up.** Lookups and exchanges run in a task of their own.
- **It says what it is doing,** as structs to read and as lines of text for a log, and prints nothing itself.

**Early days.** This is 0.1.0: names may still change. There are no examples yet, and nothing that turns the time into
dates or time zones.

## Using it

It needs the [esp32 Arduino core](https://github.com/espressif/arduino-esp32), 3.3.13 or later in 3.3.x. Put this repository
in the Arduino `libraries` folder, as `SmolTime`.

```cpp
#include <SmolTime.h>
#include <WiFi.h>

static SmolTimeClient ntp; // about 11 KB: static or global, never on the stack

static void on_event(const char *text, void *context)
{
    Serial.printf("NTP: %s\n", text);
}

void setup()
{
    Serial.begin(115200);
    WiFi.begin("network", "password");

    SmolTimeConfig config;
    config.server[0] = "ntp1.example"; // your own, or ones you may use
    config.server[1] = "ntp2.example";
    config.pps_pin = 5; // leave out for no pulse

    smol_time_client_set_event_handler(&ntp, on_event, NULL);
    smol_time_client_init(&ntp, &config);
}

void loop()
{
    static uint32_t shown;
    uint32_t utc;

    smol_time_client_service(&ntp, WiFi.isConnected()); // every pass

    if (smol_time_client_utc_now(&ntp, &utc) && utc != shown)
    {
        SmolTimeStatus status;

        smol_time_client_status(&ntp, &status);
        Serial.printf("%lu +/- %lu us\n", (unsigned long)utc,
                      (unsigned long)(status.uncertainty_ns / 1000));
        shown = utc;
    }
}
```

**Choose servers you may use.** SmolTime polls more often than the [NTP Pool](https://www.ntppool.org/) asks of its users,
and has no default server.

| Header | |
| --- | --- |
| `smol_time_client.h` | The calls, and how the client behaves |
| `smol_time_config.h` | What it is told: servers, the longest poll interval, known path errors, the PPS pin |
| `smol_time_status.h` | What it says: the clock, each server, each PPS edge |
| `smol_time_network.h` | Optional. Your own way of finding servers: a choice between IPv6 and IPv4, or DHCP's NTP server |
| `smol_time_compensation.h` | Optional. Something that knows how the crystal runs between polls, its temperature for one |

**Things to know**

- One client at a time: a second `smol_time_client_init()` returns false.
- Its functions are for one task, the one that runs `loop()`.
- `WiFi.setSleep(false)` makes the exchanges much steadier.
- An NTP client cannot see a lasting difference between the two directions of a path. If you have measured one, say so in
  `asymmetry_us` or `offset_us`.

## How well it does

From a Smol Clock over one night, 2026-12-29 to 30, against its own GNSS receiver: following one server on the local
network, over Wi-Fi, with the crystal's temperature compensated.

| | |
| --- | --- |
| Mean | -67 us, with a correction of +120 us set for the server's path |
| Standard deviation | 73 us |
| Extremes, minute means | -188 and +100 us |

One clock, one night, one good network. Servers on the Internet do worse: [src/core](src/core/README.md) has simulations.

**Temperature compensation is not in the library yet.** Smol Clock has it, and it works there. It will come once it has been
tested on more hardware. `smol_time_compensation.h` is where it, or your own, plugs in.

## The rest

- [`src/core/`](src/core/README.md): the statistics, plain C99 and usable without an ESP32 or Arduino.
- [`tests/`](tests/README.md): how it is tested, on a PC.
- [PROVENANCE.md](PROVENANCE.md): where the code comes from, and why it is MIT.

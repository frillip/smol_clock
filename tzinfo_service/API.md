# tzinfo API, protocol v1

The clock's ESP calls `/tzinfo`. The other endpoints are for monitoring. Every endpoint is a `GET` under `/smol_clock/api/v1/`, and every response is JSON with its keys in alphabetical order. The production service is at `https://rubidium.darksky.io/smol_clock/api/v1/`.

| Endpoint | Purpose |
| --- | --- |
| `/tzinfo` | The timezone at a position, a named zone or the caller's GeoIP location: its schedule of transitions, and the leap-second state |
| `/health` | Liveness |
| `/ready` | Readiness of everything the service depends on |

Protocol v1 was revised in place in December 2026: the response gained its `tz`, `leap` and `location` objects, `valid_until` became `refresh_after`, and `/special` was removed. Only the V2+ clocks call v1, and their ESP firmware changes with it.

## /tzinfo

```
GET /smol_clock/api/v1/tzinfo?lat=51.51&lon=-0.13&prec=2
GET /smol_clock/api/v1/tzinfo?zone=Europe/London
GET /smol_clock/api/v1/tzinfo
```

A request is one of three kinds, and `source` in the response says which:

| Parameters | `source` | The zone |
| --- | --- | --- |
| `lat`, `lon`, optional `prec` | `gnss` | Found from the position |
| `zone` | `pinned` | The one named |
| none | `geoip` | Found from the caller's public IP address, located with MaxMind GeoLite2 City |

- **`lat` and `lon`** are decimal degrees, both or neither. The ESP rounds the position before sending it (`tz precision`), and sends none at all with `tz precision none` or without a GNSS fix.
- **`prec`**, 0–6, is the number of decimal places the position was rounded to. It sets the rounding cell used for `radius_m` and the ambiguity test. Without it, each coordinate's precision is taken from the number of decimals it was sent with, trailing zeros included, up to 6.
- **`zone`** is an IANA timezone name, matched without regard to case against the host's tzdata. Aliases are accepted where the host's tzdata installs them, and are returned as tzdata spells them. It cannot be combined with `lat`, `lon` or `prec`.

### Response

London, 2026-12-14, tzdata 2026f:

```json
{
  "data": {"boundary": "timezonefinder 8.2.0", "tzdata": "2026f"},
  "generated": 1797271536,
  "leap": {
    "dtai": 37,
    "expires": 1814140800,
    "file_valid": true,
    "hash_valid": true,
    "issued": 1783323897,
    "next": null,
    "since": 1483228800
  },
  "location": {"lat": 51.51, "lon": -0.13, "radius_m": 655},
  "refresh_after": 1797876336,
  "source": "gnss",
  "tz": {
    "ambiguous": false,
    "current": [
      {"dst": false, "dst_offset": 3600, "offset": 0, "transition_utc": 1792890000}
    ],
    "geoip_mismatch": false,
    "horizon_end": 1932598800,
    "horizon_start": 1792890000,
    "next": [
      {"dst": true, "dst_offset": 3600, "offset": 0, "transition_utc": 1806195600},
      {"dst": false, "dst_offset": 3600, "offset": 0, "transition_utc": 1824944400}
    ],
    "posix": "GMT0BST,M3.5.0/1,M10.5.0",
    "zone": "Europe/London"
  },
  "version": 1
}
```

(`next` is shortened here. It holds up to eight entries, the last of them 2030-10-27, so `horizon_end` is 2031-03-30.)

At the top level, what the response is:

| Field | Meaning |
| --- | --- |
| `version` | Protocol version, 1 |
| `source` | `gnss`, `pinned` or `geoip` |
| `generated` | UTC epoch the response was evaluated at |
| `refresh_after` | When to ask again at the latest: `generated` plus 7 days |
| `location` | The position the answer was found for. `null` when pinned |
| `data` | `tzdata`: the host's tzdata release, from `tzdata.zi`. `boundary`: what found the zone from the position, and its version |
| `tz` | The timezone |
| `leap` | The leap-second state, or `null` |

### `location`

| Field | Meaning |
| --- | --- |
| `lat`, `lon` | `gnss`: the position as received. `geoip`: MaxMind's position for the address |
| `radius_m` | How far the true position may be from it, metres. `gnss`: half the diagonal of the rounding cell, rounded up. `geoip`: MaxMind's `accuracy_radius` |

The clock keeps its own full-precision position beside the response, to tell whether it has moved since.

### `tz`

| Field | Meaning |
| --- | --- |
| `zone` | The IANA timezone |
| `current` | One entry: the state in force at `generated` |
| `current[0].transition_utc` | When that state began, the latest transition at or before `generated`. 0 if there has been none since 1970 (`Etc/UTC`, say) |
| `next` | The states to come, each in force from its `transition_utc`, in order. Up to `TZINFO_MAX_TRANSITIONS` (8) within `TZINFO_TRANSITION_YEARS` (5) years |
| `horizon_start` | The same as `current[0].transition_utc` |
| `horizon_end` | The first transition not in `next`, or 4294967295 if there is none. The schedule is complete up to it |
| `posix` | The zone's ongoing rule as a POSIX TZ string, the last line of its TZif file. `""` if the file has none. The clock's fallback past `horizon_end` |
| `ambiguous` | The zone may be wrong for the clock's true position. See below |
| `geoip_mismatch` | `gnss` only: MaxMind places the caller's address in another zone. A diagnostic, and expected for a clock away from its network's registered location |
| `geoip_zone` | MaxMind's zone. Present only when `geoip_mismatch` is true |

Each state carries the base offset and the DST adjustment apart:

```
effective offset = offset + (dst ? dst_offset : 0)
```

| Field | Meaning |
| --- | --- |
| `offset` | Base (standard) UTC offset, seconds |
| `dst_offset` | The DST adjustment, seconds. While DST is off it is the amount DST will next apply, so the clock can show it, or 0 if DST never applies again (Eucla, Apia) |
| `dst` | Whether `dst_offset` applies |

The states come from the host's tzdata, through Python `zoneinfo` (the state at an instant) and one `zdump` run per request (the transitions). The service follows whatever that tzdata build says, and does not reinterpret rearguard or vanguard data: Ubuntu's build, for instance, gives Dublin a positive DST in summer.

`ambiguous` is true when any of these holds:

1. `gnss`: a corner of the rounding cell is in another zone, or in none. Two names count as one zone when they are the same TZif file, as an alias and its zone are.
2. `gnss` or `geoip`: the position is in open sea (`Etc/GMT`, `Etc/GMT±n`).
3. `geoip`: MaxMind's own zone for the address differs from the one found from its position.

A `pinned` answer is never ambiguous. False means not known to be ambiguous, not safe: a boundary can cross the rounding cell between its corners.

How the ESP turns `tz` into a schedule for the PIC (folding past transitions, the horizon after the eighth) is in the [ESP README](../esp_src/README.md#timezone).

### `leap`

From the host tzdata's `leap-seconds.list` (`TZINFO_LEAP_SECONDS`, by default `/usr/share/zoneinfo/leap-seconds.list`), the IERS/NIST file, read again whenever it changes.

| Field | Meaning |
| --- | --- |
| `dtai` | TAI−UTC in force at `generated`, seconds (37). Like every offset here it is added to UTC: TAI = UTC + `dtai`. `null` before 1972 |
| `since` | When `dtai` took effect. `null` before 1972 |
| `next` | The next change the file announces, `{"utc": epoch, "dtai": n}`, or `null`. `utc` is a midnight, and `dtai` differs by 1 |
| `issued`, `expires` | The file's own dates (its `#$` and `#@` lines), as Unix time. The file is reissued about every six months |
| `file_valid` | The file is complete and consistent: `#$`, `#@` and `#h` once each, at least one entry, every line well formed, entries in time order, each at 00:00 UTC, each a step of 1 |
| `hash_valid` | The SHA-1 over the file's dates and entries matches its `#h` line |

`leap` is `null` if the file cannot be read. A file that is invalid or expired still gives an object, its flags and `expires` saying so: leap-second data never fails a timezone answer. The clock uses it only when both flags are true and `expires` is still ahead, and prefers the GNSS receiver's own leap-second data when it has it.

## /health and /ready

`/health` answers `{"status": "ok"}` while the process is up.

`/ready` checks each dependency: `zdump`, `timezonefinder`, `geoip` (the GeoLite2 database loaded) and `leap_seconds` (the table readable, valid and not expired). It answers 200 with `"status": "ready"` when the first three are, and 503 with `"not_ready"` otherwise. `leap_seconds` is reported, but as `/tzinfo` answers without it, stale tzdata does not make the service unready.

## Errors

Every error is JSON with an HTTP status:

```json
{"error": {"code": "incomplete_coordinates", "message": "lat and lon must be supplied together"}}
```

| Status | Codes |
| --- | --- |
| 400 | `invalid_lat`, `invalid_lon`, `incomplete_coordinates`, `invalid_prec`, `conflicting_params` (`zone` with `lat`, `lon` or `prec`), `invalid_client_ip`, and Flask's own (`bad_request`) |
| 404 | `not_found` (no such endpoint, `/special` included), `unknown_zone` (`zone` names no timezone the host has), `geoip_not_found` (no location for the address) |
| 405 | `method_not_allowed` (anything but `GET`) |
| 422 | `timezone_not_found` (no zone at the position), `geoip_unresolvable` (a private or local address) |
| 500 | `timezone_database_error`, `zdump_failed`, `internal_error` |
| 503 | `geoip_unavailable` |
| 504 | `zdump_timeout` |

The ESP retries a failed lookup after 5 minutes, doubling up to an hour, and keeps the schedule it has meanwhile.

## The caller's address

Behind a reverse proxy, set `TZINFO_TRUST_PROXY=1` and the address is taken from `X-Forwarded-For`. The service takes the last address in that header, the one the proxy itself added. Anything before it came from the client. Without `TZINFO_TRUST_PROXY` the connection's own address is used.

The address is looked up for every request without `zone`: for the zone itself in `geoip` mode, and for `geoip_mismatch` in `gnss` mode, where an address that cannot be located simply gives `false`.

At INFO level the log records the source and zone of each request, never the coordinates or the address. Those are logged at DEBUG only. Gunicorn's access log, as the supplied unit sets it, and the example proxies' access logs record each request's path without its query string, so they hold no coordinates either. The proxy's log still holds the address, as for any site it serves.

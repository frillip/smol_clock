#!/usr/bin/env python3
"""QA for the tzinfo v1 service over HTTP.

    python3 tzinfo_qa.py https://rubidium.darksky.io/smol_clock/api/v1

Stdlib only. Checks each response's layout, then its schedule against this
machine's zoneinfo, so run it where the tzdata matches the service's (it
warns when data.tzdata differs). Prints one line per case and FAIL lines.
"""
import json
import math
import sys
import urllib.error
import urllib.request
from datetime import datetime, timezone
from pathlib import Path
from zoneinfo import TZPATH, ZoneInfo

BASE = sys.argv[1].rstrip("/") if len(sys.argv) > 1 else "https://rubidium.darksky.io/smol_clock/api/v1"
UINT32_MAX = 4294967295
EARTH_RADIUS_M = 6371008.8
fails = 0


def fail(case, msg):
    global fails
    fails += 1
    print(f"  FAIL {case}: {msg}")


def get(path, method="GET"):
    req = urllib.request.Request(BASE + path, method=method)
    try:
        with urllib.request.urlopen(req, timeout=20) as resp:
            return resp.status, json.loads(resp.read())
    except urllib.error.HTTPError as exc:
        body = exc.read()
        try:
            return exc.code, json.loads(body)
        except ValueError:
            return exc.code, {"raw": body[:200].decode("latin-1")}


def local_tzdata():
    for root in TZPATH:
        try:
            return Path(root, "tzdata.zi").read_text().split("\n", 1)[0].split()[2]
        except (OSError, IndexError):
            pass
    return None


def zstate(z, t):
    d = datetime.fromtimestamp(t, timezone.utc).astimezone(z)
    return d.utcoffset(), d.dst(), d.tzname()


def first_change_after(z, t, limit=UINT32_MAX):
    s0, a = zstate(z, t), t
    while a < limit:
        b = min(a + 6 * 3600, limit)
        if zstate(z, b) != s0:
            lo, hi = a, b
            while hi - lo > 1:
                mid = (lo + hi) // 2
                lo, hi = (mid, hi) if zstate(z, mid) == s0 else (lo, mid)
            return hi
        a = b
    return None


def radius(lat, lat_prec, lon_prec):
    lat_half, lon_half = 0.5 * 10 ** -lat_prec, 0.5 * 10 ** -lon_prec
    return math.ceil(EARTH_RADIUS_M * math.hypot(
        math.radians(lat_half), math.radians(lon_half) * math.cos(math.radians(lat))))


def check_layout(case, r):
    keys = {"data", "generated", "leap", "location", "refresh_after", "source", "tz", "version"}
    if set(r) != keys:
        fail(case, f"root keys {sorted(set(r) ^ keys)} differ")
        return False
    if r["version"] != 1:
        fail(case, f"version {r['version']}")
    if r["refresh_after"] != r["generated"] + 7 * 86400:
        fail(case, "refresh_after != generated + 7 days")
    tzk = {"ambiguous", "current", "geoip_mismatch", "horizon_end", "horizon_start", "next", "posix", "zone"}
    extra = set(r["tz"]) - tzk
    if set(r["tz"]) - extra != tzk or extra - {"geoip_zone"}:
        fail(case, f"tz keys {sorted(set(r['tz']) ^ tzk)}")
    if ("geoip_zone" in r["tz"]) != r["tz"]["geoip_mismatch"]:
        fail(case, "geoip_zone present without geoip_mismatch, or the reverse")
    if r["source"] == "pinned":
        if r["location"] is not None:
            fail(case, "location not null in pinned mode")
    elif set(r["location"] or {}) != {"lat", "lon", "radius_m"}:
        fail(case, f"location keys {sorted(r['location'] or {})}")
    return True


def check_schedule(case, r):
    tz, now = r["tz"], r["generated"]
    z = ZoneInfo(tz["zone"])
    cur, nxt = tz["current"][0], tz["next"]
    eff = lambda s: s["offset"] + (s["dst_offset"] if s["dst"] else 0)
    zeff = lambda t: int(datetime.fromtimestamp(t, timezone.utc).astimezone(z).utcoffset().total_seconds())
    zdst = lambda t: bool(datetime.fromtimestamp(t, timezone.utc).astimezone(z).dst())
    if not cur["dst"] and not any(s["dst"] for s in nxt) and tz["horizon_end"] == UINT32_MAX and cur["dst_offset"] != 0:
        fail(case, f"DST never applies again but dst_offset is {cur['dst_offset']}")
    if eff(cur) != zeff(now):
        fail(case, f"current effective {eff(cur)} != zoneinfo {zeff(now)}")
    if cur["dst"] != zdst(now):
        fail(case, "current dst flag differs from zoneinfo")
    if tz["horizon_start"] != cur["transition_utc"]:
        fail(case, "horizon_start != current.transition_utc")
    t0 = cur["transition_utc"]
    if t0 and zstate(z, t0 - 1) == zstate(z, t0):
        fail(case, f"current.transition_utc {t0} is not a change")
    fc = first_change_after(z, t0, now)
    if fc is not None:
        fail(case, f"a change at {fc} between current.transition_utc and generated")
    prev = now
    for s in nxt:
        t = s["transition_utc"]
        fc = first_change_after(z, prev, t + 1)
        if fc != t:
            fail(case, f"next {t}: zoneinfo's next change after {prev} is {fc}")
        if eff(s) != zeff(t):
            fail(case, f"next {t}: effective {eff(s)} != zoneinfo {zeff(t)}")
        if s["dst"] != zdst(t):
            fail(case, f"next {t}: dst flag differs from zoneinfo")
        prev = t
    fc = first_change_after(z, prev)
    if tz["horizon_end"] != (fc if fc is not None else UINT32_MAX):
        fail(case, f"horizon_end {tz['horizon_end']} != first change after the last entry {fc}")
    if len(nxt) > 8 or any(a["transition_utc"] >= b["transition_utc"] for a, b in zip(nxt, nxt[1:])):
        fail(case, "next not ascending, or more than 8")
    for root in TZPATH:
        p = Path(root, tz["zone"])
        if p.is_file():
            footer = p.read_bytes().rsplit(b"\n", 2)[1].decode()
            if tz["posix"] != footer:
                fail(case, f"posix {tz['posix']!r} != TZif footer {footer!r}")
            break


def split(s):
    return f'{s["offset"]:+d}{"+" if s["dst"] else "/"}{s["dst_offset"]:+d}'


# (case, lat, lon, prec or None, expected zone, expected ambiguous or None)
ZONES = [
    ("London", "51.5074", "-0.1278", 4, "Europe/London", False),
    ("St John's", "47.5615", "-52.7126", 4, "America/St_Johns", False),
    ("Troll", "-72.0117", "2.5350", 4, "Antarctica/Troll", False),
    ("Lord Howe", "-31.5553", "159.0821", 4, "Australia/Lord_Howe", False),
    ("Eucla", "-31.6773", "128.8890", 4, "Australia/Eucla", False),
    ("Chatham", "-43.9535", "-176.5597", 4, "Pacific/Chatham", False),
    ("Kathmandu", "27.7172", "85.3240", 4, "Asia/Kathmandu", False),
    ("Casablanca", "33.5731", "-7.5898", 4, "Africa/Casablanca", False),
    ("Dublin", "53.3498", "-6.2603", 4, "Europe/Dublin", False),
    ("Apia", "-13.8333", "-171.7667", 4, "Pacific/Apia", False),
    ("Kiritimati", "1.8721", "-157.4278", 4, "Pacific/Kiritimati", False),
    ("Pacific, GMT+12", "10.0000", "-178.0000", 4, "Etc/GMT+12", True),
    ("Gulf of Guinea", "0.0000", "0.0000", 4, "Etc/GMT", True),
    # Boundaries and inference
    ("Minho, ES/PT, prec 2", "42.04", "-8.64", 2, None, True),
    ("Baarle, NL/BE, prec 2", "51.44", "4.93", 2, None, None),
    ("no prec, 2 and 4 places", "51.50", "-0.1278", None, "Europe/London", None),
    ("antimeridian, Fiji", "-17.7134", "179.9999", 4, None, None),
    ("north pole", "90", "0", 0, None, None),
]

ERRORS = [
    ("lat only", "/tzinfo?lat=51.5", 400, "incomplete_coordinates"),
    ("prec 7", "/tzinfo?lat=51.5&lon=0&prec=7", 400, "invalid_prec"),
    ("prec text", "/tzinfo?lat=51.5&lon=0&prec=x", 400, "invalid_prec"),
    ("lat 91", "/tzinfo?lat=91&lon=0", 400, "invalid_lat"),
    ("lon 181", "/tzinfo?lat=0&lon=181", 400, "invalid_lon"),
    ("lat nan", "/tzinfo?lat=nan&lon=0", 400, "invalid_lat"),
    ("lat text", "/tzinfo?lat=abc&lon=0", 400, "invalid_lat"),
    ("/special removed", "/special?id=tai", 404, "not_found"),
    ("unknown path", "/nope", 404, "not_found"),
    ("zone unknown", "/tzinfo?zone=Nowhere/Land", 404, "unknown_zone"),
    ("zone empty", "/tzinfo?zone=", 404, "unknown_zone"),
    ("zone with lat, lon", "/tzinfo?zone=Europe/London&lat=51.5&lon=0", 400, "conflicting_params"),
    ("zone with prec", "/tzinfo?zone=Europe/London&prec=2", 400, "conflicting_params"),
]

# (requested name, expected zone): case-insensitive, aliases kept as asked
PINNED = [
    ("europe/london", "Europe/London"),
    ("Asia/Calcutta", "Asia/Calcutta"),
    ("ETC/GMT%2B12", "Etc/GMT+12"),
    ("Australia/Eucla", "Australia/Eucla"),
]

print(f"service {BASE}, local tzdata {local_tzdata()}")
warned = False
for case, lat, lon, prec, want_zone, want_amb in ZONES:
    q = f"/tzinfo?lat={lat}&lon={lon}" + (f"&prec={prec}" if prec is not None else "")
    status, r = get(q)
    if status != 200:
        print(f"{case:26} HTTP {status} {r.get('error', r)}")
        if want_zone:
            fail(case, f"HTTP {status}")
        continue
    if not check_layout(case, r):
        continue
    if not warned and r["data"]["tzdata"] != local_tzdata():
        print(f"  WARNING service tzdata {r['data']['tzdata']} != local {local_tzdata()}: schedule checks may differ")
        warned = True
    tz, cur = r["tz"], r["tz"]["current"][0]
    print(f'{case:26} {tz["zone"]:20} {split(cur):>14} since {cur["transition_utc"]:>10} '
          f'next {len(tz["next"])} horizon_end {tz["horizon_end"]:>10} r {r["location"]["radius_m"]:>6} m '
          f'ambiguous {tz["ambiguous"]!s:5} posix {tz["posix"]!r}')
    if want_zone and tz["zone"] != want_zone:
        fail(case, f"zone {tz['zone']} != {want_zone}")
    if want_amb is not None and tz["ambiguous"] != want_amb:
        fail(case, f"ambiguous {tz['ambiguous']} != {want_amb}")
    if r["source"] != "gnss":
        fail(case, f"source {r['source']}")
    lat_p = prec if prec is not None else len(lat.split(".")[1]) if "." in lat else 0
    lon_p = prec if prec is not None else len(lon.split(".")[1]) if "." in lon else 0
    want_r = radius(float(lat), lat_p, lon_p)
    if r["location"]["radius_m"] != want_r:
        fail(case, f"radius_m {r['location']['radius_m']} != {want_r}")
    check_schedule(case, r)

for name, want in PINNED:
    case = f"pinned {name}"
    status, r = get(f"/tzinfo?zone={name}")
    if status != 200:
        fail(case, f"HTTP {status} {r.get('error')}")
        continue
    if not check_layout(case, r):
        continue
    tz, cur = r["tz"], r["tz"]["current"][0]
    print(f'{case:26} {tz["zone"]:20} {split(cur):>14} source {r["source"]} location {r["location"]} ambiguous {tz["ambiguous"]}')
    if tz["zone"] != want or r["source"] != "pinned":
        fail(case, f"zone {tz['zone']} source {r['source']}")
    if tz["ambiguous"] or tz["geoip_mismatch"]:
        fail(case, "ambiguous or geoip_mismatch set in pinned mode")
    check_schedule(case, r)

for case, path, want_status, want_code in ERRORS:
    status, r = get(path)
    code = r.get("error", {}).get("code") if isinstance(r.get("error"), dict) else None
    print(f"{case:26} HTTP {status} {code}")
    if status != want_status or code != want_code:
        fail(case, f"wanted {want_status} {want_code}")

status, r = get("/tzinfo", method="POST")
print(f"{'POST':26} HTTP {status} {r.get('error', {}).get('code')}")
if status != 405:
    fail("POST", "wanted 405")

status, r = get("/tzinfo")
print(f"{'GeoIP':26} HTTP {status} " + (f"{r['tz']['zone']} r {r['location']['radius_m']} m ambiguous {r['tz']['ambiguous']}"
                                        if status == 200 else str(r.get("error"))))
if status == 200:
    check_layout("GeoIP", r)
    check_schedule("GeoIP", r)
    if r["source"] != "geoip" or r["tz"]["geoip_mismatch"]:
        fail("GeoIP", "source not geoip, or geoip_mismatch set in GeoIP mode")
    leap = r["leap"]
    print(f"{'leap':26} {json.dumps(leap, sort_keys=True)}")
    if not (leap and leap["file_valid"] and leap["hash_valid"] and leap["dtai"] == 37 and leap["expires"] > r["generated"]):
        fail("leap", "not valid, not 37, or expired")

for path in ("/health", "/ready"):
    status, r = get(path)
    print(f"{path:26} HTTP {status} {json.dumps(r, sort_keys=True)}")
    if status != 200:
        fail(path, f"HTTP {status}")

print(f"{fails} failures")
sys.exit(1 if fails else 0)

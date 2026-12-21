#!/usr/bin/env python3
"""Sample a Smol Clock V2+ over its telnet console, one CSV row a sample.

  clock_monitor.py HOST [HOST ...] [--port 23] [--interval 60] [--out FILE]
                   [--raw FILE] [--temp-file PATH] [--once]

For each host, every --interval seconds: connect, ask for the status (an
empty line, sent again if nothing comes: a fresh connection sometimes takes
a few), then `ntp tracking`, `ntp gnss`, `osc`, `esp` and `esp tcomp`, then quit. The
connection is not kept: the ESP's telnet takes one client, and this leaves
it free between samples. Every command used is one that needs no login, so
no password is sent or kept. `pic -v` is not used: it holds the PIC's main
loop up for some 450 ms.

Each sample appends a row to --out (default clock_monitor.csv): the host's
UTC, the clock, and the fields below; a field not found is left empty, so
an older or newer firmware still gives what it can. --raw also appends
everything received, under a header per sample, so anything not parsed now
can be read out later. The clock's own BME280 gives its board temperature
(with pressure and humidity) from the status, from PIC 0.3.41 and ESP
0.3.65. --temp-file reads a temperature from the monitoring host
(millidegrees, as /sys/class/thermal/*/temp, or degrees) too, for a host
beside the clock.

Durations are in nanoseconds, frequencies in ppm. Python 3.8+, standard
library only (a plain socket: telnetlib went in 3.13).
"""
import argparse
import csv
import datetime
import os
import re
import socket
import sys
import time

FIELDS = [
    "utc", "host",
    # The PIC, from the status (rendered by the ESP from the PIC's messages)
    "pic_version", "pic_utc_bound_ns", "pic_source", "pic_lock", "pic_freq_ppm", "pic_freq_loop_ppm", "pic_loop",
    "pic_sync", "gnss_fix", "gnss_tacc_ns",
    # The PIC's BME280 (from the status): the board, the room guessed from it
    "board_temp_c", "ambient_temp_c", "pressure_hpa", "humidity_pct",
    # The PIC's oscillator (osc, printed by the PIC)
    "osc_measured_hz", "osc_measured_ppm", "osc_stored_hz", "osc_stored_ppm", "osc_stored_over",
    # ... stored: the GNSS entry above (at the reference temperature, from
    # firmware that has one), the NTP entry, the one a start would use
    "osc_stored_ntp_ppm", "osc_stored_ntp_windows", "osc_stored_use",
    # ... against NTP over hours (osc's NTP lines): the 6 h mean, its span and
    # board temperature, and at the reference temperature; what NTP holdover
    # would hold now, and whether the loop holds it (the status); the
    # combined estimate (at the reference temperature), its windows, the
    # latest's as measured
    "osc_ntp_mean_ppm", "osc_ntp_mean_h", "osc_ntp_board_c", "osc_ntp_mean_ref_ppm",
    "osc_ntp_hold_ppm", "osc_ntp_holding", "osc_ntp_estimate_ppm",
    "osc_ntp_windows", "osc_ntp_last_ppm", "osc_ntp_last_c",
    # ... the latest 10-minute block (numbered: one row each at 60 s), and the
    # ESP's reference as the PIC sees it (TIME-ESP)
    "osc_ntp_block", "osc_ntp_block_ppm", "osc_ntp_block_c",
    "osc_ntp_esp_followed", "osc_ntp_esp_combined", "osc_ntp_esp_changes", "osc_ntp_esp_change",
    "osc_ntp_esp_crystal_ppm", "osc_ntp_esp_tcomp_ppm",
    # ... its temperature coefficient (osc's Tcomp line): k in ppb/C, how it
    # came (none, learnt, by hand), the estimates it carries, its +/- for the
    # holdover bound
    "osc_k_ppb_per_c", "osc_k_source", "osc_k_estimates", "osc_k_uncertainty",
    # The ESP's NTP (ntp tracking)
    "esp_version", "ntp_server", "ntp_stratum", "ntp_bound_ns", "ntp_synced",
    # ... the PIC's epoch against the ESP's NTP time, and whether NTP is
    # sent to the PIC (0 during a holdover test, ntp pic off)
    "pic_epoch_vs_ntp_ns", "ntp_to_pic",
    "ntp_last_sample_ns", "ntp_correction_ns", "ntp_round_trip_ns",
    "esp_freq_ppm", "esp_skew_ppm", "esp_estimates", "esp_drift_allowed_ppm", "ntp_interval_s",
    # NTP against GNSS (ntp gnss), on GNSS clocks
    "ntp_gnss_latest_ns", "ntp_gnss_hour_mean_ns", "ntp_gnss_hour_sd_ns", "ntp_gnss_hour_rms_ns",
    # The ESP's loop (esp)
    "loop_longest_ns", "loop_longest_by", "loop_slow_passes",
    # The ESP crystal's temperature compensation (esp tcomp): its setting,
    # state, reference temperature, the crystal against it (+ = fast) and
    # the correction so far; the coefficient's source (default, learnt, set),
    # and learning: estimates, the learnt value, the latest fit (+/- its
    # standard error, over its temperature range), the window, the board's
    # movement over the last 30 min, short polls and why (start, moving)
    "tcomp_enabled", "tcomp_ppb_per_c", "tcomp_state", "tcomp_reference_c", "tcomp_crystal_ppb",
    "tcomp_correction_us", "tcomp_source", "tcomp_estimates", "tcomp_learnt_ppb_per_c",
    "tcomp_last_ppb_per_c", "tcomp_last_se_ppb", "tcomp_last_range_c", "tcomp_window",
    "tcomp_short_polls", "tcomp_moved_c", "tcomp_short_reason", "tcomp_last_turn_c",
    "tcomp_last_rho",
    # The monitoring host
    "host_temp_c",
]

UNITS_NS = {"ns": 1, "us": 1000, "ms": 1000000, "s": 1000000000}
NUMBER = r"[-+]?\d+(?:\.\d+)?"
DURATION = r"([-+]?\d+(?:\.\d+)?) (ns|us|ms|s)\b"


def duration_ns(value, unit):
    return round(float(value) * UNITS_NS[unit])


def find(pattern, text, flags=re.M):
    return re.search(pattern, text, flags)


# ---- Parsing ---------------------------------------------------------------------------

def parse_status(text, row):
    """The brief status: an empty line (ESP: ... NTP: ... PIC: ... UTC: ...)."""
    match = find(r"^ESP:\s+(\S+)", text)
    if match:
        row["esp_version"] = match.group(1)
    match = find(r"^PIC:\s+([^,\s]+)", text)
    if match:
        row["pic_version"] = match.group(1)
    match = find(r"^UTC:\s+\S+ \+/-" + DURATION + r", (\w+) (\w+)", text)
    if match:
        row["pic_utc_bound_ns"] = duration_ns(match.group(1), match.group(2))
        row["pic_source"] = match.group(3)
        row["pic_lock"] = match.group(4)
    match = find(r"^Freq:\s+(" + NUMBER + r") ppm \((\w+)\)", text)
    if match:
        row["pic_freq_ppm"] = match.group(1)
        row["pic_loop"] = match.group(2)
    match = find(r"^Freq:.*, loop (" + NUMBER + r") ppm", text)
    if match:
        row["pic_freq_loop_ppm"] = match.group(1)
    match = find(r"^Sync:\s+(.+?)\s*$", text)
    if match:
        row["pic_sync"] = match.group(1)
    match = find(r"^GNSS:\s+([^,]+), tAcc " + DURATION, text)
    if match:
        row["gnss_fix"] = match.group(1)
        row["gnss_tacc_ns"] = duration_ns(match.group(2), match.group(3))
    match = find(r"^Osc:\s+NTP ", text)
    if match:
        row["osc_ntp_holding"] = 1 if find(r"^Osc:.*, HOLDING", text) else 0
    match = find(r"^Env:\s+board (" + NUMBER + r") C(.*)$", text)
    if match:
        row["board_temp_c"] = match.group(1)
        rest = match.group(2)
        for name, pattern in (("ambient_temp_c", r"ambient ~(" + NUMBER + r") C"),
                              ("pressure_hpa", r"(" + NUMBER + r") hPa"),
                              ("humidity_pct", r"(" + NUMBER + r") %RH")):
            found = re.search(pattern, rest)
            if found:
                row[name] = found.group(1)


def parse_tracking(text, row):
    """ntp tracking (also the top of ntp -v)."""
    match = find(r"^Server:\s+\d+ (\S+)(?: \([^)]*\))?, stratum (\d+)", text)
    if match:
        row["ntp_server"] = match.group(1)
        row["ntp_stratum"] = match.group(2)
    match = find(r"^Clock:\s+\S+ \+/-\s?" + DURATION + r", (synced|NOT SYNCED)", text)
    if match:
        row["ntp_bound_ns"] = duration_ns(match.group(1), match.group(2))
        row["ntp_synced"] = 1 if match.group(3) == "synced" else 0
    elif find(r"^Clock:\s+\S+ \+/- over", text):
        row["ntp_bound_ns"] = ""
    if find(r"^Clock:", text):
        row["ntp_to_pic"] = 0 if find(r"^Clock:.*NOT SENT TO THE PIC", text) else 1
    match = find(r"^PIC:\s+epoch " + DURATION + r" from NTP", text)
    if match:
        row["pic_epoch_vs_ntp_ns"] = duration_ns(match.group(1), match.group(2))
    match = find(r"^Last:\s+sample " + DURATION + r", correction " + DURATION +
                 r", round trip " + DURATION, text)
    if match:
        row["ntp_last_sample_ns"] = duration_ns(match.group(1), match.group(2))
        row["ntp_correction_ns"] = duration_ns(match.group(3), match.group(4))
        row["ntp_round_trip_ns"] = duration_ns(match.group(5), match.group(6))
    match = find(r"^Frequency:\s+(" + NUMBER + r") ppm, skew (" + NUMBER + r") \((\d+) estimates",
                 text)
    if match:
        row["esp_freq_ppm"] = match.group(1)
        row["esp_skew_ppm"] = match.group(2)
        row["esp_estimates"] = match.group(3)
    match = find(r"drift allowed (" + NUMBER + r") ppm", text)
    if match:
        row["esp_drift_allowed_ppm"] = match.group(1)
    match = find(r"^Interval:\s+(\d+) s", text)
    if match:
        row["ntp_interval_s"] = match.group(1)


def parse_ntp_gnss(text, row):
    """ntp gnss: the latest and the last hour's summary."""
    match = find(r"^NTP vs GNSS at \S+: latest " + DURATION, text)
    if match:
        row["ntp_gnss_latest_ns"] = duration_ns(match.group(1), match.group(2))
    match = find(r"last hour: mean " + DURATION + r", sd " + DURATION + r", RMS " + DURATION, text)
    if match:
        row["ntp_gnss_hour_mean_ns"] = duration_ns(match.group(1), match.group(2))
        row["ntp_gnss_hour_sd_ns"] = duration_ns(match.group(3), match.group(4))
        row["ntp_gnss_hour_rms_ns"] = duration_ns(match.group(5), match.group(6))


def parse_osc(text, row):
    """osc, as the PIC prints it."""
    match = find(r"^Oscillator: (" + NUMBER + r") Hz \((" + NUMBER + r") ppm\), measured", text)
    if match:
        row["osc_measured_hz"] = match.group(1)
        row["osc_measured_ppm"] = match.group(2)
    # "Stored: 39999924.369 Hz (-1.891 ppm), over 10d 17:13:32", or since
    # the record has two entries, "Stored: GNSS 39999928.000 Hz (-1.800
    # ppm) at 30.00 C (measured at 35.00 C), +/-20 ppb, over 00:10:00, ..."
    # and "          NTP  ... +/-100 ppb, 1 window, ...", either "(a start
    # uses this)" or NONE.
    match = find(r"^\s+Stored: (?:GNSS\s+)?(" + NUMBER + r") Hz \((" + NUMBER + r") ppm\)"
                 r"(?:.*?, over ((?:\d+d )?[\d:]+))?", text)
    if match:
        row["osc_stored_hz"] = match.group(1)
        row["osc_stored_ppm"] = match.group(2)
        row["osc_stored_over"] = match.group(3) or ""
    match = find(r"^\s+NTP\s+" + NUMBER + r" Hz \((" + NUMBER + r") ppm\).*?, (\d+) windows?", text)
    if match:
        row["osc_stored_ntp_ppm"] = match.group(1)
        row["osc_stored_ntp_windows"] = match.group(2)
    match = find(r"^\s+(?:Stored: )?(GNSS|NTP)\s+.*\(a start uses this\)", text)
    if match:
        row["osc_stored_use"] = match.group(1)
    match = find(r"^NTP: (" + NUMBER + r") ppm mean over (" + NUMBER + r") h(?: \(of 6 h\))?"
                 r"(?:, board (" + NUMBER + r") C(?: \((" + NUMBER + r") ppm at)?)?", text)
    if match:
        row["osc_ntp_mean_ppm"] = match.group(1)
        row["osc_ntp_mean_h"] = match.group(2)
        row["osc_ntp_board_c"] = match.group(3) or ""
        row["osc_ntp_mean_ref_ppm"] = match.group(4) or ""
    match = find(r"^\s+Hold: (" + NUMBER + r") ppm", text)
    if match:
        row["osc_ntp_hold_ppm"] = match.group(1)
    match = find(r"^\s+Last 10 min: (" + NUMBER + r") ppm(?:, board (" + NUMBER + r") C)?"
                 r" \(block (\d+)\)", text)
    if match:
        row["osc_ntp_block_ppm"] = match.group(1)
        row["osc_ntp_block_c"] = match.group(2) or ""
        row["osc_ntp_block"] = match.group(3)
    match = find(r"^\s+ESP: following (\d+|none)(?:, combining ([\d ]+|none))?, (\d+) reference "
                 r"changes?(?: \(([^,]+), \d+ min ago\))?; crystal (" + NUMBER + r") ppm"
                 r"(?:, of it temperature (" + NUMBER + r") ppm)?", text)
    if match:
        row["osc_ntp_esp_followed"] = match.group(1)
        row["osc_ntp_esp_combined"] = (match.group(2) or "").strip()
        row["osc_ntp_esp_changes"] = match.group(3)
        row["osc_ntp_esp_change"] = match.group(4) or ""
        row["osc_ntp_esp_crystal_ppm"] = match.group(5)
        row["osc_ntp_esp_tcomp_ppm"] = match.group(6) or ""
    match = find(r"^\s+Estimate: (" + NUMBER + r") ppm(?: at \S+ C)? from (\d+) windows? of 6 h, last (" + NUMBER +
                 r") ppm(?: at (" + NUMBER + r") C)?", text)
    if match:
        row["osc_ntp_estimate_ppm"] = match.group(1)
        row["osc_ntp_windows"] = match.group(2)
        row["osc_ntp_last_ppm"] = match.group(3)
        row["osc_ntp_last_c"] = match.group(4) or ""
    parse_osc_k(text, row)


def parse_osc_k(text, row):
    """osc's Tcomp line: "Tcomp: learnt +6.3 ppb/C (4 estimates, last ...),
    +/-3 ppb/C", "set by hand", or "nothing learnt (0 ppb/C), +/-50 ppb/C"."""
    match = find(r"^Tcomp: (?:(learnt|set by hand) (" + NUMBER + r") ppb/C \((\d+) estimates?"
                 r"|nothing learnt \((" + NUMBER + r") ppb/C\)).*?\+/-(\d+) ppb/C", text)
    if match:
        if match.group(1):
            row["osc_k_source"] = "hand" if match.group(1) == "set by hand" else "learnt"
            row["osc_k_ppb_per_c"] = match.group(2).lstrip("+")
            row["osc_k_estimates"] = match.group(3)
        else:
            row["osc_k_source"] = "none"
            row["osc_k_ppb_per_c"] = match.group(4)
            row["osc_k_estimates"] = "0"
        row["osc_k_uncertainty"] = match.group(5)


def parse_esp(text, row):
    """esp: the longest loop() pass."""
    match = find(r"^ESP (\S+) \(", text)
    if match:
        row["esp_version"] = match.group(1)
    match = find(r"^Loop:\s+longest pass " + DURATION + r"(?: \((\S+))?.*?; (\d+) of \d+ passes over 1 s",
                 text)
    if match:
        row["loop_longest_ns"] = duration_ns(match.group(1), match.group(2))
        row["loop_longest_by"] = (match.group(3) or "").rstrip(",")
        row["loop_slow_passes"] = match.group(4)


def parse_tcomp(text, row):
    """esp tcomp: the ESP crystal's temperature compensation."""
    match = find(r"^esp tcomp: (ON|OFF), (" + NUMBER + r") ppb/C(?: \((\w+)\))?[^;]*; ([A-Z ]+?)(?:,|$)(.*)$",
                 text)
    if not match:
        return
    row["tcomp_enabled"] = "1" if match.group(1) == "ON" else "0"
    row["tcomp_ppb_per_c"] = match.group(2)
    if match.group(3):
        row["tcomp_source"] = match.group(3)
    learning = find(r"^esp tcomp learning: (\d+) estimates(.*)$", text)
    if learning:
        row["tcomp_estimates"] = learning.group(1)
        more = learning.group(2)
        row["tcomp_short_polls"] = "1" if "short polls" in more else "0"
        found = re.search(r"short polls \(([a-z ]+)(?:, \d+ s)?\)", more)
        row["tcomp_short_reason"] = found.group(1) if found else ""
        found = re.search(r"moved (" + NUMBER + r") C", more)
        if found:
            row["tcomp_moved_c"] = found.group(1)
        found = re.search(r"over " + NUMBER + r" C \((" + NUMBER + r") C each way\), r (" + NUMBER + r")",
                          more)
        if found:
            row["tcomp_last_turn_c"], row["tcomp_last_rho"] = found.groups()
        for name, pattern in (("tcomp_learnt_ppb_per_c", r"learnt (" + NUMBER + r") ppb/C"),
                              ("tcomp_window", r"window (\d+) samples")):
            found = re.search(pattern, more)
            if found:
                row[name] = found.group(1)
        found = re.search(r"last (" + NUMBER + r") \+/- (" + NUMBER + r") ppb/C over (" + NUMBER + r") C",
                          more)
        if found:
            row["tcomp_last_ppb_per_c"], row["tcomp_last_se_ppb"], row["tcomp_last_range_c"] = found.groups()
    row["tcomp_state"] = match.group(4).strip()
    rest = match.group(5)
    for name, pattern in (("tcomp_reference_c", r"reference (" + NUMBER + r") C"),
                          ("tcomp_crystal_ppb", r"crystal (" + NUMBER + r") ppb"),
                          ("tcomp_correction_us", r"correction (" + NUMBER + r") us")):
        found = re.search(pattern, rest)
        if found:
            row[name] = found.group(1)


# ---- Talking to the clock --------------------------------------------------------------

IAC = 255


def strip_telnet(data):
    """Bytes as text, telnet negotiation (IAC ...) and CRs taken out."""
    out = bytearray()
    index = 0
    while index < len(data):
        byte = data[index]
        if byte == IAC and index + 1 < len(data):
            command = data[index + 1]
            if command == IAC:
                out.append(IAC)
                index += 2
            elif command in (251, 252, 253, 254):  # WILL, WONT, DO, DONT + option
                index += 3
            elif command == 250:  # SB ... SE
                end = data.find(bytes([IAC, 240]), index)
                index = len(data) if end < 0 else end + 2
            else:
                index += 2
            continue
        out.append(byte)
        index += 1
    return out.decode("utf-8", "replace").replace("\r", "")


class Console:
    def __init__(self, host, port, timeout):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(0.2)
        self.received = []

    def read_until(self, wanted, timeout, quiet=0.4):
        """Text until wanted (a regex) is seen and the line has been quiet for
        quiet seconds, or until timeout. wanted None: until quiet."""
        text = ""
        deadline = time.monotonic() + timeout
        last = time.monotonic()
        seen = wanted is None
        while time.monotonic() < deadline:
            try:
                chunk = self.sock.recv(4096)
            except socket.timeout:
                chunk = None
            if chunk == b"":
                break  # closed
            if chunk:
                text += strip_telnet(chunk)
                last = time.monotonic()
                if not seen and re.search(wanted, re.sub(r"(?m)^(?:> )+", "", text), re.M):
                    seen = True
            elif seen and time.monotonic() - last >= quiet:
                break
        self.received.append(text)
        # Text that came after a prompt (the PIC's, printed once the ESP has
        # answered) starts on the prompt's line: the prompts taken out.
        return re.sub(r"(?m)^(?:> )+", "", text)

    def send(self, line):
        self.sock.sendall(line.encode() + b"\r\n")

    def command(self, line, wanted, timeout=6.0, quiet=0.4):
        self.send(line)
        return self.read_until(wanted, timeout, quiet)

    def close(self):
        try:
            self.send("quit")
        except OSError:
            pass
        self.sock.close()


def sample(host, port, timeout):
    """One sample of host: the row, and everything received."""
    row = {field: "" for field in FIELDS}
    row["utc"] = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    row["host"] = host
    console = Console(host, port, timeout)
    try:
        console.read_until(None, 2.0)  # the banner and the first prompt
        status = ""
        # The status, for an empty line: a fresh connection sometimes needs
        # a few before it answers.
        for _ in range(4):
            status += console.command("", r"^GNSS:|^Sync:|^UTC:\s+unknown", timeout=2.0, quiet=0.6)
            if re.search(r"^PIC:", status, re.M):
                break
        parse_status(status, row)
        parse_tracking(console.command("ntp tracking", r"^Interval:|^Clock:.*NOT SYNCED"), row)
        parse_ntp_gnss(console.command("ntp gnss", r"last hour:|^NTP vs GNSS.*\n.*no", quiet=0.3), row)
        # Printed by the PIC, so it comes after the prompt: waited for.
        # The NTP lines last ("  Estimate:"); older firmware has none and
        # times out.
        parse_osc(console.command("osc", r"^\s+Estimate:", timeout=4.0, quiet=0.5), row)
        parse_esp(console.command("esp", r"^Settings:", quiet=0.5), row)
        # Older firmware has none: its error ends it as quickly.
        parse_tcomp(console.command("esp tcomp", r"^esp tcomp(?: learning)?:|^esp\b.*(?:unknown|expected)",
                                    timeout=3.0, quiet=0.3), row)
    finally:
        console.close()
    return row, "".join(console.received)


def host_temperature(path):
    try:
        with open(path) as handle:
            value = float(handle.read().strip())
    except (OSError, ValueError):
        return ""
    return "%.2f" % (value / 1000.0 if abs(value) > 200 else value)


def file_fields(path):
    """The columns of an existing CSV, or None for a new (or empty) one."""
    if not os.path.exists(path) or os.path.getsize(path) == 0:
        return None
    with open(path, newline="") as handle:
        return next(csv.reader(handle), None)


def write_row(path, row):
    """Appended under the file's own header: a file begun by an older version
    of this script keeps its columns (and the new ones are left out, with a
    warning), so its rows stay aligned."""
    fields = file_fields(path)
    if fields is not None and fields != FIELDS:
        dropped = [name for name in FIELDS if name not in fields and row.get(name) not in (None, "")]
        if dropped and not getattr(write_row, "warned", False):
            print("%s has older columns: leaving out %s (start a new file for them)" %
                  (path, ", ".join(dropped)), file=sys.stderr)
            write_row.warned = True
    with open(path, "a", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=fields or FIELDS, extrasaction="ignore")
        if fields is None:
            writer.writeheader()
        writer.writerow(row)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("hosts", nargs="+", help="the clocks' names or addresses")
    parser.add_argument("--port", type=int, default=23)
    parser.add_argument("--interval", type=float, default=60.0, help="seconds between samples")
    parser.add_argument("--out", default="clock_monitor.csv", help="the CSV to append to")
    parser.add_argument("--raw", help="also append everything received to this file")
    parser.add_argument("--temp-file", help="the monitoring host's temperature, to sample too")
    parser.add_argument("--timeout", type=float, default=10.0, help="connection timeout, seconds")
    parser.add_argument("--once", action="store_true", help="one sample of each, then stop")
    args = parser.parse_args(argv)
    next_at = time.monotonic()
    while True:
        for host in args.hosts:
            try:
                row, raw = sample(host, args.port, args.timeout)
            except OSError as error:
                print("%s: %s" % (host, error), file=sys.stderr, flush=True)
                continue
            if args.temp_file:
                row["host_temp_c"] = host_temperature(args.temp_file)
            write_row(args.out, row)
            if args.raw:
                with open(args.raw, "a", encoding="utf-8") as handle:
                    handle.write("===== %s %s\n%s\n" % (row["utc"], host, raw))
            print("%s %s: PIC %s ppm %s, NTP vs GNSS %s ns, ESP %s ppm, board %s C" %
                  (row["utc"], host, row["pic_freq_ppm"] or "-", row["pic_loop"] or "-",
                   row["ntp_gnss_latest_ns"] or "-", row["esp_freq_ppm"] or "-",
                   row["board_temp_c"] or "-"), flush=True)
        if args.once:
            return 0
        next_at += args.interval
        time.sleep(max(0.0, next_at - time.monotonic()))


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(0)

#!/usr/bin/env python3
"""Tests for the leap-second table behind the /tzinfo leap object.

fixtures/leap-seconds.list is the IERS/NIST file as tzdata 2026f installs it:
issued 2026-07-06, expires 2027-06-28, TAI-UTC 37 since 2017.
"""

import hashlib
import os
import tempfile
import unittest
from datetime import datetime, timezone
from pathlib import Path

from tzinfo_service import NTP_UNIX_EPOCH_DELTA, LeapSecondTable


FIXTURE = Path(__file__).parent / "fixtures" / "leap-seconds.list"
REAL = FIXTURE.read_text(encoding="ascii")


def epoch(iso_date: str) -> int:
    return int(datetime.fromisoformat(iso_date).replace(tzinfo=timezone.utc).timestamp())


def ntp(iso_date: str) -> int:
    return epoch(iso_date) + NTP_UNIX_EPOCH_DELTA


class LeapParseTests(unittest.TestCase):
    def parse(self, text: str, when: str = "2026-12-14T00:00:00"):
        data = LeapSecondTable._parse(text)
        return data, data.state(epoch(when))

    def test_installed_file(self):
        data, state = self.parse(REAL)
        self.assertEqual(state, {
            "dtai": 37,
            "expires": epoch("2027-06-28T00:00:00"),
            "file_valid": True,
            "hash_valid": True,
            "issued": 3992312697 - NTP_UNIX_EPOCH_DELTA,
            "next": None,
            "since": epoch("2017-01-01T00:00:00"),
        })

    def test_value_changes_at_the_exact_second(self):
        _, state = self.parse(REAL, "2017-01-01T00:00:00")
        self.assertEqual((state["dtai"], state["since"]), (37, epoch("2017-01-01T00:00:00")))
        self.assertIsNone(state["next"])
        _, state = self.parse(REAL, "2016-12-31T23:59:59")
        self.assertEqual((state["dtai"], state["since"]), (36, epoch("2015-07-01T00:00:00")))
        self.assertEqual(state["next"], {"utc": epoch("2017-01-01T00:00:00"), "dtai": 37})

    def test_before_1972_has_no_value(self):
        _, state = self.parse(REAL, "1971-06-01T00:00:00")
        self.assertIsNone(state["dtai"])
        self.assertIsNone(state["since"])
        self.assertEqual(state["next"], {"utc": epoch("1972-01-01T00:00:00"), "dtai": 10})

    def test_line_endings_and_blank_lines(self):
        for name, text in (("trailing blanks", REAL + "\n\n  \n"), ("CRLF", REAL.replace("\n", "\r\n"))):
            with self.subTest(name):
                data, state = self.parse(text)
                self.assertTrue(data.file_valid)
                self.assertTrue(data.hash_valid)
                self.assertEqual(state["dtai"], 37)

    def test_announced_change(self):
        # Any edit breaks the hash, but the structure stays valid.
        data, state = self.parse(REAL + f"{ntp('2027-07-01T00:00:00')}\t38\t# 1 Jul 2027\n")
        self.assertTrue(data.file_valid)
        self.assertFalse(data.hash_valid)
        self.assertEqual(state["dtai"], 37)
        self.assertEqual(state["next"], {"utc": epoch("2027-07-01T00:00:00"), "dtai": 38})

    def test_negative_leap_second_is_valid(self):
        data, state = self.parse(REAL + f"{ntp('2027-07-01T00:00:00')}\t36\n")
        self.assertTrue(data.file_valid)
        self.assertEqual(state["next"]["dtai"], 36)

    def test_structural_faults(self):
        cases = {
            "off-midnight entry": REAL + f"{ntp('2027-07-01T09:00:00')}\t38\n",
            "step of 2": REAL + f"{ntp('2027-07-01T00:00:00')}\t39\n",
            "out of order": REAL + f"{ntp('2016-07-01T00:00:00')}\t36\n",
            "no #$": REAL.replace("#$", "# $"),
            "no #@": REAL.replace("#@", "# @"),
            "no #h": REAL.replace("#h", "# h"),
            "duplicate #@": REAL + "#@\t4023129600\n",
            "malformed data line": REAL + "3692217600 37 extra\n",
            "short #h": REAL.replace("#h\ta9bad145 84c31c70 758402aa b37bfd54 5923836a",
                                     "#h\ta9bad145 84c31c70"),
        }
        for name, text in cases.items():
            with self.subTest(name):
                self.assertNotEqual(text, REAL)
                data, state = self.parse(text)
                self.assertFalse(data.file_valid)
                # The flags describe the file; a value is still reported.
                self.assertIsNotNone(state["dtai"])

    def test_hash_faults(self):
        cases = {
            "edited value": REAL.replace("3692217600      37", "3692217600      38"),
            "edited expiry": REAL.replace("#@\t4023129600", "#@\t4023129601"),
            "wrong hash": REAL.replace("a9bad145", "a9bad146"),
            "no #$": REAL.replace("#$", "# $"),
            "duplicate #@": REAL + "#@\t4023129600\n",
        }
        for name, text in cases.items():
            with self.subTest(name):
                self.assertNotEqual(text, REAL)
                data, _ = self.parse(text)
                self.assertFalse(data.hash_valid)

    def test_hash_words_without_leading_zeros(self):
        # The published files have sometimes dropped a word's leading zeros.
        # Find an expiry whose hash has a word starting with 0.
        body = "3692217600\t37\n"
        for expires in range(4023129600, 4023129600 + 1000):
            digest = hashlib.sha1(f"3992312697{expires}369221760037".encode()).hexdigest()
            words = [digest[i:i + 8] for i in range(0, 40, 8)]
            if any(word.startswith("0") for word in words):
                break
        else:
            self.fail("no hash with a leading zero in range")
        text = f"#$\t3992312697\n#@\t{expires}\n{body}#h\t" + " ".join(w.lstrip("0") or "0" for w in words) + "\n"
        data, state = self.parse(text)
        self.assertTrue(data.file_valid)
        self.assertTrue(data.hash_valid)
        self.assertEqual(state["dtai"], 37)

    def test_not_text(self):
        data, state = self.parse("")
        self.assertFalse(data.file_valid)
        self.assertFalse(data.hash_valid)
        self.assertIsNone(state["dtai"])


class LeapTableTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.path = Path(self.tmp.name) / "leap-seconds.list"
        self.now = epoch("2026-12-14T00:00:00")

    def tearDown(self):
        self.tmp.cleanup()

    def test_missing_file_is_none(self):
        table = LeapSecondTable(str(self.path))
        self.assertIsNone(table.state(self.now))
        self.assertFalse(table.ready(self.now))

    def test_ready_needs_valid_and_unexpired(self):
        self.path.write_text(REAL, encoding="ascii")
        table = LeapSecondTable(str(self.path))
        self.assertTrue(table.ready(self.now))
        self.assertFalse(table.ready(epoch("2027-06-28T00:00:00")))

    def test_binary_file_is_invalid_not_missing(self):
        self.path.write_bytes(b"\xff\xfe\x00junk")
        state = LeapSecondTable(str(self.path)).state(self.now)
        self.assertIsNotNone(state)
        self.assertFalse(state["file_valid"])
        self.assertFalse(state["hash_valid"])

    def test_replaced_file_is_reread(self):
        self.path.write_text(REAL, encoding="ascii")
        table = LeapSecondTable(str(self.path))
        self.assertIsNone(table.state(self.now)["next"])
        self.path.write_text(REAL + f"{ntp('2027-07-01T00:00:00')}\t38\n", encoding="ascii")
        os.utime(self.path, ns=(1, 1))
        self.assertEqual(table.state(self.now)["next"]["dtai"], 38)
        self.path.unlink()
        self.assertIsNone(table.state(self.now))


if __name__ == "__main__":
    unittest.main()

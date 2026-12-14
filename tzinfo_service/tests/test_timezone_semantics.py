#!/usr/bin/env python3
"""Regression tests for Smol Clock timezone protocol semantics.

Run from the application directory:
    .venv/bin/python -m unittest -v tests.test_timezone_semantics
"""

import unittest
from datetime import datetime, timezone
from unittest.mock import patch

from tests.zones import installed_alias
from tzinfo_service import ServiceError, TzInfoService, inferred_precision


UTC = timezone.utc


def epoch(iso_date: str) -> int:
    return int(datetime.fromisoformat(iso_date).replace(tzinfo=UTC).timestamp())


def effective_offset(state) -> int:
    return state.offset + (state.dst_offset if state.dst else 0)


class TimezoneSemanticsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.service = TzInfoService(
            db_path="/nonexistent/GeoLite2-City.mmdb",
            transition_years=5,
            max_transitions=8,
        )

    def assert_protocol_invariant(self, zone: str, when: str):
        ts = epoch(when)
        state, _ = self.service.snapshot(zone, ts)
        effective, _active_delta, _active = self.service._zoneinfo_state(zone, ts)
        self.assertEqual(effective_offset(state), effective, (zone, when, state))
        self.assertLessEqual(state.transition_utc, ts)

    def test_protocol_invariant_pathological_zones(self):
        cases = [
            ("Europe/London", "2026-01-15T12:00:00"),
            ("Europe/London", "2026-08-15T12:00:00"),
            ("Europe/Berlin", "2026-08-15T12:00:00"),
            ("America/New_York", "2026-01-15T12:00:00"),
            ("America/New_York", "2026-08-15T12:00:00"),
            ("Australia/Lord_Howe", "2026-01-15T12:00:00"),
            ("Australia/Lord_Howe", "2026-08-15T12:00:00"),
            ("Asia/Kolkata", "2026-08-15T12:00:00"),
            ("Asia/Kathmandu", "2026-08-15T12:00:00"),
            ("Pacific/Chatham", "2026-01-15T12:00:00"),
            ("Africa/Casablanca", "2026-03-15T12:00:00"),
            ("Africa/Casablanca", "2026-08-15T12:00:00"),
            ("Antarctica/Troll", "2026-01-15T12:00:00"),
            ("Antarctica/Troll", "2026-08-15T12:00:00"),
            ("Etc/UTC", "2026-08-15T12:00:00"),
        ]
        for zone, when in cases:
            with self.subTest(zone=zone, when=when):
                self.assert_protocol_invariant(zone, when)

    def test_current_transition_is_most_recent_past_transition(self):
        ts = epoch("2026-08-15T12:00:00")
        state, future = self.service.snapshot("Europe/London", ts)

        self.assertGreater(state.transition_utc, 0)
        self.assertLessEqual(state.transition_utc, ts)
        self.assertTrue(state.dst)
        self.assertEqual(state.offset, 0)
        self.assertEqual(state.dst_offset, 3600)
        self.assertTrue(future)
        self.assertGreater(future[0].transition_utc, ts)

    def test_no_modern_transition_uses_zero_sentinel(self):
        state, transitions = self.service.snapshot(
            "Etc/UTC", epoch("2026-08-15T12:00:00")
        )
        self.assertEqual(state.transition_utc, 0)
        self.assertFalse(state.dst)
        self.assertEqual(state.offset, 0)
        self.assertEqual(state.dst_offset, 0)
        self.assertEqual(transitions, [])

    def test_half_hour_dst_is_preserved(self):
        state, _ = self.service.snapshot(
            "Australia/Lord_Howe", epoch("2026-01-15T12:00:00")
        )
        self.assertTrue(state.dst)
        self.assertEqual(state.dst_offset, 1800)
        self.assertEqual(state.offset, 37800)

    def test_casablanca_rearguard_semantics_are_self_consistent(self):
        cases = [
            ("2026-03-15T12:00:00", 0),
            ("2026-04-01T12:00:00", 3600),
            ("2026-10-01T12:00:00", 0),
        ]
        for when, expected_effective in cases:
            with self.subTest(when=when):
                ts = epoch(when)
                state, _ = self.service.snapshot("Africa/Casablanca", ts)
                self.assertEqual(effective_offset(state), expected_effective)
                zoneinfo_effective, _, _ = self.service._zoneinfo_state(
                    "Africa/Casablanca", ts
                )
                self.assertEqual(effective_offset(state), zoneinfo_effective)

    def test_no_dst_quarter_hour_zone(self):
        state, transitions = self.service.snapshot(
            "Asia/Kathmandu", epoch("2026-08-15T12:00:00")
        )
        self.assertFalse(state.dst)
        self.assertEqual(state.offset, 20700)
        self.assertEqual(state.dst_offset, 0)
        self.assertEqual(transitions, [])

    def test_each_returned_transition_is_self_consistent(self):
        zones = (
            "Europe/London",
            "America/New_York",
            "Australia/Lord_Howe",
            "Africa/Casablanca",
            "Antarctica/Troll",
        )
        for zone in zones:
            _, transitions = self.service.snapshot(
                zone, epoch("2026-08-15T12:00:00")
            )
            for item in transitions:
                with self.subTest(zone=zone, transition_utc=item.transition_utc):
                    effective, _, _ = self.service._zoneinfo_state(
                        zone, item.transition_utc
                    )
                    self.assertEqual(effective_offset(item), effective)

    def test_snapshot_invokes_zdump_once(self):
        original = self.service._zdump_records
        with patch.object(
            self.service,
            "_zdump_records",
            wraps=original,
        ) as mocked:
            self.service.snapshot("Europe/London", epoch("2026-08-15T12:00:00"))
            self.assertEqual(mocked.call_count, 1)

    def test_response_layout(self):
        now = epoch("2026-08-15T12:00:00")
        response = self.service.build_response(
            "Europe/London", "gnss", now, lat=51.5074, lon=-0.1278, radius_m=7
        )

        self.assertEqual(
            set(response),
            {"data", "generated", "leap", "location", "refresh_after", "source", "tz", "version"},
        )
        self.assertEqual(response["generated"], now)
        self.assertEqual(response["refresh_after"], now + 7 * 24 * 60 * 60)
        self.assertEqual(response["source"], "gnss")
        self.assertEqual(response["version"], 1)
        self.assertEqual(response["location"], {"lat": 51.5074, "lon": -0.1278, "radius_m": 7})
        self.assertEqual(set(response["data"]), {"boundary", "tzdata"})
        tz = response["tz"]
        self.assertEqual(
            set(tz),
            {"ambiguous", "current", "geoip_mismatch", "horizon_end", "horizon_start",
             "next", "posix", "zone"},
        )
        self.assertEqual(tz["zone"], "Europe/London")
        self.assertEqual(len(tz["current"]), 1)
        for item in tz["current"] + tz["next"]:
            self.assertEqual(set(item), {"dst", "dst_offset", "offset", "transition_utc"})

    def test_horizon_is_the_first_transition_not_sent(self):
        now = epoch("2026-12-14T00:00:00")
        tz = self.service.build_response(
            "Europe/London", "gnss", now, lat=51.5, lon=0.0, radius_m=1
        )["tz"]
        self.assertEqual(len(tz["next"]), 8)
        self.assertEqual(tz["horizon_start"], tz["current"][0]["transition_utc"])
        self.assertEqual(tz["next"][-1]["transition_utc"], epoch("2030-10-27T01:00:00"))
        self.assertEqual(tz["horizon_end"], epoch("2031-03-30T01:00:00"))

    def test_horizon_is_open_without_future_transitions(self):
        now = epoch("2026-12-14T00:00:00")
        for zone in ("Asia/Kathmandu", "Etc/UTC", "Australia/Eucla"):
            with self.subTest(zone=zone):
                tz = self.service.build_response(
                    zone, "gnss", now, lat=0.0, lon=0.0, radius_m=1
                )["tz"]
                self.assertEqual(tz["next"], [])
                self.assertEqual(tz["horizon_end"], 4294967295)

    def test_horizon_stops_at_the_transition_years_window(self):
        service = TzInfoService(
            db_path="/nonexistent/GeoLite2-City.mmdb", transition_years=1, max_transitions=8
        )
        now = epoch("2026-12-14T00:00:00")
        tz = service.build_response("Europe/London", "gnss", now, lat=51.5, lon=0.0, radius_m=1)["tz"]
        self.assertEqual([item["transition_utc"] for item in tz["next"]],
                         [epoch("2027-03-28T01:00:00"), epoch("2027-10-31T01:00:00")])
        self.assertEqual(tz["horizon_end"], epoch("2028-03-26T01:00:00"))

    def test_posix_is_the_tzif_footer(self):
        now = epoch("2026-12-14T00:00:00")
        cases = {
            "Europe/London": "GMT0BST,M3.5.0/1,M10.5.0",
            "Antarctica/Troll": "<+00>0<+02>-2,M3.5.0/1,M10.5.0/3",
            "Asia/Kathmandu": "<+0545>-5:45",
            "Etc/GMT+12": "<-12>12",
        }
        for zone, posix in cases.items():
            with self.subTest(zone=zone):
                tz = self.service.build_response(zone, "gnss", now, lat=0.0, lon=0.0, radius_m=1)["tz"]
                self.assertEqual(tz["posix"], posix)

    def test_inactive_dst_reports_the_next_dst_amount(self):
        winter = epoch("2026-12-14T00:00:00")
        for zone, amount in (("Europe/London", 3600), ("Antarctica/Troll", 7200),
                             ("Australia/Lord_Howe", 1800)):
            with self.subTest(zone=zone):
                ts = winter if zone != "Australia/Lord_Howe" else epoch("2026-07-15T00:00:00")
                state, _ = self.service.snapshot(zone, ts)
                self.assertFalse(state.dst)
                self.assertEqual(state.dst_offset, amount)

    def test_abolished_dst_reports_zero(self):
        # Eucla's last DST ended in 2009, Apia's in 2021: neither returns.
        now = epoch("2026-12-14T00:00:00")
        for zone in ("Australia/Eucla", "Pacific/Apia", "Asia/Kathmandu"):
            with self.subTest(zone=zone):
                state, transitions = self.service.snapshot(zone, now)
                self.assertFalse(state.dst)
                self.assertEqual(state.dst_offset, 0)
                self.assertEqual(transitions, [])

    def test_dst_amount_before_abolition_is_kept(self):
        # Apia in the southern winter of 2020: DST was still to come that
        # September, so the inactive amount is the coming one, not 0.
        state, _ = self.service.snapshot("Pacific/Apia", epoch("2020-07-01T00:00:00"))
        self.assertFalse(state.dst)
        self.assertEqual(state.dst_offset, 3600)

    def test_pinned_zone_matching(self):
        self.assertEqual(self.service.pinned_zone("europe/london"), "Europe/London")
        self.assertEqual(self.service.pinned_zone(" ETC/GMT+12 "), "Etc/GMT+12")
        alias = installed_alias()
        if alias:
            # An alias is accepted and kept as asked.
            self.assertEqual(self.service.pinned_zone(alias[0].lower()), alias[0])
        for bad in ("Nowhere/Land", "", "../etc/passwd", "/usr/share/zoneinfo/UTC"):
            with self.subTest(name=bad):
                with self.assertRaises(ServiceError) as caught:
                    self.service.pinned_zone(bad)
                self.assertEqual(caught.exception.status, 404)
                self.assertEqual(caught.exception.code, "unknown_zone")

    def test_pinned_response(self):
        now = epoch("2026-12-14T00:00:00")
        response = self.service.build_response(
            "Etc/GMT+12", "pinned", now, lat=None, lon=None, radius_m=None
        )
        self.assertEqual(response["source"], "pinned")
        self.assertIsNone(response["location"])
        # Asked for by name: not open sea.
        self.assertFalse(response["tz"]["ambiguous"])
        self.assertFalse(response["tz"]["geoip_mismatch"])
        self.assertEqual(response["tz"]["current"][0]["offset"], -43200)

    def test_open_sea_is_ambiguous_by_position(self):
        now = epoch("2026-12-14T00:00:00")
        for zone in ("Etc/GMT+12", "Etc/GMT", "Etc/GMT-3"):
            with self.subTest(zone=zone):
                tz = self.service.build_response(zone, "gnss", now, lat=0.0, lon=0.0, radius_m=1)["tz"]
                self.assertTrue(tz["ambiguous"])

    def test_same_zone(self):
        self.assertTrue(self.service.same_zone("Europe/London", "Europe/London"))
        alias = installed_alias()
        if alias:
            self.assertTrue(self.service.same_zone(*alias))
        self.assertFalse(self.service.same_zone("Europe/London", "Europe/Dublin"))
        self.assertFalse(self.service.same_zone("Nowhere/Land", "Europe/London"))
        self.assertFalse(self.service.same_zone("../x", "Europe/London"))

    def test_geoip_mismatch(self):
        now = epoch("2026-12-14T00:00:00")
        build = lambda zone, source, geoip_zone: self.service.build_response(
            zone, source, now, lat=22.57, lon=88.36, radius_m=1, geoip_zone=geoip_zone)["tz"]

        alias = installed_alias()
        if alias:
            tz = build(alias[1], "gnss", alias[0])
            self.assertFalse(tz["geoip_mismatch"], "an alias is the same zone")
            self.assertNotIn("geoip_zone", tz)

        tz = build("Asia/Kolkata", "gnss", "Asia/Dhaka")
        self.assertTrue(tz["geoip_mismatch"])
        self.assertEqual(tz["geoip_zone"], "Asia/Dhaka")
        self.assertFalse(tz["ambiguous"])

        tz = build("Asia/Kolkata", "gnss", None)
        self.assertFalse(tz["geoip_mismatch"])

        # In GeoIP mode the disagreement makes the answer ambiguous instead.
        tz = build("Asia/Kolkata", "geoip", "Asia/Dhaka")
        self.assertFalse(tz["geoip_mismatch"])
        self.assertNotIn("geoip_zone", tz)
        self.assertTrue(tz["ambiguous"])

    def test_rounding_cell_radius(self):
        # Half the diagonal of the rounding cell, rounded up.
        cases = [
            (-72.0117, 4, 4, 6),
            (51.51, 2, 2, 655),
            (0.0, 0, 0, 78627),  # 0.5 degree x sqrt 2 on the 6371008.8 m sphere
            (51.50, 2, 4, 556),
        ]
        for lat, lat_prec, lon_prec, radius in cases:
            with self.subTest(lat=lat, lat_prec=lat_prec, lon_prec=lon_prec):
                got, _ = self.service.rounding_cell(lat, 0.0, lat_prec, lon_prec, "Etc/GMT")
                self.assertEqual(got, radius)

    def test_rounding_cell_corners(self):
        # Mid-England at 2 places: every corner is in London.
        _, ambiguous = self.service.rounding_cell(52.5, -1.5, 2, 2, "Europe/London")
        self.assertFalse(ambiguous)
        # A whole degree around 42N 8W spans Spain and Portugal.
        _, ambiguous = self.service.rounding_cell(42.0, -8.0, 0, 0, "Europe/Madrid")
        self.assertTrue(ambiguous)
        # A whole degree on 7.5E, where the open-sea zones GMT and GMT-1 meet.
        _, ambiguous = self.service.rounding_cell(0.0, 7.5, 0, 0, "Etc/GMT")
        self.assertTrue(ambiguous)

    def test_rounding_cell_corner_without_zone(self):
        # A corner for which the lookup finds no zone at all is ambiguous.
        # TimezoneFinder's methods are read-only: replace the whole finder.
        class Finder:
            @staticmethod
            def timezone_at(lat, lng):
                return None if lat > 50.0 else "Europe/London"

        with patch.object(self.service, "timezone_finder", Finder()):
            _, ambiguous = self.service.rounding_cell(50.0, 0.0, 2, 2, "Europe/London")
        self.assertTrue(ambiguous)


class PrecisionTests(unittest.TestCase):
    def test_inferred_precision(self):
        cases = {"51": 0, "51.5": 1, "51.50": 2, "-0.1278": 4, "51.12345678": 6, "1e-3": 3, "5E+1": 0}
        for text, places in cases.items():
            with self.subTest(text=text):
                self.assertEqual(inferred_precision(text), places)

    def test_inferred_precision_rejects_junk(self):
        with self.assertRaises(ServiceError) as caught:
            inferred_precision("abc")
        self.assertEqual(caught.exception.code, "invalid_prec")


if __name__ == "__main__":
    unittest.main()

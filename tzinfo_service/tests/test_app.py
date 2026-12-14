#!/usr/bin/env python3
"""HTTP-level tests: the /tzinfo request modes and errors, the leap object
with and without leap-second data, readiness, the removed /special, and the
forwarded client address. No GeoIP database is loaded."""

import os
import shutil
import tempfile
import unittest
from pathlib import Path

import tzinfo_service
from tests.zones import installed_alias
from tzinfo_service import create_app


FIXTURE = Path(__file__).parent / "fixtures" / "leap-seconds.list"


class AppTests(unittest.TestCase):
    def make_app(self, leap_path: str, trust_proxy: bool = False):
        environment = {
            "TZINFO_GEOIP_DB": "/nonexistent/GeoLite2-City.mmdb",
            "TZINFO_LEAP_SECONDS": leap_path,
            "TZINFO_TRUST_PROXY": "1" if trust_proxy else "0",
        }
        saved = {name: os.environ.get(name) for name in environment}
        os.environ.update(environment)
        try:
            return create_app()
        finally:
            for name, value in saved.items():
                if value is None:
                    os.environ.pop(name, None)
                else:
                    os.environ[name] = value

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.leap_path = Path(self.tmp.name) / "leap-seconds.list"
        shutil.copyfile(FIXTURE, self.leap_path)
        self.missing_leap = str(Path(self.tmp.name) / "missing.list")
        self.client = self.make_app(str(self.leap_path)).test_client()

    def tearDown(self):
        self.tmp.cleanup()

    def get_error(self, query: str, status: int, code: str):
        response = self.client.get(tzinfo_service.API_PATH + query)
        self.assertEqual(response.status_code, status, response.get_json())
        self.assertEqual(response.get_json()["error"]["code"], code)

    def test_wrong_method_is_405_not_500(self):
        response = self.client.post(tzinfo_service.API_PATH)
        self.assertEqual(response.status_code, 405)
        self.assertEqual(response.get_json()["error"]["code"], "method_not_allowed")

    def test_unknown_path_is_404(self):
        response = self.client.get("/smol_clock/api/v1/nothing")
        self.assertEqual(response.status_code, 404)
        self.assertEqual(response.get_json()["error"]["code"], "not_found")

    def test_special_is_gone(self):
        response = self.client.get("/smol_clock/api/v1/special?id=tai")
        self.assertEqual(response.status_code, 404)
        self.assertEqual(response.get_json()["error"]["code"], "not_found")

    def test_position_request(self):
        response = self.client.get(tzinfo_service.API_PATH + "?lat=51.5074&lon=-0.1278&prec=4")
        self.assertEqual(response.status_code, 200)
        body = response.get_json()
        self.assertEqual(body["version"], 1)
        self.assertEqual(body["source"], "gnss")
        self.assertEqual(body["tz"]["zone"], "Europe/London")
        self.assertFalse(body["tz"]["ambiguous"])
        # No GeoIP database: nothing to compare with.
        self.assertFalse(body["tz"]["geoip_mismatch"])
        self.assertEqual(body["location"], {"lat": 51.5074, "lon": -0.1278, "radius_m": 7})
        self.assertEqual(body["refresh_after"], body["generated"] + 7 * 24 * 60 * 60)
        self.assertTrue(body["leap"]["file_valid"])
        self.assertTrue(body["leap"]["hash_valid"])
        self.assertEqual(body["leap"]["dtai"], 37)

    def test_keys_are_alphabetical(self):
        raw = self.client.get(tzinfo_service.API_PATH + "?lat=51.5074&lon=-0.1278").get_data(as_text=True)
        self.assertLess(raw.index('"data"'), raw.index('"generated"'))
        self.assertLess(raw.index('"refresh_after"'), raw.index('"source"'))
        self.assertLess(raw.index('"source"'), raw.index('"tz"'))

    def test_precision_inferred_per_axis(self):
        # 2 places of latitude, 4 of longitude: half the diagonal of a
        # 0.01 x 0.0001 degree cell at 51.5N.
        body = self.client.get(tzinfo_service.API_PATH + "?lat=51.50&lon=-0.1278").get_json()
        self.assertEqual(body["location"]["radius_m"], 556)

    def test_pinned_request(self):
        response = self.client.get(tzinfo_service.API_PATH + "?zone=europe/london")
        self.assertEqual(response.status_code, 200)
        body = response.get_json()
        self.assertEqual(body["source"], "pinned")
        self.assertEqual(body["tz"]["zone"], "Europe/London")
        self.assertIsNone(body["location"])
        self.assertFalse(body["tz"]["ambiguous"])

    def test_pinned_alias_and_open_sea_zone(self):
        alias = installed_alias()
        if alias:
            body = self.client.get(tzinfo_service.API_PATH + "?zone=" + alias[0]).get_json()
            self.assertEqual(body["tz"]["zone"], alias[0])
        body = self.client.get(tzinfo_service.API_PATH + "?zone=Etc/GMT%2B12").get_json()
        self.assertEqual(body["tz"]["zone"], "Etc/GMT+12")
        self.assertFalse(body["tz"]["ambiguous"])

    def test_request_errors(self):
        self.get_error("?lat=51.5", 400, "incomplete_coordinates")
        self.get_error("?lon=0", 400, "incomplete_coordinates")
        self.get_error("?lat=51.5&lon=0&prec=7", 400, "invalid_prec")
        self.get_error("?lat=51.5&lon=0&prec=x", 400, "invalid_prec")
        self.get_error("?lat=51.5&lon=0&prec=-1", 400, "invalid_prec")
        self.get_error("?lat=91&lon=0", 400, "invalid_lat")
        self.get_error("?lat=0&lon=181", 400, "invalid_lon")
        self.get_error("?lat=nan&lon=0", 400, "invalid_lat")
        self.get_error("?lat=abc&lon=0", 400, "invalid_lat")
        self.get_error("?zone=Nowhere/Land", 404, "unknown_zone")
        self.get_error("?zone=", 404, "unknown_zone")
        self.get_error("?zone=Europe/London&lat=51.5&lon=0", 400, "conflicting_params")
        self.get_error("?zone=Europe/London&prec=2", 400, "conflicting_params")

    def test_geoip_without_database(self):
        self.get_error("", 503, "geoip_unavailable")

    def test_leap_is_null_without_data(self):
        client = self.make_app(self.missing_leap).test_client()
        response = client.get(tzinfo_service.API_PATH + "?zone=Europe/London")
        self.assertEqual(response.status_code, 200)
        self.assertIsNone(response.get_json()["leap"])

    def test_bad_leap_data_never_fails_the_response(self):
        self.leap_path.write_text("not a leap-second file\n", encoding="ascii")
        response = self.client.get(tzinfo_service.API_PATH + "?zone=Europe/London")
        self.assertEqual(response.status_code, 200)
        leap = response.get_json()["leap"]
        self.assertFalse(leap["file_valid"])
        self.assertFalse(leap["hash_valid"])
        self.assertEqual(response.get_json()["tz"]["zone"], "Europe/London")

    def test_readiness_does_not_depend_on_leap_data(self):
        for path, leap_ready in ((self.missing_leap, False), (str(self.leap_path), True)):
            with self.subTest(leap_ready=leap_ready):
                app = self.make_app(path)
                app.extensions["tzinfo_service"].geoip_ready = lambda: True
                response = app.test_client().get(tzinfo_service.READY_PATH)
                body = response.get_json()
                self.assertEqual(response.status_code, 200)
                self.assertEqual(body["status"], "ready")
                self.assertEqual(body["leap_seconds"], leap_ready)

    def test_forwarded_address_is_the_last(self):
        app = self.make_app(str(self.leap_path), trust_proxy=True)
        headers = {"X-Forwarded-For": "8.8.8.8, 203.0.113.7"}
        with app.test_request_context(headers=headers, environ_base={"REMOTE_ADDR": "127.0.0.1"}):
            self.assertEqual(tzinfo_service.get_client_ip(True), "203.0.113.7")
            self.assertEqual(tzinfo_service.get_client_ip(False), "127.0.0.1")
        with app.test_request_context(headers={"X-Forwarded-For": "junk"},
                                      environ_base={"REMOTE_ADDR": "127.0.0.1"}):
            self.assertEqual(tzinfo_service.get_client_ip(True), "127.0.0.1")


if __name__ == "__main__":
    unittest.main()

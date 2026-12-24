"""release.py: only components with a new version are built and released."""
import hashlib
import json
import os
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import release  # noqa: E402


def manifest(esp="0.3.64", pic="0.3.40", spl="1.0.0", config=None):
    entry = {"hardware": "v2"}
    if config:
        entry["config"] = config
    base = "https://example.org/v2plus/%s/" % (config or "prod")
    for key, version, name in (("esp", esp, "esp-%s.bin"), ("pic", pic, "app-%s.smolpic"),
                               ("pic_spl", spl, "spl-%s.smolspl")):
        data = ("live " + key).encode()
        entry[key] = {"version": version, "url": base + name % version, "size": len(data),
                      "sha256": hashlib.sha256(data).hexdigest()}
    return {"format": 2, "configurations": [entry]}


SOURCES = {"ESP": "0.3.64", "PIC": "0.3.40", "SPL": "1.0.0"}


def sources(path, prefix):
    return SOURCES[prefix]


class VersionTest(unittest.TestCase):
    def test_headers_read(self):
        self.assertRegex(release.source_version(release.COMPONENTS["esp"][0], "ESP"), r"^\d+\.\d+\.\d+$")
        self.assertRegex(release.source_version(release.COMPONENTS["pic"][0], "PIC"), r"^\d+\.\d+\.\d+$")
        self.assertRegex(release.source_version(release.COMPONENTS["pic_spl"][0], "SPL"), r"^\d+\.\d+\.\d+$")

    def test_numeric(self):
        self.assertEqual(release.numeric("0.3.63_dev"), (0, 3, 63))
        self.assertIsNone(release.numeric("1.2"))

    @mock.patch.object(release, "source_version", sources)
    @mock.patch.object(release, "say", lambda text: None)
    def test_changed(self):
        live = json.dumps(manifest(esp="0.3.63")).encode()
        entry = release.live_entry(live, "", [])
        changed = release.changed_components(entry, ["pic", "pic_spl", "esp"])
        self.assertEqual(changed, {"pic": False, "pic_spl": False, "esp": True})
        # Another configuration: nothing offered there, all new.
        self.assertIsNone(release.live_entry(live, "dev", []))
        self.assertEqual(release.changed_components(None, ["pic"]), {"pic": True})


class KeepTest(unittest.TestCase):
    @mock.patch.object(release, "say", lambda text: None)
    def test_unchanged_files_and_entries_put_back(self):
        live = manifest()
        with tempfile.TemporaryDirectory() as dist:
            os.makedirs(os.path.join(dist, "prod"))
            # What make_dist.py wrote: a rebuild of the same versions.
            rebuilt = manifest()
            for key in ("pic", "pic_spl"):
                rebuilt["configurations"][0][key]["sha256"] = "0" * 64
                name = live["configurations"][0][key]["url"].rsplit("/", 1)[-1]
                with open(os.path.join(dist, "prod", name), "wb") as handle:
                    handle.write(b"rebuilt")
            path = os.path.join(dist, "manifest.json")
            with open(path, "w") as handle:
                json.dump(rebuilt, handle)
            served = {c["url"]: ("live " + k).encode()
                      for k, c in live["configurations"][0].items() if isinstance(c, dict)}
            with mock.patch.object(release, "fetch", lambda url: served.get(url)):
                kept = release.keep_live(path, "", [], live["configurations"][0], ["pic", "pic_spl"],
                                         dist, "prod")
            with open(path) as handle:
                after = json.load(handle)
            self.assertEqual(after["configurations"][0]["pic"], live["configurations"][0]["pic"])
            self.assertEqual(after["configurations"][0]["pic_spl"], live["configurations"][0]["pic_spl"])
            self.assertEqual(len(kept), 2)
            with open(kept[0], "rb") as handle:
                self.assertTrue(handle.read().startswith(b"live "))
            # Not served as the manifest says: refused.
            with mock.patch.object(release, "fetch", lambda url: b"other"):
                with self.assertRaises(release.ReleaseError):
                    release.keep_live(path, "", [], live["configurations"][0], ["pic"], dist, "prod")


class MainTest(unittest.TestCase):
    def run_main(self, argv, live, settings=None, check=None):
        calls = []
        with mock.patch.object(release, "source_version", sources), \
                mock.patch.object(release, "say", lambda text: None), \
                mock.patch.object(release, "step", lambda text: None), \
                mock.patch.object(release, "check_clean", lambda allow: None), \
                mock.patch.object(release, "head_commit", lambda: "0" * 40), \
                mock.patch.object(release, "need", lambda tool, why: tool), \
                mock.patch.object(release, "load_settings", lambda: settings or {}), \
                mock.patch.object(release.upload_dist, "check", check or (lambda s: "scp")), \
                mock.patch.object(release, "live_manifest", lambda url, path, dry, new=False: live), \
                mock.patch.object(release.run_tests, "main", lambda a: calls.append("tests") or 0), \
                mock.patch.object(release, "build_esp", lambda s, d: calls.append("esp")), \
                mock.patch.object(release, "build_pic", lambda s, d, p=None: calls.append(tuple(p))):
            code = release.main(argv + ["--dry-run"])
        return code, calls

    def test_nothing_new_nothing_built(self):
        code, calls = self.run_main([], json.dumps(manifest()).encode())
        self.assertEqual((code, calls), (0, []))

    def test_only_the_new_one_built(self):
        code, calls = self.run_main([], json.dumps(manifest(pic="0.3.39")).encode())
        self.assertEqual(code, 0)
        self.assertNotIn("esp", calls)
        self.assertTrue(any(isinstance(c, tuple) and "dspic_src" in c for c in calls))
        # The SPL as offered: never built, the merged hex made from the
        # served file.
        self.assertFalse(any(isinstance(c, tuple) and "dspic_spl" in c for c in calls))

    def test_merged_hex_from_the_served_spl(self):
        # Not a dry run: the SPL as offered is fetched, checked, and given
        # to make_dist as --spl-file; nothing builds it.
        seen = {}

        def build(args):
            with open(args.spl_file, "rb") as handle:
                seen["spl"] = (os.path.basename(args.spl_file), handle.read())
            return [(os.path.join(args.dist, "prod", "app-0.3.41.smolpic"), "application")]

        live = json.dumps(manifest(pic="0.3.39")).encode()
        calls = []
        with mock.patch.object(release, "source_version", sources), \
                mock.patch.object(release, "say", lambda text: None), \
                mock.patch.object(release, "step", lambda text: None), \
                mock.patch.object(release, "check_clean", lambda allow: None), \
                mock.patch.object(release, "head_commit", lambda: "0" * 40), \
                mock.patch.object(release, "load_settings", lambda: {}), \
                mock.patch.object(release, "live_manifest", lambda url, path, dry, new=False: live), \
                mock.patch.object(release, "fetch", lambda url: ("live pic_spl" if url.endswith(".smolspl")
                                                                 else "?").encode()), \
                mock.patch.object(release.run_tests, "main", lambda a: 0), \
                mock.patch.object(release, "build_esp", lambda s, d: calls.append("esp")), \
                mock.patch.object(release, "build_pic", lambda s, d, p=None: calls.append(tuple(p))), \
                mock.patch.object(release.make_dist, "build", build), \
                mock.patch.object(release, "keep_live", lambda *a: []):
            code = release.main(["--no-upload"])
        self.assertEqual(code, 0)
        self.assertEqual(seen["spl"], ("spl-1.0.0.smolspl", b"live pic_spl"))
        self.assertFalse(any(isinstance(c, tuple) and "dspic_spl" in c for c in calls))

    def test_served_file_checked(self):
        component = manifest()["configurations"][0]["pic_spl"]
        with mock.patch.object(release, "fetch", lambda url: b"live pic_spl"):
            self.assertEqual(release.served(component), b"live pic_spl")
        for data in (b"another build", None):
            with mock.patch.object(release, "fetch", lambda url: data):
                with self.assertRaises(release.ReleaseError):
                    release.served(component)

    def test_upload_checked_before_anything_is_built(self):
        # The real check: no target set, so it stops at step 1.
        code, calls = self.run_main(["--allow-dirty"], json.dumps(manifest()).encode(),
                                    check=release.upload_dist.check)
        self.assertEqual((code, calls), (1, []))
        code, calls = self.run_main(["--allow-dirty", "--no-upload"], json.dumps(manifest()).encode(),
                                    check=release.upload_dist.check)
        self.assertEqual(code, 0)

    def test_release_tag_names_the_new_versions(self):
        # The ESP new at the tag's version, the application as offered: the
        # ESP alone.
        code, calls = self.run_main(["--tag", "v0.3.64"], json.dumps(manifest(esp="0.3.63")).encode())
        self.assertEqual(code, 0)
        self.assertIn("esp", calls)
        # (The application is built only when its build is missing.)
        self.assertFalse(any(isinstance(c, tuple) and "dspic_src" in c and
                             os.path.isfile(release.make_dist.APP_HEX) for c in calls))
        # The application new too, but not at the tag's version: refused,
        # nothing built.
        code, calls = self.run_main(["--tag", "v0.3.64"],
                                    json.dumps(manifest(esp="0.3.63", pic="0.3.39")).encode())
        self.assertEqual((code, [c for c in calls if c != "tests"]), (1, []))

    def test_allow_dirty_builds_everything(self):
        code, calls = self.run_main(["--allow-dirty"], json.dumps(manifest()).encode())
        self.assertEqual(code, 0)
        self.assertIn("esp", calls)
        self.assertTrue(any(isinstance(c, tuple) and "dspic_src" in c and "dspic_spl" in c
                            for c in calls))


class NoManifestGuardTest(unittest.TestCase):
    """A 404 on the live manifest stops a release, unless it is the first
    one to a server: a moved or wrong base URL looks the same as no manifest
    yet, and a manifest started afresh would replace the real one."""

    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.path = os.path.join(self.folder.name, "dist", "manifest.json")
        self.say = mock.patch.object(release, "say", lambda text: None)
        self.say.start()

    def tearDown(self):
        self.say.stop()
        self.folder.cleanup()

    def test_404_refused(self):
        with mock.patch.object(release, "fetch", lambda url: None):
            with self.assertRaises(release.ReleaseError) as caught:
                release.live_manifest("https://example.org/old/v2plus/", self.path, False)
        self.assertIn("https://example.org/old/v2plus/manifest.json", str(caught.exception))
        self.assertIn("--new-manifest", str(caught.exception))

    def test_404_with_new_manifest(self):
        os.makedirs(os.path.dirname(self.path))
        with open(self.path, "wb") as handle:
            handle.write(b"left from before")
        with mock.patch.object(release, "fetch", lambda url: None):
            self.assertIsNone(release.live_manifest("https://example.org/v2plus/", self.path, False,
                                                    new_manifest=True))
        self.assertFalse(os.path.exists(self.path))  # not merged into

    def test_new_manifest_refused_where_one_is_served(self):
        with mock.patch.object(release, "fetch", lambda url: b"{}"):
            with self.assertRaises(release.ReleaseError) as caught:
                release.live_manifest("https://example.org/v2plus/", self.path, False,
                                      new_manifest=True)
        self.assertIn("is served", str(caught.exception))

    def test_served_and_given_to_the_upload(self):
        live = json.dumps(manifest(pic="0.3.39")).encode()
        seen = {}
        with mock.patch.object(release, "fetch", lambda url: live):
            self.assertEqual(release.live_manifest("https://example.org/v2plus/", self.path, False), live)

        def upload(settings, dist, files, manifest_path, dry, force=False, expect_live="unset"):
            seen["expect_live"] = expect_live

        with mock.patch.object(release, "source_version", sources), \
                mock.patch.object(release, "step", lambda text: None), \
                mock.patch.object(release, "check_clean", lambda allow: None), \
                mock.patch.object(release, "head_commit", lambda: "0" * 40), \
                mock.patch.object(release, "load_settings", lambda: {}), \
                mock.patch.object(release.upload_dist, "check", lambda s: "sftp"), \
                mock.patch.object(release.upload_dist, "upload", upload), \
                mock.patch.object(release, "live_manifest", lambda url, path, dry, new=False: live), \
                mock.patch.object(release, "fetch", lambda url: b"live pic_spl"), \
                mock.patch.object(release.run_tests, "main", lambda a: 0), \
                mock.patch.object(release, "build_pic", lambda s, d, p=None: None), \
                mock.patch.object(release.make_dist, "build", lambda args: [
                    (os.path.join(args.dist, "prod", "app-0.3.41.smolpic"), "application")]), \
                mock.patch.object(release, "keep_live", lambda *a: []):
            self.assertEqual(release.main(["--no-verify", "--skip-build"]), 0)
        self.assertEqual(seen["expect_live"], live)

    def test_tag_check_404(self):
        with mock.patch.object(release, "fetch", lambda url: None), \
                mock.patch.object(release, "header_versions",
                                  lambda cwd=None: {"esp": "0.5.2", "pic": "0.5.2", "pic_spl": "1.0.0"}), \
                mock.patch.object(release, "tag_commit", lambda tag, cwd=None: "abc"), \
                mock.patch.object(release, "output", lambda command, cwd=None: "abc"), \
                mock.patch.object(release.subprocess, "call", lambda command, cwd=None: 0):
            with self.assertRaises(release.ReleaseError) as caught:
                release.check_tag("v0.5.2", base_url="https://example.org/old/")
            self.assertIn("--new-manifest", str(caught.exception))
            self.assertFalse(release.check_tag("v0.5.2", base_url="https://example.org/new/",
                                               new_manifest=True))


class TagTest(unittest.TestCase):
    """The CI's tags against a repository of their own. A tag names a
    release: a test tag builds whatever versions; a release tag must name
    each new version of the ESP and the application, against what the
    default configuration is offered."""

    def git(self, *arguments):
        import subprocess
        subprocess.check_call(["git", "-c", "user.name=t", "-c", "user.email=t@t", "-c",
                               "commit.gpgsign=false", "-c", "tag.gpgsign=false"] + list(arguments),
                              cwd=self.repo, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def headers(self, esp, pic, spl="1.0.0"):
        for path, prefix, version in (("esp_src/src/version.h", "ESP", esp),
                                      ("dspic_src/platform/version.h", "PIC", pic),
                                      ("dspic_spl/spl_version.h", "SPL", spl)):
            full = os.path.join(self.repo, *path.split("/"))
            os.makedirs(os.path.dirname(full), exist_ok=True)
            major, minor, patch = version.split(".")
            with open(full, "w") as handle:
                handle.write("#define %s_VERSION_MAJOR %s\n#define %s_VERSION_MINOR %s\n"
                             "#define %s_VERSION_PATCH %s\n" % (prefix, major, prefix, minor, prefix, patch))

    def commit(self, message, tag=None, master=True):
        self.git("add", "-A")
        self.git("commit", "-q", "--allow-empty", "-m", message)
        if tag:
            self.git("tag", tag)
        if master:
            self.git("update-ref", "refs/remotes/origin/master", "HEAD")

    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.repo = self.folder.name
        self.git("init", "-q", "-b", "master")
        # As now: the ESP and the application numbered apart.
        self.headers("0.5.1", "0.4.8")
        self.commit("start")
        self.out = []
        self.say = mock.patch.object(release, "say", self.out.append)
        self.say.start()
        # What the default configuration is offered.
        self.live = {"esp": {"version": "0.5.1"}, "pic": {"version": "0.4.8"},
                     "pic_spl": {"version": "1.0.0"}}

    def tearDown(self):
        self.say.stop()
        self.folder.cleanup()

    def check(self, tag, live=None):
        self.git("checkout", "-q", tag)
        return release.check_tag(tag, live=self.live if live is None else live, cwd=self.repo)

    def release_of(self, esp, pic, spl="1.0.0", tag="v0.5.2"):
        self.git("checkout", "-q", "master")
        self.headers(esp, pic, spl)
        self.commit(tag, tag)
        return self.check(tag)

    def test_test_tag_any_versions(self):
        self.headers("0.5.2", "0.4.8")
        self.commit("work", "v9.9.9-test")
        self.assertTrue(self.check("v9.9.9-test"))
        self.assertTrue(any("for the dev configuration" in line for line in self.out))

    def test_one_new_at_the_tag(self):
        self.assertFalse(self.release_of("0.5.2", "0.4.8"))
        self.assertTrue(any("releases the ESP at 0.5.2" in line for line in self.out))
        self.assertEqual(release.tag_components("v0.5.2", self.live, release.header_versions(self.repo)),
                         ["esp"])

    def test_both_new_at_the_tag(self):
        self.release_of("0.5.2", "0.5.2")
        self.assertEqual(release.tag_components("v0.5.2", self.live, release.header_versions(self.repo)),
                         ["esp", "pic"])

    def test_new_but_not_the_tag(self):
        with self.assertRaises(release.ReleaseError) as caught:
            self.release_of("0.5.2", "0.4.9")
        self.assertIn("the application's version header says 0.4.9, offered 0.4.8",
                      str(caught.exception))

    def test_nothing_new(self):
        with self.assertRaises(release.ReleaseError) as caught:
            self.release_of("0.5.1", "0.4.8", tag="v0.5.1")
        self.assertIn("nothing for this tag to release", str(caught.exception))

    def test_spl_numbered_apart(self):
        self.release_of("0.5.2", "0.4.8", spl="1.0.1")
        self.assertEqual(release.tag_components("v0.5.2", self.live, release.header_versions(self.repo)),
                         ["esp", "pic_spl"])
        # The SPL alone is not a release.
        self.live["esp"]["version"] = "0.5.2"
        with self.assertRaises(release.ReleaseError):
            release.tag_components("v0.5.2", self.live, release.header_versions(self.repo))

    def test_none_offered_yet(self):
        self.git("checkout", "-q", "master")
        self.headers("0.5.2", "0.5.2")
        self.commit("first", "v0.5.2")
        self.assertFalse(self.check("v0.5.2", live={}))
        with self.assertRaises(release.ReleaseError):
            release.tag_components("v0.5.2", None, {"esp": "0.5.2", "pic": "0.4.8",
                                                    "pic_spl": "1.0.0"})

    def test_not_on_master(self):
        self.git("checkout", "-q", "-b", "side")
        self.headers("0.5.2", "0.4.8")
        self.commit("side", "v0.5.2", master=False)
        with self.assertRaises(release.ReleaseError) as caught:
            self.check("v0.5.2")
        self.assertIn("not on origin/master", str(caught.exception))

    def test_names_and_head(self):
        for bad in ("0.3.73", "v0.3", "v0.3.73-rc1", "v0.3.73-test2"):
            with self.assertRaises(release.ReleaseError):
                release.check_tag(bad, live={}, cwd=self.repo)
        with self.assertRaises(release.ReleaseError):
            release.tag_components("v0.5.2-test", self.live, {"esp": "0.5.2", "pic": "0.4.8",
                                                              "pic_spl": "1.0.0"})
        self.headers("0.5.2", "0.4.8")
        self.commit("work", "v0.5.2-test")
        self.headers("0.5.3", "0.4.8")
        self.commit("later")
        with self.assertRaises(release.ReleaseError) as caught:
            release.check_tag("v0.5.2-test", live={}, cwd=self.repo)
        self.assertIn("is not HEAD", str(caught.exception))

    def test_from_tag_sets_the_release(self):
        recorded = []

        def parse(argv):
            recorded.append(argv)
            raise release.ReleaseError("stop here")

        for tag, config in (("v0.5.2-test", ["--config", "dev"]), ("v0.5.2", [])):
            with mock.patch.object(release, "check_tag",
                                   lambda t, **kw: t.endswith("-test")), \
                    mock.patch.object(release, "load_settings", lambda: {}), \
                    mock.patch.object(release, "check_clean", lambda allow: None), \
                    mock.patch.object(release, "head_commit", lambda: "abc"), \
                    mock.patch.object(release.upload_dist, "check", lambda s: "sftp"), \
                    mock.patch.object(release, "need", lambda tool, why: tool), \
                    mock.patch.object(release.make_dist, "parse_args", parse), mock.patch("sys.stderr"):
                self.assertEqual(release.main(["--from-tag", tag]), 1)
            self.assertEqual(recorded[-1][2:], config)  # after --base-url URL
        # --from-tag decides --config and --tag itself.
        with self.assertRaises(SystemExit), mock.patch("sys.stderr"):
            release.main(["--from-tag", "v0.5.2", "--config", "dev"])


class PicBuildTest(unittest.TestCase):
    def test_xc16_alone(self):
        built = []
        with mock.patch.object(release.pic_builder, "find_xc16", lambda given: "/x/xc16"), \
                mock.patch.object(release.pic_builder, "find_dfp", lambda given, device: "/p/dfp"), \
                mock.patch.object(release.pic_builder, "build",
                                  lambda folder, xc16, dfp, show=False: built.append(
                                      (os.path.basename(folder), xc16, dfp, show))):
            release.build_pic({"pic_build": "xc16"}, True, ["dspic_spl", "dspic_src"])
        self.assertEqual(built, [("dspic_spl", "/x/xc16", "/p/dfp", True),
                                 ("dspic_src", "/x/xc16", "/p/dfp", True)])

    def test_xc16_by_default(self):
        built = []
        with mock.patch.object(release.pic_builder, "find_xc16", lambda given: "/x/xc16"), \
                mock.patch.object(release.pic_builder, "find_dfp", lambda given, device: "/p/dfp"), \
                mock.patch.object(release.pic_builder, "build",
                                  lambda folder, xc16, dfp, show=False: built.append(folder)), \
                mock.patch.object(release, "pic_tools", side_effect=AssertionError("MPLAB X")):
            release.build_pic({}, True, ["dspic_src"])
        self.assertEqual(len(built), 1)

    def test_unknown_builder(self):
        with self.assertRaises(release.ReleaseError):
            release.build_pic({"pic_build": "make"}, True, ["dspic_src"])


class SampleSettingsTest(unittest.TestCase):
    """tools/release.sample.json: valid, every key noted, and every key the
    tools read noted there."""

    def test_sample(self):
        import re
        with open(os.path.join(release.TOOLS, "release.sample.json")) as handle:
            sample = json.load(handle)
        notes = sample["_notes"]
        for key in sample:
            if not key.startswith("_"):
                self.assertIn(key, notes, key)
        read = set()
        for name in ("release.py", "upload_dist.py", "build_esp.py", "build_pic.py"):
            with open(os.path.join(release.TOOLS, name)) as handle:
                read.update(re.findall(r'settings(?:\(\))?(?:\.get\(|\[)"(\w+)"', handle.read()))
        read.discard("winscp_hostkey")  # hostkey's older name, still read
        self.assertEqual(read - set(notes), set())
        self.assertEqual(set(notes) - {"about"} - read, set())

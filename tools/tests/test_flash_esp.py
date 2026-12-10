"""flash_esp.py: the newest build, its partition table against partitions.csv,
boot_app0.bin, the esptool command, and running it either way."""
import hashlib
import os
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import flash_esp  # noqa: E402


def table_image(entries):
    """A partition table image as gen_esp32part.py makes one, MD5 entry included."""
    data = b"".join(flash_esp.ENTRY.pack(flash_esp.ENTRY_MAGIC, kind, subtype, offset, size,
                                         label.encode(), 0)
                    for label, kind, subtype, offset, size in entries)
    data += b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(data).digest()
    return data + b"\xff" * (0xC00 - len(data))


def make_build(folder, entries, when):
    os.makedirs(folder, exist_ok=True)
    for name in (flash_esp.APP, flash_esp.BOOTLOADER):
        with open(os.path.join(folder, name), "wb") as handle:
            handle.write(b"\xe9" + b"\0" * 1000)
    with open(os.path.join(folder, flash_esp.PARTITIONS), "wb") as handle:
        handle.write(table_image(entries))
    os.utime(os.path.join(folder, flash_esp.APP), (when, when))


class Base(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = self.temp.name
        self.export = os.path.join(self.root, "export")
        self.sketches = os.path.join(self.root, "sketches")
        self.data = os.path.join(self.root, "Arduino15")
        self.wanted = flash_esp.read_csv()
        for version in ("3.3.12", "3.3.13", "3.10.0-rc1"):
            folder = os.path.join(self.data, "packages", "esp32", "hardware", "esp32", version,
                                  "tools", "partitions")
            os.makedirs(folder)
            with open(os.path.join(folder, flash_esp.BOOT_APP0), "wb") as handle:
                handle.write(b"\xff" * 8192)
        self.lines = []

    def tearDown(self):
        self.temp.cleanup()

    def say(self, line):
        self.lines.append(line)


class Table(Base):
    def test_csv_read(self):
        labels = [entry[0] for entry in self.wanted]
        self.assertEqual(labels, ["nvs", "otadata", "app0", "app1", "smolmeta", "nvs_keys", "cache",
                                  "picfw", "tzdata", "tzindex", "tzgeo", "coredump"])
        self.assertIn(("cache", 0x01, 0x02, 0x3D3000, 0xD000), self.wanted)
        self.assertIn(("app1", 0x00, 0x11, 0x1F0000, 0x1E0000), self.wanted)
        self.assertIn(("picfw", 0x01, 0x44, 0x3E0000, 0x80000), self.wanted)

    def test_image_read_back(self):
        self.assertEqual(flash_esp.read_table(table_image(self.wanted)), self.wanted)

    def test_sizes(self):
        self.assertEqual(flash_esp.number("0x1000"), 0x1000)
        self.assertEqual(flash_esp.number("64K"), 65536)
        self.assertEqual(flash_esp.number("4M"), 4 * 1024 * 1024)


class Builds(Base):
    def test_newest(self):
        make_build(self.export, self.wanted, 1000)
        make_build(os.path.join(self.sketches, "AAA"), self.wanted, 3000)
        make_build(os.path.join(self.sketches, "BBB"), self.wanted, 2000)
        os.makedirs(os.path.join(self.sketches, "CCC"))  # incomplete: no files
        self.assertEqual(flash_esp.find_build(None, self.export, self.sketches),
                         os.path.join(self.sketches, "AAA"))
        self.assertEqual(len(flash_esp.builds(self.export, self.sketches)), 3)

    def test_none(self):
        with self.assertRaises(flash_esp.FlashError):
            flash_esp.find_build(None, self.export, self.sketches)

    def test_given_incomplete(self):
        os.makedirs(self.export)
        with self.assertRaises(flash_esp.FlashError):
            flash_esp.find_build(self.export, self.export, self.sketches)

    def test_boot_app0_newest_core(self):
        self.assertIn(os.sep + "3.3.13" + os.sep, flash_esp.find_boot_app0(self.data))

    def test_boot_app0_missing(self):
        with self.assertRaises(flash_esp.FlashError):
            flash_esp.find_boot_app0(os.path.join(self.root, "elsewhere"))


class Command(Base):
    def test_arguments(self):
        arguments = flash_esp.esptool_arguments("COM3", 921600, "b.bin", "p.bin", "o.bin",
                                                "a.bin")
        self.assertEqual(arguments[:arguments.index("write-flash")],
                         ["--chip", "esp32", "--port", "COM3", "--baud", "921600",
                          "--before", "default-reset", "--after", "hard-reset"])
        self.assertEqual(arguments[-8:], ["0x1000", "b.bin", "0x8000", "p.bin",
                                          "0xe000", "o.bin", "0x10000", "a.bin"])
        self.assertIn("-z", arguments)
        for option in ("--flash-mode", "--flash-freq", "--flash-size"):
            self.assertEqual(arguments[arguments.index(option) + 1], "keep")

    def test_underscored_for_esptool_4(self):
        arguments = flash_esp.underscored(
            flash_esp.esptool_arguments("COM3", 921600, "b", "p", "o", "a"))
        self.assertIn("write_flash", arguments)
        self.assertIn("default_reset", arguments)
        self.assertIn("--flash_mode", arguments)
        self.assertNotIn("write-flash", arguments)


class Flash(Base):
    def module(self, version="5.1.0"):
        calls = []
        module = mock.Mock()
        module.__version__ = version
        module.main = lambda arguments: calls.append(list(arguments))
        return module, calls

    def test_package(self):
        make_build(self.export, self.wanted, 1000)
        module, calls = self.module()
        with mock.patch.object(flash_esp, "esptool_module", return_value=module):
            flash_esp.flash("COM3", data=self.data, say=self.say, export=self.export,
                            sketches=self.sketches)
        self.assertEqual(len(calls), 1)
        self.assertIn("write-flash", calls[0])
        self.assertEqual(calls[0][-1], os.path.join(self.export, flash_esp.APP))
        self.assertTrue(calls[0][-3].endswith(flash_esp.BOOT_APP0))
        self.assertTrue(any(line.startswith("Table:    as partitions.csv") for line in self.lines))

    def test_package_4(self):
        make_build(self.export, self.wanted, 1000)
        module, calls = self.module("4.8.1")
        with mock.patch.object(flash_esp, "esptool_module", return_value=module):
            flash_esp.flash("COM3", data=self.data, say=self.say, export=self.export,
                            sketches=self.sketches)
        self.assertIn("write_flash", calls[0])

    def test_print_flashes_nothing(self):
        make_build(self.export, self.wanted, 1000)
        module, calls = self.module()
        with mock.patch.object(flash_esp, "esptool_module", return_value=module):
            flash_esp.flash("COM3", data=self.data, show=True, say=self.say, export=self.export,
                            sketches=self.sketches)
        self.assertEqual(calls, [])

    def test_failure(self):
        make_build(self.export, self.wanted, 1000)
        module = mock.Mock()
        module.__version__ = "5.1.0"
        module.main = mock.Mock(side_effect=SystemExit(2))
        with mock.patch.object(flash_esp, "esptool_module", return_value=module):
            with self.assertRaises(flash_esp.FlashError):
                flash_esp.flash("COM3", data=self.data, say=self.say, export=self.export,
                                sketches=self.sketches)

    def test_old_table_refused(self):
        old = [entry for entry in self.wanted if entry[0] != "cache"]
        make_build(self.export, old, 1000)
        module, calls = self.module()
        with mock.patch.object(flash_esp, "esptool_module", return_value=module):
            with self.assertRaises(flash_esp.FlashError):
                flash_esp.flash("COM3", data=self.data, say=self.say, export=self.export,
                                sketches=self.sketches)
            self.assertEqual(calls, [])
            flash_esp.flash("COM3", data=self.data, force=True, say=self.say,
                            export=self.export, sketches=self.sketches)
        self.assertEqual(len(calls), 1)

    def test_core_esptool(self):
        make_build(self.export, self.wanted, 1000)
        folder = os.path.join(self.data, "packages", "esp32", "tools", "esptool_py", "5.3.1")
        os.makedirs(folder)
        name = "esptool.exe" if sys.platform.startswith("win") else "esptool"
        with open(os.path.join(folder, name), "w") as handle:
            handle.write("")
        with mock.patch.object(flash_esp, "esptool_module", return_value=None), \
                mock.patch.object(flash_esp.subprocess, "call", return_value=0) as call:
            flash_esp.flash("COM3", data=self.data, say=self.say, export=self.export,
                            sketches=self.sketches)
        command = call.call_args[0][0]
        self.assertEqual(command[0], os.path.join(folder, name))
        self.assertIn("write-flash", command)

    def test_no_esptool(self):
        make_build(self.export, self.wanted, 1000)
        with mock.patch.object(flash_esp, "esptool_module", return_value=None):
            with self.assertRaises(flash_esp.FlashError):
                flash_esp.flash("COM3", data=self.data, say=self.say, export=self.export,
                                sketches=self.sketches)


if __name__ == "__main__":
    unittest.main()

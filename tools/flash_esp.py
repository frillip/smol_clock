#!/usr/bin/env python3
"""
Flashes the latest ESP build over USB, as the Arduino IDE's upload does, and
with the partition table: the way to a new table (esp_src/partitions.csv),
which an update over the air cannot change.

  python3 tools/flash_esp.py --port COM3 [--baud 921600] [--build DIR]
                             [--arduino-data DIR] [--print] [--yes]

Written, as the IDE writes them: the bootloader at 0x1000, the partition
table at 0x8000, boot_app0.bin at 0xE000 (otadata cleared, so app0 boots,
whichever slot ran before) and the application at 0x10000. Nothing else is
erased, so NVS (Wi-Fi, settings) and the PIC's staged files are kept. Never
the merged image: it would fill the gaps with 0xFF, NVS included.

The build: --build, else the newest esp_src.ino.bin of the exported one
(esp_src/build/esp32.esp32.esp32/, build_esp.py and the IDE's "Export
Compiled Binary") and the IDE's own build folders (arduino/sketches/*).
Its partition table is read back and compared with partitions.csv: a build
from before a change of the table is refused (--yes flashes it anyway).

boot_app0.bin: the esp32 core's (Arduino15/packages/esp32/hardware/esp32/
<version>/tools/partitions/), --arduino-data giving Arduino15's place if it
is not the usual one.

esptool: the esptool Python package if it imports (pip install esptool),
else the core's own (Arduino15/packages/esp32/tools/esptool_py/<version>/,
esptool.exe or esptool.py). --print shows the command and flashes nothing.
"""
import argparse
import glob
import os
import struct
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SKETCH = os.path.join(ROOT, "esp_src")
PARTITIONS_CSV = os.path.join(SKETCH, "partitions.csv")
EXPORT = os.path.join(SKETCH, "build", "esp32.esp32.esp32")
APP = "esp_src.ino.bin"
BOOTLOADER = "esp_src.ino.bootloader.bin"
PARTITIONS = "esp_src.ino.partitions.bin"
BOOT_APP0 = "boot_app0.bin"

ADDRESS_BOOTLOADER = 0x1000
ADDRESS_PARTITIONS = 0x8000
ADDRESS_BOOT_APP0 = 0xE000
ADDRESS_APP = 0x10000

# A partition table entry (ESP-IDF gen_esp32part.py): magic, type, subtype,
# offset, size, label (16), flags.
ENTRY = struct.Struct("<HBBII16sI")
ENTRY_MAGIC = 0x50AA
MD5_MAGIC = 0xEBEB

TYPES = {"app": 0x00, "data": 0x01}
SUBTYPES = {
    "app": {"factory": 0x00, "test": 0x20, **{"ota_%d" % n: 0x10 + n for n in range(16)}},
    "data": {"ota": 0x00, "phy": 0x01, "nvs": 0x02, "coredump": 0x03, "nvs_keys": 0x04,
             "efuse": 0x05, "undefined": 0x06, "esphttpd": 0x80, "fat": 0x81, "spiffs": 0x82,
             "littlefs": 0x83},
}


class FlashError(Exception):
    pass


# ---------------------------------------------------------------------------
# Where things are

def arduino_data(given=None):
    """Arduino15: --arduino-data, else where the IDE keeps it on this system."""
    if given:
        return given
    if sys.platform.startswith("win"):
        return os.path.join(os.environ.get("LOCALAPPDATA", ""), "Arduino15")
    if sys.platform == "darwin":
        return os.path.expanduser("~/Library/Arduino15")
    return os.path.expanduser("~/.arduino15")


def ide_sketches():
    """The IDE's build folders' parent."""
    if sys.platform.startswith("win"):
        return os.path.join(os.environ.get("LOCALAPPDATA", ""), "arduino", "sketches")
    if sys.platform == "darwin":
        return os.path.expanduser("~/Library/Caches/arduino/sketches")
    return os.path.expanduser("~/.cache/arduino/sketches")


def complete(folder):
    return all(os.path.isfile(os.path.join(folder, name))
               for name in (APP, BOOTLOADER, PARTITIONS))


def builds(export=EXPORT, sketches=None):
    """Every complete build found, newest application first."""
    sketches = ide_sketches() if sketches is None else sketches
    folders = [export] + sorted(glob.glob(os.path.join(sketches, "*")))
    found = [folder for folder in folders if os.path.isdir(folder) and complete(folder)]
    return sorted(found, key=lambda folder: os.path.getmtime(os.path.join(folder, APP)),
                  reverse=True)


def find_build(given=None, export=EXPORT, sketches=None):
    if given:
        if not complete(given):
            raise FlashError("%s: needs %s, %s and %s" % (given, APP, BOOTLOADER, PARTITIONS))
        return given
    found = builds(export, sketches)
    if not found:
        raise FlashError("no ESP build found: build it (tools/build_esp.py, or the IDE), "
                         "or give --build")
    return found[0]


def version_key(path):
    """.../3.3.13 -> (3, 3, 13), for the newest; anything else first."""
    try:
        return tuple(int(part) for part in os.path.basename(path).split("."))
    except ValueError:
        return (0,)


def find_boot_app0(data):
    found = glob.glob(os.path.join(data, "packages", "esp32", "hardware", "esp32", "*", "tools",
                                   "partitions", BOOT_APP0))
    if not found:
        raise FlashError("%s not found under %s: give --arduino-data" % (BOOT_APP0, data))
    return max(found, key=lambda path: version_key(path.split(os.sep)[-4]))


def find_core_esptool(data):
    """The core's esptool: [program] to run, or None."""
    tools = glob.glob(os.path.join(data, "packages", "esp32", "tools", "esptool_py", "*"))
    for folder in sorted(tools, key=version_key, reverse=True):
        exe = os.path.join(folder, "esptool.exe" if sys.platform.startswith("win") else "esptool")
        if os.path.isfile(exe):
            return [exe]
        script = os.path.join(folder, "esptool.py")
        if os.path.isfile(script):
            return [sys.executable, script]
    return None


# ---------------------------------------------------------------------------
# The partition table: the build's against partitions.csv

def read_table(data):
    """A partition table image as [(label, type, subtype, offset, size)]."""
    entries = []
    for start in range(0, len(data) - ENTRY.size + 1, ENTRY.size):
        magic, kind, subtype, offset, size, label, _flags = ENTRY.unpack_from(data, start)
        if magic != ENTRY_MAGIC:
            break  # the MD5 entry (0xEBEB), or the end (0xFFFF)
        entries.append((label.rstrip(b"\0").decode("ascii", "replace"), kind, subtype, offset,
                        size))
    return entries


def number(text):
    text = text.strip()
    if not text:
        return None
    scale = 1
    if text[-1] in "KkMm":
        scale = 1024 if text[-1] in "Kk" else 1024 * 1024
        text = text[:-1]
    return int(text, 0) * scale


def read_csv(path=PARTITIONS_CSV):
    """partitions.csv as read_table() gives it (offsets as written: all are)."""
    entries = []
    with open(path) as handle:
        for line in handle:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            fields = [field.strip() for field in line.split(",")]
            label, kind, subtype, offset, size = fields[:5]
            kind_value = TYPES[kind] if kind in TYPES else int(kind, 0)
            names = SUBTYPES.get(kind, {})
            subtype_value = names[subtype] if subtype in names else int(subtype, 0)
            entries.append((label, kind_value, subtype_value, number(offset), number(size)))
    return entries


def table_text(entries):
    return "\n".join("  %-9s %#04x %#04x %#09x %#09x" % entry for entry in entries)


# ---------------------------------------------------------------------------
# The command

def esptool_arguments(port, baud, bootloader, partitions, boot_app0, app):
    return ["--chip", "esp32", "--port", port, "--baud", str(baud),
            "--before", "default-reset", "--after", "hard-reset",
            "write-flash", "-z", "--flash-mode", "keep", "--flash-freq", "keep",
            "--flash-size", "keep",
            "%#x" % ADDRESS_BOOTLOADER, bootloader,
            "%#x" % ADDRESS_PARTITIONS, partitions,
            "%#x" % ADDRESS_BOOT_APP0, boot_app0,
            "%#x" % ADDRESS_APP, app]


def underscored(arguments):
    """esptool before 5 spells its commands and choices with underscores."""
    old = {"default-reset": "default_reset", "hard-reset": "hard_reset",
           "write-flash": "write_flash", "--flash-mode": "--flash_mode",
           "--flash-freq": "--flash_freq", "--flash-size": "--flash_size"}
    return [old.get(argument, argument) for argument in arguments]


def esptool_module():
    try:
        import esptool  # noqa: F401
    except ImportError:
        return None
    return esptool


def major(version):
    try:
        return int(str(version).split(".")[0])
    except ValueError:
        return 0


def run(arguments, data, show=False, say=print):
    """Through the esptool package if it imports, else the core's esptool."""
    module = esptool_module()
    if module is not None:
        if major(getattr(module, "__version__", "5")) < 5:
            arguments = underscored(arguments)
        say("esptool %s (Python package): esptool %s"
            % (getattr(module, "__version__", "?"), " ".join(arguments)))
        if show:
            return
        try:
            module.main(arguments)
        except SystemExit as stop:
            if stop.code not in (None, 0):
                raise FlashError("esptool stopped: %s" % stop.code)
        except Exception as error:  # esptool's FatalError and the serial port's errors
            raise FlashError("esptool: %s" % error)
        return
    program = find_core_esptool(data)
    if program is None:
        raise FlashError("no esptool: pip install esptool, or install the esp32 core")
    command = program + arguments
    say(" ".join('"%s"' % part if " " in part else part for part in command))
    if show:
        return
    if subprocess.call(command) != 0:
        raise FlashError("esptool failed")


def flash(port, baud=921600, build=None, data=None, show=False, force=False, say=print,
          export=EXPORT, sketches=None, csv=PARTITIONS_CSV):
    folder = find_build(build, export, sketches)
    data = arduino_data(data)
    app = os.path.join(folder, APP)
    say("Build:    %s" % folder)
    say("          %s, %d bytes, built %s" % (APP, os.path.getsize(app),
                                              time.strftime("%Y-%m-%d %H:%M:%S",
                                                            time.localtime(os.path.getmtime(app)))))
    with open(os.path.join(folder, PARTITIONS), "rb") as handle:
        built = read_table(handle.read())
    wanted = read_csv(csv)
    if built != wanted:
        message = ("The build's partition table is not partitions.csv's (built before a change "
                   "of the table?):\nbuilt:\n%s\npartitions.csv:\n%s"
                   % (table_text(built), table_text(wanted)))
        if not force:
            raise FlashError(message + "\nRebuild it, or give --yes to flash it anyway")
        say(message + "\nFlashed anyway (--yes)")
    else:
        say("Table:    as partitions.csv, %d partitions" % len(built))
    boot_app0 = find_boot_app0(data)
    arguments = esptool_arguments(port, baud, os.path.join(folder, BOOTLOADER),
                                  os.path.join(folder, PARTITIONS), boot_app0, app)
    run(arguments, data, show, say)
    if not show:
        say("Flashed. Wi-Fi and settings are kept; the ESP restarts into the new image.")


def main(argv=None):
    parser = argparse.ArgumentParser(description="Flash the latest ESP build over USB, "
                                                 "partition table included.")
    parser.add_argument("--port", required=True, help="the serial port, e.g. COM3 or "
                                                      "/dev/ttyUSB0")
    parser.add_argument("--baud", type=int, default=921600)
    parser.add_argument("--build", help="the build folder (default: the newest)")
    parser.add_argument("--arduino-data", help="Arduino15's place, if not the usual one")
    parser.add_argument("--print", action="store_true", dest="show",
                        help="show the command, flash nothing")
    parser.add_argument("--yes", action="store_true",
                        help="flash a build whose partition table differs from partitions.csv")
    args = parser.parse_args(argv)
    try:
        flash(args.port, args.baud, args.build, args.arduino_data, args.show, args.yes)
    except FlashError as error:
        print("flash_esp: %s" % error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

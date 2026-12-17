#!/usr/bin/env python3
"""The release files, from the latest builds, into dist/<folder>/, and their
configuration in dist/manifest.json:

  <folder>/ipl-X.Y.Z.hex          the IPL to release (make_image.py ipl)
  <folder>/spl-X.Y.Z.smolspl      the SPL file for the ESP (make_image.py spl)
  <folder>/app-X.Y.Z.smolpic      the application file for the ESP (make_image.py app)
  <folder>/merged-iX.Y.Z-sX.Y.Z-aX.Y.Z.hex  the first-installation hex
  <folder>/esp-X.Y.Z.bin          the ESP's image, as built
  manifest.json                   the update manifest (make_manifest.py), the
                                  merged hex listed in it too (pic_merged), for people

  make_dist.py [--config NAME] [--base-url URL] [--dist DIR] [--manifest FILE]
               [--device MAC ...] [--ipl HEX] [--spl HEX | --spl-file SMOLSPL]
               [--app HEX] [--esp BIN] [--no-esp] [--check]

--spl-file: a released SPL file used as it is, in place of a build of it:
its file in dist/ and in the first-installation hex is the one the clocks
are offered (release.py gives it whenever the SPL is kept).

--config is the ESP's "update config": the manifest's configuration for it,
and the folder its files go in, <base URL><config>/. Without it (or with
"default"), the configuration without a config string, the one every ESP
takes unless set otherwise, in prod/. The manifest is updated, not
replaced: only that configuration is written, and the others are kept as
they are. Upload dist/ as it is to the base URL.

--device MAC (repeatable) limits the configuration to those ESPs, by their
Wi-Fi MAC address ("wifi -v" prints it): a configuration of its own,
written ahead of the ones without devices, so those ESPs take it first. Its
files go in a folder of their own inside the config's, named after the
addresses (prod/EC64C906D350/, dev/EC64C906D350/), so they never overwrite
the files of the configuration everyone else takes.

No version is typed in. The IPL's comes from its info block, the ESP's from
its image (its user agent string), and the SPL's and the application's from
the headers the builds were made from (dspic_spl/spl_version.h,
dspic_src/platform/version.h), as make_image.py reads them; a header changed
after its build is reported, as the build is then stale. Each file is named
after the version read back from the file written.

Each component is compared with what the manifest offered this
configuration before. A different build under the same version is warned
of: a clock already at that version keeps what it has ("update install"
takes only newer versions; "update esp|pic|spl force" installs it anyway).
Bump the version, or force it on the clocks that should have it.

--check writes nothing: it compares the builds with what the manifest
offers this configuration (--manifest a file, by default dist/manifest.json,
or an http(s) URL such as the live one) and prints, for each component,
whether the manifest offers this build. It exits 0 when it offers all of
them, 1 when it does not: a build not yet put in the manifest, or a
manifest not yet uploaded.

Paths default to the MPLAB X production builds and the Arduino build folder,
from the repository root, wherever this is run from. The IPL is the newest
released one in dspic_ipl/release/ (ipl-X.Y.Z.hex) when there is one, copied
as it was released, so every first-installation hex carries the same IPL
bits; else the IPL's production build, made into a release hex here.
"""
import argparse
import json
import os
import re
import shutil
import sys
import tempfile
import urllib.request

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(TOOLS, ".."))
sys.path.insert(0, TOOLS)
import make_image as mi  # noqa: E402
import make_manifest  # noqa: E402

BASE_URL = "https://rubidium.darksky.io/smol_clock/v2plus/"
DEFAULT_FOLDER = "prod"
IPL_HEX = os.path.join(ROOT, "dspic_ipl", "dist", "default", "production", "dspic_ipl.production.hex")
IPL_RELEASE = os.path.join(ROOT, "dspic_ipl", "release")
SPL_HEX = os.path.join(ROOT, "dspic_spl", "dist", "default", "production", "dspic_spl.production.hex")
APP_HEX = os.path.join(ROOT, "dspic_src", "dist", "default", "production", "dspic_src.production.hex")
ESP_BIN = os.path.join(ROOT, "esp_src", "build", "esp32.esp32.esp32", "esp_src.ino.bin")


class DistError(Exception):
    pass


def warn(text):
    print("warning: " + text, file=sys.stderr)


def check_fresh(built, header, what):
    """A version header edited after the build: the build does not carry it."""
    if os.path.getmtime(header) > os.path.getmtime(built):
        warn("%s: %s changed after %s was built: rebuild, or the version is wrong"
             % (what, os.path.relpath(header, ROOT), os.path.relpath(built, ROOT)))


def ipl_version(words):
    info = mi.check_ipl(words, "IPL")
    return info[mi.L["IPL_INFO_VERSION"]] << 16 | info[mi.L["IPL_INFO_VERSION"] + 1]


def released_ipl():
    """The newest dspic_ipl/release/ipl-X.Y.Z.hex, or None."""
    found = []
    if os.path.isdir(IPL_RELEASE):
        for name in os.listdir(IPL_RELEASE):
            match = re.match(r"^ipl-(\d+)\.(\d+)\.(\d+)\.hex$", name)
            if match:
                found.append((tuple(int(part) for part in match.groups()), name))
    return os.path.join(IPL_RELEASE, max(found)[1]) if found else None


def copy_released_ipl(path, out):
    """A released IPL hex, checked (its info block filled in, as make_image.py
    ipl leaves it), copied into out as ipl-X.Y.Z.hex. Its version and path."""
    words, config = mi.split_config(mi.read_hex(path))
    if not config:
        raise DistError("%s: no configuration words: not a released IPL" % path)
    info = mi.check_ipl(words, path)
    if info[mi.L["IPL_INFO_CRC"]] != mi.ipl_info_crc(words):
        raise DistError("%s: the info block's CRC-16 does not match: not as released" % path)
    ipl = mi.version_text(ipl_version(words))
    ipl_path = os.path.join(out, "ipl-%s.hex" % ipl)
    shutil.copyfile(path, ipl_path)
    return ipl, ipl_path


def write(path, data):
    with open(path, "wb") as handle:
        handle.write(data)


def folder_of(config):
    """The folder a configuration's files go in."""
    if config == "":
        return DEFAULT_FOLDER
    if config == DEFAULT_FOLDER:
        raise DistError("--config %s: %s/ is the default configuration's folder (no --config)"
                        % (config, DEFAULT_FOLDER))
    if not re.match(r"^[A-Za-z0-9][A-Za-z0-9._-]*$", config):
        raise DistError("--config %r: a folder name, letters, digits, '.', '_' and '-'" % config)
    return config


def normal_mac(text):
    """AA:BB:CC:DD:EE:FF, from any case, with ':', '-' or nothing between."""
    digits = re.sub(r"[:-]", "", text)
    if not re.match(r"^[0-9A-Fa-f]{12}$", digits) or (len(text) != 12 and len(text) != 17):
        raise DistError("--device %r: a MAC address, such as EC:64:C9:06:D3:50" % text)
    digits = digits.upper()
    return ":".join(digits[index:index + 2] for index in range(0, 12, 2))


COMPONENTS = (("esp", "ESP"), ("pic", "application"), ("pic_spl", "SPL"))
UPDATE_NAMES = {"esp": "esp", "pic": "pic", "pic_spl": "spl"}


def offered(manifest, config, devices):
    """The configuration a manifest offers this target (as make_manifest
    replaces it), or None."""
    probe = {"hardware": "v2", "config": config}
    if devices:
        probe["devices"] = devices
    for entry in manifest.get("configurations", []) if isinstance(manifest, dict) else []:
        if make_manifest.same_target(entry, probe):
            return entry
    return None


def compare(old, new):
    """Each component of the new configuration against the old: a list of
    (key, state, text), state one of "same" (the same build), "version"
    (another version), "rebuild" (another build under the same version),
    "new" (not offered before) or "gone" (offered before, not now)."""
    found = []
    for key, what in COMPONENTS:
        before = (old or {}).get(key)
        now = new.get(key)
        if now is None:
            if before is not None:
                found.append((key, "gone", "%s %s offered before, not now" % (what, before["version"])))
            continue
        if before is None:
            found.append((key, "new", "%s %s, not offered before" % (what, now["version"])))
        elif before.get("sha256") == now["sha256"]:
            found.append((key, "same", "%s %s, the build offered" % (what, now["version"])))
        elif before.get("version") != now["version"]:
            found.append((key, "version", "%s %s, was %s" % (what, now["version"], before["version"])))
        else:
            found.append((key, "rebuild", "%s %s: another build under the same version: clocks at %s "
                          "keep theirs (update %s force installs it), or bump the version"
                          % (what, now["version"], now["version"],
                             UPDATE_NAMES[key])))
    return found


def load_manifest(where):
    """A manifest from a file or an http(s) URL; None if the file is not
    there."""
    if re.match(r"https?://", where):
        with urllib.request.urlopen(where, timeout=15) as response:
            return json.loads(response.read().decode())
    if not os.path.exists(where):
        return None
    with open(where) as handle:
        return json.load(handle)


def build(args):
    folder = folder_of(args.config)
    if args.device:
        args.device = sorted(set(normal_mac(device) for device in args.device))
        folder += "/" + "_".join(device.replace(":", "") for device in args.device)
    out = os.path.join(args.dist, folder)
    base_url = args.base_url + folder + "/"
    released = args.ipl is None and released_ipl() is not None
    if args.ipl is None:
        args.ipl = released_ipl() or IPL_HEX
    spl_source = args.spl_file or args.spl
    for path, what in ((args.ipl, "IPL"), (spl_source, "SPL"), (args.app, "application")):
        if not os.path.isfile(path):
            raise DistError("%s: no %s build there" % (path, what))
    if not args.no_esp and not os.path.isfile(args.esp):
        raise DistError("%s: no ESP build there (or --no-esp)" % args.esp)
    os.makedirs(out, exist_ok=True)
    made = []

    # The IPL, its version from its own info block: the released one as it
    # is, else made from the production build.
    if released:
        ipl, ipl_path = copy_released_ipl(args.ipl, out)
        made.append((ipl_path, "IPL %s, released (%s)" % (ipl, os.path.relpath(args.ipl, ROOT))))
    else:
        words, summary = mi.build_ipl(args.ipl, mi.default_build_time(args.ipl), warn)
        ipl = mi.version_text(ipl_version(words))
        ipl_path = os.path.join(out, "ipl-%s.hex" % ipl)
        mi.write_hex(ipl_path, words)
        made.append((ipl_path, summary))

    # The SPL's and the application's files.
    check_fresh(args.app, mi.VERSION_HEADER, "application")
    if args.spl_file:
        # A released SPL, as it is: the merged hex then carries the SPL the
        # clocks run, not a rebuild of it.
        with open(args.spl_file, "rb") as handle:
            spl_data = handle.read()
    else:
        check_fresh(args.spl, mi.SPL_VERSION_HEADER, "SPL")
        spl_data = mi.build_spl(args.spl, mi.spl_version(), 0, mi.default_build_time(args.spl), warn)
    app_data = mi.build_app(args.app, mi.default_build_time(args.app), warn)
    spl_file, app_file = mi.parse_file(spl_data), mi.parse_file(app_data)
    spl = mi.version_text(spl_file["version"])
    app = mi.version_text(app_file["version"])
    spl_path = os.path.join(out, "spl-%s.smolspl" % spl)
    app_path = os.path.join(out, "app-%s.smolpic" % app)
    write(spl_path, spl_data)
    write(app_path, app_data)
    made.append((spl_path, "SPL %s, %d instructions%s" % (spl, spl_file["length"],
                                                          ", released" if args.spl_file else "")))
    made.append((app_path, "application %s, %d instructions, SML %d.%d" % (
        app, app_file["length"], app_file["sml_version"] >> 8, app_file["sml_version"] & 0xFF)))

    # The first installation, from the released IPL.
    merged = mi.build_install(ipl_path, spl_source, args.app, spl_file["version"],
                              mi.default_build_time(args.app), warn)
    merged_path = os.path.join(out, "merged-i%s-s%s-a%s.hex" % (ipl, spl, app))
    mi.write_hex(merged_path, merged)
    made.append((merged_path, "first installation: IPL, SPL (confirmed), application"))

    # The ESP's image, named by its own version.
    esp_path = None
    if not args.no_esp:
        with open(args.esp, "rb") as handle:
            try:
                esp = make_manifest.esp_version(handle.read())
            except make_manifest.ManifestError as error:
                raise DistError("%s: %s" % (args.esp, error))
        esp_path = os.path.join(out, "esp-%s.bin" % esp)
        shutil.copyfile(args.esp, esp_path)
        made.append((esp_path, "ESP %s" % esp))

    # This configuration in the manifest, the others kept.
    manifest_path = args.manifest or os.path.join(args.dist, "manifest.json")
    before = offered(load_manifest(manifest_path) or {}, args.config, args.device)
    command = ["--base-url", base_url, "--pic", app_path, "--pic-spl", spl_path,
               "--pic-merged", merged_path, "-o", manifest_path]
    if os.path.exists(manifest_path):
        command += ["--merge", manifest_path]
    if esp_path:
        command += ["--esp", esp_path]
    if args.config:
        command += ["--config", args.config]
    for device in args.device or []:
        command += ["--device", device]
    if make_manifest.main(command) != 0:
        raise DistError("the manifest was not written")
    for key, state, text in compare(before, offered(load_manifest(manifest_path), args.config,
                                                    args.device)):
        if state == "rebuild":
            warn(text)
    made.append((manifest_path, "configuration %s%s, files at %s" % (
        repr(args.config) if args.config else "DEFAULT",
        " for " + ", ".join(args.device) if args.device else "", base_url)))
    return made


def parse_args(argv=None):
    """The arguments, as main() takes them: for release.py too."""
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0].rstrip(":") + ".")
    parser.add_argument("--config", default="",
                        help="the ESP's update config it is for, and its folder (default: none, in prod/)")
    parser.add_argument("--base-url", default=BASE_URL,
                        help="where dist/ is uploaded, the manifest's folder (default %(default)s)")
    parser.add_argument("--dist", default=os.path.join(ROOT, "dist"), help="output folder (default dist/)")
    parser.add_argument("--manifest", help="the manifest to update (default: manifest.json in --dist)")
    parser.add_argument("--device", action="append",
                        help="limit the configuration to an ESP's MAC address (repeatable), "
                             "its files in a folder of their own")
    parser.add_argument("--ipl", default=None,
                        help="the IPL's production hex (default: the newest in dspic_ipl/release/, "
                             "else the production build)")
    parser.add_argument("--spl", default=SPL_HEX, help="the SPL's production hex")
    parser.add_argument("--spl-file", help="a released SPL (.smolspl), used as it is in place of --spl")
    parser.add_argument("--app", default=APP_HEX, help="the application's production hex")
    parser.add_argument("--esp", default=ESP_BIN, help="the ESP's image (Arduino's build folder)")
    parser.add_argument("--no-esp", action="store_true", help="leave the ESP out")
    parser.add_argument("--check", action="store_true",
                        help="write nothing: does the manifest (--manifest, a file or URL) offer these builds?")
    args = parser.parse_args(argv)
    if args.config.lower() == "default":
        args.config = ""
    if not args.base_url.endswith("/"):
        args.base_url += "/"
    return args


def check(args):
    """The builds against what the manifest offers: 0 if it offers them all."""
    if args.device:
        args.device = sorted(set(normal_mac(device) for device in args.device))
    where = args.manifest or os.path.join(args.dist, "manifest.json")
    manifest = load_manifest(where)
    if manifest is None:
        raise DistError("%s: no manifest there" % where)
    old = offered(manifest, args.config, args.device)
    with tempfile.TemporaryDirectory() as scratch:
        made = argparse.Namespace(**vars(args))
        made.dist = scratch
        made.manifest = os.path.join(scratch, "manifest.json")
        build(made)
        new = offered(load_manifest(made.manifest), args.config, args.device)
    found = compare(old, new)
    print("%s, configuration %s%s:" % (where, repr(args.config) if args.config else "DEFAULT",
                                       " for " + ", ".join(args.device) if args.device else ""))
    for key, state, text in found:
        print("  %-8s %s" % ("ok" if state == "same" else state.upper(), text))
    if any(state != "same" for key, state, text in found):
        print("The manifest does not offer these builds: run make_dist.py, then upload dist/.")
        return 1
    print("The manifest offers these builds.")
    return 0


def main(argv=None):
    args = parse_args(argv)
    if args.check:
        try:
            return check(args)
        except (DistError, mi.ImageError, OSError, ValueError) as error:
            print("make_dist: %s" % error, file=sys.stderr)
            return 1
    try:
        made = build(args)
    except (DistError, mi.ImageError, OSError) as error:
        print("make_dist: %s" % error, file=sys.stderr)
        return 1
    for path, what in made:
        print("%-40s %s" % (os.path.relpath(path), what))
    return 0


if __name__ == "__main__":
    sys.exit(main())

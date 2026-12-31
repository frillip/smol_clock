#!/usr/bin/env python3
"""The copies of shared files, refreshed from their originals.

  sync_common.py           copy every original over its copy, where they differ
  sync_common.py --check   change nothing; exit 1, listing them, if any differ
  sync_common.py --fix     as with no option, then any copy git holds as a
                           symbolic link staged again as a plain file

The Arduino build compiles only what is inside the sketch, so the ESP keeps
copies of the SML codec and the bootloader's layout from common/, and the
helper sketches in etc/ a copy of the ESP's partition table. They are plain
files, not symbolic links, so a checkout works anywhere (Windows included)
without special settings. Edit the originals, then run this; the ESP's host
tests run --check, so a copy left behind fails them.

The libraries the ESP shares with other projects need none of this: they are
submodules, in esp_src/libraries/.

A copy git still holds as a symbolic link (mode 120000) is reported. On
Windows, with core.symlinks false, git keeps that mode whenever such a file
is added again (after a reset, or by a tool that rebuilds what is staged),
storing the file's contents as the link's target. --fix stages it again as
a plain file (git rm --cached, then git add): commit that straight away,
with nothing in between that rebuilds the index. It only stages: nothing
is committed.
"""
import argparse
import filecmp
import os
import shutil
import subprocess
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

# (original, copy), from the repository root.
COPIES = [
    ("common/sml.c", "esp_src/src/pic/sml/sml.c"),
    ("common/sml.h", "esp_src/src/pic/sml/sml.h"),
    ("common/sml_proto.h", "esp_src/src/pic/sml/sml_proto.h"),
    ("common/boot_layout.h", "esp_src/src/pic/sml/boot_layout.h"),
    ("common/boot_crc.h", "esp_src/src/pic/sml/boot_crc.h"),
    ("common/boot_crc.c", "esp_src/src/pic/sml/boot_crc.c"),
    ("esp_src/partitions.csv", "etc/pic_uart_usb/partitions.csv"),
    ("esp_src/partitions.csv", "etc/i2cscanner/i2cscanner/partitions.csv"),
]


def differs(original, copy):
    return not os.path.isfile(copy) or os.path.islink(copy) or not filecmp.cmp(original, copy, shallow=False)


def stored_as_links(copies):
    """The copies git holds as symbolic links (mode 120000): what a checkout
    with core.symlinks false commits when a link is replaced by a file, and
    which other checkouts then cannot write. Empty without git."""
    try:
        listing = subprocess.run(["git", "ls-files", "-s", "--"] + copies, cwd=ROOT,
                                 capture_output=True, text=True, check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        return []
    return [line.split("\t", 1)[1] for line in listing.splitlines()
            if line.startswith("120000 ")]


def git(arguments):
    subprocess.run(["git"] + arguments, cwd=ROOT, check=True)


def fix_links(links):
    """Each one staged again as a plain file; the ones still links after."""
    for copy in links:
        try:
            git(["rm", "--cached", "--quiet", "--", copy])
            git(["add", "--", copy])
        except (OSError, subprocess.CalledProcessError) as error:
            print("sync_common: %s: %s" % (copy, error), file=sys.stderr)
            continue
        print("%s staged as a plain file" % copy)
    return stored_as_links(links)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--check", action="store_true", help="report copies that differ, change nothing")
    parser.add_argument("--fix", action="store_true",
                        help="also stage copies git holds as symbolic links again as plain files")
    args = parser.parse_args(argv)
    if args.check and args.fix:
        parser.error("--check changes nothing: not with --fix")
    pairs = [(os.path.join(ROOT, original), copy) for original, copy in COPIES]
    stale = []
    for source, copy in pairs:
        target = os.path.join(ROOT, copy)
        if not differs(source, target):
            continue
        stale.append(copy)
        if not args.check:
            if os.path.islink(target):
                os.remove(target)
            os.makedirs(os.path.dirname(target), exist_ok=True)
            shutil.copyfile(source, target)
            print("%s <- %s" % (copy, os.path.relpath(source, ROOT)))
    links = stored_as_links([copy for _, copy in COPIES])
    if args.fix and links:
        fixed = len(links)
        links = fix_links(links)
        if not links:
            print("sync_common: %d staged as plain files: commit them now, on their own "
                  "(git commit), and check with git show --raw HEAD (:120000 100644)" % fixed)
    for copy in links:
        print("sync_common: %s is in git as a symbolic link, not a file: "
              "tools/sync_common.py --fix" % copy, file=sys.stderr)
    if args.check and stale:
        for copy in stale:
            print("sync_common: %s differs from its original: run tools/sync_common.py" % copy,
                  file=sys.stderr)
        return 1
    if links:
        return 1
    if not stale:
        print("sync_common: every copy is up to date")
    return 0


if __name__ == "__main__":
    sys.exit(main())

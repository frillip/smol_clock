#!/usr/bin/env python3
"""The copies of shared files, refreshed from their originals.

  sync_common.py           copy every original over its copy, where they differ
  sync_common.py --check   change nothing; exit 1, listing them, if any differ
  sync_common.py --fix     as with no option, then any copy git holds as a
                           symbolic link staged again as a plain file
  --smol-assist PATH       also SmolAssist's client_c, from a checkout at
                           PATH (or $SMOL_ASSIST): copied, with the version
                           and commit recorded; with --check, compared
  --smol-tzinfo PATH       the same for SmolTzinfo's (or $SMOL_TZINFO)
  --smol-time PATH         the same for SmolTime's statistics (or $SMOL_TIME)

The Arduino build compiles only what is inside the sketch, so the ESP keeps
copies of the SML codec and the bootloader's layout from common/, and the
helper sketches in etc/ a copy of the ESP's partition table. They are plain
files, not symbolic links, so a checkout works anywhere (Windows included)
without special settings. Edit the originals, then run this; the ESP's host
tests run --check, so a copy left behind fails them.

The portable cores of two clients live in the repositories of the services
they ask: SmolAssist's client_c, copied to esp_src/src/assist/lib/, and
SmolTzinfo's, to esp_src/src/tz/lib/. SmolTime's statistics are written
elsewhere too: its src, to esp_src/libraries/SmolTime/src/core/. Each is
refreshed only when a checkout is named. SOURCE beside them records where the
copies came from and each file's SHA-256: without a checkout, --check compares the copies with those,
so a copy edited here (instead of in its own repository) fails the tests.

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
import hashlib
import os
import re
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


class ClientC:
    """A repository's client_c, or other folder (original): the files copied,
    where to, and its version's macro (None: it has none yet)."""

    def __init__(self, repository, folder, version_file, version_macro, modules,
                 original="client_c", others=()):
        self.repository = repository
        self.option = "--" + repository.replace("_", "-")
        self.source = folder + "/SOURCE"
        self.version_file = version_file
        self.version_macro = version_macro
        self.original = original
        # (original in a checkout, copy here)
        self.files = [(original + "/" + module + suffix, folder + "/" + module + suffix)
                      for module in modules for suffix in (".c", ".h")]
        # Single files besides, from the checkout's root.
        self.files += [(other, folder + "/" + os.path.basename(other)) for other in others]


CLIENT_CS = [
    ClientC("smol_assist", "esp_src/src/assist/lib", "assist_store.h", "ASSIST_CLIENT_C_VERSION",
            ["assist_json", "assist_store", "assist_plan"]),
    ClientC("smol_tzinfo", "esp_src/src/tz/lib", "tzinfo_schedule.h", "TZINFO_CLIENT_C_VERSION",
            ["tzinfo_json", "tzinfo_schedule", "tzinfo_leap", "tzinfo_response", "tzinfo_request"]),
    ClientC("smol_time", "esp_src/libraries/SmolTime/src/core", "smol_time_line.h", None,
            ["smol_time_line", "smol_time_combine", "smol_time_poll"],
            original="src", others=["src/smol_time_line_t.h", "LICENSE"]),
]


def sha256(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def read_source(client):
    """{copy's name: sha256} and the line naming where they came from; ({}, None) if none."""
    try:
        with open(os.path.join(ROOT, client.source)) as f:
            lines = f.read().splitlines()
    except OSError:
        return {}, None
    sums = {}
    origin = None
    for line in lines:
        if line.startswith("sha256 "):
            _, digest, name = line.split(None, 2)
            sums[name] = digest
        elif line.startswith(client.repository + " "):
            origin = line
    return sums, origin


def checkout_origin(client, checkout):
    """'<repository> <version> <commit>[+changes]' for the checkout's files."""
    version = "unknown"
    if client.version_macro:
        try:
            with open(os.path.join(checkout, client.original, client.version_file)) as f:
                found = re.search(r'#define %s "([^"]+)"' % client.version_macro, f.read())
                version = found.group(1) if found else version
        except OSError:
            pass
    commit = "unknown"
    try:
        commit = subprocess.run(["git", "rev-parse", "HEAD"], cwd=checkout, capture_output=True,
                                text=True, check=True).stdout.strip()
        changed = subprocess.run(["git", "status", "--porcelain", "--", client.original], cwd=checkout,
                                 capture_output=True, text=True, check=True).stdout.strip()
        if changed:
            commit += "+changes"
    except (OSError, subprocess.CalledProcessError):
        pass
    return "%s %s %s" % (client.repository, version, commit)


def write_source(client, origin):
    lines = ["# %s's %s, copied by tools/sync_common.py %s PATH."
             % (client.repository, client.original, client.option),
             "# Edit the originals in %s, never these." % client.repository, origin]
    for _, copy in client.files:
        lines.append("sha256 %s %s" % (sha256(os.path.join(ROOT, copy)), os.path.basename(copy)))
    with open(os.path.join(ROOT, client.source), "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")


def client_c_edited(client):
    """Copies that no longer match lib/SOURCE (or all, if it is missing)."""
    sums, _ = read_source(client)
    return [copy for _, copy in client.files
            if not os.path.isfile(os.path.join(ROOT, copy))
            or sums.get(os.path.basename(copy)) != sha256(os.path.join(ROOT, copy))]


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
    for client in CLIENT_CS:
        variable = client.repository.upper()
        parser.add_argument(client.option, dest=client.repository, metavar="PATH",
                            default=os.environ.get(variable),
                            help="a %s checkout: its %s too (default $%s)"
                            % (client.repository, client.original, variable))
    args = parser.parse_args(argv)
    if args.check and args.fix:
        parser.error("--check changes nothing: not with --fix")
    pairs = [(os.path.join(ROOT, original), copy) for original, copy in COPIES]
    checkouts = {}
    for client in CLIENT_CS:
        named = getattr(args, client.repository)
        if not named:
            continue
        checkout = os.path.abspath(os.path.expanduser(named))
        if not os.path.isfile(os.path.join(checkout, client.original, client.version_file)):
            parser.error("%s is not a %s checkout with %s/" % (named, client.repository, client.original))
        checkouts[client] = checkout
        pairs += [(os.path.join(checkout, original), copy) for original, copy in client.files]
    stale = []
    edited = []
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
    for client in CLIENT_CS:
        if client in checkouts:
            origin = checkout_origin(client, checkouts[client])
            if not args.check and (any(copy in stale for _, copy in client.files)
                                   or client_c_edited(client) or read_source(client)[1] != origin):
                write_source(client, origin)
                print("%s: %s" % (client.source, origin))
            continue
        for copy in client_c_edited(client):
            edited.append(copy)
            print("sync_common: %s does not match %s: edit the original in %s's %s, then "
                  "run tools/sync_common.py %s PATH"
                  % (copy, client.source, client.repository, client.original, client.option),
                  file=sys.stderr)
    links = stored_as_links([copy for _, copy in
                             COPIES + [pair for client in CLIENT_CS for pair in client.files]])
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
    if links or edited:
        return 1
    if not stale:
        print("sync_common: every copy is up to date")
    return 0


if __name__ == "__main__":
    sys.exit(main())

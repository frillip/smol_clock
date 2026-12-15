"""Compiles every dsPIC source file with the host's gcc, against the real
XC16 and device headers, for names, types and declarations only
(-fsyntax-only): what the host tests never build (main.c, the drivers, the
interrupt handlers) gets a compiler before the target build.

  dspic_compile_check.py [--xc16 DIR] [--dfp DIR] [--verbose]

The projects (dspic_ipl, dspic_spl, dspic_src), their C files and macros,
and where XC16 and the device family pack are, all as build_pic.py finds
them: --xc16 and --dfp (the install's and the pack's folders), else "xc16"
and "dfp" in tools/release.local.json, else the usual places. Or the header
folders themselves: XC16_INCLUDE (support/generic/h) and DFP_INCLUDE
(xc16/support/dsPIC33E/h).

The headers are Microchip's and stay where they are installed: nothing of
theirs is copied into the repository. tools/xc16_shim.h, ours, stands in
for the XC16 extensions host gcc does not have, and builtins.h is read
through a temporary copy without its declaration of _Static_assert (a
keyword to gcc).

Exits 0 if every file compiles, 1 if any does not, 77 (SKIPPED in
run_tests.py) if the headers are not found. Not checked: anything that
depends on int being 16 bits (host gcc's is 32), the generated code, the
inline assembler's instructions.
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import build_pic  # noqa: E402

PROJECTS = ("dspic_ipl", "dspic_spl", "dspic_src")
SHIM = os.path.join(ROOT, "tools", "xc16_shim.h")
SKIPPED = 77


def project_sources(name):
    """The project's C files (from its folder), its C macros, its device."""
    project = build_pic.Project(os.path.join(ROOT, name))
    macros = [m for m in project.option("C30", "preprocessor-macros").split(";") if m]
    return [path for path in project.sources if path.endswith(".c")], macros, project.device


def wsl_newest(pattern):
    found = glob.glob(pattern)
    return max(found, key=lambda path: [int(part) for part in re.findall(r"\d+", path)]) if found else None


def header_folders(xc16, dfp, device):
    """(generic headers, device headers), or a reason they are not found."""
    generic = os.environ.get("XC16_INCLUDE")
    devices = os.environ.get("DFP_INCLUDE")
    try:
        if not generic:
            generic = os.path.join(build_pic.find_xc16(xc16), "support", "generic", "h")
        if not devices:
            devices = os.path.join(build_pic.find_dfp(dfp, device), "xc16", "support",
                                   "dsPIC33E", "h")
    except build_pic.BuildError as error:
        # In WSL (run_tests.py on Windows), the Windows installs.
        generic = generic or wsl_newest("/mnt/c/Program Files/Microchip/xc16/v2.*/support/generic/h")
        devices = devices or wsl_newest("/mnt/c/Users/*/.mchp_packs/Microchip/%s/*/xc16/support/"
                                        "dsPIC33E/h" % build_pic.PACKS.get(device, "?"))
        if not generic or not devices:
            return None, str(error)
    for folder, name in ((generic, "xc.h"), (devices, "p%s.h" % device[len("dsPIC"):])):
        if not os.path.isfile(os.path.join(folder, name)):
            return None, "%s not in %s" % (name, folder)
    return (generic, devices), None


def gcc_major():
    done = subprocess.run(["gcc", "-dumpversion"], stdout=subprocess.PIPE)
    match = re.match(r"(\d+)", done.stdout.decode())
    return int(match.group(1)) if match else 0


def prepared_builtins(generic, folder):
    """builtins.h without its function-like declaration of _Static_assert,
    in a folder searched before XC16's."""
    with open(os.path.join(generic, "builtins.h"), encoding="latin-1") as source:
        text = source.read()
    text = re.sub(r"void\s+_Static_assert\s*\(\s*uint16_t\s*,\s*const\s+char\s*\*\s*\)\s*;", "",
                  text)
    with open(os.path.join(folder, "builtins.h"), "w", encoding="latin-1") as out:
        out.write(text)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--xc16", help="XC16's folder (holding bin/ and support/)")
    parser.add_argument("--dfp", help="the device family pack's folder (holding xc16/)")
    parser.add_argument("--verbose", action="store_true", help="every file, not just failures")
    args = parser.parse_args()
    if shutil.which("gcc") is None:
        print("SKIPPED: gcc not found")
        return SKIPPED
    projects = [(name,) + project_sources(name) for name in PROJECTS]
    folders, reason = header_folders(args.xc16, args.dfp, projects[-1][3])
    if folders is None:
        print("SKIPPED: %s (--xc16, --dfp, or XC16_INCLUDE and DFP_INCLUDE)" % reason)
        return SKIPPED
    generic, devices = folders
    print("XC16 headers: %s\nDevice headers: %s" % (generic, devices))
    failures = 0
    total = 0
    with tempfile.TemporaryDirectory() as fixed:
        prepared_builtins(generic, fixed)
        for name, files, macros, device in projects:
            # builtins.h for every file: XC16 knows its __builtin_* functions
            # without a header. No -w: it would hide these too on an older
            # gcc. Gcc 14's errors made errors on any gcc, so one at 13 (they
            # are warnings there) fails as caesium's does. Other warnings are
            # printed only for a file that fails.
            base = ["gcc", "-std=gnu99", "-fsyntax-only", "-Werror=implicit-function-declaration",
                    "-Werror=implicit-int", "-Werror=int-conversion", "-Werror=incompatible-pointer-types",
                    "-Werror=return-mismatch" if gcc_major() >= 14 else "-Werror=return-type",
                    "-include", SHIM, "-include", os.path.join(fixed, "builtins.h"),
                    "-D__%s__" % device, "-D__dsPIC33E__", "-D__XC16__", "-D__XC16_VERSION__=2100",
                    "-I", fixed, "-I", generic, "-I", devices] + ["-D" + m for m in macros]
            bad = 0
            for source in files:
                total += 1
                done = subprocess.run(base + [source], cwd=os.path.join(ROOT, name),
                                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                if done.returncode != 0:
                    bad += 1
                    print("%s/%s:\n%s" % (name, source,
                                          done.stdout.decode("utf-8", "replace").rstrip()))
                elif args.verbose:
                    print("%s/%s: ok" % (name, source))
            print("%s: %d files, %d failed%s" % (name, len(files), bad,
                                                 " (macros %s)" % " ".join(macros) if macros else ""))
            failures += bad
    print("%d of %d files failed" % (failures, total) if failures else "all %d files compile" % total)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

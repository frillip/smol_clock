#!/usr/bin/env python3
"""Every host test, with a summary: the shared files' copies, the dsPIC's
(IPL, SPL, application, the release tools), the ESP's.

  run_tests.py [--list] [--only NAME ...] [--clean] [--jobs N] [--no-wsl]

The suites run side by side, as many at once as there are processors
(--jobs, 1 for one after another). Each suite's output is held until it
ends and then printed whole, so the log reads as if they ran in turn; the
order of the suites in it is the order they finished.

Each suite is built and run by its own Makefile, so a suite is also run by
hand with make in its folder. Needs make, gcc and g++. On Windows, where
they are not on the PATH, it runs itself again in WSL (wsl.exe, in this
folder there), which needs python3, make, gcc and g++ installed in the
distribution (apt install python3 make gcc g++); MSYS2's MinGW gcc will not
do, as the ESP's suites use the address and undefined-behaviour sanitisers.
Suites whose tools are missing are reported as SKIPPED, with what is
missing, and count as not passed. A suite that exits 77 itself (dspic-compile
without the XC16 headers, as on GitHub's runners) is SKIPPED too, its reason
in its output, but is not counted against the run: it needs what only some
machines have, and release.py's machine has it. Exits non-zero unless every suite passed.
Used by CI (.github/workflows/ci.yml) and by release.py.
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import time

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
PYTHON = sys.executable or "python3"

# (name, folder from the root, command). Each suite builds in its own folder
# alone, so any two can run at once, but for AFTER.
SUITES = [
    ("shared-copies", ".", [PYTHON, "tools/sync_common.py", "--check"]),
    ("dspic-ipl", "dspic_ipl/tests/host", ["make"]),
    ("dspic-spl", "dspic_spl/tests/host", ["make"]),
    ("dspic-app", "dspic_src/tests/host", ["make"]),
    ("release-tools", "dspic_src",
     [PYTHON, "-m", "unittest", "discover", "-s", "tests/tools", "-t", "tests/tools"]),
    ("monitor", ".", [PYTHON, "-m", "unittest", "discover", "-s", "tools/tests", "-t", "tools/tests"]),
    ("esp-app-image", "esp_src/tests/app_image", ["make", "test"]),
    ("esp-assist", "esp_src/tests/assist", ["make", "test"]),
    ("esp-commands", "esp_src/tests/commands", ["make", "test"]),
    ("esp-manifest", "esp_src/tests/manifest", ["make", "test"]),
    ("esp-net", "esp_src/tests/net", ["make", "test"]),
    ("esp-ntp", "esp_src/tests/ntp", ["make", "test"]),
    ("esp-pic-update", "esp_src/tests/pic_update", ["make", "test"]),
    ("esp-settings", "esp_src/tests/settings", ["make", "test"]),
    ("esp-tz", "esp_src/tests/tz", ["make", "test"]),
    ("esp-updater", "esp_src/tests/updater", ["make", "test"]),
    ("smol-assist", "esp_src/libraries/SmolAssist/tests", ["make", "test"]),
    ("smol-tzinfo", "esp_src/libraries/SmolTzinfo/tests", ["make", "test"]),
    ("smol-time", "esp_src/libraries/SmolTime/tests", ["make", "test"]),
    # Every dsPIC source through host gcc against the real XC16 headers; 77
    # (SKIPPED) where they are not installed.
    ("dspic-compile", ".", [PYTHON, "tools/dspic_compile_check.py"]),
]

# A suite's own "skipped" exit code (automake's), for what it needs and
# cannot find: reported as SKIPPED, with its reason in its output, and not
# failing the run.
SKIP_CODE = 77

# A suite and the suites that must finish before it starts: the release
# tools' tests run pic_boot.py against spl_sim, which dspic-spl builds.
AFTER = {"release-tools": ("dspic-spl",)}


TOOLS = ("make", "gcc", "g++")


def missing_tools():
    return [tool for tool in TOOLS if shutil.which(tool) is None]


def in_wsl(argv):
    """On Windows without the tools: this script again, in WSL. None if
    there is no WSL to run it in."""
    wsl = shutil.which("wsl")
    if os.name != "nt" or wsl is None:
        return None
    print("make, gcc or g++ not on the PATH: running in WSL", flush=True)
    # wsl.exe starts in the Windows folder it is run from, as /mnt/c/...
    return subprocess.call([wsl, "--cd", ROOT, "python3", "tools/run_tests.py", "--no-wsl"] + argv)


def run(name, folder, command, clean):
    """One suite: (exit code, seconds, its output). The output is held, not
    printed, so suites running together do not interleave."""
    path = os.path.join(ROOT, folder)
    if clean and command[0] == "make":
        subprocess.call(["make", "clean"], cwd=path, stdout=subprocess.DEVNULL,
                        stderr=subprocess.DEVNULL)
    header = "=== %s (%s: %s)\n" % (name, folder, " ".join(command))
    start = time.time()
    try:
        done = subprocess.run(command, cwd=path, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        code, output = done.returncode, done.stdout.decode("utf-8", "replace")
    except OSError as error:
        code, output = 127, "%s: %s\n" % (name, error)
    return code, time.time() - start, header + output


def run_all(suites, clean, jobs):
    """Every suite given, up to jobs at once, each started once those it
    comes AFTER have finished (or are not being run). {name: (code, seconds)}."""
    names = set(suite[0] for suite in suites)
    waiting = list(suites)
    finished = {}
    running = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        while waiting or running:
            for suite in list(waiting):
                if len(running) >= jobs:
                    break
                needs = [n for n in AFTER.get(suite[0], ()) if n in names]
                if all(n in finished for n in needs):
                    waiting.remove(suite)
                    running[pool.submit(run, suite[0], suite[1], suite[2], clean)] = suite[0]
            done, _ = concurrent.futures.wait(running, return_when=concurrent.futures.FIRST_COMPLETED)
            for future in done:
                name = running.pop(future)
                code, seconds, output = future.result()
                sys.stdout.write(output)
                sys.stdout.flush()
                finished[name] = (code, seconds)
    return finished


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--list", action="store_true", help="list the suites and stop")
    parser.add_argument("--only", action="append", help="run only this suite (repeatable)")
    parser.add_argument("--clean", action="store_true", help="make clean before each build")
    parser.add_argument("--jobs", "-j", type=int, default=os.cpu_count() or 1,
                        help="suites at once (default: the processors, %(default)s)")
    parser.add_argument("--no-wsl", action="store_true", help="on Windows, never run in WSL")
    raw = list(sys.argv[1:] if argv is None else argv)
    args = parser.parse_args(raw)
    if args.list:
        for name, folder, command in SUITES:
            print("%-16s %s: %s" % (name, folder, " ".join(command)))
        return 0
    names = [suite[0] for suite in SUITES]
    for name in args.only or []:
        if name not in names:
            parser.error("--only %s: one of %s" % (name, ", ".join(names)))
    missing = missing_tools()
    if missing and not args.no_wsl:
        code = in_wsl([part for part in raw if part != "--no-wsl"])
        if code is not None:
            return code
    chosen = []
    for name, folder, command in SUITES:
        if args.only and name not in args.only:
            continue
        if command[0] == "make" and missing:
            print("=== %s: SKIPPED, %s not found" % (name, ", ".join(missing)), flush=True)
            continue
        chosen.append((name, folder, command))
    start = time.time()
    finished = run_all(chosen, args.clean, max(1, args.jobs))
    # The summary in the suites' own order, whatever order they finished in.
    results = [(name, finished[name][0] if name in finished else None,
                finished[name][1] if name in finished else 0.0)
               for name, _, _ in SUITES if not args.only or name in args.only]
    print()
    for name, code, seconds in results:
        state = "SKIPPED" if code in (None, SKIP_CODE) else "ok" if code == 0 else "FAILED"
        print("%-16s %-7s %5.0f s" % (name, state, seconds))
    failed = [name for name, code, _ in results if code not in (None, 0, SKIP_CODE)]
    skipped = [name for name, code, _ in results if code is None]
    optional = [name for name, code, _ in results if code == SKIP_CODE]
    if failed:
        print("%d of %d suites failed: %s" % (len(failed), len(results), ", ".join(failed)))
    if skipped:
        print("%d of %d suites skipped, without %s: %s" % (len(skipped), len(results), ", ".join(missing),
                                                           ", ".join(skipped)))
        if os.name == "nt":
            print("on Windows: install WSL (wsl --install), then in it: "
                  "sudo apt install python3 make gcc g++")
    if failed or skipped:
        return 1
    if optional:
        print("%d suites passed, %d skipped (their output says why): %s, %.0f s"
              % (len(results) - len(optional), len(optional), ", ".join(optional),
                 time.time() - start))
        return 0
    print("all %d suites passed, %.0f s" % (len(results), time.time() - start))
    return 0


if __name__ == "__main__":
    sys.exit(main())

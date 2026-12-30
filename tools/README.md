# Tools

_Everything that is not firmware: tests, builds, releases and watching the clocks._

Python 3, standard library only unless noted. Each tool's own `--help` and opening comment have the details; this is the map.

| Tool | Does |
| --- | --- |
| [run_tests.py](run_tests.py) | Every host test of both chips, in order, with a summary (below) |
| [sync_common.py](sync_common.py) | The ESP's copies of `common/` (and the helper sketches' `partitions.csv`) refreshed from their originals; `--check` changes nothing and fails if any differ. With `--smol-assist PATH`, SmolAssist's `client_c` too (into `esp_src/src/assist/lib/`, version and commit in its `SOURCE`), and with `--smol-tzinfo PATH`, SmolTzinfo's (into `esp_src/src/tz/lib/`), and with `--smol-time PATH`, SmolTime's statistics (into `esp_src/libraries/SmolTime/src/core/`); without, `--check` fails if a copy there was edited |
| [build_esp.py](build_esp.py) | The ESP's build with arduino-cli |
| [flash_esp.py](flash_esp.py) | The latest ESP build flashed over USB, partition table included |
| [build_pic.py](build_pic.py) | A PIC project's build with XC16 and the device family pack alone, no MPLAB X |
| [dspic_compile_check.py](dspic_compile_check.py) | Every PIC source file through host gcc against the real XC16 and device headers, names and types only, with [xc16_shim.h](xc16_shim.h) for XC16's extensions (below) |
| [make_image.py](make_image.py) | The bootloader's files from the PIC's `.hex` builds: the application (`.smolpic`) and SPL (`.smolspl`) files the ESP sends, the IPL to release, and the first-installation hex for a PICkit; `info` checks a file |
| [make_manifest.py](make_manifest.py) | The update manifest for a set of files |
| [make_dist.py](make_dist.py) | A release's files and its manifest configuration, into `dist/` |
| [upload_dist.py](upload_dist.py) | `dist/` to the update server over SFTP, the manifest last |
| [release.py](release.py) | All of the above in one command, settings in `release.local.json` (from [release.sample.json](release.sample.json)) |
| [ci/](ci) | Releases from tags on a build machine of their own ([ci/README.md](ci/README.md)) |
| [pic_boot.py](pic_boot.py) | The PIC's bootloader from a PC, through a serial port wired to the PIC's UART1 (needs pyserial), or the SPL simulator |
| [clock_monitor.py](clock_monitor.py) | Samples clocks over Telnet into a CSV, for long runs (below) |

# Tests

```
python3 tools/run_tests.py            # every suite
python3 tools/run_tests.py --list     # their names
python3 tools/run_tests.py --only esp-ntp
```

The suites: the shared copies (`sync_common.py --check`), the IPL's, the SPL's and the application's host tests, the release tools' and the monitor's Python tests, the ESP's nine (app_image, assist, commands, manifest, net, ntp, pic_update, settings, tz), and the PIC's compile check (`dspic-compile`). Each is also run by hand with `make` (or `make test`) in its folder. They need make, gcc and g++, and the ESP's are built with the address and undefined-behaviour sanitisers. On Windows it runs itself again in WSL (`apt install python3 make gcc g++` there); MSYS2's MinGW gcc lacks the sanitisers. A suite whose tools are missing is SKIPPED and counts as not passed.

`dspic-compile` (`dspic_compile_check.py`) compiles every C file of the IPL, SPL and application, as their MPLAB projects list them, with host gcc and `-fsyntax-only`: the files the host tests never build (`main.c`, the drivers, the interrupt handlers) reach a compiler, and a mistyped register or bit field fails against the real device header. It finds XC16 and the pack as `build_pic.py` does (`--xc16`, `--dfp`, `release.local.json`, the usual places, and in WSL the Windows installs), or takes the header folders as `XC16_INCLUDE` and `DFP_INCLUDE`. Microchip's headers are used where installed, never copied here. Without them it exits 77: SKIPPED, but not counted against the run, so GitHub's runners pass without XC16 while caesium and the workstation run it. It does not see what depends on `int` being 16 bits, or the inline assembler's instructions. CI ([.github/workflows/ci.yml](../.github/workflows/ci.yml)) runs it on every push, and `release.py` before every release.

# A new clock

The PIC is programmed once with a PICkit, with the first-installation hex: the IPL, the SPL with its record committed and confirmed, and the application, from the released files or made with `make_image.py install`. From then on both of the PIC's parts are updated by the ESP. The ESP is flashed once over USB, which also writes the partition table with the `picfw` slots ([esp_src/README.md](../esp_src/README.md#building)); its updates then come over the air too. Then Wi-Fi from the setup access point, as the [top README](../README.md#getting-started) says.

`pic_boot.py` is for the bench: a PIC's bootloader driven from a PC (status, hold, an application installed or verified, the SPL's test page, flash read back), as the ESP drives it.

# Releases

[tools/make_manifest.py](make_manifest.py) writes the manifest for a set of files, reading each version from the file itself (the PIC's headers, the ESP's user agent string), and adds to or replaces a configuration in an existing one with `--merge`. The `issued` times are the time it runs, or `SOURCE_DATE_EPOCH`'s, or `--issued`:

```
make_manifest.py --base-url https://rubidium.darksky.io/smol/clock/v2plus/dev/ --esp esp_src.ino.bin --pic app.smolpic --pic-spl spl.smolspl -o manifest.json
```

[tools/make_dist.py](make_dist.py) does the whole release from the latest builds: the released IPL hex, the SPL and application files, the first-installation hex and the ESP's image, each named after the version read from it, into `dist/<folder>/`, and their configuration into `dist/manifest.json`. A version header edited after its build is reported. With no arguments it uses the MPLAB X production builds and the Arduino build folder, and writes the default configuration (no `update config`) with its files in `prod/`. `--config dev` writes the configuration an ESP set to `update config dev` takes, with its files in `dev/`. The manifest is updated, not replaced: only that configuration changes. Upload `dist/` as it is to `https://rubidium.darksky.io/smol/clock/v2plus/`:

```
python tools/make_dist.py                # prod/, the default configuration
python tools/make_dist.py --config dev   # dev/, for update config dev
python tools/make_dist.py --config dev --device EC:64:C9:06:D3:50   # dev/EC64C906D350/, that clock alone
```

Each component is compared with what the manifest offered that configuration before. A different build under the same version is warned of (`warning: ESP 0.3.69: another build under the same version: clocks at 0.3.69 keep theirs (update esp force installs it), or bump the version`), as `update install` takes only newer versions. `--check` writes nothing: it compares the builds with what the manifest offers (`--manifest` a file, by default `dist/manifest.json`, or a URL, such as the live one) and says, component by component, whether it offers them, exiting 1 if not. Run it before updating the clocks to catch a build that never reached the manifest, or a manifest not uploaded:

```
python tools/make_dist.py --check --manifest https://rubidium.darksky.io/smol/clock/v2plus/manifest.json
```

`--device` (repeatable) limits a configuration to those clocks, by the Wi-Fi MAC address `wifi -v` prints. It is a configuration of its own, put ahead of the ones without devices so those clocks take it first, but only while their `update config` matches too. Its files go in a folder named after the addresses, inside the config's, so the configuration everyone else takes keeps its own.

[tools/release.py](release.py) does all of it, and the rest, in one command on Windows or Linux: refuses a working tree with uncommitted changes, runs every host test ([tools/run_tests.py](run_tests.py)), builds the ESP with arduino-cli ([tools/build_esp.py](build_esp.py), below) and the IPL, SPL and application with XC16 alone ([tools/build_pic.py](build_pic.py), below) or, with `"pic_build": "mplabx"`, with MPLAB X's own Makefiles (headless, production, as the IDE builds them), downloads the live manifest so a new configuration is merged into what the clocks see now (not into an older copy left on this machine; none served, a 404, stops it: a wrong or moved base URL looks the same as a server with no manifest yet, and `--new-manifest` is for the first release to a server, refused where one is served), runs make_dist.py, uploads with [tools/upload_dist.py](upload_dist.py) (below; nothing is uploaded unless the upload folder's manifest is the one the base URL served, so a base URL and an upload folder that are not the same folder are caught before anything is written), downloads every file back to check it, and with `--tag v1.2.3` makes a GitHub release of the commit with the files attached (the GitHub CLI, `gh`). The upload puts the files first and the manifest last, beside the old one and renamed over it, so no clock ever reads a manifest that names a file not there yet, or half of one. It builds and releases only what is new: each component (the ESP, the PIC application, the SPL) whose version.h differs from the live manifest's entry for the configuration. The others keep their live entries and files, which are downloaded back and checked against the manifest's SHA-256 rather than rebuilt (a rebuild would change the build stamp, and every clock would take it as an update). With nothing new it says so and stops. `--allow-dirty` builds and releases everything, whatever the version headers say, and with uncommitted changes. It takes `--config` and `--device` as make_dist.py does, and `--dry-run` prints what it would do. The machine's own settings (the SSH target and key, and where arduino-cli, XC16 and the device family pack are, if not in their usual places) go in `tools/release.local.json`, which git ignores. [tools/release.sample.json](release.sample.json) is a sample to copy, with each setting explained.

[tools/build_esp.py](build_esp.py) builds the ESP with arduino-cli: `python3 tools/build_esp.py`. The board, flash size, partition scheme and libraries are set in it, and the images are exported to `build/esp32.esp32.esp32/`, where make_dist.py looks. The build is verbose, every command shown, as the PIC builds are. arduino-cli comes from `--cli`, or `arduino_cli` in the release settings, or the PATH. `--config-file` (or `arduino_config`) gives arduino-cli a configuration of its own, so the cores and toolchains for this firmware can be kept apart from the machine's others. The esp32 core is checked first: `--core` (or `esp32_core`) names the exact version wanted; without it, the version the firmware is built with is wanted, a later 3.3.x gives a warning and any other series stops the build. A core before 3.3.13 always stops it. `--print` prints the command.

[tools/flash_esp.py](flash_esp.py) flashes the latest ESP build over USB, as the IDE's upload does: `python3 tools/flash_esp.py --port COM3` (`--baud`, 921600 by default). It writes the bootloader at 0x1000, the partition table at 0x8000, the core's `boot_app0.bin` at 0xE000 (otadata cleared, so app0 boots whichever slot ran before) and the application at 0x10000, and nothing else, so Wi-Fi, settings and the PIC's staged files are kept; never the merged image, which would fill NVS with 0xFF. The build is the newest `esp_src.ino.bin` of the exported one (`esp_src/build/esp32.esp32.esp32/`) and the IDE's own build folders, or `--build`. Its partition table is read back and compared with `partitions.csv`, and a build from before a change of the table is refused (`--yes` flashes it anyway). esptool is the Python package if it imports (`pip install esptool`, 4.x or 5.x), else the esp32 core's own; `--arduino-data` gives Arduino15's place if it is not the usual one (`%LOCALAPPDATA%\Arduino15`, `~/.arduino15`, `~/Library/Arduino15`). `--print` shows the command and flashes nothing. This is the way to a new partition table: an update over the air cannot change it.

[tools/build_pic.py](build_pic.py) builds a PIC project with XC16 and the device family pack alone, no MPLAB X and no make: `python3 tools/build_pic.py dspic_src dspic_spl dspic_ipl`. It reads the project's `nbproject/configurations.xml` (the device, the sources in the project tree's order, which is the link order, the linker script, and the options) and runs the commands MPLAB X 6.20's generated Makefiles run for the production image, the outputs where MPLAB puts them. Each option is turned into the flags MPLAB writes for it; an option set to something its table does not know stops the build rather than build something MPLAB would not. For all three projects the commands are checked against MPLAB's own builds ([tools/tests/test_build_pic.py](tests/test_build_pic.py)); built on Linux, the SPL and IPL hex files are the same as MPLAB's on Windows, and the application's the same apart from the order of two pairs of independent instructions in two functions (XC16's Linux and Windows builds order them differently). Windows' bin2hex also ends its lines with CR LF, which make_image.py does not mind. XC16 and the pack: `--xc16` and `--dfp`, or `xc16` and `dfp` in the release settings, or the usual places; `--print` prints the commands.

[tools/upload_dist.py](upload_dist.py) is the upload on its own, for a `dist/` made by hand with make_dist.py. It sends the files the manifest names (or the files given, or `--all` of `dist/`), then the manifest last, beside the old one and renamed over it, so a failure part way leaves the clocks on the old manifest. Files the server already has are skipped: the live manifest is read first (over SFTP), and a file it offers at the same path with the same SHA-256 is read back over SFTP and not sent again if the server's copy matches, so an ordinary release sends the new builds and the manifest. One the manifest offers but the server no longer has, or has a different copy of (cut short by an upload that failed), is sent again. A file it does not offer (an install hex given by name) always goes, and when nothing has changed, the manifest included, nothing is sent. `--force` (`release.py --force-upload`) sends everything. It uses SFTP only, never a shell or scp, so an account chrooted to `internal-sftp` will do; the folder is then the path inside the chroot (`smol-upload@rubidium.darksky.io:/smol/clock/v2plus`). OpenSSH's `sftp` replaces the old manifest in a single step (OpenSSH's posix-rename extension). WinSCP does not use that extension, so the server refuses its rename over an existing file: then the old manifest is renamed aside to a name of its own (`manifest.json.old-YYYYMMDDHHMMSS`), the new one into place, and the old one removed, leaving a moment without a manifest but never a wrong one; if the second rename fails, the old one is put back. For the single step on Windows, use `"upload_method": "sftp"` with an OpenSSH key (Windows 10 and 11 have OpenSSH's `sftp`). Public-key authentication only: no password is ever asked for. On Windows it uses WinSCP's console (`WinSCP.com`) with a PuTTY `.ppk` key or Pageant, and checks the server against `hostkey` (`winscp_hostkey` also read; WinSCP does not read `known_hosts`: the `SHA256:...` that `ssh HOST` shows on a first connection, or WinSCP's form from Session > Generate Session URL/Code). Elsewhere, or on Windows without WinSCP, it uses OpenSSH's `sftp` in batch mode with an OpenSSH key or the agent. With `hostkey` set, a first connection that does nothing else learns the server's key into a `known_hosts` of its own, it is checked against `hostkey`, and only that key is trusted for the upload (`ssh-keyscan` is not used: the Windows build fails on OpenSSH 8.9's key exchange offer); without it, the server must already be in `known_hosts`, as batch mode never prompts. It reads the same `tools/release.local.json`:

```
{
  "upload": "user@rubidium.darksky.io:/var/www/smol/clock/v2plus",
  "ssh_port": 22,
  "ssh_key": "C:/Users/me/.ssh/rubidium.ppk",
  "upload_method": "auto",
  "hostkey": "SHA256:..."
}
```

```
python tools/make_dist.py
python tools/upload_dist.py --dry-run      # what would go, and how (reads the live manifest)
python tools/upload_dist.py
```

```
python tools/release.py --tag v1.0.0                                # tests, builds, prod/, upload, GitHub
python tools/release.py --config dev --device EC:64:C9:06:D3:50   # one clock's dev build, no GitHub release
```

The host tests need make, gcc and g++: on Windows from MSYS2 or WSL. Where they are not, `--skip-tests` leaves them to CI ([.github/workflows/ci.yml](../.github/workflows/ci.yml)), which runs every host test and builds the ESP on every push. The PIC's builds are not in CI: they need MPLAB X and XC16.

# Watching clocks

[tools/clock_monitor.py](clock_monitor.py) samples clocks over telnet, for long runs: every minute (`--interval`) it connects, reads the status (an empty line, resent if nothing comes), `ntp tracking`, `ntp gnss`, `osc`, `esp` and `esp tcomp`, disconnects, and appends a CSV row: the PIC's frequency and lock, the oscillator measured and stored, the ESP's frequency, skew, bound and last sample, NTP against GNSS, the longest loop pass, and the BME280's board temperature, pressure and humidity. A file begun by an older version keeps its columns (new ones are left out, with a warning): start a new file for them. `--raw` keeps everything received as well, and `--temp-file` adds a temperature from the monitoring host. It needs no login (every command it uses is open), and leaves telnet free between samples. Python 3, standard library only.

```
python tools/clock_monitor.py 192.168.3.146 192.168.3.147 --out clocks.csv --raw clocks.log
```

The columns, in the order written. Durations are in nanoseconds, frequencies in ppm, + = fast; a field the firmware does not report is left empty.

| Columns | From | What |
| --- | --- | --- |
| `utc`, `host` | | When the sample was taken (the monitoring host's clock) and which clock |
| `pic_version` to `gnss_tacc_ns` | status | The PIC: version, its UTC bound, source and lock, the loop's frequency (Kalman) and with its integral (`pic_freq_loop_ppm`), loop state, sync state, the GNSS fix and its time accuracy |
| `board_temp_c` to `humidity_pct` | status | The BME280: the board, the room guessed from it, pressure, humidity |
| `osc_measured_*` | `osc` | The loop's frequency, as a frequency and in ppm |
| `osc_stored_hz`, `osc_stored_ppm`, `osc_stored_over` | `osc` | The stored GNSS value (at 30°C), and how long the loop had tracked when it was saved |
| `osc_stored_ntp_ppm`, `osc_stored_ntp_windows`, `osc_stored_use` | `osc` | The stored NTP value (at 30°C) and the windows behind it; which stored value a start would use |
| `osc_ntp_mean_ppm`, `osc_ntp_mean_h`, `osc_ntp_board_c`, `osc_ntp_mean_ref_ppm` | `osc` | The oscillator against NTP over the last 6 hours of 10-minute blocks: as measured, its span, its mean board temperature, and at 30°C |
| `osc_ntp_hold_ppm`, `osc_ntp_holding` | `osc`, status | What NTP holdover would hold now, and whether the loop holds it (1) |
| `osc_ntp_estimate_ppm`, `osc_ntp_windows`, `osc_ntp_last_ppm`, `osc_ntp_last_c` | `osc` | The 6-hour windows combined (at 30°C), how many, and the latest as measured with its temperature |
| `osc_ntp_block*` | `osc` | The latest 10-minute block: its number (one row each at 60 s), frequency and temperature |
| `osc_ntp_esp_*` | `osc` | The ESP's reference as the PIC sees it: the server followed, those combined, reference changes and the latest's cause, the ESP crystal and its temperature compensation |
| `esp_version` to `ntp_interval_s` | `ntp tracking`, status | The ESP's NTP: server, stratum, bound, synced, the PIC's epoch against it and whether NTP is sent to the PIC (0 during a holdover test, `ntp pic off`), the last sample, correction and round trip, the crystal's frequency, skew, estimates, drift allowance, poll interval |
| `ntp_gnss_*` | `ntp gnss` | On GNSS clocks: the ESP's NTP time against the PIC's GNSS time, latest and over the last hour |
| `loop_longest_ns`, `loop_longest_by`, `loop_slow_passes` | `esp` | The ESP's longest `loop()` pass, the service that took it, and passes over a second |
| `tcomp_*` | `esp tcomp` | The ESP crystal's temperature compensation: setting, state, reference temperature, the crystal and the correction so far; the coefficient's source and its learning (estimates, learnt value, the latest fit, window, the board's movement, short polls and why) |
| `host_temp_c` | `--temp-file` | A temperature from the monitoring host |

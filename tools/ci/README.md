# Releases from tags: caesium

Releases are built on **caesium**, a small VM beside rubidium (4 vCPUs, about 3.4 GB of memory), by a GitHub Actions runner that only tags start. Rubidium itself only serves: no runner, no compilers, no tokens. Caesium uploads to it through the same SFTP-only account as a release from a desk does.

## The flow

A tag names a release. The ESP, the application and the SPL keep their own versions (ESP 0.5.1 beside application 0.4.8 is normal), and a release carries only the components whose version is new: the others keep the files the clocks have.

1. Work as usual. Pushes and pull requests run `.github/workflows/ci.yml` on GitHub's own runners (host tests, the ESP build), as before.
2. **A test release (optional):** tag `vX.Y.Z-test` and push the tag. The workflow runs every host test, builds whatever differs from what the `dev` configuration is offered, whatever its version, and releases it to `dev` (the clocks set to `update config dev`). The numbers need not match the tag.
3. **A release:** set the version header of each component to release (the ESP's and/or the application's) to X.Y.Z, commit, tag `vX.Y.Z`, push. The workflow checks that the tag is HEAD and on master, and that against what everyone is offered now (the live manifest), each of the ESP and the application that differs says X.Y.Z, and at least one does: a new version not named by the tag is refused. The SPL keeps its own numbering and goes out when its version is new. Then it waits for approval (the `production` environment), builds from the tag, releases to the default configuration, and makes the GitHub release with the same files.

A release is built from its tag, not promoted from a test: a change tested on the bench can go straight to everyone by the same route. The checks run again against the manifest at release time, after the approval.

`python3 tools/release.py --check-tag TAG` runs the checks anywhere.

## GitHub, once

- **Tag ruleset** (Settings > Rules > Rulesets > New tag ruleset): target `v*`, restrict creations, updates and deletions, bypass list: the Repository admin role, "Always allow" (on a personal repository there is no adding yourself by name: the admin is you).
- **Environment** `production` (Settings > Environments): required reviewer, you, with "Prevent self-review" left off (on, nobody could approve your own releases); deployment branches and tags: selected, a tag rule `v*`.
- **Actions > General:** fork pull request workflows require approval for all outside collaborators. The release workflow starts on tag pushes only, so forks never reach caesium, but this keeps it so if a workflow is ever added carelessly.
- **The runner:** Settings > Actions > Runners > New self-hosted runner gives the registration token (below).

## caesium, once

Ubuntu Server 26.04 LTS (2026-12-12). The PIC is built with XC16 alone (`tools/build_pic.py`), so no MPLAB X. caesium was set up by hand; `tools/ci/setup_caesium.sh` records the same layout, to build another:

| | Where |
| --- | --- |
| XC16 2.10 | `/opt/microchip/xc16/v2.10` |
| dsPIC33E-GM-GP-MC-GU-MU_DFP 1.6.297 | `/opt/microchip/dfp/dsPIC33E-GM-GP-MC-GU-MU_DFP/1.6.297` |
| arduino-cli 1.6.0, esp32 core 3.3.13 | `/opt/arduino-cli/1.6.0/arduino-cli` (the core in `~smol-build/.arduino15`) |
| The settings | `~smol-build/release.local.json`, outside any checkout: the workflow names it (`SMOL_RELEASE_SETTINGS`). Full paths for arduino-cli, XC16 and the pack: the runner's service does not read a login shell's PATH |
| The upload key | `~smol-build/.ssh/smol-upload_ed25519`, its public half in `/etc/ssh/authorized_keys/smol-upload` on rubidium |
| The upload | `smol-upload@rubidium.darksky.io:/smol/clock/v2plus` (the account's home is `/smol/clock`), served at `https://rubidium.darksky.io/smol/clock/v2plus/` (make_dist.py's `BASE_URL`). A release stops when no manifest is served there (unless `--new-manifest`), and when the upload folder's manifest is not the one served: they must be the same folder |
| The GitHub CLI | `gh`, for the GitHub release |

1. Set its CPU shares on the host below rubidium's (libvirt `<cputune><shares>`), so a build never slows NTP serving.
2. Check a build and the upload as `smol-build`, with nothing changed on the server: `python3 tools/release.py --allow-dirty --no-upload`, then `python3 tools/upload_dist.py --dry-run`. (Done 2026-12-12: builds and upload work. The PIC's hex matches the Windows build but for the order of two independent four-instruction groups at two places, the same XC16 and pack: functionally the same.)
3. Install `gh` (the GitHub CLI's own apt repository, as the script does).
4. Register the runner (the token from GitHub, valid an hour):
   ```
   cd ~smol-build/actions-runner
   sudo -u smol-build ./config.sh --url https://github.com/frillip/smol_clock --token TOKEN --name caesium --labels caesium --unattended
   sudo ./svc.sh install smol-build && sudo ./svc.sh start
   ```
   Run these from an admin account: only the service's install needs root (it writes a systemd unit), and the service runs as `smol-build`, which has no sudo, as anything a workflow runs, runs as it.
   (`setup_caesium.sh` downloads the runner; by hand: GitHub's Settings > Actions > Runners > New self-hosted runner shows the download and the token.)

## What runs where

| | GitHub's runners | caesium | rubidium |
| --- | --- | --- | --- |
| Pushes, pull requests | host tests, ESP build | nothing | nothing |
| `vX.Y.Z-test` tag | host tests, ESP build | tests, builds, release to `dev` | serves it |
| `vX.Y.Z` tag | host tests, ESP build | checks, approval, builds, release, GitHub release | serves it |
| Holds | | XC16, arduino-cli, the runner, the upload key | the web root, `smol-upload` (SFTP only, home `/smol/clock`) |

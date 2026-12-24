#!/bin/bash
# caesium: the build machine for releases, set up from a fresh Ubuntu
# Server 26.04 LTS install (Debian-based systems alike), as root. Safe to
# run again: each step checks first. caesium itself was set up by hand to
# the same layout (2026-12-12); this script records it, to build another.
#
#   sudo ./setup_caesium.sh --hostkey "SHA256:..." [--installers DIR]
#
# What it does (tools/ci/README.md has the whole, and what is left to do by
# hand: the runner's registration, the upload key on rubidium):
#
#   1. Packages: build tools for the host tests, git, curl, the GitHub CLI.
#   2. XC16 (the version the projects name), unattended, in /opt/microchip,
#      and the device family pack in /opt/microchip/dfp. No MPLAB X: the
#      PIC is built with XC16 alone (tools/build_pic.py, "pic_build": "xc16").
#   3. The smol-build user: arduino-cli and the esp32 core (the version the CI
#      builds with), an SSH key of its own for the upload, release.local.json.
#   4. The GitHub Actions runner, downloaded into ~smol-build/actions-runner,
#      ready to register.
#
# The Microchip installers are fetched from Microchip unless they are in
# --installers already (copy them there if Microchip's site asks for a
# login or changes its links). Set the SHA256 values below once known, and
# a changed download is refused.
set -euo pipefail

XC16_VERSION=2.10
DFP_NAME=dsPIC33E-GM-GP-MC-GU-MU_DFP
DFP_VERSION=1.6.297
ARDUINO_CLI_VERSION=1.6.0
ESP32_CORE=3.3.13
ESP32_INDEX=https://espressif.github.io/arduino-esp32/package_esp32_index.json

MICROCHIP=https://ww1.microchip.com/downloads/aemDocuments/documents/DEV/ProductDocuments/SoftwareTools
XC16_FILE=xc16-v${XC16_VERSION}-full-install-linux64-installer.run
DFP_FILE=Microchip.${DFP_NAME}.${DFP_VERSION}.atpack
DFP_URL=https://packs.download.microchip.com/${DFP_FILE}
XC16_SHA256=""
DFP_SHA256=""
XC16=/opt/microchip/xc16/v${XC16_VERSION}
PACK=/opt/microchip/dfp/${DFP_NAME}/${DFP_VERSION}
ARDUINO_CLI=/opt/arduino-cli/${ARDUINO_CLI_VERSION}/arduino-cli

BUILD_USER=smol-build
UPLOAD_TARGET=smol-upload@rubidium.darksky.io:/smol/clock/v2plus
INSTALLERS=/var/cache/smol-build
HOSTKEY=""

while [ $# -gt 0 ]; do
    case "$1" in
        --hostkey) HOSTKEY="$2"; shift 2 ;;
        --installers) INSTALLERS="$2"; shift 2 ;;
        --upload) UPLOAD_TARGET="$2"; shift 2 ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac
done
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 1; }
[ "$(uname -m)" = x86_64 ] || { echo "XC16 is x86-64 only" >&2; exit 1; }
[ -n "$HOSTKEY" ] || { echo "--hostkey: rubidium's host key, SHA256:... (ssh rubidium shows it)" >&2; exit 2; }

say() { echo; echo "=== $*"; }

# A file in $INSTALLERS, fetched if missing, checked if a SHA256 is given.
fetch() {
    local file="$1" url="$2" sum="$3"
    mkdir -p "$INSTALLERS"
    if [ ! -s "$INSTALLERS/$file" ]; then
        echo "fetching $file"
        curl -fL --retry 3 -A "Mozilla/5.0" -o "$INSTALLERS/$file.part" "$url"
        mv "$INSTALLERS/$file.part" "$INSTALLERS/$file"
    fi
    local got
    got=$(sha256sum "$INSTALLERS/$file" | cut -d' ' -f1)
    if [ -n "$sum" ] && [ "$got" != "$sum" ]; then
        echo "$file: SHA256 $got, not $sum: refused" >&2
        exit 1
    fi
    [ -n "$sum" ] || echo "$file: SHA256 $got (pin it in this script)"
}

say "1. Packages"
apt-get update -q
apt-get install -yq --no-install-recommends \
    build-essential git curl ca-certificates unzip procps python3 openssh-client
if ! command -v gh >/dev/null; then
    curl -fsSL https://cli.github.com/packages/githubcli-archive-keyring.gpg \
        -o /usr/share/keyrings/githubcli-archive-keyring.gpg
    echo "deb [arch=amd64 signed-by=/usr/share/keyrings/githubcli-archive-keyring.gpg] https://cli.github.com/packages stable main" \
        > /etc/apt/sources.list.d/github-cli.list
    apt-get update -q
    apt-get install -yq gh
fi

say "2. XC16 ${XC16_VERSION}, ${DFP_NAME} ${DFP_VERSION}"
if [ ! -x "$XC16/bin/xc16-gcc" ]; then
    fetch "$XC16_FILE" "$MICROCHIP/$XC16_FILE" "$XC16_SHA256"
    chmod +x "$INSTALLERS/$XC16_FILE"
    "$INSTALLERS/$XC16_FILE" --mode unattended --unattendedmodeui none \
        --netservername localhost --LicenseType FreeMode --prefix "$XC16"
fi
"$XC16/bin/xc16-gcc" --version | head -1
if [ ! -d "$PACK/xc16" ]; then
    fetch "$DFP_FILE" "$DFP_URL" "$DFP_SHA256"
    mkdir -p "$PACK"
    unzip -q "$INSTALLERS/$DFP_FILE" -d "$PACK"
fi
echo "pack: $PACK"

say "3. The ${BUILD_USER} user"
id "$BUILD_USER" >/dev/null 2>&1 || adduser --disabled-password --gecos "smol_clock builds" "$BUILD_USER"
HOME_DIR=$(getent passwd "$BUILD_USER" | cut -d: -f6)
if [ ! -x "$ARDUINO_CLI" ]; then
    mkdir -p "$(dirname "$ARDUINO_CLI")"
    curl -fL -o /tmp/arduino-cli.tar.gz \
        "https://downloads.arduino.cc/arduino-cli/arduino-cli_${ARDUINO_CLI_VERSION}_Linux_64bit.tar.gz"
    tar -xzf /tmp/arduino-cli.tar.gz -C "$(dirname "$ARDUINO_CLI")" arduino-cli
    rm /tmp/arduino-cli.tar.gz
fi
sudo -u "$BUILD_USER" -H bash -c "
    set -e
    '$ARDUINO_CLI' config init --overwrite >/dev/null
    '$ARDUINO_CLI' config add board_manager.additional_urls '$ESP32_INDEX'
    '$ARDUINO_CLI' core update-index
    '$ARDUINO_CLI' core list | grep -q 'esp32:esp32 *$ESP32_CORE' || '$ARDUINO_CLI' core install 'esp32:esp32@$ESP32_CORE'
    mkdir -p ~/.ssh && chmod 700 ~/.ssh
    [ -f ~/.ssh/smol-upload_ed25519 ] || ssh-keygen -q -t ed25519 -N '' -C 'smol-build@caesium' -f ~/.ssh/smol-upload_ed25519
"
SETTINGS="$HOME_DIR/release.local.json"
if [ -f "$SETTINGS" ]; then
    echo "$SETTINGS kept (delete it to have it written again)"
else
cat > "$SETTINGS" <<JSON
{
  "upload": "$UPLOAD_TARGET",
  "ssh_port": 22,
  "ssh_key": "$HOME_DIR/.ssh/smol-upload_ed25519",
  "upload_method": "sftp",
  "hostkey": "$HOSTKEY",
  "arduino_cli": "$ARDUINO_CLI",
  "esp32_core": "$ESP32_CORE",
  "pic_build": "xc16",
  "xc16": "$XC16",
  "dfp": "$PACK"
}
JSON
chown "$BUILD_USER:" "$SETTINGS"
chmod 600 "$SETTINGS"
fi

say "4. The GitHub Actions runner"
RUNNER="$HOME_DIR/actions-runner"
if [ ! -x "$RUNNER/config.sh" ]; then
    version=$(curl -fsSL https://api.github.com/repos/actions/runner/releases/latest \
              | python3 -c 'import json,sys; print(json.load(sys.stdin)["tag_name"].lstrip("v"))')
    sudo -u "$BUILD_USER" -H bash -c "
        set -e
        mkdir -p '$RUNNER' && cd '$RUNNER'
        curl -fsSL -o runner.tar.gz \
            https://github.com/actions/runner/releases/download/v$version/actions-runner-linux-x64-$version.tar.gz
        tar -xzf runner.tar.gz && rm runner.tar.gz
    "
    "$RUNNER/bin/installdependencies.sh" >/dev/null
fi

say "Done. By hand now (tools/ci/README.md):"
echo " - on rubidium, add this key to /etc/ssh/authorized_keys/smol-upload:"
echo "     $(cat "$HOME_DIR/.ssh/smol-upload_ed25519.pub")"
echo " - register the runner (a token from GitHub: Settings > Actions > Runners > New):"
echo "     cd $RUNNER && sudo -u $BUILD_USER ./config.sh --url https://github.com/frillip/smol_clock \\"
echo "         --token TOKEN --name caesium --labels caesium --unattended"
echo "     sudo ./svc.sh install $BUILD_USER && sudo ./svc.sh start"

#!/bin/sh
# Fetches Espressif's compiler and emulator for the ESP32, about 190 MB, from its own releases. Linux on x86-64 only.
#   tools/get_esp32.sh build/esp32-tools
# The versions are fixed, and so are the checksums: the compiler's is the one Espressif publishes beside it. It
# publishes none for this emulator, so that one is of the file as fetched on 2026-12-28.
set -e
to=$1
mkdir -p "$to"
cd "$to"
from=https://github.com/espressif
get()
{
    [ -d "$1" ] && return
    curl --fail --silent --show-error --location --retry 3 --output "$1.tar.xz" "$2"
    echo "$3  $1.tar.xz" | sha256sum --check --quiet
    tar -xf "$1.tar.xz"
    rm "$1.tar.xz"
}
get xtensa-esp-elf "$from/crosstool-NG/releases/download/esp-14.2.0_20241119/xtensa-esp-elf-14.2.0_20241119-x86_64-linux-gnu.tar.xz" \
    e3e6dcf3d275c3c9ab0e4c8a9d93fd10e7efc035d435460576c9d95b4140c676
get qemu "$from/qemu/releases/download/esp-develop-9.0.0-20240606/qemu-xtensa-softmmu-esp_develop_9.0.0_20240606-x86_64-linux-gnu.tar.xz" \
    071d117c44a6e9a1bc8664ab63b592d3e17ceb779119dcb46c59571a4a7a88c9

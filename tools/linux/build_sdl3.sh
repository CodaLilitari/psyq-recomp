#!/usr/bin/env bash
# Build the SDL3 that goes in the Linux packages: build_sdl3.sh SDL3-VERSION.tar.gz PREFIX
# (tools/get_build_tools.py linux FOLDER downloads the source and checks its hash.)
#
# Run it on the oldest system the packages support, Ubuntu 22.04, with the packages below. SDL3 loads X11, Wayland,
# PipeWire, PulseAudio, ALSA and the rest when it starts, so a player needs only what their desktop already has.
#   cmake ninja-build pkg-config gcc libgl-dev libegl-dev libdrm-dev libgbm-dev libx11-dev libxext-dev libxrandr-dev
#   libxcursor-dev libxi-dev libxfixes-dev libxss-dev libxtst-dev libwayland-dev libxkbcommon-dev libdecor-0-dev
#   libdbus-1-dev libibus-1.0-dev libudev-dev libusb-1.0-0-dev libasound2-dev libpulse-dev libpipewire-0.3-dev
set -euo pipefail
source=$(realpath "$1")
prefix=$(realpath -m "$2")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
tar -xzf "$source" -C "$work" --strip-components=1
cmake -S "$work" -B "$work/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
  -DCMAKE_INSTALL_LIBDIR=lib -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_TESTS=OFF \
  -DSDL_EXAMPLES=OFF -DSDL_INSTALL_DOCS=OFF > "$work/options.txt"
for part in X11 WAYLAND WAYLAND_LIBDECOR KMSDRM PIPEWIRE PULSEAUDIO ALSA DBUS IBUS LIBUDEV VULKAN; do
  grep -Eq "SDL_$part +\(Wanted: ON\): ON" "$work/options.txt" || { echo "SDL3 was configured without $part" >&2; exit 1; }
done
cmake --build "$work/build"
cmake --install "$work/build" --strip

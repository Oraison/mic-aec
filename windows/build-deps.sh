#!/bin/sh
# Cross-builds WebRTC AudioProcessing 1.3 for Windows (static) into deps/prefix.
set -e
cd "$(dirname "$0")/deps"
[ -d .venv ] || { python3 -m venv .venv && .venv/bin/pip install -q meson ninja; }
export PATH="$PWD/.venv/bin:$PATH"
[ -d webrtc-audio-processing ] || git clone -q --depth 1 --branch v1.3 \
    https://gitlab.freedesktop.org/pulseaudio/webrtc-audio-processing.git
meson setup --wipe build-win webrtc-audio-processing --cross-file mingw.ini --prefix="$PWD/prefix" \
    --default-library=static --buildtype=release -Dabseil-cpp:default_library=static
ninja -C build-win
ninja -C build-win install

#!/bin/sh
set -eu
cd "$(dirname "$0")"
if [ -z "${PI_HID_BINARY:-}" ]; then
    cmake -S native -B native/build -DCMAKE_BUILD_TYPE=Release
    cmake --build native/build --parallel 2
fi
exec /usr/bin/python3 run_pi_app.py

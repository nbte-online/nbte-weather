#!/usr/bin/env bash
# Diagnostic Weather plugin for the emulator only (never the car): weather_app.cpp with -DWX_DIAG.
# Output: build/Weather-diag (version 0.2.2-diag) plus probe copies of a 0.2.0 / 0.2.1 build with the soname patched
# (libWeather.so -> libWxProb0.so / libWxProb1.so, same length) so they can be dlopen'ed next to the running plugin.
#   ./build-diag.sh [PATH_TO_0.2.0_BINARY]
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p build
source vendor/nbte/c/qnx-build.sh
QNX_CXXFLAGS+=(-DWX_DIAG)
qnx_plugin build/Weather-diag libWeather.so src/weather_app.cpp src/wx_core.c
patch_soname() {  # IN OUT NEWNAME
    python3 -I - "$1" "$2" "$3" <<'PY'
import sys
d = open(sys.argv[1], 'rb').read()
old, new = b'libWeather.so\0', sys.argv[3].encode() + b'\0'
assert len(old) == len(new) and d.count(old) == 1, 'soname not found exactly once'
open(sys.argv[2], 'wb').write(d.replace(old, new))
PY
    echo "probe $2 (soname $3)"
}
[[ -n ${1:-} ]] && patch_soname "$1" build/probe-020 libWxProb0.so
patch_soname ../../packages/Weather/Weather build/probe-021 libWxProb1.so
shasum -a 256 build/Weather-diag build/probe-02* 

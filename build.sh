#!/usr/bin/env bash
# Build Weather: the QNX feeder (weatherd), the HMI plugin (libWeather.so -> Weather) and stage the plugin folder.
# Host builds for tests: build/wx_host, build/weatherd-host.   ./build.sh --host-only   skips the QNX part.
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p build
HOSTCC=(cc -std=c11 -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -I vendor/nbte/c -I src)
"${HOSTCC[@]}" tests/wx_host.c src/wx_core.c src/wx_loc.c vendor/netlink/nl_core.c -o build/wx_host
"${HOSTCC[@]}" src/weatherd.c src/wx_core.c src/wx_loc.c vendor/netlink/nl_core.c -o build/weatherd-host
echo "built build/wx_host, build/weatherd-host (host test builds)"
[[ ${1:-} == --host-only ]] && exit 0
source vendor/nbte/c/qnx-build.sh
qnx_exe build/weatherd src/weatherd.c src/wx_core.c src/wx_loc.c vendor/netlink/nl_core.c
qnx_plugin build/Weather libWeather.so src/weather_app.cpp src/wx_core.c
OUT=${1:-../../packages/Weather}
python3 res/make_db.py >/dev/null
mkdir -p "$OUT"
cp res/Weather_ALL_Texts.zip res/Weather_ALL_Images.zip "$OUT/"
cp build/Weather build/weatherd res/Weather.xml res/Weather.manifest res/nbtapp.ini res/weather.conf "$OUT/"
sed -n 's/^#define WX_APP_VERSION "\(.*\)"/\1/p' src/weather_app.cpp | tail -n 1 > "$OUT/version.txt"
chmod 755 "$OUT/Weather" "$OUT/weatherd"
echo "staged in $OUT"

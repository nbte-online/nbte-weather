#!/usr/bin/env python3
"""tile_review - show the Weather main-menu tile with fake weather records and put the results on one picture.

Emulator only. The HMI must show the main menu with the Weather tile visible (a Weather pad chosen in Options >
Contents of main menu). For every case the tool writes /dev/shmem/weather/current.txt in the guest, waits until a
tile changes, and crops that tile from the screen, wherever it is; at the end it asks weatherd for real data again.
A record that draws the same tile as the one on screen changes nothing and is reported as an error.

  tile_review.py icons             one tile per icon kind
  tile_review.py names             long place names and long condition names
  tile_review.py set KEY=VALUE...  one record, left on screen; the picture is the tile alone
  tile_review.py screen            the app's own screen for the long names and for real weather-like records
  tile_review.py bring [PAD]       put the Weather tile on screen: scroll the main menu to it, or pick the pad in
                                   Options > Contents of main menu (PAD 1 = picture tile, the default; 0 = number
                                   tile). Run it once after an emulator restart.
  options: --out FILE.png (default work/tile-review-<command>.png)
           --check GOLDEN.png   icons / names / screen: compare the sheet with an earlier one instead of replacing it;
                                exit status 1 and the new sheet in work/ when they differ visibly

Record keys: temp cond detail icon place updated source tmin tmax range (see weatherd; unset keys take BASE).

The sheet is filled row by row, 4 tiles per row, in the order printed.
"""
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "vendor"))
sys.path.insert(0, os.path.join(ROOT, "apps", "weather", "res"))

import icons                                                                # noqa: E402
from nbte.emu import screens, tiles                                         # noqa: E402

RECORD_KEYS = ("temp", "cond", "detail", "icon", "place", "updated", "source", "tmin", "tmax", "range")
BASE = {"temp": "-11.8 C", "cond": "Overcast", "icon": "cloud", "place": "Kyiv", "updated": "02:30",
        "source": "open-meteo.com"}

NAME_CASES = [
    {"place": "Ivano-Frankivsk", "cond": "Hailstorm", "icon": "storm"},
    {"place": "Kamianets-Podilskyi", "cond": "Partly cloudy", "icon": "partly",
     "tmin": "-12", "tmax": "-10", "range": "-12 / -10"},
    {"place": "Llanfairpwllgwyngyll", "cond": "Heavy showers", "icon": "rain", "temp": "-25.4 C"},
    {"place": "Oy", "cond": "Fog", "icon": "fog", "temp": "3.1 C"},
]


def write_record(guest, fields):
    """Writes current.txt the way weatherd does. Built-in echo only: the head unit has no printf, its shell cannot
    make here-documents, and /dev/shmem cannot rename over an existing file."""
    record = dict(BASE, **fields)
    lines = "; ".join("echo '%s=%s'" % (key, str(record.get(key, "")).replace("'", "'\\''"))
                      for key in RECORD_KEYS)
    guest.run("{ %s; } > /dev/shmem/weather/current.txt" % lines)


PROBES = [{"place": "Probe", "cond": "Fog", "icon": "fog", "temp": "1.0 C"}, NAME_CASES[3]]
PAD_ENTRY_HINT = {0: 4, 1: 5}           # the pads' entries in Options > Contents of main menu; only a first guess
# Parts of the 395 x 462 tile picture that tell the two pads apart, drawn for PROBES[1]:
ICON_BOX = (90, 110, 310, 160)          # top of the picture tile's icon; the number tile draws nothing there
NUMBER_BOX = (49, 170, 110, 240)        # the number tile's big number; the picture tile's icon ends right of it
LIT = 60                                # a channel above this is not tile background


def lit(tile, box):
    width, _, pixels = tile
    left, top, right, bottom = box
    return sum(1 for y in range(top, bottom, 4) for x in range(left, right, 4)
               if max(pixels[(y * width + x) * 3:(y * width + x) * 3 + 3]) > LIT)


def shown_pad(tile):
    """Which Weather pad drew the tile: 1 picture tile, 0 number tile, None for another tile."""
    if lit(tile, ICON_BOX) > 20:
        return 1
    return 0 if lit(tile, NUMBER_BOX) > 20 else None


SCREEN_CASES = NAME_CASES + [{"detail": "Wind 1.4 km/h, 74%", "cond": "Partly cloudy", "temp": "-5.4 C"}]


def open_screen(guest):
    guest.run(": > /dev/shmem/weather/open")


def hold_weather(guest):
    """weatherd leaves current.txt alone from now on, so a fetch cannot replace a case in the middle of a review."""
    guest.run(": > /dev/shmem/weather/hold")


def real_weather(guest):
    guest.run("rm -f /dev/shmem/weather/hold; : > /dev/shmem/weather/refresh")


def held(review):
    """Runs review() with weatherd on hold and real weather back afterwards, also when the review fails."""
    guest = tiles.Guest()
    hold_weather(guest)
    try:
        review()
    finally:
        real_weather(guest)
        guest.close()


def main(argv):
    if not argv or argv[0] not in ("icons", "names", "set", "bring", "screen"):
        sys.exit(__doc__)
    work = os.path.join(ROOT, "work")
    if argv[0] == "bring":
        pad = int(argv[1]) if len(argv) > 1 else 1
        held(lambda: tiles.bring(write_record, PROBES, accept=lambda tile: shown_pad(tile) == pad,
                                 hint=PAD_ENTRY_HINT[pad], scratch_root=work))
        return
    out = os.path.join(work, "tile-review-%s.png" % argv[0])
    if "--out" in argv:
        at = argv.index("--out")
        out = os.path.abspath(argv[at + 1])
        argv = argv[:at] + argv[at + 2:]
    golden = None
    if "--check" in argv:
        at = argv.index("--check")
        golden = os.path.abspath(argv[at + 1])
        out = os.path.join(work, "tile-review-%s.new.png" % argv[0])
        argv = argv[:at] + argv[at + 2:]
    if argv[0] == "set":
        tiles.show(dict(item.split("=", 1) for item in argv[1:]), write_record, out, scratch_root=work)
        return
    if argv[0] == "screen":
        held(lambda: screens.review(SCREEN_CASES, write_record, open_screen, out, golden=golden, scratch_root=work))
        return
    cases = NAME_CASES if argv[0] == "names" else [{"icon": kind, "cond": kind, "place": "Kyiv"}
                                                    for kind in icons.KINDS]
    held(lambda: tiles.review(cases, write_record, out, golden=golden, scratch_root=work))


if __name__ == "__main__":
    main(sys.argv[1:])

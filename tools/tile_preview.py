#!/usr/bin/env python3
"""tile_preview - the Weather main-menu tiles drawn on the host from a weather record, without the emulator.

Same inputs as tile_review.py, a result in well under a second: the record goes through the app's own cell
templates (kDefaultPadCells / kPicturePadCells in src/weather_app.cpp, expanded by the C code that runs on the head
unit) and sdk/nbte/tilesim draws the stock widget (nbte.tilesim.preview does the rest). Use it while designing; tile_review.py shows the real HMI.

  tile_preview.py set KEY=VALUE...   one record, every tile tilesim can draw, side by side
  tile_preview.py icons              one tile per icon kind
  tile_preview.py names              long place names and long condition names
  options: --lang ru     language of the condition name (a TextDB language of res/make_db.py; default en-UK)
           --pad N       only the app's N-th pad (0 = the number tile, 1 = the picture tile; default: all)
           --out FILE.png (default work/tile-preview-<command>.png)

Run with the Pillow environment: work/venv/bin/python apps/weather/tools/tile_preview.py ... (see nbte.tilesim).
"""
import io
import os
import re
import subprocess
import sys
import tempfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
APP = os.path.dirname(HERE)
ROOT = os.path.dirname(os.path.dirname(APP))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "vendor"))
sys.path.insert(0, os.path.join(APP, "res"))
sys.path.insert(0, HERE)

import icons                                                                # noqa: E402
import make_db                                                              # noqa: E402
import tile_review                                                          # noqa: E402
from nbte.tilesim import preview                                            # noqa: E402

WX = os.path.join(APP, "build", "wx_host")
TEMPLATES = (("kDefaultPadCells", "96"), ("kPicturePadCells", "99"))      # the constant and its pad model


def pads():
    """[(widget, column keys, cell template)] of the app's pads, from Weather.xml and weather_app.cpp."""
    with open(os.path.join(APP, "src", "weather_app.cpp"), encoding="utf-8") as source:
        code = source.read()
    templates = [(model, re.search(r'%s = "([^"]*)"' % constant, code).group(1)) for constant, model in TEMPLATES]
    return preview.pads_of(os.path.join(APP, "res", "Weather.xml"), templates)


def wx(*args):
    return subprocess.run([WX] + [str(arg) for arg in args], check=True, capture_output=True,
                          text=True).stdout.rstrip("\n")


def icon_picture(kind):
    """The condition picture as the HMI shows it (the zip stores red and blue exchanged, make_db.SWAP_RB)."""
    from PIL import Image
    index = icons.KINDS.index(kind) if kind in icons.KINDS else 0
    with zipfile.ZipFile(os.path.join(APP, "res", "Weather_ALL_Images.zip")) as images:
        picture = Image.open(io.BytesIO(images.read("%d.png" % (make_db.ICON_BASE + index)))).convert("RGBA")
    if make_db.SWAP_RB:
        red, green, blue, alpha = picture.split()
        picture = Image.merge("RGBA", (blue, green, red, alpha))
    return picture


def condition_text(name, lang):
    """The condition name as the HMI of that language shows it; an unknown name is shown as it is."""
    english = [pair[0] for pair in make_db.CONDITIONS]
    if name not in english:
        return name
    return make_db.texts_for(lang)[make_db.TEXT_COND_BASE + english.index(name)]


def cells_of(fields, columns, template, lang=preview.DEFAULT_LANGUAGE, with_pictures=True):
    """param -> text / picture / None for one pad, the way fillPad() in weather_app.cpp fills it."""
    record = dict(tile_review.BASE, **fields)
    values = dict(record, t=wx("whole", record["temp"]), unit="°C")
    values["tile_temp"] = "%s °C" % record["range"] if record.get("range") else record["temp"]
    with tempfile.NamedTemporaryFile("w", suffix=".txt", encoding="utf-8") as source:
        source.write("".join("%s=%s\n" % item for item in values.items()))
        source.flush()
        cells = {}
        for column, cell in zip(columns, template.split("|")):
            if cell in ("@icon", "@titleicon"):
                cells[column] = icon_picture(record["icon"]) if with_pictures else None
            elif cell.startswith("@"):
                cells[column] = None
            elif cell == "{cond}":
                cells[column] = condition_text(record["cond"], lang)
            else:
                cells[column] = wx("expand", source.name, cell)
    return cells


def built_pads():
    subprocess.run([os.path.join(APP, "build.sh"), "--host-only"], check=True, stdout=subprocess.DEVNULL)
    return pads()


CASE_SETS = {"names": tile_review.NAME_CASES,
             "icons": [{"icon": kind, "cond": kind, "place": "Kyiv"} for kind in icons.KINDS]}

if __name__ == "__main__":
    preview.main(sys.argv[1:], __doc__, built_pads, cells_of, CASE_SETS)

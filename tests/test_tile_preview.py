"""The host pre-render (tools/tile_preview.py + devtools/tilesim) against real emulator frames.

Needs the repo's Pillow environment and the HMI fonts (work/venv, work/fonts: see devtools/tilesim/tilesim.py);
skipped without them. The pre-render is an approximation, so the limits are loose: they catch a layout that moved,
not a pixel of anti-aliasing.
"""
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
APP = os.path.dirname(HERE)
ROOT = os.path.dirname(os.path.dirname(APP))
PYTHON = os.path.join(ROOT, "work", "venv", "bin", "python")
FONTS = os.path.join(ROOT, "work", "fonts", "BMWTALG.ttf")
sys.path.insert(0, os.path.join(APP, "tools"))

import tile_review                                                          # noqa: E402
from nbte import png                                                        # noqa: E402

MAX_DIFFERENT = 0.03
# the records behind tests/reference/number-tile-<n>.png (tile_review.py set ..., the "Weather" pad)
NUMBER_TILES = [
    {"temp": "3.1 C", "place": "Oy", "cond": "Fog", "icon": "fog"},
    {"temp": "-6.0 C", "place": "Kyiv", "cond": "Overcast", "icon": "cloud", "range": "-8 / -4"},
    {"temp": "24.6 C", "place": "Kamianets-Podilskyi", "cond": "Partly cloudy", "icon": "partly",
     "range": "18 / 25"},
    {"temp": "0.4 C", "place": "Lviv", "cond": "Thunderstorm", "icon": "storm"},
    {"temp": "-25.4 C", "place": "Llanfairpwllgwyngyll", "cond": "Freezing rain", "icon": "rain",
     "range": "-25 / -19"},
]


def decoded(path):
    with open(path, "rb") as source:
        return png.decode(source.read())


@unittest.skipUnless(os.path.exists(PYTHON) and os.path.exists(FONTS), "no work/venv with Pillow or no work/fonts")
class TilePreview(unittest.TestCase):
    def preview(self, *args):
        with tempfile.TemporaryDirectory() as scratch:
            out = os.path.join(scratch, "tile.png")
            done = subprocess.run([PYTHON, os.path.join(APP, "tools", "tile_preview.py")] + list(args) +
                                  ["--out", out], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            self.assertEqual(done.returncode, 0, done.stdout.decode(errors="replace"))
            return decoded(out), done.stdout.decode()

    def assert_close(self, picture, real):
        share = tile_review.tiles.different_share(decoded(real), picture)
        self.assertLess(share, MAX_DIFFERENT, "%s: %.2f %% of pixels differ" % (real, share * 100))

    @unittest.skipUnless(os.path.isdir(os.path.join(ROOT, "docs", "img")), "no docs/img (monorepo only)")
    def test_picture_tile_matches_the_emulator(self):
        for name in ("icons", "names"):
            picture, _ = self.preview(name, "--pad", "1")
            self.assert_close(picture, os.path.join(ROOT, "docs", "img", "weather-tile-%s-0.3.7.png" % name))

    @unittest.skipUnless(os.path.isdir(os.path.join(HERE, "reference")),
                         "no tests/reference: emulator crops stay in the private workspace")
    def test_number_tile_matches_the_emulator(self):
        for index, record in enumerate(NUMBER_TILES):
            picture, _ = self.preview("set", "--pad", "0", *["%s=%s" % item for item in record.items()])
            self.assert_close(picture, os.path.join(HERE, "reference", "number-tile-%d.png" % (index + 1)))

    def test_a_line_that_would_clip_is_reported(self):
        _, text = self.preview("set", "range=-12 / -10 and more")
        self.assertIn("warning: Date_TextYear", text)


if __name__ == "__main__":
    unittest.main()

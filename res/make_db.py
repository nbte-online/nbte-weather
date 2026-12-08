#!/usr/bin/env python3
"""Build the resource archives named by Weather.manifest.

  Weather_ALL_Texts.zip   <lang>.txt with "id=text" lines (PluginsCoded text DB format)
  Weather_ALL_Images.zip  <imageId>.png

Why: the main-menu pad entry ("Contents of main menu" radio row) reads its label from a textIdModel and its
preview from an imageIdModel (HmiMain3D CAbstractPadView: textModel -> CTextIDDataModel, iconModel ->
CImageIDDataModel). A raDataModel there leaves the row blank, so the label and icon have to come from these DBs.
Every textId / imageId used in Weather.xml must exist here.

Usage: python3 res/make_db.py [outdir]   (default: res/)
"""
import os
import struct
import sys
import zipfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "vendor"))   # the nbte package (vendor/nbte -> sdk/nbte)
import icons  # noqa: E402
from nbte import lineicon  # noqa: E402

LANGS = {"de": "Deutsch", "en-UK": "English (UK)", "en-US": "English (US)", "es-ES": "Espanol",
         "es-US": "Espanol (US)", "fr-FR": "Francais", "fr-CA": "Francais (CA)", "it": "Italiano",
         "pt": "Portugues", "ru": "Russian"}

TEXT_PAD_ENTRY = 1          # textIdModel 97: pad row label in "Contents of main menu"
IMAGE_PAD_PREVIEW = 56001   # imageIdModel 98: pad row preview

TEXT_PICTURE_PAD_ENTRY = 3  # textIdModel 100: label of the picture-only pad row

TEXT_BLANK = 2              # defaultValue of the pad's String columns (CustomMapping needs an existing text id)
COND_MAX_CHARS = 13
TEXT_COND_BASE = 10         # condition names: id = TEXT_COND_BASE + index in CONDITIONS (src/wx_core.h)

# Label texts per language; a language without an entry gets the English text.
LABELS = {
    TEXT_PAD_ENTRY: {"en": "Weather", "ru": "Погода", "de": "Wetter", "fr": "Météo", "it": "Meteo",
                     "es": "Tiempo", "pt": "Tempo"},
    TEXT_BLANK: {"en": " "},
    TEXT_PICTURE_PAD_ENTRY: {"en": "Weather (picture)", "ru": "Погода (картинка)", "de": "Wetter (Bild)",
                             "fr": "Météo (image)", "it": "Meteo (immagine)", "es": "Tiempo (imagen)",
                             "pt": "Tempo (imagem)"},
}

# (English, Russian) in the order of kCondText in src/wx_core.c; tests/test_weather.py checks both lists agree.
# At most COND_MAX_CHARS characters: the bottom text line of the tile clips longer names.
CONDITIONS = [
    ("Clear sky", "Ясно"),
    ("Mainly clear", "Малооблачно"),
    ("Partly cloudy", "Прояснения"),
    ("Overcast", "Пасмурно"),
    ("Fog", "Туман"),
    ("Drizzle", "Морось"),
    ("Icy drizzle", "Лед. морось"),
    ("Light rain", "Слабый дождь"),
    ("Rain", "Дождь"),
    ("Heavy rain", "Сильный дождь"),
    ("Freezing rain", "Ледяной дождь"),
    ("Light snow", "Слабый снег"),
    ("Snow", "Снег"),
    ("Heavy snow", "Сильный снег"),
    ("Snow grains", "Снежная крупа"),
    ("Rain showers", "Ливень"),
    ("Snow showers", "Снежный заряд"),
    ("Thunderstorm", "Гроза"),
    ("Hailstorm", "Гроза, град"),
    ("Unknown", "Нет данных"),
]


def texts_for(lang):
    """id -> text of one TextDB language file ("de", "en-UK", "ru", ...)."""
    base = lang.split("-")[0]
    texts = {text_id: by_lang.get(base, by_lang["en"]) for text_id, by_lang in LABELS.items()}
    for i, (english, russian) in enumerate(CONDITIONS):
        texts[TEXT_COND_BASE + i] = russian if base == "ru" else english
    return texts


ICON_SIZE = (240, 170)      # transparent condition icon for widgets without a cover box
ICON_BASE = 56010           # imageId of icons.KINDS[i] = ICON_BASE + i (shared with src/wx_core.h WX_ICON_BASE)
TITLE_ICON_BASE = 56030     # small transparent icon for the tile title row (src/wx_core.h WX_TITLE_ICON_BASE)
TITLE_ICON_SIZE = 64
ENTRY_ICON = 56050          # imageIdModel 101: icon of the "Weather" row in ConnectedDrive (nbte.lineicon)

# The HMI plugin image path shows our RGBA PNGs with red and blue exchanged (an orange sun rendered blue in the
# emulator, 0.3.1), so channels are stored swapped. Verify on the car once; flip here if the car differs.
SWAP_RB = True


def png_bytes(width, height, pixel):
    """Encode an RGBA image; pixel(x, y) -> (r, g, b, a)."""
    raw = bytearray()
    for y in range(height):
        raw.append(0)
        for x in range(width):
            raw.extend(pixel(x, y))

    def chunk(tag, data):
        body = tag + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes(raw), 9))
            + chunk(b"IEND", b""))


def icon_png(kind, width, height):
    rows = icons.render(kind, width, height)

    def pixel(x, y):
        r, g, b, a = rows[y][x]
        if SWAP_RB:
            r, b = b, r
        return tuple(int(c * 255 + 0.5) for c in (r, g, b, a))

    return png_bytes(width, height, pixel)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else HERE
    texts_zip = os.path.join(out, "Weather_ALL_Texts.zip")
    with zipfile.ZipFile(texts_zip, "w", zipfile.ZIP_DEFLATED) as z:
        for lang, name in LANGS.items():
            body = "100000=%s\n" % name + "".join("%d=%s\n" % kv for kv in sorted(texts_for(lang).items()))
            z.writestr(lang + ".txt", body.encode("utf-8"))
    images_zip = os.path.join(out, "Weather_ALL_Images.zip")
    with zipfile.ZipFile(images_zip, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("%d.png" % IMAGE_PAD_PREVIEW, icon_png("partly", 160, 160))
        z.writestr("%d.png" % ENTRY_ICON, lineicon.icon_png("weather", swap_rb=SWAP_RB))
        for i, kind in enumerate(icons.KINDS):
            z.writestr("%d.png" % (ICON_BASE + i), icon_png(kind, *ICON_SIZE))
            z.writestr("%d.png" % (TITLE_ICON_BASE + i), icon_png(kind, TITLE_ICON_SIZE, TITLE_ICON_SIZE))
    print("wrote %s, %s" % (texts_zip, images_zip))


if __name__ == "__main__":
    main()

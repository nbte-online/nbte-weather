"""Weather host tests: Open-Meteo request path, reply parsing (incl. the current_units trap), WMO mapping, the
current.txt contract, and weatherd end-to-end against a local fake Open-Meteo HTTP server (no internet needed).

    python3 -m unittest discover -s Weather/tests        (from apps/)
"""
import os
import time
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest
from xml.etree import ElementTree
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
APP = os.path.dirname(HERE)
BUILD = os.path.join(APP, "build")
WX = os.path.join(BUILD, "wx_host")
DAEMON = os.path.join(BUILD, "weatherd-host")
FRAMEWORK = os.path.join(APP, "vendor")   # vendor/nbte -> sdk/nbte
sys.path.insert(0, FRAMEWORK)
from nbte import bus, pad  # noqa: E402  (bus provides capability "internet" the way NetLink does)

# Shape of a real api.open-meteo.com /v1/forecast reply (current=...); current_units carries the same keys as strings.
SAMPLE = (
    '{"latitude":50.44,"longitude":30.52,"generationtime_ms":0.05,"utc_offset_seconds":7200,"timezone":"Europe/Kyiv",'
    '"timezone_abbreviation":"GMT+2","elevation":169.0,"current_units":{"time":"iso8601","interval":"seconds",'
    '"temperature_2m":"°C","relative_humidity_2m":"%","weather_code":"wmo code","wind_speed_10m":"km/h",'
    '"is_day":""},"current":{"time":"2026-12-03T14:15","interval":900,"temperature_2m":-5.46,'
    '"relative_humidity_2m":80,"weather_code":3,"wind_speed_10m":4.0,"is_day":1}}'
)


def setUpModule():
    subprocess.run([os.path.join(APP, "build.sh"), "--host-only"], check=True, stdout=subprocess.DEVNULL)


def wx(*args):
    return subprocess.run([WX, *map(str, args)], check=True, capture_output=True, text=True).stdout


class Tmp(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="wx-test-")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def file(self, name, data):
        p = os.path.join(self.tmp, name)
        with open(p, "w", encoding="utf-8") as f:
            f.write(data)
        return p


class CoreTest(Tmp):
    def test_gps_json_from_cds(self):
        self.assertEqual(wx("gpsjson", '{"GPSPosition":{"latitude":50.454900,"longitude":30.523400}}'), "5045 3052\n")
        self.assertEqual(wx("gpsjson", '{"GPSPosition":{"latitude":-33.8651,"longitude":151.2099}}'), "-3387 15121\n")
        self.assertEqual(wx("gpsjson", '{"GPSPosition":{"latitude":0.000000,"longitude":0.000000}}'), "none\n")
        self.assertEqual(wx("gpsjson", '{"GPSPosition":{"latitude":4294.967295,"longitude":30.5}}'), "none\n")
        self.assertEqual(wx("gpsjson", '{"GPSPosition":{"latitude":50.45}}'), "none\n")
        self.assertEqual(wx("gpsjson", "garbage"), "none\n")

    def test_request_path_rounds_to_hundredths(self):
        self.assertEqual(
            wx("path", 5045, -373).strip(),
            "/v1/forecast?latitude=50.45&longitude=-3.73&current=temperature_2m,relative_humidity_2m,"
            "weather_code,wind_speed_10m,is_day&daily=weather_code,temperature_2m_max,temperature_2m_min&forecast_days=6"
            "&timezone=auto")
        self.assertEqual(wx("path", -5, 0).strip().split("&")[0], "/v1/forecast?latitude=-0.05")
        self.assertEqual(wx("path", 9100, 0).strip(), "error")

    def test_parse_reads_current_not_units(self):
        out = wx("parse", self.file("b.json", SAMPLE), "Kyiv")
        self.assertEqual(out, "temp=-5.5 C\ncond=Overcast\ndetail=Wind 4.0 km/h, 80%\nicon=cloud\nplace=Kyiv\n"
                              "updated=14:15\nsource=open-meteo.com\ntmin=\ntmax=\nrange=\n")

    def test_parse_daily_min_max(self):
        body = SAMPLE[:-1] + (',"daily_units":{"time":"iso8601","temperature_2m_max":"°C","temperature_2m_min":"°C"},'
                              '"daily":{"time":["2026-12-03"],"temperature_2m_max":[21.6],"temperature_2m_min":[-0.4]}}')
        out = wx("parse", self.file("d.json", body), "Kyiv")
        self.assertIn("tmin=0\ntmax=22\nrange=0 / 22\n", out)
        cold = body.replace("[21.6]", "[-2.5]").replace("[-0.4]", "[-7.5]")
        self.assertIn("tmin=-8\ntmax=-3\nrange=-8 / -3\n", wx("parse", self.file("c.json", cold), "Kyiv"))

    def test_parse_five_day_forecast(self):
        daily = ('"daily":{"time":["2026-12-03","2026-12-04","2026-12-05","2026-12-06","2026-12-07","2026-12-08"],'
                 '"weather_code":[3,71,0,95,61,null],"temperature_2m_max":[1.2,-2.5,4.4,10.6,7,3],'
                 '"temperature_2m_min":[-3,-7.5,-1.2,2.4,0.4,-1]}')
        out = wx("parse", self.file("f.json", SAMPLE[:-1] + "," + daily + "}"), "Kyiv")
        self.assertIn("range=-3 / 1\n", out)
        self.assertIn("day1=Fri 4   -8 / -3   Light snow\nday2=Sat 5   -1 / 4   Clear sky\n"
                      "day3=Sun 6   2 / 11   Thunderstorm\nday4=Mon 7   0 / 7   Light rain\n"
                      "day5=Tue 8   -1 / 3   Unknown\n", out)
        short = daily.replace(',"2026-12-08"]', ']').replace(",null]", "]").replace(",3]", "]").replace(",-1]", "]")
        out = wx("parse", self.file("g.json", SAMPLE[:-1] + "," + short + "}"), "Kyiv")
        self.assertIn("day4=", out)
        self.assertNotIn("day5=", out)

    def test_condition_text_ids_match_text_db(self):
        sys.path.insert(0, os.path.join(APP, "res"))
        import make_db
        codes = [0, 1, 2, 3, 45, 51, 56, 61, 63, 65, 66, 71, 73, 75, 77, 80, 85, 95, 96, -1]
        names = [wx("wmo", code).split("|")[0] for code in codes]
        self.assertEqual(names, [english for english, _ in make_db.CONDITIONS])
        for i, name in enumerate(names):
            self.assertEqual(wx("condid", name).strip(), str(make_db.TEXT_COND_BASE + i))
            self.assertEqual(make_db.texts_for("en-UK")[make_db.TEXT_COND_BASE + i], name)
        for names_of_language in zip(*make_db.CONDITIONS):
            self.assertLessEqual(max(map(len, names_of_language)), make_db.COND_MAX_CHARS)
        self.assertEqual(wx("condid", "Waiting for weather data").strip(), "0")
        self.assertEqual(make_db.texts_for("ru")[make_db.TEXT_COND_BASE + 3], "Пасмурно")
        self.assertEqual(make_db.texts_for("fr-CA")[make_db.TEXT_PAD_ENTRY], "Météo")

    def test_abbreviate_long_names(self):
        self.assertEqual(wx("abbr", "Ivano-Frankivsk", 9).strip(), "Ivano-Fr.")
        self.assertEqual(wx("abbr", "Ivano-Frankivsk", 7).strip(), "Ivano.")
        self.assertEqual(wx("abbr", "Kyiv", 9).strip(), "Kyiv")
        self.assertEqual(wx("abbr", "Kyiv", 4).strip(), "Kyiv")
        self.assertEqual(wx("abbr", "K\u00f6nigsberg", 4).strip(), "K\u00f6n.")
        self.assertEqual(wx("abbr", "Ivano-Frankivsk", 0).strip(), "Ivano-Frankivsk")

    def test_default_tile_lines_fit_their_widgets(self):
        """The built-in pad_cells templates with the longest values a record can hold stay inside the measured line
        room of the stock widgets (sdk/nbte/pad.py): the widgets clip without an ellipsis."""
        sys.path.insert(0, os.path.join(APP, "res"))
        import make_db
        with open(os.path.join(APP, "src", "weather_app.cpp"), encoding="utf-8") as source:
            code = source.read()
        with open(os.path.join(APP, "res", "Weather.xml"), encoding="utf-8") as source:
            views = ElementTree.parse(source)
        worst = self.file("worst.txt", "temp=-25.4 \u00b0C\nplace=Llanfairpwllgwyngyll\nrange=-25 / -19\n"
                                       "t=-25\nunit=\u00b0C\ntile_temp=-25 / -19 \u00b0C\n")
        longest_condition = max((text for lang in make_db.LANGS
                                 for text_id, text in make_db.texts_for(lang).items()
                                 if text_id >= make_db.TEXT_COND_BASE), key=len)
        for constant, model in (("kDefaultPadCells", "96"), ("kPicturePadCells", "99")):
            template = re.search(r'%s = "([^"]*)"' % constant, code).group(1)
            columns = [column.get("key") for column in views.find(".//raListModel[@id='%s']" % model).iter("column")]
            widget = views.find(".//pad[@model='%s']" % model).get("widgetName")
            cells = []
            for cell in template.split("|"):
                if cell.startswith("@"):
                    cells.append(None)
                elif cell == "{cond}":
                    cells.append(longest_condition)
                else:
                    cells.append(wx("expand", worst, cell).rstrip("\n"))
            self.assertEqual(pad.overlong(widget, columns, cells), [], constant)

    def test_pad_text_is_latin1(self):
        self.assertEqual(wx("latin1", "-4 / 0 \u00b0C").strip(), "-4 / 0 \u00b0C".encode("latin-1").hex())
        self.assertEqual(wx("latin1", "M\u00fcnchen").strip(), "M\u00fcnchen".encode("latin-1").hex())
        self.assertEqual(wx("latin1", "\u041a\u0438\u0457\u0432").strip(), b"????".hex())

    def test_icon_index_matches_icon_set(self):
        sys.path.insert(0, os.path.join(HERE, "..", "res"))
        import icons
        for i, kind in enumerate(icons.KINDS):
            self.assertEqual(wx("iconidx", kind).strip(), str(i), kind)
        self.assertEqual(wx("iconidx", "nonsense").strip(), str(len(icons.KINDS) - 1))

    def test_whole_temperature(self):
        for temp, want in (("12.3 C", "12"), ("-1.6 C", "-2"), ("-0.4 C", "0"), ("0.5 C", "1"), ("-12.5 C", "-13"),
                           ("--", "--"), ("", "--")):
            self.assertEqual(wx("whole", temp).strip(), want, temp)

    def test_night_icons(self):
        clear = '{"current":{"temperature_2m":5,"weather_code":0,"is_day":0}}'
        self.assertIn("icon=moon\n", wx("parse", self.file("n.json", clear)))
        partly = clear.replace('"weather_code":0', '"weather_code":2')
        self.assertIn("icon=partly-night\n", wx("parse", self.file("p.json", partly)))
        self.assertIn("icon=cloud\n", wx("parse", self.file("o.json", clear.replace(":0,", ":3,", 1))))

    def test_parse_full_http_reply(self):
        reply = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n" + SAMPLE
        self.assertTrue(wx("parse", self.file("r.txt", reply)).startswith("temp=-5.5 C\n"))
        self.assertEqual(wx("parse", self.file("e.txt", "HTTP/1.1 429 Too Many\r\n\r\n{}")).strip(), "none")

    def test_parse_rejects_missing_fields(self):
        self.assertEqual(wx("parse", self.file("x.json", '{"current_units":{"temperature_2m":"C"}}')).strip(), "none")
        self.assertEqual(wx("parse", self.file("y.json", '{"current":{"temperature_2m":1.0}}')).strip(), "none")

    def test_optional_fields_missing(self):
        out = wx("parse", self.file("m.json", '{"current":{"temperature_2m":21,"weather_code":0}}'))
        self.assertIn("temp=21.0 C\ncond=Clear sky\ndetail=\nicon=sun\n", out)

    def test_wmo(self):
        self.assertEqual(wx("wmo", 0).strip(), "Clear sky|sun")
        self.assertEqual(wx("wmo", 2).strip(), "Partly cloudy|partly")
        self.assertEqual(wx("wmo", 63).strip(), "Rain|rain")
        self.assertEqual(wx("wmo", 81).strip(), "Rain showers|rain")
        self.assertEqual(wx("wmo", 75).strip(), "Heavy snow|snow")
        self.assertEqual(wx("wmo", 99).strip(), "Hailstorm|storm")
        self.assertEqual(wx("wmo", 42).strip(), "Unknown|unknown")

    def test_temp_format(self):
        self.assertEqual(wx("temp", -5).strip(), "-0.5 C")
        self.assertEqual(wx("temp", 123).strip(), "12.3 C")
        self.assertEqual(wx("temp", 0).strip(), "0.0 C")

    def test_kv(self):
        p = self.file("c.txt", "temp=1.0 C\ncond=Fog\nplace=\n")
        self.assertEqual(wx("kv", p, "cond").strip(), "Fog")
        self.assertEqual(wx("kv", p, "place").strip(), "")
        self.assertEqual(wx("kv", p, "tem").strip(), "none")

    def test_expand(self):
        p = self.file("c.txt", "temp=1.0 C\ncond=Fog\nplace=\n")
        self.assertEqual(wx("expand", p, "{temp} {cond}").strip(), "1.0 C Fog")
        self.assertEqual(wx("expand", p, "{place}|{nokey}|x").strip(), "||x")
        self.assertEqual(wx("expand", p, "{ open {").strip(), "{ open {")


def nmea(body):
    x = 0
    for ch in body:
        x ^= ord(ch)
    return "$%s*%02X" % (body, x)


RMC = nmea("GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W")      # 48.1173 N, 11.5167 E
GGA_NOFIX = nmea("GPGGA,123519,5027.000,N,03031.000,E,0,08,0.9,545.4,M,46.9,M,,")


class LocationTest(Tmp):
    def test_e4_to_e2_rounding_via_latlon(self):
        self.assertEqual(wx("pos", self.file("a.txt", "50.4550, -30.5249\n")).strip(), "5046 -3052")
        self.assertEqual(wx("pos", self.file("b.txt", "-0.0049,0.0050")).strip(), "0 1")

    def test_nmea_last_valid_line_wins(self):
        text = "50.45,30.52\n" + RMC + "\r\n" + GGA_NOFIX + "\ngarbage\n"
        self.assertEqual(wx("pos", self.file("n.txt", text)).strip(), "4812 1152")

    def test_rejects_no_fix_bad_checksum_out_of_range(self):
        bad = RMC[:-2] + ("00" if RMC[-2:] != "00" else "01")
        self.assertEqual(wx("pos", self.file("x.txt", GGA_NOFIX + "\n" + bad + "\n91.0,10\n\n")).strip(), "none")
        self.assertEqual(wx("pos", self.file("e.txt", "")).strip(), "none")

    def test_ipgeo(self):
        ok = '{"status":"success","city":"Lviv","lat":49.8419,"lon":24.0315}'
        self.assertEqual(wx("ipgeo", self.file("i.json", ok)).strip(), "4984 2403|Lviv")
        self.assertEqual(wx("ipgeo", self.file("f.json", '{"status":"fail","message":"private range"}')).strip(), "none")


class FakeMeteo(BaseHTTPRequestHandler):
    paths = []
    agents = []
    body = SAMPLE

    geo = '{"status":"success","city":"Lviv","lat":49.8419,"lon":24.0315}'

    def do_GET(self):
        FakeMeteo.paths.append(self.path)
        FakeMeteo.agents.append(self.headers.get("User-Agent", ""))
        data = (FakeMeteo.geo if self.path.startswith("/json") else FakeMeteo.body).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *a):
        pass


class DaemonTest(Tmp):
    def setUp(self):
        super().setUp()
        FakeMeteo.paths.clear()
        FakeMeteo.agents.clear()
        self.srv = ThreadingHTTPServer(("127.0.0.1", 0), FakeMeteo)
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        self.env = dict(os.environ, NBTE_CAPS=os.path.join(self.tmp, "caps"))
        self.netlink(online=True)

    def netlink(self, online, **loc):
        """stand in for NetLink: publish capability internet (stack default = loopback reaches the fake server)"""
        old = os.environ.get("NBTE_CAPS")
        os.environ["NBTE_CAPS"] = self.env["NBTE_CAPS"]
        try:
            bus.provide("internet", dict({"online": online, "stack": "default"}, **loc))
        finally:
            if old is None:
                del os.environ["NBTE_CAPS"]
            else:
                os.environ["NBTE_CAPS"] = old

    def tearDown(self):
        self.srv.shutdown()
        self.srv.server_close()
        super().tearDown()

    def run_once(self, conf):
        state = os.path.join(self.tmp, "state")
        c = self.file("weather.conf", conf + "host=127.0.0.1\nport=%d\n" % self.srv.server_address[1])
        r = subprocess.run([DAEMON, "once", "--conf", c, "--state", state], capture_output=True, text=True, timeout=30,
                           env=self.env)
        cur = os.path.join(state, "current.txt")
        text = ""
        if os.path.exists(cur):
            with open(cur, encoding="utf-8") as f:
                text = f.read()
        return r.returncode, text

    def test_once_writes_current_with_rounded_coordinates(self):
        rc, text = self.run_once("lat=50.4512\nlon=30.5234\nplace=Test City\n")
        self.assertEqual(rc, 0)
        self.assertIn("temp=-5.5 C\ncond=Overcast\n", text)
        self.assertIn("place=Test City\n", text)
        self.assertEqual(len(FakeMeteo.paths), 1)
        self.assertIn("latitude=50.45&longitude=30.52&", FakeMeteo.paths[0])
        self.assertTrue(FakeMeteo.agents[0].startswith("nbtevo-weather/"))   # generic UA, nothing personal

    def test_gps_file_wins_over_fixed(self):
        gps = self.file("position.txt", "garbage\n" + RMC + "\n")
        rc, text = self.run_once("lat=50.45\nlon=30.52\nplace=Kyiv\ngps_file=%s\n" % gps)
        self.assertEqual(rc, 0)
        self.assertIn("latitude=48.12&longitude=11.52&", FakeMeteo.paths[-1])
        self.assertIn("place=\n", text)                   # Kyiv is far away: no name rather than a wrong one

    def car_gps(self, age=0, fix=1, city=""):
        line = "v=1 seq=3 t=%d fix=%d" % (int(time.time()) - age, fix)
        if fix:
            line += " lat=50.461234 lon=30.514999 alt=170 hdg=90 spd=40 q=1"
        if city:
            line += " city=" + city
        return self.file("gps", line + "\n")        # what the SDK publisher (nbte_gps_cds.hpp) keeps in RAM

    def test_car_gps_from_the_sdk_is_first(self):
        gps = self.car_gps()
        rc, text = self.run_once("lat=50.45\nlon=30.52\nplace=Kyiv\ncar_gps=%s\n" % gps)
        self.assertEqual(rc, 0)
        self.assertIn("latitude=50.46&longitude=30.51&", FakeMeteo.paths[-1])    # rounded to 0.01 deg here
        self.assertIn("place=Kyiv\n", text)               # the configured place is near: its name is kept
        rc, _ = self.run_once("lat=50.45\nlon=30.52\ncar_gps=\n")   # empty car_gps= turns it off
        self.assertIn("latitude=50.45&longitude=30.52&", FakeMeteo.paths[-1])

    def test_city_from_the_car_map_names_the_tile(self):
        # far from every other known place (no IP, no NetLink): only the map's city can name it
        rc, text = self.run_once("geo_host=\ncar_gps=%s\n" % self.car_gps(city="Bila Tserkva"))
        self.assertEqual(rc, 0)
        self.assertIn("place=Bila Tserkva\n", text)
        rc, text = self.run_once("geo_host=\ngps_place=Home\ncar_gps=%s\n" % self.car_gps(city="Bila Tserkva"))
        self.assertIn("place=Home\n", text)                # an explicit gps_place= still wins

    def test_stale_or_no_fix_car_gps_is_skipped(self):
        for gps in (self.car_gps(age=2000), self.car_gps(fix=0)):
            rc, _ = self.run_once("lat=50.45\nlon=30.52\ncar_gps=%s\n" % gps)
            self.assertEqual(rc, 0)
            self.assertIn("latitude=50.45&longitude=30.52&", FakeMeteo.paths[-1])
        rc, _ = self.run_once("lat=50.45\nlon=30.52\ncar_gps=%s\ncar_gps_age=3000\n" % self.car_gps(age=2000))
        self.assertIn("latitude=50.46&", FakeMeteo.paths[-1])

    def test_unusable_gps_falls_back_to_fixed(self):
        gps = self.file("position.txt", GGA_NOFIX + "\n")
        rc, text = self.run_once("lat=50.45\nlon=30.52\nplace=Kyiv\ngps_place=Car\ngps_file=%s\n" % gps)
        self.assertEqual(rc, 0)
        self.assertIn("latitude=50.45&longitude=30.52&", FakeMeteo.paths[-1])
        self.assertIn("place=Kyiv\n", text)
        rc, _ = self.run_once("lat=50.45\nlon=30.52\ngps_file=%s\n" % os.path.join(self.tmp, "missing.txt"))
        self.assertEqual(rc, 0)
        self.assertIn("latitude=50.45&", FakeMeteo.paths[-1])

    def test_ip_geolocation_only_without_fixed(self):
        port = self.srv.server_address[1]
        rc, text = self.run_once("geo_host=127.0.0.1\ngeo_port=%d\n" % port)
        self.assertEqual(rc, 0)
        self.assertTrue(FakeMeteo.paths[0].startswith("/json"))
        self.assertIn("latitude=49.84&longitude=24.03&", FakeMeteo.paths[-1])
        self.assertIn("place=Lviv\n", text)
        FakeMeteo.paths.clear()
        self.run_once("lat=1\nlon=2\ngeo_host=127.0.0.1\ngeo_port=%d\n" % port)
        self.assertFalse(any(p.startswith("/json") for p in FakeMeteo.paths))   # fixed position: no IP lookup

    def test_netlink_position_before_ip_after_fixed(self):
        self.netlink(True, lat_e4=394699, lon_e4=-3763, place="Valencia, Spain", loc_src="IP")
        port = self.srv.server_address[1]
        rc, text = self.run_once("geo_host=127.0.0.1\ngeo_port=%d\n" % port)
        self.assertEqual(rc, 0)
        self.assertFalse(any(p.startswith("/json") for p in FakeMeteo.paths))   # NetLink knew: no own IP lookup
        self.assertIn("latitude=39.46&longitude=-0.37&", FakeMeteo.paths[-1])
        self.assertIn("place=Valencia\n", text)
        rc, text = self.run_once("lat=50.45\nlon=30.52\nplace=Kyiv\n")             # a fixed place set by hand wins
        self.assertIn("latitude=50.45&longitude=30.52&", FakeMeteo.paths[-1])

    def test_shipped_conf_has_no_fixed_city(self):
        with open(os.path.join(HERE, "..", "res", "weather.conf")) as f:
            conf = f.read()
        self.assertNotRegex(conf, r"(?m)^lat=")
        self.assertRegex(conf, r"(?m)^geo_host=")

    def test_bad_reply_writes_placeholder(self):
        FakeMeteo.body = '{"error":true,"reason":"nope"}'
        try:
            rc, text = self.run_once("lat=1\nlon=2\n")
        finally:
            FakeMeteo.body = SAMPLE
        self.assertEqual(rc, 1)
        self.assertIn("temp=--\ncond=No weather data\n", text)

    def test_without_netlink_no_request_and_no_internet_on_screen(self):
        shutil.rmtree(self.env["NBTE_CAPS"])                                   # NetLink not installed
        rc, text = self.run_once("lat=1\nlon=2\n")
        self.assertEqual(rc, 1)
        self.assertEqual(FakeMeteo.paths, [])                                   # Weather does not go online on its own
        self.assertIn("detail=No internet (NetLink)\n", text)
        self.netlink(online=False)                                              # NetLink alive, but offline
        rc, _ = self.run_once("lat=1\nlon=2\n")
        self.assertEqual((rc, FakeMeteo.paths), (1, []))


if __name__ == "__main__":
    unittest.main()

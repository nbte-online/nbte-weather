/* wx_core.h - portable weather core for the Weather pad (no I/O): Open-Meteo request path, reply parsing, WMO code
 * text / icon class, and the key=value "current.txt" that weatherd writes and the HMI plugin reads.
 * Builds freestanding for QNX (qnxmini.h) and with libc on the host (unit tests). Fixed point everywhere: no float
 * printf on the car (soft-float, libc printf %f is not worth the risk). */
#ifndef WX_CORE_H
#define WX_CORE_H

#include "qnxmini.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WX_DAYS 5          /* forecast days after today (the app's "5-day forecast" screen) */
typedef struct {
    char date[11];         /* "2026-12-04" */
    int code;              /* WMO weather code, -1 unknown */
    long tmin_e1, tmax_e1; /* 0.1 C */
} WxDay;

typedef struct {
    long temp_e1;          /* 0.1 C */
    int code;              /* WMO weather code, -1 unknown */
    long wind_e1;          /* 0.1 km/h, -1 unknown */
    int humidity;          /* %, -1 unknown */
    int is_day;            /* 1 day, 0 night, -1 unknown */
    char time[20];         /* "2026-12-03T14:15" local time of the observation, "" unknown */
    int has_daily;         /* 1 when tmin_e1 / tmax_e1 are set (today's "daily" forecast) */
    long tmin_e1, tmax_e1; /* 0.1 C, today's min / max */
    int days;              /* forecast days after today in day[] (0..WX_DAYS) */
    WxDay day[WX_DAYS];
} WxNow;

/* "/v1/forecast?latitude=50.45&longitude=30.52&current=..." - coordinates in 1e-2 degrees (the only precision that
 * leaves the car). Returns the length, or -1 when it does not fit. */
int wx_request_path(char *out, size_t cap, long lat_e2, long lon_e2);

/* Split an HTTP/1.x reply: -> status code (0 when not HTTP), *body points into resp. */
int wx_http_body(const char *resp, const char **body);

/* Parse an Open-Meteo forecast reply body: the "current" object ("current_units" is skipped) and, when present, the
 * "daily" arrays (index 0 = today's min / max, 1..WX_DAYS = the forecast days).
 * -> 1 when temperature and weather code were found. */
int wx_parse_open_meteo(const char *body, WxNow *now);

const char *wx_wmo_text(int code);          /* "Overcast" */
/* TextDB id of a condition name returned by wx_wmo_text (the HMI then shows it in its own language), 0 when cond is
 * some other text. Ids are WX_TEXT_COND_BASE + n, filled by res/make_db.py. */
#define WX_TEXT_COND_BASE 10
int wx_cond_text_id(const char *cond);
const char *wx_wmo_icon(int code);          /* icon class: sun, partly, cloud, fog, drizzle, rain, snow, storm, unknown */
const char *wx_icon(int code, int is_day);
/* index of an icon name in res/icons.py KINDS (ImageDB id = WX_ICON_BASE + index); unknown names -> "unknown" */
#define WX_ICON_BASE 56010
#define WX_TITLE_ICON_BASE 56030  /* small icon for the tile title row (res/make_db.py TITLE_ICON_BASE) */
int wx_icon_index(const char *name);
/* in place: UTF-8 -> Latin-1 (code points above U+00FF become '?'); the pad widget reads char strings as Latin-1 */
void wx_utf8_to_latin1(char *s);  /* wx_wmo_icon with night variants: sun -> moon, partly -> partly-night */

/* "2026-12-04" -> 0 Sunday .. 6 Saturday, -1 when it is not a date */
int wx_weekday(const char *date);
/* "Fri 4   -3 / 2   Light snow": one forecast day as a line of the app's forecast screen */
void wx_fmt_day(char *out, size_t cap, const WxDay *d);

/* "12.3 C" / "-0.5 C" */
void wx_fmt_temp(char *out, size_t cap, long temp_e1);
/* "12.3 C" -> "12", "-1.6 C" -> "-2", "-0.4 C" -> "0", no number -> "--": the temperature as a whole number */
void wx_whole_temp(char *out, size_t cap, const char *temp);

/* current.txt - one key=value per line (the plugin <-> feeder contract):
 *   temp=12.3 C            line1 of the pad (big text)
 *   cond=Overcast          line2
 *   detail=Wind 5.4 km/h, 81%
 *   icon=cloud
 *   place=Kyiv             free text from the config, may be empty
 *   updated=14:15          local HH:MM of the observation
 *   source=open-meteo.com
 *   tmin=-1                today's min / max, whole degrees (empty without "daily")
 *   tmax=4
 *   range=-1 / 4           "min / max" as on the stock ConnectedDrive weather tile
 *   day1=Fri 4   -3 / 2   Light snow   one line per forecast day (day1..dayN, only the days the reply had)
 * -> length, or -1 when it does not fit. */
int wx_format_current(char *out, size_t cap, const WxNow *now, const char *place);

/* The CDS value of navigation.GPSPosition ({"GPSPosition":{"latitude":50.4501,"longitude":30.5234}}) -> 1 and the
 * position in 1e-2 deg (rounded half away from zero), 0 when it is missing, out of range or 0/0 (no fix yet).
 * The plugin writes only this rounded position: nothing finer leaves the HMI process. */
int wx_gps_json(const char *text, long *lat_e2, long *lon_e2);

/* Look up key in a current.txt text: copies the value (without the newline) -> 1 found, 0 missing. */
int wx_kv_get(const char *text, const char *key, char *out, size_t cap);

/* In place: a UTF-8 text longer than max_chars characters is cut to at most max_chars and ends with a full stop
 * ("Ivano-Frankivsk", 9 -> "Ivano-Fr."); max_chars 0 leaves it alone. */
void wx_abbreviate(char *s, size_t max_chars);

/* "{key:N}" expands like "{key}" and abbreviates the value to N characters. */
/* Expand "{key}" placeholders in tmpl with values from a current.txt text (missing keys -> ""); other text is copied.
 * Used for the pad table cells, whose layout is set in weather.conf (pad_cells=). -> length (truncated to cap). */
size_t wx_expand(const char *tmpl, const char *text, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
#endif

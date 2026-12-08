/* wx_loc.h - pure location helpers for weatherd (no I/O): the car position from a text file (NMEA or "lat,lon") and
 * the IP-geolocation reply. Coordinates leave as 1e-2 degrees (city level, the only precision sent to Open-Meteo).
 * Reuses NetLink's nl_core.c parsers read-only (nl_nmea_parse, nl_latlon_parse, nl_json_*); linked into weatherd and
 * the host tests only, not into the HMI plugin. See docs/hu-gps-position.md for why the HU has no passive GPS file. */
#ifndef WX_LOC_H
#define WX_LOC_H

#include "qnxmini.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 1e-4 deg -> 1e-2 deg, rounded half away from zero */
long wx_e4_to_e2(long v_e4);

/* Position text: one fix per line, "$GPRMC/$GPGGA..." (valid fix, checksum checked when present) or "50.4501, 30.5234".
 * The LAST valid line wins (append-style logs). -> 1 found (lat/lon in 1e-2 deg), 0 none. */
int wx_position_parse(const char *text, long *lat_e2, long *lon_e2);

/* ip-api.com /json reply: status "success" + lat/lon -> 1e-2 deg; city (may be "") copied to city. -> 1 ok, 0 not. */
int wx_ipgeo_parse(const char *body, long *lat_e2, long *lon_e2, char *city, int cap);

#ifdef __cplusplus
}
#endif
#endif

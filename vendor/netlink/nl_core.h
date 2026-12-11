/* nl_core.h - NetLink logic without sockets or files, so the host tests run it as-is:
 * DNS packets, a tiny JSON reader, HTTP response parsing, NMEA, weather-code text and the screen text.
 * No floating point anywhere (the QNX build is soft-float without libgcc): numbers are fixed point longs,
 * e.g. temperature in tenths of a degree, coordinates in 1e-4 degrees. */
#ifndef NL_CORE_H
#define NL_CORE_H

#include "qnxmini.h"

/* ---- DNS (RFC 1035, A record over UDP) ---------------------------------------------------------------------- */
int nl_dns_build(uint8_t *buf, int cap, uint16_t id, const char *name);       /* -> length, -1 if it does not fit */
/* -> 1 and *addr_be on an A answer, 0 when the answer has no A record, -1 malformed / wrong id, -2 - rcode error */
int nl_dns_parse_a(const uint8_t *buf, int n, uint16_t id, uint32_t *addr_be);

/* ---- JSON: look up "a.b.c" in an object (no arrays in the path) ---------------------------------------------- */
const char *nl_json_find(const char *json, const char *path);                 /* -> start of the value or 0 */
int nl_json_fixed(const char *json, const char *path, int decimals, long *out);/* number * 10^decimals, rounded */
int nl_json_str(const char *json, const char *path, char *out, int cap);      /* string value, escapes decoded */

/* ---- HTTP/1.x response (dechunks in place) ------------------------------------------------------------------ */
typedef struct {
    int status;                 /* 200, ... ; 0 if the status line is bad */
    char *body;                 /* NUL-terminated, inside the caller's buffer */
    int body_len;
    char date_hhmm[6];          /* from the Date: header (GMT), "" if none */
} NlHttp;
int nl_http_parse(char *resp, int n, NlHttp *out);                             /* resp needs n+1 bytes; -> 1 ok */
int nl_http_header(const char *resp, const char *name, char *out, int cap);    /* first header value, -> 1 found */

/* ---- misc --------------------------------------------------------------------------------------------------- */
const char *nl_wmo_text(int code);                                             /* WMO weather code -> "Overcast" */
int nl_nmea_parse(const char *line, long *lat_e4, long *lon_e4);               /* $xxRMC (A) / $xxGGA (fix>0) */
int nl_latlon_parse(const char *text, long *lat_e4, long *lon_e4);             /* "50.4501, 30.5234" */
int nl_ipv4_parse(const char *s, uint32_t *addr_be, unsigned *port);          /* "1.2.3.4" or "1.2.3.4:53" */
void nl_fmt_fixed(char *out, int cap, long v, int decimals);                   /* -54,1 -> "-5.4" */
void nl_local_hhmm(const char *gmt_hhmm, long utc_offset_s, char out[6]);      /* "02:48" + 7200 -> "04:48" */
/* wttr.in "?format=%t|%C|%h" -> "-4°C|Overcast |93%" */
int nl_wttr_parse(const char *text, long *temp_e1, char *cond, int cap, int *humidity);

/* ---- screen ------------------------------------------------------------------------------------------------- */
#define NL_SCREEN_LINES 11
#define NL_SCREEN_COLUMNS 33        /* measured in the emulator: a stock label row shows 33 characters */
typedef struct {
    int phase;                  /* 0 never checked, 1 checking, 2 checked */
    int online;
    char fail[72];              /* why not online */
    char stack[24];             /* "default" or "/idrive" */
    char local_ip[16];
    char public_ip[40];
    char dns[40];               /* "system resolver", "160.48.199.3 (udp)" */
    long dns_ms, tcp_ms;        /* -1 unknown */
    int have_loc;
    char loc_src[8];            /* "GPS", "IP", "manual" */
    char loc_name[64];
    long lat_e4, lon_e4;
    int have_wx;
    char wx_src[16];            /* "open-meteo", "wttr.in" */
    long temp_e1;
    char cond[40];
    long wind_e1;               /* -1 unknown */
    int humidity;               /* -1 unknown */
    char updated[6];            /* local HH:MM of the last weather fetch, "" unknown */
    long next_s;                /* seconds to the next check, -1 none */
    int gave_up;                /* that many checks failed in a row: no more until "Check now" (0 = still trying) */
    char wx_fail[48];
    int wifi_looked;            /* sources tried in the last lookup, 0 = not looked yet */
    char wifi_ssid[40];         /* the head unit's own AP (uap0), "" unknown */
    char wifi_pass[72];
    char wifi_src[128];         /* where it was found */
} NlState;
void nl_state_init(NlState *s);
int nl_screen(const NlState *s, char *out, int cap);                           /* NL_SCREEN_LINES lines, '\n' after each */
/* Wi-Fi AP name / passphrase from a config text or command output: "key=value", "key = value", "key: value",
 * <key>value</key>, "key": "value" lines; keys like ssid / uap_ssid, passphrase / wpa_passphrase / psk / password.
 * -> bit 1 ssid found, bit 2 passphrase found (first match wins; ssid 1..32 chars, passphrase 8..64). */
int nl_wifi_parse(const char *text, char *ssid, int scap, char *pass, int pcap);

#endif

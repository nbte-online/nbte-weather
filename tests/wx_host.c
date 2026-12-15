/* wx_host.c - command-line access to wx_core.c for the Python tests (host build only).
 *   path LAT_E2 LON_E2     -> request path or "error"
 *   parse FILE             -> current.txt text from an Open-Meteo body (or a full HTTP reply), "none" when unparsable
 *   wmo CODE               -> "text|icon"
 *   temp TEMP_E1           -> "12.3 C"
 *   kv FILE KEY            -> value or "none"
 *   expand FILE TEMPLATE   -> TEMPLATE with {key} placeholders filled from FILE
 *   pos FILE               -> "LAT_E2 LON_E2" from a position text (NMEA / lat,lon), "none"
 *   ipgeo FILE             -> "LAT_E2 LON_E2|city" from an ip-api.com body, "none"
 */
#include "wx_core.h"
#include "wx_loc.h"

static char *slurp(const char *path) {
    static char buf[65536];
    FILE *f = fopen(path, "rb");
    size_t n = 0;
    if (f) { n = fread(buf, 1, sizeof buf - 1, f); fclose(f); }
    buf[n] = 0;
    return buf;
}

int main(int argc, char **argv) {
    if (argc < 3) return 64;
    const char *c = argv[1];
    if (!strcmp(c, "path") && argc == 4) {
        char out[256];
        if (wx_request_path(out, sizeof out, strtol(argv[2], 0, 10), strtol(argv[3], 0, 10)) < 0) puts("error");
        else puts(out);
        return 0;
    }
    if (!strcmp(c, "gpsjson") && argc == 3) {
        long la, lo;
        if (wx_gps_json(argv[2], &la, &lo)) printf("%ld %ld\n", la, lo);
        else puts("none");
        return 0;
    }
    if (!strcmp(c, "parse")) {
        const char *text = slurp(argv[2]), *body = text;
        if (!strncmp(text, "HTTP/", 5) && wx_http_body(text, &body) != 200) { puts("none"); return 0; }
        WxNow now;
        char out[1024];
        if (!wx_parse_open_meteo(body, &now) || wx_format_current(out, sizeof out, &now, argc > 3 ? argv[3] : "") < 0) {
            puts("none");
            return 0;
        }
        fputs(out, stdout);
        return 0;
    }
    if (!strcmp(c, "wmo")) { int k = (int)strtol(argv[2], 0, 10); printf("%s|%s\n", wx_wmo_text(k), wx_wmo_icon(k)); return 0; }
    if (!strcmp(c, "abbr") && argc == 4) {
        char buf[256]; snprintf(buf, sizeof buf, "%s", argv[2]); wx_abbreviate(buf, (size_t)strtol(argv[3], 0, 10));
        puts(buf); return 0;
    }
    if (!strcmp(c, "condid") && argc == 3) { printf("%d\n", wx_cond_text_id(argv[2])); return 0; }
    if (!strcmp(c, "latin1") && argc == 3) {
        char buf[256]; snprintf(buf, sizeof buf, "%s", argv[2]); wx_utf8_to_latin1(buf);
        for (unsigned char *p = (unsigned char *)buf; *p; p++) printf("%02x", *p);
        puts(""); return 0;
    }
    if (!strcmp(c, "iconidx") && argc == 3) { printf("%d\n", wx_icon_index(argv[2])); return 0; }
    if (!strcmp(c, "whole") && argc == 3) {
        char out[16];
        wx_whole_temp(out, sizeof out, argv[2]);
        printf("%s\n", out);
        return 0;
    }
    if (!strcmp(c, "temp")) { char out[24]; wx_fmt_temp(out, sizeof out, strtol(argv[2], 0, 10)); puts(out); return 0; }
    if (!strcmp(c, "kv") && argc == 4) {
        char v[128];
        puts(wx_kv_get(slurp(argv[2]), argv[3], v, sizeof v) ? v : "none");
        return 0;
    }
    if (!strcmp(c, "expand") && argc == 4) {
        char out[256];
        wx_expand(argv[3], slurp(argv[2]), out, sizeof out);
        puts(out);
        return 0;
    }
    if (!strcmp(c, "pos")) {
        long a, b;
        if (wx_position_parse(slurp(argv[2]), &a, &b)) printf("%ld %ld\n", a, b); else puts("none");
        return 0;
    }
    if (!strcmp(c, "ipgeo")) {
        long a, b;
        char city[48];
        if (wx_ipgeo_parse(slurp(argv[2]), &a, &b, city, sizeof city)) printf("%ld %ld|%s\n", a, b, city); else puts("none");
        return 0;
    }
    return 64;
}

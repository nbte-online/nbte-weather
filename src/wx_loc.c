/* wx_loc.c - see wx_loc.h */
#include "wx_loc.h"
#include "../vendor/netlink/nl_core.h"   /* read-only reuse, not modified */

long wx_e4_to_e2(long v) { return v >= 0 ? (v + 50) / 100 : -((-v + 50) / 100); }

static int in_range(long lat_e2, long lon_e2) { return lat_e2 >= -9000 && lat_e2 <= 9000 && lon_e2 >= -18000 && lon_e2 <= 18000; }

int wx_position_parse(const char *text, long *lat_e2, long *lon_e2) {
    char line[128];
    int found = 0;
    for (const char *p = text; p && *p;) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        if (n < sizeof line) {
            memcpy(line, p, n);
            line[n] = 0;
            while (n && (line[n - 1] == '\r' || line[n - 1] == ' ' || line[n - 1] == '\t')) line[--n] = 0;
            char *s = line;
            while (*s == ' ' || *s == '\t') s++;
            long a, b;
            if ((nl_nmea_parse(s, &a, &b) || nl_latlon_parse(s, &a, &b)) && in_range(wx_e4_to_e2(a), wx_e4_to_e2(b))) {
                *lat_e2 = wx_e4_to_e2(a);
                *lon_e2 = wx_e4_to_e2(b);
                found = 1;                                  /* keep scanning: the last valid line wins */
            }
        }
        p = nl ? nl + 1 : 0;
    }
    return found;
}

int wx_ipgeo_parse(const char *body, long *lat_e2, long *lon_e2, char *city, int cap) {
    char st[16] = "";
    long a, b;
    if (!body || !nl_json_str(body, "status", st, sizeof st) || strcmp(st, "success")) return 0;
    if (!nl_json_fixed(body, "lat", 2, &a) || !nl_json_fixed(body, "lon", 2, &b) || !in_range(a, b)) return 0;
    *lat_e2 = a;
    *lon_e2 = b;
    if (city && cap > 0 && !nl_json_str(body, "city", city, cap)) city[0] = 0;
    return 1;
}

/* nl_core.c - see nl_core.h. Only the libc functions declared in qnxmini.h. */
#include "nl_core.h"

static int is_digit(int c) { return c >= '0' && c <= '9'; }
static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

/* ---- DNS ---------------------------------------------------------------------------------------------------- */
int nl_dns_build(uint8_t *buf, int cap, uint16_t id, const char *name) {
    int n = 12;
    if (cap < 12 + 2 + 4 || !name || !name[0]) return -1;
    memset(buf, 0, 12);
    buf[0] = (uint8_t)(id >> 8);
    buf[1] = (uint8_t)id;
    buf[2] = 0x01;                                   /* RD: recursion desired */
    buf[5] = 1;                                      /* QDCOUNT */
    const char *p = name;
    while (*p) {
        const char *dot = strchr(p, '.');
        int len = dot ? (int)(dot - p) : (int)strlen(p);
        if (len == 0 && !dot) break;                 /* trailing dot */
        if (len < 1 || len > 63 || n + 1 + len + 5 > cap) return -1;
        buf[n++] = (uint8_t)len;
        memcpy(buf + n, p, (size_t)len);
        n += len;
        p += len;
        if (*p == '.') p++;
    }
    if (n == 12 || n + 5 > cap) return -1;
    buf[n++] = 0;
    buf[n++] = 0; buf[n++] = 1;                      /* QTYPE A */
    buf[n++] = 0; buf[n++] = 1;                      /* QCLASS IN */
    return n;
}

static int dns_skip_name(const uint8_t *b, int n, int off) {    /* -> offset after the name, -1 bad */
    for (int guard = 0; guard < 128; guard++) {
        if (off >= n) return -1;
        uint8_t len = b[off];
        if (len == 0) return off + 1;
        if ((len & 0xC0) == 0xC0) return off + 2 <= n ? off + 2 : -1;   /* compression pointer ends the name */
        if (len & 0xC0) return -1;
        off += 1 + len;
    }
    return -1;
}

int nl_dns_parse_a(const uint8_t *b, int n, uint16_t id, uint32_t *addr_be) {
    if (n < 12) return -1;
    if (((b[0] << 8) | b[1]) != id || !(b[2] & 0x80)) return -1;
    if (b[3] & 0x0F) return -2;
    int qd = (b[4] << 8) | b[5], an = (b[6] << 8) | b[7];
    int off = 12;
    for (int i = 0; i < qd; i++) {
        off = dns_skip_name(b, n, off);
        if (off < 0 || off + 4 > n) return -1;
        off += 4;
    }
    for (int i = 0; i < an; i++) {
        off = dns_skip_name(b, n, off);
        if (off < 0 || off + 10 > n) return -1;
        int type = (b[off] << 8) | b[off + 1], cls = (b[off + 2] << 8) | b[off + 3];
        int rdlen = (b[off + 8] << 8) | b[off + 9];
        off += 10;
        if (off + rdlen > n) return -1;
        if (type == 1 && cls == 1 && rdlen == 4) {
            memcpy(addr_be, b + off, 4);
            return 1;
        }
        off += rdlen;                                 /* CNAME etc.: the A record follows */
    }
    return 0;
}

/* ---- JSON --------------------------------------------------------------------------------------------------- */
static const char *ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

static const char *skip_string(const char *p) {      /* p at '"' -> after the closing quote, 0 if unterminated */
    for (p++; *p; p++) {
        if (*p == '\\') { if (!*++p) return 0; }
        else if (*p == '"') return p + 1;
    }
    return 0;
}

static const char *skip_value(const char *p, int depth) {
    p = ws(p);
    if (depth > 32) return 0;
    if (*p == '"') return skip_string(p);
    if (*p == '{' || *p == '[') {
        char close = *p == '{' ? '}' : ']';
        p = ws(p + 1);
        if (*p == close) return p + 1;
        for (;;) {
            if (close == '}') {
                if (*p != '"' || !(p = skip_string(p))) return 0;
                p = ws(p);
                if (*p++ != ':') return 0;
            }
            if (!(p = skip_value(p, depth + 1))) return 0;
            p = ws(p);
            if (*p == ',') { p = ws(p + 1); continue; }
            if (*p == close) return p + 1;
            return 0;
        }
    }
    const char *s = p;                                /* number / true / false / null */
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') p++;
    return p > s ? p : 0;
}

static const char *obj_member(const char *p, const char *key, int keylen) {   /* p at '{' */
    p = ws(p);
    if (*p != '{') return 0;
    p = ws(p + 1);
    if (*p == '}') return 0;
    for (;;) {
        if (*p != '"') return 0;
        const char *k = p + 1, *end = skip_string(p);
        if (!end) return 0;
        int match = (int)(end - 1 - k) == keylen && !memcmp(k, key, (size_t)keylen);
        p = ws(end);
        if (*p++ != ':') return 0;
        p = ws(p);
        if (match) return p;
        if (!(p = skip_value(p, 0))) return 0;
        p = ws(p);
        if (*p != ',') return 0;
        p = ws(p + 1);
    }
}

const char *nl_json_find(const char *json, const char *path) {
    const char *p = json;
    if (!p || !path) return 0;
    while (*path) {
        const char *dot = strchr(path, '.');
        int len = dot ? (int)(dot - path) : (int)strlen(path);
        if (!(p = obj_member(p, path, len))) return 0;
        path += len;
        if (*path == '.') path++;
    }
    return ws(p);
}

int nl_json_fixed(const char *json, const char *path, int decimals, long *out) {
    const char *p = nl_json_find(json, path);
    if (!p) return 0;
    if (*p == '"') p++;                               /* some APIs quote numbers ("temp_C": "9") */
    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    if (!is_digit(*p)) return 0;
    long v = 0;
    while (is_digit(*p)) { v = v * 10 + (*p - '0'); p++; }
    int d = 0, round = 0;
    if (*p == '.') {
        p++;
        while (is_digit(*p)) {
            if (d < decimals) { v = v * 10 + (*p - '0'); d++; }
            else if (d == decimals) { round = *p >= '5'; d++; }
            p++;
        }
    }
    for (; d < decimals; d++) v *= 10;
    v += round;
    *out = neg ? -v : v;
    return 1;
}

static int put_utf8(char *out, int i, int cap, unsigned cp) {
    if (cp < 0x80) { if (i + 1 < cap) out[i++] = (char)cp; }
    else if (cp < 0x800) {
        if (i + 2 < cap) { out[i++] = (char)(0xC0 | (cp >> 6)); out[i++] = (char)(0x80 | (cp & 0x3F)); }
    } else if (i + 3 < cap) {
        out[i++] = (char)(0xE0 | (cp >> 12));
        out[i++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[i++] = (char)(0x80 | (cp & 0x3F));
    }
    return i;
}

int nl_json_str(const char *json, const char *path, char *out, int cap) {
    const char *p = nl_json_find(json, path);
    if (!p || *p != '"' || cap < 1) return 0;
    int i = 0;
    for (p++; *p && *p != '"'; p++) {
        char c = *p;
        if (c == '\\') {
            c = *++p;
            if (!c) break;
            if (c == 'u') {
                unsigned cp = 0;
                int k;
                for (k = 1; k <= 4; k++) {
                    char h = p[k];
                    cp <<= 4;
                    if (is_digit(h)) cp |= (unsigned)(h - '0');
                    else if (lower(h) >= 'a' && lower(h) <= 'f') cp |= (unsigned)(lower(h) - 'a' + 10);
                    else break;
                }
                if (k <= 4) break;
                p += 4;
                i = put_utf8(out, i, cap, cp >= 0xD800 && cp <= 0xDFFF ? '?' : cp);
                continue;
            }
            c = c == 'n' ? ' ' : c == 't' ? ' ' : c == 'r' ? ' ' : c == 'b' || c == 'f' ? ' ' : c;
        }
        if (i + 1 < cap) out[i++] = c;
    }
    out[i] = 0;
    return *p == '"';                                /* unterminated or bad escape -> not a value */
}

/* ---- HTTP --------------------------------------------------------------------------------------------------- */
int nl_http_header(const char *resp, const char *name, char *out, int cap) {
    const char *end = strstr(resp, "\r\n\r\n");
    int nl = (int)strlen(name);
    const char *p = strstr(resp, "\r\n");
    while (p && (!end || p < end)) {
        p += 2;
        int k = 0;
        while (k < nl && p[k] && lower(p[k]) == lower(name[k])) k++;
        if (k == nl && p[k] == ':') {
            const char *v = ws(p + k + 1);
            int i = 0;
            while (v[i] && v[i] != '\r' && v[i] != '\n' && i + 1 < cap) { out[i] = v[i]; i++; }
            out[i] = 0;
            return 1;
        }
        p = strstr(p, "\r\n");
    }
    return 0;
}

static long hexval(const char *p, const char **end) {
    long v = 0;
    int any = 0;
    for (;; p++) {
        int c = lower(*p);
        if (is_digit(c)) v = v * 16 + (c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16 + (c - 'a' + 10);
        else break;
        any = 1;
        if (v > 0x1000000) return -1;
    }
    *end = p;
    return any ? v : -1;
}

int nl_http_parse(char *resp, int n, NlHttp *out) {
    char val[64];
    memset(out, 0, sizeof *out);
    resp[n] = 0;
    if (strncmp(resp, "HTTP/1.", 7) || n < 12 || resp[8] != ' ') return 0;
    out->status = (int)strtol(resp + 9, 0, 10);
    char *hdr_end = strstr(resp, "\r\n\r\n");
    if (!hdr_end) { out->body = resp + n; return 0; }
    if (nl_http_header(resp, "Date", val, sizeof val)) {
        for (int i = 0; val[i] && val[i + 4]; i++)
            if (is_digit(val[i]) && is_digit(val[i + 1]) && val[i + 2] == ':' && is_digit(val[i + 3]) && is_digit(val[i + 4])) {
                memcpy(out->date_hhmm, val + i, 5);
                out->date_hhmm[5] = 0;
                break;
            }
    }
    char *body = hdr_end + 4;
    int len = n - (int)(body - resp);
    if (nl_http_header(resp, "Transfer-Encoding", val, sizeof val) && strstr(val, "hunked")) {
        char *src = body, *dst = body, *end = body + len;
        for (;;) {
            const char *after;
            long sz = hexval(src, &after);
            if (sz < 0) break;
            src = strstr(after, "\r\n");
            if (!src) break;
            src += 2;
            if (sz == 0 || src + sz > end) {
                if (sz && src < end) { memmove(dst, src, (size_t)(end - src)); dst += end - src; }  /* cut short */
                break;
            }
            memmove(dst, src, (size_t)sz);
            dst += sz;
            src += sz;
            if (src + 2 <= end && src[0] == '\r') src += 2;
        }
        *dst = 0;
        len = (int)(dst - body);
    }
    out->body = body;
    out->body_len = len;
    return out->status > 0;
}

/* ---- misc --------------------------------------------------------------------------------------------------- */
const char *nl_wmo_text(int c) {
    switch (c) {
    case 0: return "Clear sky";
    case 1: return "Mainly clear";
    case 2: return "Partly cloudy";
    case 3: return "Overcast";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: return "Drizzle";
    case 56: case 57: return "Freezing drizzle";
    case 61: return "Light rain";
    case 63: return "Rain";
    case 65: return "Heavy rain";
    case 66: case 67: return "Freezing rain";
    case 71: return "Light snow";
    case 73: return "Snow";
    case 75: return "Heavy snow";
    case 77: return "Snow grains";
    case 80: case 81: case 82: return "Rain showers";
    case 85: case 86: return "Snow showers";
    case 95: return "Thunderstorm";
    case 96: case 99: return "Thunderstorm, hail";
    default: return "Unknown";
    }
}

/* "4807.038" (ddmm.mmm or dddmm.mmm) -> 1e-4 degrees */
static int nmea_coord(const char *f, int deg_digits, char hemi, long *out) {
    long deg = 0, min_e4 = 0;
    int i;
    for (i = 0; i < deg_digits; i++) { if (!is_digit(f[i])) return 0; deg = deg * 10 + (f[i] - '0'); }
    int mi = 0;
    for (; is_digit(f[i]); i++) { min_e4 = min_e4 * 10 + (f[i] - '0'); mi++; }
    if (mi != 2) return 0;
    min_e4 *= 10000;
    if (f[i] == '.') {
        long scale = 1000;
        for (i++; is_digit(f[i]); i++) { min_e4 += (f[i] - '0') * scale; scale /= 10; }
    }
    long v = deg * 10000 + (min_e4 + 30) / 60;
    if (hemi == 'S' || hemi == 'W') v = -v;
    else if (hemi != 'N' && hemi != 'E') return 0;
    *out = v;
    return 1;
}

int nl_nmea_parse(const char *line, long *lat_e4, long *lon_e4) {
    const char *f[16];
    char buf[128];
    int nf = 0;
    if (line[0] != '$' || strlen(line) >= sizeof buf) return 0;
    snprintf(buf, sizeof buf, "%s", line);
    char *star = strchr(buf, '*');
    if (star) {                                       /* checksum: XOR of the bytes between '$' and '*' */
        unsigned x = 0;
        for (char *p = buf + 1; p < star; p++) x ^= (unsigned char)*p;
        const char *e;
        long want = hexval(star + 1, &e);
        if (want < 0 || (unsigned)want != x) return 0;
        *star = 0;
    }
    for (char *p = buf; nf < 16;) {
        f[nf++] = p;
        char *c = strchr(p, ',');
        if (!c) break;
        *c = 0;
        p = c + 1;
    }
    if (strlen(f[0]) != 6) return 0;
    const char *type = f[0] + 3;
    int la, ha, lo, ho;
    if (!strcmp(type, "RMC")) {
        if (nf < 7 || f[2][0] != 'A') return 0;
        la = 3; ha = 4; lo = 5; ho = 6;
    } else if (!strcmp(type, "GGA")) {
        if (nf < 7 || f[6][0] < '1' || f[6][0] > '9') return 0;
        la = 2; ha = 3; lo = 4; ho = 5;
    } else return 0;
    long a, b;
    if (!nmea_coord(f[la], 2, f[ha][0], &a) || !nmea_coord(f[lo], 3, f[ho][0], &b)) return 0;
    *lat_e4 = a;
    *lon_e4 = b;
    return 1;
}

static const char *parse_dec_e4(const char *p, long *out) {
    int neg = 0;
    while (*p == ' ') p++;
    if (*p == '-') { neg = 1; p++; } else if (*p == '+') p++;
    if (!is_digit(*p)) return 0;
    long v = 0;
    while (is_digit(*p)) { v = v * 10 + (*p - '0'); p++; if (v > 1000) return 0; }
    v *= 10000;
    if (*p == '.') {
        long scale = 1000;
        for (p++; is_digit(*p); p++) { v += (*p - '0') * scale; scale /= 10; }
    }
    *out = neg ? -v : v;
    return p;
}

int nl_latlon_parse(const char *text, long *lat_e4, long *lon_e4) {
    long a, b;
    const char *p = parse_dec_e4(text, &a);
    if (!p) return 0;
    while (*p == ' ') p++;
    if (*p != ',' && *p != ';') return 0;
    if (!parse_dec_e4(p + 1, &b)) return 0;
    if (a < -900000 || a > 900000 || b < -1800000 || b > 1800000) return 0;
    *lat_e4 = a;
    *lon_e4 = b;
    return 1;
}

int nl_ipv4_parse(const char *s, uint32_t *addr_be, unsigned *port) {
    uint8_t b[4];
    for (int i = 0; i < 4; i++) {
        if (!is_digit(*s)) return 0;
        long v = 0;
        int k = 0;
        while (is_digit(*s) && k < 4) { v = v * 10 + (*s++ - '0'); k++; }
        if (v > 255) return 0;
        b[i] = (uint8_t)v;
        if (i < 3 && *s++ != '.') return 0;
    }
    if (port) *port = 53;
    if (*s == ':') {
        long p = strtol(s + 1, 0, 10);
        if (p <= 0 || p > 65535) return 0;
        if (port) *port = (unsigned)p;
    } else if (*s && *s != ' ' && *s != ',') return 0;
    memcpy(addr_be, b, 4);
    return 1;
}

void nl_fmt_fixed(char *out, int cap, long v, int decimals) {
    long scale = 1;
    for (int i = 0; i < decimals; i++) scale *= 10;
    const char *sign = v < 0 ? "-" : "";
    if (v < 0) v = -v;
    if (decimals) snprintf(out, (size_t)cap, "%s%ld.%0*ld", sign, v / scale, decimals, v % scale);
    else snprintf(out, (size_t)cap, "%s%ld", sign, v);
}

void nl_local_hhmm(const char *gmt, long utc_offset_s, char out[6]) {
    out[0] = 0;
    if (!gmt || strlen(gmt) != 5 || gmt[2] != ':') return;
    long m = (long)((gmt[0] - '0') * 10 + (gmt[1] - '0')) * 60 + (gmt[3] - '0') * 10 + (gmt[4] - '0');
    m += utc_offset_s / 60;
    m %= 1440;
    if (m < 0) m += 1440;
    snprintf(out, 6, "%02ld:%02ld", m / 60, m % 60);
}

int nl_wttr_parse(const char *text, long *temp_e1, char *cond, int cap, int *humidity) {
    const char *p = text;
    while (*p == ' ' || *p == '\n') p++;
    int neg = 0;
    if (*p == '+') p++;
    else if (*p == '-') { neg = 1; p++; }
    if (!is_digit(*p)) return 0;
    long v = 0;
    while (is_digit(*p)) v = v * 10 + (*p++ - '0');
    *temp_e1 = (neg ? -v : v) * 10;
    const char *bar = strchr(p, '|');
    if (!bar) return 0;
    p = bar + 1;
    while (*p == ' ') p++;
    int i = 0;
    while (*p && *p != '|' && *p != '\n' && i + 1 < cap) cond[i++] = *p++;
    while (i && cond[i - 1] == ' ') i--;
    cond[i] = 0;
    *humidity = -1;
    if (*p == '|') *humidity = (int)strtol(p + 1, 0, 10);
    return i > 0;
}

/* ---- screen ------------------------------------------------------------------------------------------------- */
void nl_state_init(NlState *s) {
    memset(s, 0, sizeof *s);
    s->dns_ms = s->tcp_ms = -1;
    s->wind_e1 = -1;
    s->humidity = -1;
    s->next_s = -1;
}

/* Cuts a line to the room of a screen row, never inside a UTF-8 sequence. */
static void fit_row(char *line) {
    size_t n = strlen(line);
    if (n <= NL_SCREEN_COLUMNS) return;
    n = NL_SCREEN_COLUMNS;
    while (n > 0 && ((unsigned char)line[n] & 0xC0) == 0x80) n--;
    line[n] = 0;
}

int nl_screen(const NlState *s, char *out, int cap) {
    char l[NL_SCREEN_LINES][200], a[16], b[16];
    enum { L_STATE, L_LOCAL, L_PUBLIC, L_DNS, L_PLACE, L_COORDS, L_WEATHER, L_WIND, L_WIFI, L_PASS, L_LAST };
    memset(l, 0, sizeof l);
    if (s->phase == 0) snprintf(l[L_STATE], sizeof l[0], "Internet: not checked yet");
    else if (s->online) {
        int k = snprintf(l[L_STATE], sizeof l[0], "Internet: OK via %s", s->stack[0] ? s->stack : "?");
        if (s->tcp_ms >= 0) snprintf(l[L_STATE] + k, sizeof l[0] - (size_t)k, ", %ld ms", s->tcp_ms);
        if (s->local_ip[0]) snprintf(l[L_LOCAL], sizeof l[0], "Local IP %s", s->local_ip);
    } else if (s->phase == 1) snprintf(l[L_STATE], sizeof l[0], "Internet: checking...");
    else {
        snprintf(l[L_STATE], sizeof l[0], "Internet: no");
        snprintf(l[L_LOCAL], sizeof l[0], "%s", s->fail[0] ? s->fail : "unknown reason");
    }
    if (s->public_ip[0]) snprintf(l[L_PUBLIC], sizeof l[0], "Public IP %s", s->public_ip);

    if (s->dns[0]) {
        int k = snprintf(l[L_DNS], sizeof l[0], "DNS %s", s->dns);
        if (s->dns_ms >= 0) snprintf(l[L_DNS] + k, sizeof l[0] - (size_t)k, " %ld ms", s->dns_ms);
    } else if (s->phase == 2) snprintf(l[L_DNS], sizeof l[0], "DNS -");

    if (s->have_loc) {
        /* the source stays readable whatever the length of the name */
        int room = NL_SCREEN_COLUMNS - (int)strlen("Location:  ()") - (int)strlen(s->loc_src);
        snprintf(l[L_PLACE], sizeof l[0], "Location: %.*s (%s)", room, s->loc_name[0] ? s->loc_name : "?", s->loc_src);
        nl_fmt_fixed(a, sizeof a, s->lat_e4, 4);
        nl_fmt_fixed(b, sizeof b, s->lon_e4, 4);
        snprintf(l[L_COORDS], sizeof l[0], "%s, %s", a, b);
    } else if (s->phase == 2) snprintf(l[L_PLACE], sizeof l[0], "Location: unknown");

    if (s->have_wx) {
        nl_fmt_fixed(a, sizeof a, s->temp_e1, 1);
        snprintf(l[L_WEATHER], sizeof l[0], "Weather: %s C, %s", a, s->cond[0] ? s->cond : "?");
        int k = 0;
        if (s->wind_e1 >= 0) {
            nl_fmt_fixed(b, sizeof b, s->wind_e1, 1);
            k = snprintf(l[L_WIND], sizeof l[0], "Wind %s km/h", b);
        }
        if (s->humidity >= 0)
            snprintf(l[L_WIND] + k, sizeof l[0] - (size_t)k, "%sHumidity %d%%", k ? ", " : "", s->humidity);
    } else if (s->phase == 2) {
        snprintf(l[L_WEATHER], sizeof l[0], "Weather: %s", s->wx_fail[0] ? s->wx_fail : "not available");
    }

    {
        int k = 0;
        /* wttr.in gives no UTC offset: that time is GMT, not local */
        if (s->updated[0]) k = snprintf(l[L_LAST], sizeof l[0], "Updated %s%s", s->updated, strstr(s->wx_src, "GMT") ? " GMT" : "");
        if (s->phase == 1) snprintf(l[L_LAST] + k, sizeof l[0] - (size_t)k, "%s", k ? ", checking..." : "Checking...");
        else if (s->gave_up)
            snprintf(l[L_LAST] + k, sizeof l[0] - (size_t)k, "%s%d tries failed: Check now", k ? ", " : "", s->gave_up);
        else if (s->next_s >= 60)
            snprintf(l[L_LAST] + k, sizeof l[0] - (size_t)k, "%s %ld min", k ? ", next in" : "Next check in", (s->next_s + 30) / 60);
        else if (s->next_s >= 0)
            snprintf(l[L_LAST] + k, sizeof l[0] - (size_t)k, "%s %ld s", k ? ", next in" : "Next check in", s->next_s);
    }

    /* where the name and the passphrase were found is in <state>/wifi.txt, not on the screen */
    if (s->wifi_ssid[0]) snprintf(l[L_WIFI], sizeof l[0], "Car Wi-Fi: %s", s->wifi_ssid);
    else if (s->wifi_pass[0]) snprintf(l[L_WIFI], sizeof l[0], "Car Wi-Fi: name not found yet");
    else if (s->wifi_looked) snprintf(l[L_WIFI], sizeof l[0], "Car Wi-Fi: not found (%d tried)", s->wifi_looked);
    if (s->wifi_pass[0]) {
        snprintf(l[L_PASS], sizeof l[0], "Password: %s", s->wifi_pass);
        if (strlen(l[L_PASS]) > NL_SCREEN_COLUMNS) snprintf(l[L_PASS], sizeof l[0], "%s", s->wifi_pass);
    } else if (s->wifi_ssid[0]) snprintf(l[L_PASS], sizeof l[0], "Password: not found yet");
    for (int i = 0; i < NL_SCREEN_LINES; i++) fit_row(l[i]);

    int n = 0;
    for (int i = 0; i < NL_SCREEN_LINES; i++) {
        int w = snprintf(out + n, (size_t)(cap - n), "%s\n", l[i]);
        if (w < 0 || w >= cap - n) { out[cap - 1] = 0; return cap - 1; }
        n += w;
    }
    return n;
}

/* ---- Wi-Fi AP config ---------------------------------------------------------------------------------------- */
static int wifi_key_kind(const char *k) {           /* 1 ssid, 2 passphrase, 0 other; k is normalized */
    int n = (int)strlen(k);
    if (strstr(k, "bssid") || strstr(k, "hide") || strstr(k, "ignore") || strstr(k, "broadcast") || strstr(k, "len") ||
        strstr(k, "file") || strstr(k, "mgmt") || strstr(k, "type") || strstr(k, "mode"))
        return 0;
    if (n >= 4 && !strcmp(k + n - 4, "ssid")) return 1;
    if (!strcmp(k, "network_name")) return 1;
    if (strstr(k, "passphrase") || strstr(k, "password") || strstr(k, "passwd")) return 2;
    if (!strcmp(k, "psk") || (n >= 4 && !strcmp(k + n - 4, "_psk")) || !strcmp(k, "key") || !strcmp(k, "wpa_key") ||
        !strcmp(k, "wifi_key") || !strcmp(k, "ap_key"))
        return 2;
    return 0;
}

/* hostapd can run several networks: "bss=" (or another "interface=") starts the next one. A hidden one
 * (ignore_broadcast_ssid=1, the CarPlay link) is not what the car shows people: the first visible network wins,
 * a hidden one only when nothing else is there. Name and passphrase always come from the same network. */
static int truthy(const char *v) {
    while (*v == ' ' || *v == '\t' || *v == '"' || *v == '\'') v++;
    return (*v >= '1' && *v <= '9') || lower(*v) == 't' || lower(*v) == 'y' || (lower(v[0]) == 'o' && lower(v[1]) == 'n');
}

int nl_wifi_parse(const char *text, char *ssid, int scap, char *pass, int pcap) {
    int found = 0, hidden = 0, best = -1;           /* best: found of the kept network, -1 none yet */
    char cs[40] = "", cp[72] = "";                    /* the network being read */
    if (scap > 0) ssid[0] = 0;
    if (pcap > 0) pass[0] = 0;
#define NL_WIFI_KEEP()                                                                                          \
    do {                                                                                                        \
        if (found && (best < 0 || (best & 4)) && !(hidden && best >= 0)) {                                       \
            snprintf(ssid, (size_t)scap, "%s", (found & 1) ? cs : "");                                         \
            snprintf(pass, (size_t)pcap, "%s", (found & 2) ? cp : "");                                         \
            best = found | (hidden ? 4 : 0);                                                                    \
        }                                                                                                       \
        found = hidden = 0;                                                                                     \
        cs[0] = cp[0] = 0;                                                                                      \
    } while (0)
    for (const char *line = text; line && *line;) {
        const char *eol = strchr(line, '\n');
        int len = eol ? (int)(eol - line) : (int)strlen(line);
        char buf[256], key[48], val[128];
        if (len >= (int)sizeof buf) len = (int)sizeof buf - 1;
        memcpy(buf, line, (size_t)len);
        buf[len] = 0;
        line = eol ? eol + 1 : 0;
        char *p = buf;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || (p[0] == '/' && p[1] == '/')) continue;
        char *v = 0, *kend = 0;
        if (*p == '<') {                            /* <key>value</key> */
            char *gt = strchr(p, '>');
            if (!gt || p[1] == '/' || p[1] == '?' || p[1] == '!') continue;
            kend = gt;
            p++;
            char *sp = strchr(p, ' ');                /* <key attr="..."> */
            if (sp && sp < kend) kend = sp;
            v = gt + 1;
            char *lt = strchr(v, '<');
            if (lt) *lt = 0;
        } else {
            char *sep = 0;
            for (char *q = p; *q; q++)
                if (*q == '=' || *q == ':') { sep = q; break; }
            if (!sep) continue;
            kend = sep;
            v = sep + 1;
        }
        int kn = 0;
        for (char *q = p; q < kend && kn < (int)sizeof key - 1; q++) {
            char ch = *q;
            if (ch == '"' || ch == '\'') continue;
            if (ch == ' ' || ch == '-' || ch == '.' || ch == '\t') ch = '_';
            key[kn++] = lower(ch);
        }
        while (kn && key[kn - 1] == '_') kn--;
        key[kn] = 0;
        if (!strcmp(key, "bss") || (!strcmp(key, "interface") && found)) { NL_WIFI_KEEP(); continue; }
        if (strstr(key, "ignore_broadcast") || strstr(key, "hidden") || strstr(key, "hide_ssid")) {
            if (truthy(v)) hidden = 1;
            continue;
        }
        int kind = wifi_key_kind(key);
        if (!kind || (found & kind)) continue;
        while (*v == ' ' || *v == '\t') v++;
        int vn = (int)strlen(v);
        while (vn && (v[vn - 1] == ' ' || v[vn - 1] == '\t' || v[vn - 1] == '\r' || v[vn - 1] == ',' || v[vn - 1] == ';'))
            vn--;
        if (vn >= 2 && (v[0] == '"' || v[0] == '\'') && v[vn - 1] == v[0]) { v++; vn -= 2; }
        if (vn <= 0 || vn >= (int)sizeof val) continue;
        memcpy(val, v, (size_t)vn);
        val[vn] = 0;
        int printable = 1;
        for (int i = 0; i < vn; i++) if ((unsigned char)val[i] < 0x20) printable = 0;
        if (!printable) continue;
        if (kind == 1 && vn <= 32) { snprintf(cs, sizeof cs, "%s", val); found |= 1; }
        if (kind == 2 && vn >= 8 && vn <= 64) { snprintf(cp, sizeof cp, "%s", val); found |= 2; }
    }
    NL_WIFI_KEEP();
#undef NL_WIFI_KEEP
    memset(cp, 0, sizeof cp);
    return best < 0 ? 0 : best & 3;
}

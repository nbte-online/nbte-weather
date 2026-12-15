/* wx_core.c - see wx_core.h. Pure functions, no allocation, no I/O. */
#include "wx_core.h"

static int is_digit(char c) { return c >= '0' && c <= '9'; }

static void fmt_fixed(char *out, size_t cap, long v, int decimals) {     /* v in 10^-decimals units */
    long div = decimals == 2 ? 100 : decimals == 1 ? 10 : 1;
    const char *sign = v < 0 ? "-" : "";
    long a = v < 0 ? -v : v;
    if (decimals == 0) snprintf(out, cap, "%s%ld", sign, a);
    else if (decimals == 1) snprintf(out, cap, "%s%ld.%01ld", sign, a / div, a % div);
    else snprintf(out, cap, "%s%ld.%02ld", sign, a / div, a % div);
}

int wx_request_path(char *out, size_t cap, long lat_e2, long lon_e2) {
    char la[16], lo[16];
    if (lat_e2 < -9000 || lat_e2 > 9000 || lon_e2 < -18000 || lon_e2 > 18000) return -1;
    fmt_fixed(la, sizeof la, lat_e2, 2);
    fmt_fixed(lo, sizeof lo, lon_e2, 2);
    int n = snprintf(out, cap, "/v1/forecast?latitude=%s&longitude=%s&current=temperature_2m,relative_humidity_2m,"
                     "weather_code,wind_speed_10m,is_day&daily=weather_code,temperature_2m_max,temperature_2m_min&forecast_days=6"
                     "&timezone=auto", la, lo);
    return n < 0 || (size_t)n >= cap ? -1 : n;
}

int wx_http_body(const char *resp, const char **body) {
    *body = 0;
    if (strncmp(resp, "HTTP/1.", 7) || !resp[7] || resp[8] != ' ') return 0;
    int status = (int)strtol(resp + 9, 0, 10);
    const char *b = strstr(resp, "\r\n\r\n");
    if (b) b += 4;
    else if ((b = strstr(resp, "\n\n"))) b += 2;
    else return 0;
    *body = b;
    return status;
}

/* fixed point number at q with `decimals` digits (rounded) -> 1 found */
static int parse_fixed(const char *q, int decimals, long *out) {
    int neg = 0;
    if (*q == '-') { neg = 1; q++; }
    if (!is_digit(*q)) return 0;
    long ip = 0, fp = 0;
    int fd = 0, round = 0;
    while (is_digit(*q)) ip = ip * 10 + (*q++ - '0');
    if (*q == '.') {
        q++;
        while (is_digit(*q)) {
            if (fd < decimals) { fp = fp * 10 + (*q - '0'); fd++; }
            else if (fd == decimals) { round = *q >= '5'; fd++; }
            q++;
        }
    }
    for (int i = fd < decimals ? fd : decimals; i < decimals; i++) fp *= 10;
    long scale = 1;
    for (int i = 0; i < decimals; i++) scale *= 10;
    long v = ip * scale + fp + round;
    *out = neg ? -v : v;
    return 1;
}

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

/* the value after "key": inside obj..end (whitespace skipped), 0 when missing */
static const char *json_value(const char *obj, const char *end, const char *key) {
    char pat[48];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    size_t pl = strlen(pat);
    for (const char *p = obj; p && p < end; p += pl) {
        p = strstr(p, pat);
        if (!p || p >= end) return 0;
        const char *q = p + pl;
        while (is_space(*q)) q++;
        if (*q != ':') continue;
        q++;
        while (is_space(*q)) q++;
        return q;
    }
    return 0;
}

/* element idx of the array value of "key" (q points past '[' and idx commas), 0 when missing or a null */
static const char *json_item(const char *obj, const char *end, const char *key, int idx) {
    const char *q = json_value(obj, end, key);
    if (!q || *q != '[') return 0;
    q++;
    for (int i = 0; i < idx; i++) {
        while (*q && *q != ',' && *q != ']') q++;
        if (*q != ',') return 0;
        q++;
    }
    while (is_space(*q)) q++;
    return *q == ']' || *q == 'n' ? 0 : q;
}

/* number after "key": inside obj (obj..end); the first element when the value is an array */
static int json_fixed(const char *obj, const char *end, const char *key, int decimals, long *out) {
    const char *q = json_value(obj, end, key);
    if (q && *q == '[') q = json_item(obj, end, key, 0);
    return q && parse_fixed(q, decimals, out);
}

static int json_item_fixed(const char *obj, const char *end, const char *key, int idx, int decimals, long *out) {
    const char *q = json_item(obj, end, key, idx);
    return q && parse_fixed(q, decimals, out);
}

static int json_string(const char *obj, const char *end, const char *key, char *out, size_t cap) {
    char pat[48];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(obj, pat);
    if (!p || p >= end) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    if (*p != '"') return 0;
    p++;
    size_t j = 0;
    while (*p && *p != '"' && j + 1 < cap) out[j++] = *p++;
    out[j] = 0;
    return *p == '"';
}

/* start of the object value of "key" ('{'), skipping "key_units" and string values -> 0 when missing */
static const char *json_object(const char *body, const char *key) {
    char pat[32];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    size_t pl = strlen(pat);
    for (const char *p = body; (p = strstr(p, pat)); p += pl) {
        const char *q = p + pl;
        while (*q == ' ' || *q == ':' || *q == '\n' || *q == '\r' || *q == '\t') q++;
        if (*q == '{') return q;
    }
    return 0;
}

static void parse_daily(const char *body, WxNow *now) {
    const char *obj = json_object(body, "daily");
    const char *end = obj ? strchr(obj, '}') : 0;          /* arrays only inside: the first '}' closes it */
    long lo, hi;
    if (!end || !json_fixed(obj, end, "temperature_2m_min", 1, &lo) || !json_fixed(obj, end, "temperature_2m_max", 1, &hi))
        return;
    now->tmin_e1 = lo;
    now->tmax_e1 = hi;
    now->has_daily = 1;
    for (int i = 1; i <= WX_DAYS; i++) {
        WxDay *d = &now->day[i - 1];
        long code;
        const char *t = json_item(obj, end, "time", i);
        if (!t || *t != '"' || !json_item_fixed(obj, end, "temperature_2m_min", i, 1, &d->tmin_e1) ||
            !json_item_fixed(obj, end, "temperature_2m_max", i, 1, &d->tmax_e1))
            break;
        d->code = json_item_fixed(obj, end, "weather_code", i, 0, &code) ? (int)code : -1;
        snprintf(d->date, sizeof d->date, "%.10s", t + 1);
        now->days = i;
    }
}

int wx_parse_open_meteo(const char *body, WxNow *now) {
    memset(now, 0, sizeof *now);
    now->code = -1;
    now->wind_e1 = -1;
    now->humidity = -1;
    now->is_day = -1;
    if (!body) return 0;
    /* "current":{ ... } - not "current_units" (has the same keys, as strings) */
    const char *obj = json_object(body, "current");
    if (!obj) return 0;
    const char *end = strchr(obj, '}');           /* "current" is flat: no nested objects */
    if (!end) return 0;
    long t, code, v;
    if (!json_fixed(obj, end, "temperature_2m", 1, &t) || !json_fixed(obj, end, "weather_code", 0, &code)) return 0;
    now->temp_e1 = t;
    now->code = (int)code;
    if (json_fixed(obj, end, "wind_speed_10m", 1, &v)) now->wind_e1 = v;
    if (json_fixed(obj, end, "relative_humidity_2m", 0, &v)) now->humidity = (int)v;
    if (json_fixed(obj, end, "is_day", 0, &v)) now->is_day = (int)v;
    json_string(obj, end, "time", now->time, sizeof now->time);
    parse_daily(body, now);
    return 1;
}

/* Condition names in TextDB order: the text id of kCondText[i] is WX_TEXT_COND_BASE + i (res/make_db.py CONDITIONS
 * holds the same list with translations). */
static const char *const kCondText[] = {
    "Clear sky", "Mainly clear", "Partly cloudy", "Overcast", "Fog", "Drizzle", "Icy drizzle", "Light rain",
    "Rain", "Heavy rain", "Freezing rain", "Light snow", "Snow", "Heavy snow", "Snow grains", "Rain showers",
    "Snow showers", "Thunderstorm", "Hailstorm", "Unknown",
};
#define COND_COUNT ((int)(sizeof kCondText / sizeof kCondText[0]))

static int cond_index(int c) {
    switch (c) {
    case 0: return 0;
    case 1: return 1;
    case 2: return 2;
    case 3: return 3;
    case 45: case 48: return 4;
    case 51: case 53: case 55: return 5;
    case 56: case 57: return 6;
    case 61: return 7;
    case 63: return 8;
    case 65: return 9;
    case 66: case 67: return 10;
    case 71: return 11;
    case 73: return 12;
    case 75: return 13;
    case 77: return 14;
    case 80: case 81: case 82: return 15;
    case 85: case 86: return 16;
    case 95: return 17;
    case 96: case 99: return 18;
    default: return COND_COUNT - 1;
    }
}

const char *wx_wmo_text(int c) { return kCondText[cond_index(c)]; }

int wx_cond_text_id(const char *cond) {
    for (int i = 0; i < COND_COUNT; i++)
        if (!strcmp(cond, kCondText[i])) return WX_TEXT_COND_BASE + i;
    return 0;
}

const char *wx_wmo_icon(int c) {
    if (c == 0 || c == 1) return "sun";
    if (c == 2) return "partly";
    if (c == 3) return "cloud";
    if (c == 45 || c == 48) return "fog";
    if (c >= 51 && c <= 57) return "drizzle";
    if ((c >= 61 && c <= 67) || (c >= 80 && c <= 82)) return "rain";
    if ((c >= 71 && c <= 77) || c == 85 || c == 86) return "snow";
    if (c >= 95 && c <= 99) return "storm";
    return "unknown";
}

static const char *const kIconKinds[] = {"sun", "moon", "partly", "partly-night", "cloud", "fog", "drizzle", "rain",
                                         "snow", "storm", "unknown"};

void wx_whole_temp(char *out, size_t cap, const char *temp) {
    const char *p = temp;
    while (*p == ' ') p++;
    const int negative = *p == '-';
    if (*p == '-' || *p == '+') p++;
    if (*p < '0' || *p > '9') {
        snprintf(out, cap, "--");
        return;
    }
    long whole = 0;
    while (*p >= '0' && *p <= '9') whole = whole * 10 + (*p++ - '0');
    if (*p == '.' && p[1] >= '5' && p[1] <= '9') whole++;   /* half away from zero */
    snprintf(out, cap, "%s%ld", negative && whole ? "-" : "", whole);
}

int wx_icon_index(const char *name) {
    const int n = (int)(sizeof kIconKinds / sizeof kIconKinds[0]);
    for (int i = 0; name && i < n; i++)
        if (!strcmp(name, kIconKinds[i])) return i;
    return n - 1;
}

void wx_utf8_to_latin1(char *s) {
    unsigned char *in = (unsigned char *)s, *out = (unsigned char *)s;
    while (*in) {
        unsigned c = *in;
        if (c < 0x80) { *out++ = (unsigned char)c; in++; continue; }
        int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        unsigned cp = c & (0x3f >> extra);
        in++;
        for (int i = 0; i < extra && (*in & 0xc0) == 0x80; i++) cp = cp << 6 | (*in++ & 0x3f);
        *out++ = (unsigned char)(extra && cp < 0x100 ? cp : '?');
    }
    *out = 0;
}

const char *wx_icon(int c, int is_day) {
    const char *i = wx_wmo_icon(c);
    if (is_day == 0 && !strcmp(i, "sun")) return "moon";
    if (is_day == 0 && !strcmp(i, "partly")) return "partly-night";
    return i;
}

/* 0.1 C -> whole degrees, half away from zero, never "-0" */
static long round_deg(long e1) {
    long a = ((e1 < 0 ? -e1 : e1) + 5) / 10;
    return e1 < 0 ? -a : a;
}

int wx_weekday(const char *date) {
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    for (int i = 0; i < 10; i++)
        if (i == 4 || i == 7 ? date[i] != '-' : !is_digit(date[i])) return -1;
    int y = (int)strtol(date, 0, 10), m = (int)strtol(date + 5, 0, 10), d = (int)strtol(date + 8, 0, 10);
    if (m < 1 || m > 12 || d < 1 || d > 31) return -1;
    if (m < 3) y--;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;   /* Sakamoto */
}

void wx_fmt_day(char *out, size_t cap, const WxDay *d) {
    static const char *const names[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    const int wd = wx_weekday(d->date);
    const int mday = wd < 0 ? 0 : (int)strtol(d->date + 8, 0, 10);
    snprintf(out, cap, "%s %d   %ld / %ld   %s", wd < 0 ? "?" : names[wd], mday, round_deg(d->tmin_e1),
             round_deg(d->tmax_e1), wx_wmo_text(d->code));
}

void wx_fmt_temp(char *out, size_t cap, long temp_e1) {
    char n[16];
    fmt_fixed(n, sizeof n, temp_e1, 1);
    snprintf(out, cap, "%s C", n);
}

int wx_format_current(char *out, size_t cap, const WxNow *now, const char *place) {
    char temp[24], detail[64], updated[8];
    wx_fmt_temp(temp, sizeof temp, now->temp_e1);
    detail[0] = 0;
    if (now->wind_e1 >= 0) {
        char w[16];
        fmt_fixed(w, sizeof w, now->wind_e1, 1);
        snprintf(detail, sizeof detail, "Wind %s km/h", w);
    }
    if (now->humidity >= 0) {
        size_t l = strlen(detail);
        snprintf(detail + l, sizeof detail - l, "%s%d%%", l ? ", " : "Humidity ", now->humidity);
    }
    updated[0] = 0;
    const char *tp = strchr(now->time, 'T');
    if (tp && strlen(tp) >= 6) snprintf(updated, sizeof updated, "%.5s", tp + 1);
    char tmin[12] = "", tmax[12] = "", range[28] = "";
    if (now->has_daily) {
        snprintf(tmin, sizeof tmin, "%ld", round_deg(now->tmin_e1));
        snprintf(tmax, sizeof tmax, "%ld", round_deg(now->tmax_e1));
        snprintf(range, sizeof range, "%s / %s", tmin, tmax);
    }
    int n = snprintf(out, cap, "temp=%s\ncond=%s\ndetail=%s\nicon=%s\nplace=%s\nupdated=%s\nsource=open-meteo.com\n"
                     "tmin=%s\ntmax=%s\nrange=%s\n",
                     temp, wx_wmo_text(now->code), detail, wx_icon(now->code, now->is_day), place ? place : "", updated,
                     tmin, tmax, range);
    for (int i = 0; i < now->days && n > 0 && (size_t)n < cap; i++) {
        char line[64];
        wx_fmt_day(line, sizeof line, &now->day[i]);
        n += snprintf(out + n, cap - (size_t)n, "day%d=%s\n", i + 1, line);
    }
    return n < 0 || (size_t)n >= cap ? -1 : n;
}

int wx_kv_get(const char *text, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    const char *p = text;
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            size_t j = 0;
            while (*p && *p != '\n' && *p != '\r' && j + 1 < cap) out[j++] = *p++;
            out[j] = 0;
            return 1;
        }
        p = strchr(p, '\n');
        if (p) p++;
    }
    if (cap) out[0] = 0;
    return 0;
}

void wx_abbreviate(char *s, size_t max_chars) {
    size_t chars = 0, cut = 0;   /* cut: byte offset after max_chars - 1 characters */
    if (!max_chars) return;
    for (size_t i = 0; s[i]; i++) {
        if (((unsigned char)s[i] & 0xC0) == 0x80) continue;   /* UTF-8 continuation byte */
        if (chars == max_chars - 1) cut = i;
        if (chars++ == max_chars) {
            while (cut && (s[cut - 1] == ' ' || s[cut - 1] == '-' || s[cut - 1] == ',')) cut--;
            s[cut] = '.';
            s[cut + 1] = 0;
            return;
        }
    }
}

size_t wx_expand(const char *tmpl, const char *text, char *out, size_t cap) {
    size_t j = 0;
    if (!cap) return 0;
    while (*tmpl && j + 1 < cap) {
        const char *end = *tmpl == '{' ? strchr(tmpl, '}') : 0;
        if (end && end - tmpl > 1 && end - tmpl < 32) {
            char key[32], val[128];
            memcpy(key, tmpl + 1, (size_t)(end - tmpl - 1));
            key[end - tmpl - 1] = 0;
            char *limit = strchr(key, ':');
            if (limit) *limit = 0;
            wx_kv_get(text, key, val, sizeof val);
            if (limit) wx_abbreviate(val, (size_t)strtol(limit + 1, 0, 10));
            for (const char *v = val; *v && j + 1 < cap; v++) out[j++] = *v;
            tmpl = end + 1;
        } else {
            out[j++] = *tmpl++;
        }
    }
    out[j] = 0;
    return j;
}

/* "key":-12.3456 -> 1e-2 deg, rounded half away from zero; 0 when the key or a number is missing */
static int json_deg_e2(const char *text, const char *key, long *out) {
    const char *p = strstr(text, key);
    if (!p) return 0;
    p += strlen(key);
    while (*p == ' ' || *p == '"' || *p == ':') p++;
    int neg = *p == '-';
    if (neg || *p == '+') p++;
    if (*p < '0' || *p > '9') return 0;
    long ip = 0, frac = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') { if (ip < 100000) ip = ip * 10 + (*p - '0'); p++; }
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') { if (digits < 3) { frac = frac * 10 + (*p - '0'); digits++; } p++; }
    }
    while (digits < 3) { frac *= 10; digits++; }
    long e3 = ip * 1000 + frac;                       /* 1e-3 deg */
    long e2 = (e3 + 5) / 10;
    *out = neg ? -e2 : e2;
    return 1;
}

int wx_gps_json(const char *text, long *lat_e2, long *lon_e2) {
    long la, lo;
    if (!text || !json_deg_e2(text, "\"latitude\"", &la) || !json_deg_e2(text, "\"longitude\"", &lo)) return 0;
    if (la < -9000 || la > 9000 || lo < -18000 || lo > 18000 || (la == 0 && lo == 0)) return 0;
    *lat_e2 = la;
    *lon_e2 = lo;
    return 1;
}

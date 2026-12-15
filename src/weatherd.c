/* weatherd.c - Weather pad feeder (prototype). Fetches current weather from Open-Meteo (no API key, plain HTTP,
 * coordinates rounded to 0.01 deg) and writes the key=value file the HMI plugin shows in the ConnectedDrive pad:
 *   <state>/current.txt   (atomic: write .tmp, rename)
 *   <state>/weatherd.pid, <state>/weatherd.log
 *   <state>/hold          while it exists nothing is fetched or written (review tools show their own records)
 * Location, first that works on every fetch (see docs/hu-gps-position.md):
 *   1. car_gps=PATH   - the SDK's shared GPS file (nbte_gps.h, default /dev/shmem/nbte/gps): the Weather plugin
 *                       publishes the HMI's own CDS navigation.GPSPosition there (nbte_gps_cds.hpp); used when it
 *                       holds a fix at most car_gps_age seconds old (default 900), rounded here to 0.01 deg.
 *                       "car_gps=" with no value: off.
 *      gps_file=PATH  - text file with NMEA ($GPRMC/$GPGGA, valid fix) or "lat,lon" lines, last valid line wins
 *                       (read-only, off by default). Never /dev/nav/gps: a single-reader queue owned by
 *                       NavigationPositioning.
 *   2. lat=/lon=      - fixed position from the config.
 *   3. NetLink        - the position NetLink publishes with capability "internet" (its GPS, IP or manual place).
 *   4. IP geolocation - only when the config has no lat/lon and geo_host is not empty (GET http://ip-api.com/json).
 *   (none of them: the built-in default 50.45/30.52)
 *
 *   weatherd [serve|once] [--conf FILE] [--state DIR] [--host H] [--port N]
 *
 * Config (key=value): lat=50.45  lon=30.52  place=Kyiv  interval=1800  host=api.open-meteo.com  port=80
 *                     car_gps=/dev/shmem/nbte/gps  car_gps_age=900  gps_file=  gps_place=
 *                     geo_host=ip-api.com  geo_port=80
 * Network: only through capability "internet" (nbtapp.ini requires=internet, provider NetLink, SDK
 * nbus_internet_stack): NetLink finds the io-pkt stack that reaches the internet, Weather just uses it. No NetLink or
 * offline -> "No internet" on the screen and a retry next cycle. Read-only towards the car: nothing but this state dir. */
#include "qnxmini.h"
#include "wx_core.h"
#include "wx_loc.h"
#include "nbte_gps.h"                   /* the car position shared by the SDK GPS publisher */
#include "../vendor/netlink/nl_net.h"   /* socket subset with QNX constants (read-only reuse, not modified) */
#include "../vendor/netlink/nl_core.h"  /* nl_dns_build / nl_dns_parse_a (read-only reuse, not modified) */
#include "nbte_bus.hpp"                 /* capability "internet" (after nl_net.h: reuses its socket layer) */

#define UA "nbtevo-weather/0.1"
#define RESP_CAP 16384

static struct {
    long lat_e2, lon_e2;
    char place[48];
    int interval;
    char host[64];
    int port;
    char dns[96];          /* own UDP A queries when the system resolver fails (it does on the HU / emulator) */
    int have_fixed;        /* lat= and lon= both given in the config */
    char gps_file[160];    /* position text file (empty: no GPS source) */
    char gps_place[48];    /* place text while the GPS position is used ("": the NetLink / IP city when near) */
    char geo_host[64];     /* IP geolocation host ("" disables) */
    int geo_port;
    char car_gps[96];      /* the SDK's shared GPS file (nbte_gps.h; "": off) */
    long car_gps_age;      /* its fix counts while at most this many seconds old */
} C = {5045, 3052, "", 1800, "api.open-meteo.com", 80, "1.1.1.1,8.8.8.8,9.9.9.9", 0, "", "", "ip-api.com", 80,
       NBTE_GPS_PATH, 900};

static struct { int have; long lat_e2, lon_e2; char city[48]; } g_ip;   /* IP location, looked up once per run */
static char g_src[8];                                                  /* last location source, for the log */

static char g_state[160] = "/dev/shmem/weather";
static char g_stack[32] = "-";                   /* last stack from NetLink, for log lines only */

static void path_in(char *out, size_t cap, const char *name) { snprintf(out, cap, "%s/%s", g_state, name); }

static void logf_(const char *fmt, ...) {
    char line[300], path[200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    path_in(path, sizeof path, "weatherd.log");
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) { write(fd, line, (size_t)n); close(fd); }
}

static int read_small(const char *path, char *buf, int cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = (int)read(fd, buf, (size_t)cap - 1);
    close(fd);
    if (n < 0) n = 0;
    buf[n] = 0;
    return n;
}

static void write_atomic(const char *name, const char *text) {
    char path[200], tmp[210];
    path_in(path, sizeof path, name);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) { logf_("open %s failed", tmp); return; }
    write(fd, text, strlen(text));
    close(fd);
    if (rename(tmp, path) == 0) return;
    /* QNX /dev/shmem has no rename(): write in place (readers parse key=value lines, a torn read is retried) */
    unlink(tmp);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) { logf_("open %s failed", path); return; }
    write(fd, text, strlen(text));
    close(fd);
}

/* "50.45" / "-3.7" -> 1e-2 degrees */
static int parse_deg(const char *s, long *out) {
    int neg = 0;
    long ip = 0, fp = 0, fd = 0;
    if (*s == '-') { neg = 1; s++; }
    if (*s < '0' || *s > '9') return 0;
    while (*s >= '0' && *s <= '9') ip = ip * 10 + (*s++ - '0');
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') { if (fd < 2) { fp = fp * 10 + (*s - '0'); fd++; } s++; }
    }
    while (fd < 2) { fp *= 10; fd++; }
    *out = neg ? -(ip * 100 + fp) : ip * 100 + fp;
    return 1;
}

static void load_conf(const char *path) {
    char text[1024], v[160];
    if (!path || read_small(path, text, sizeof text) <= 0) return;
    long d;
    int la = 0, lo = 0;
    if (wx_kv_get(text, "lat", v, sizeof v) && parse_deg(v, &d)) { C.lat_e2 = d; la = 1; }
    if (wx_kv_get(text, "lon", v, sizeof v) && parse_deg(v, &d)) { C.lon_e2 = d; lo = 1; }
    C.have_fixed = la && lo;
    if (wx_kv_get(text, "gps_file", v, sizeof v)) snprintf(C.gps_file, sizeof C.gps_file, "%s", v);
    if (wx_kv_get(text, "car_gps", v, sizeof v)) snprintf(C.car_gps, sizeof C.car_gps, "%s", v);
    if (wx_kv_get(text, "car_gps_age", v, sizeof v) && strtol(v, 0, 10) > 0) C.car_gps_age = strtol(v, 0, 10);
    if (wx_kv_get(text, "gps_place", v, sizeof v)) snprintf(C.gps_place, sizeof C.gps_place, "%s", v);
    if (wx_kv_get(text, "geo_host", v, sizeof v)) snprintf(C.geo_host, sizeof C.geo_host, "%s", v);
    if (wx_kv_get(text, "geo_port", v, sizeof v) && strtol(v, 0, 10) > 0) C.geo_port = (int)strtol(v, 0, 10);
    if (wx_kv_get(text, "place", v, sizeof v)) snprintf(C.place, sizeof C.place, "%s", v);
    if (wx_kv_get(text, "interval", v, sizeof v) && strtol(v, 0, 10) >= 60) C.interval = (int)strtol(v, 0, 10);
    if (wx_kv_get(text, "host", v, sizeof v) && v[0]) snprintf(C.host, sizeof C.host, "%s", v);
    if (wx_kv_get(text, "port", v, sizeof v) && strtol(v, 0, 10) > 0) C.port = (int)strtol(v, 0, 10);
    if (wx_kv_get(text, "dns", v, sizeof v)) snprintf(C.dns, sizeof C.dns, "%s", v);
}

/* ---- network ------------------------------------------------------------------------------------------------ */
static long now_ms(void) {
    struct timespec ts;
    clock_gettime(NL_CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void use_stack(const char *sock) {
    if (sock[0]) setenv("SOCK", sock, 1); else unsetenv("SOCK");
}

/* Switch to the stack NetLink says reaches the internet. 0 with err filled when there is no live, online provider. */
static int net_up(char *err, size_t errcap) {
    char sk[32];
    if (!nbus_internet_stack(sk, sizeof sk)) { snprintf(err, errcap, "No internet (NetLink)"); return 0; }
    if (strcmp(sk, g_stack)) { logf_("stack %s from capability internet", sk[0] ? sk : "default"); snprintf(g_stack, sizeof g_stack, "%s", sk); }
    use_stack(sk);
    return 1;
}

static int wait_fd(int fd, short ev, int ms) {
    struct pollfd p;
    p.fd = fd; p.events = ev; p.revents = 0;
    return poll(&p, 1, ms) > 0;
}

static int tcp_connect(uint32_t addr, unsigned port, int ms) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int fl = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    struct sockaddr_in a;
    nl_sockaddr(&a, addr, port);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        int e = 0;
        socklen_t el = sizeof e;
        if (!wait_fd(fd, NL_POLLOUT, ms) || getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) != 0 || e) { close(fd); return -1; }
    }
    fcntl(fd, F_SETFL, fl);
    return fd;
}

/* "1.2.3.4" -> network-order address */
static int ipv4(const char *s, uint32_t *out) {
    uint8_t b[4];
    for (int i = 0; i < 4; i++) {
        if (*s < '0' || *s > '9') return 0;
        long v = 0;
        while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
        if (v > 255 || (i < 3 && *s++ != '.')) return 0;
        b[i] = (uint8_t)v;
    }
    if (*s && *s != ',') return 0;
    memcpy(out, b, 4);
    return 1;
}

static int udp_dns(uint32_t server, const char *host, uint32_t *out) {
    uint8_t q[300], r[512];
    uint16_t id = (uint16_t)(now_ms() ^ 0x5a5a);
    int qn = nl_dns_build(q, sizeof q, id, host);
    if (qn < 0) return 0;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    struct sockaddr_in a;
    nl_sockaddr(&a, server, 53);
    int ok = 0;
    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
        if (sendto(fd, q, (size_t)qn, 0, (struct sockaddr *)&a, sizeof a) != qn) break;
        long until = now_ms() + 2000;
        while (!ok) {
            long left = until - now_ms();
            if (left <= 0 || !wait_fd(fd, NL_POLLIN, (int)left)) break;
            ssize_t k = recvfrom(fd, r, sizeof r, 0, 0, 0);
            if (k > 0 && nl_dns_parse_a(r, (int)k, id, out) == 1) ok = 1;
        }
    }
    close(fd);
    return ok;
}

/* system resolver, then own UDP queries to the dns= servers */
static int resolve(const char *host, uint32_t *out) {
    if (ipv4(host, out)) return 1;
    struct hostent *he = gethostbyname(host);
    if (he && he->h_length == 4 && he->h_addr_list && he->h_addr_list[0]) { memcpy(out, he->h_addr_list[0], 4); return 1; }
    for (const char *p = C.dns; p && *p; ) {
        uint32_t srv;
        if (ipv4(p, &srv) && udp_dns(srv, host, out)) return 1;
        p = strchr(p, ',');
        if (p) p++;
    }
    return 0;
}

/* GET on the current stack -> bytes in resp (NUL-terminated), -1 on failure */
static int http_get(const char *host, int port, const char *path, char *resp, char *err, size_t errcap) {
    uint32_t addr;
    if (!resolve(host, &addr)) { snprintf(err, errcap, "DNS failed (%s)", host); return -1; }
    int fd = tcp_connect(addr, (unsigned)port, 5000);
    if (fd < 0) { snprintf(err, errcap, "TCP connect failed"); return -1; }
    char req[512];
    int rn = snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: " UA "\r\nAccept: application/json\r\n"
                      "Connection: close\r\n\r\n", path, host);
    if (send(fd, req, (size_t)rn, 0) != rn) { close(fd); snprintf(err, errcap, "send failed"); return -1; }
    int n = 0;
    long until = now_ms() + 8000;
    while (n < RESP_CAP - 1) {
        long left = until - now_ms();
        if (left <= 0 || !wait_fd(fd, NL_POLLIN, (int)left)) break;
        ssize_t k = recv(fd, resp + n, (size_t)(RESP_CAP - 1 - n), 0);
        if (k <= 0) break;
        n += (int)k;
    }
    close(fd);
    resp[n] = 0;
    if (!n) { snprintf(err, errcap, "no HTTP reply"); return -1; }
    return n;
}

/* IP geolocation; cached for the run (the public IP location does not move with the car) */
static void ip_lookup(void) {
    static char resp[RESP_CAP];
    char err[80] = "";
    if (g_ip.have || !C.geo_host[0]) return;
    if (net_up(err, sizeof err) && http_get(C.geo_host, C.geo_port, "/json/?fields=status,city,lat,lon", resp, err, sizeof err) >= 0) {
        const char *body;
        if (wx_http_body(resp, &body) == 200 && wx_ipgeo_parse(body, &g_ip.lat_e2, &g_ip.lon_e2, g_ip.city, sizeof g_ip.city)) {
            g_ip.have = 1;
            logf_("ip location %ld/%ld (1e-2 deg) %s", g_ip.lat_e2, g_ip.lon_e2, g_ip.city);
            return;
        }
        snprintf(err, sizeof err, "unexpected reply");
    }
    logf_("ip location failed: %s", err);
}

/* the car's position as NetLink found it (capability "internet": lat_e4/lon_e4/place, NetLink >= 0.3.2) */
static int netlink_location(long *lat, long *lon, char *place, size_t pcap) {
    char body[1024], name[48] = "";
    long la, lo;
    if (nbus_use("internet", body, (int)sizeof body, NBUS_DEFAULT_MAX_AGE) < 0) return 0;
    if (!nbus_json_long(body, "lat_e4", &la) || !nbus_json_long(body, "lon_e4", &lo)) return 0;
    if (la < -900000 || la > 900000 || lo < -1800000 || lo > 1800000) return 0;
    nbus_json_str(body, "place", name, (int)sizeof name);
    char *comma = strchr(name, ',');                 /* "Valencia, Spain" -> "Valencia": the tile is narrow */
    if (comma && comma != name) *comma = 0;
    *lat = la / 100;
    *lon = lo / 100;
    snprintf(place, pcap, "%s", name[0] ? name : "NetLink");
    return 1;
}

static long near_(long d) { return d < 0 ? -d : d; }

/* a name for a GPS position: the NetLink / IP city when it is within ~0.5 deg (the tile wants a word, not "GPS") */
static void gps_place_name(long lat, long lon, char *place, size_t pcap) {
    long la, lo;
    char name[48] = "";
    snprintf(place, pcap, "%s", C.gps_place);
    if (place[0]) return;
    if (netlink_location(&la, &lo, name, sizeof name) && strcmp(name, "NetLink") &&
        near_(la - lat) <= 50 && near_(lo - lon) <= 50) { snprintf(place, pcap, "%s", name); return; }
    if (!C.have_fixed) ip_lookup();                 /* the same rule as for the position: no IP lookup with lat/lon */
    if (g_ip.have && g_ip.city[0] && near_(g_ip.lat_e2 - lat) <= 50 && near_(g_ip.lon_e2 - lon) <= 50)
        snprintf(place, pcap, "%s", g_ip.city);
    else if (C.place[0] && C.have_fixed && near_(C.lat_e2 - lat) <= 50 && near_(C.lon_e2 - lon) <= 50)
        snprintf(place, pcap, "%s", C.place);
}

/* car_gps -> gps_file -> fixed lat/lon -> NetLink's position -> IP -> built-in default */
static const char *pick_location(long *lat, long *lon, char *place, size_t pcap) {
    char text[4096];
    struct nbte_gps car;
    if (C.car_gps[0] && nbte_gps_read_from(C.car_gps, &car, C.car_gps_age)) {
        *lat = nbte_gps_round(car.lat_e6, 2);
        *lon = nbte_gps_round(car.lon_e6, 2);
        gps_place_name(*lat, *lon, place, pcap);
        if (car.city[0] && !C.gps_place[0]) snprintf(place, pcap, "%s", car.city);   /* the car's map names it */
        return "gps";
    }
    if (C.gps_file[0] && read_small(C.gps_file, text, sizeof text) > 0 && wx_position_parse(text, lat, lon)) {
        gps_place_name(*lat, *lon, place, pcap);
        return "gps";
    }
    if (!C.have_fixed && netlink_location(lat, lon, place, pcap)) return "netlink";
    if (!C.have_fixed) {
        ip_lookup();
        if (g_ip.have) { *lat = g_ip.lat_e2; *lon = g_ip.lon_e2; snprintf(place, pcap, "%s", g_ip.city); return "ip"; }
    }
    *lat = C.lat_e2;
    *lon = C.lon_e2;
    snprintf(place, pcap, "%s", C.place);
    return C.have_fixed ? "conf" : "default";
}

/* A review tool keeps its own record on screen while <state>/hold exists (apps/weather/tools/tile_review.py). */
static int held(void) {
    char path[200];
    path_in(path, sizeof path, "hold");
    return access(path, F_OK) == 0;
}

/* Where the last good forecast was for: a new city or a move of MOVE_E2 (1e-2 deg, about 11 km) fetches at once,
 * so the interval can stay long (the weather changes slowly, the place changes when the car drives). */
#define MOVE_E2 10
#define MOVE_CHECK_S 60
static struct { int have; long lat_e2, lon_e2; char place[48]; } g_last;

static int moved(void) {
    char place[48];
    long lat, lon;
    if (!g_last.have) return 0;
    pick_location(&lat, &lon, place, sizeof place);
    if (place[0] && g_last.place[0] && strcmp(place, g_last.place)) return 1;
    long dlat = lat - g_last.lat_e2, dlon = lon - g_last.lon_e2;
    return dlat >= MOVE_E2 || -dlat >= MOVE_E2 || dlon >= MOVE_E2 || -dlon >= MOVE_E2;
}

static int fetch_once(void) {
    static char resp[RESP_CAP];
    char path[256], err[80] = "", out[1024], place[48];
    long lat, lon;
    const char *src = pick_location(&lat, &lon, place, sizeof place);
    if (strcmp(src, g_src)) { logf_("location source %s: %ld/%ld (1e-2 deg)", src, lat, lon); snprintf(g_src, sizeof g_src, "%s", src); }
    if (wx_request_path(path, sizeof path, lat, lon) < 0) { logf_("bad coordinates"); return 0; }
    if (!net_up(err, sizeof err)) logf_("%s", err);
    else if (http_get(C.host, C.port, path, resp, err, sizeof err) < 0) logf_("stack %s: %s", g_stack[0] ? g_stack : "default", err);
    else {
        const char *body;
        int status = wx_http_body(resp, &body);
        WxNow now;
        if (status == 200 && wx_parse_open_meteo(body, &now)) {
            if (held()) return 1;
            if (wx_format_current(out, sizeof out, &now, place) > 0) write_atomic("current.txt", out);
            g_last.have = 1;
            g_last.lat_e2 = lat;
            g_last.lon_e2 = lon;
            snprintf(g_last.place, sizeof g_last.place, "%s", place);
            logf_("ok stack %s: %ld/10 C code %d", g_stack[0] ? g_stack : "default", now.temp_e1, now.code);
            return 1;
        }
        snprintf(err, sizeof err, "HTTP %d: unexpected reply", status);
        logf_("%s", err);
    }
    char msg[160];
    snprintf(msg, sizeof msg, "temp=--\ncond=No weather data\ndetail=%s\nicon=unknown\nplace=%s\nupdated=\nsource=open-meteo.com\n",
             err, place);
    char old[1024];
    path_in(path, sizeof path, "current.txt");
    if (read_small(path, old, sizeof old) <= 0 || strstr(old, "temp=--")) write_atomic("current.txt", msg);   /* keep last good */
    return 0;
}

int main(int argc, char **argv) {
    const char *cmd = "serve", *conf = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--conf") && i + 1 < argc) conf = argv[++i];
        else if (!strcmp(argv[i], "--state") && i + 1 < argc) snprintf(g_state, sizeof g_state, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--host") && i + 1 < argc) snprintf(C.host, sizeof C.host, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) C.port = (int)strtol(argv[++i], 0, 10);
        else cmd = argv[i];
    }
    mkdir(g_state, 0777);
    load_conf(conf);
    if (!strcmp(cmd, "once")) return fetch_once() ? 0 : 1;
    if (strcmp(cmd, "serve")) return 64;
    char pidtxt[16], path[200];
    snprintf(pidtxt, sizeof pidtxt, "%d\n", (int)getpid());
    write_atomic("weatherd.pid", pidtxt);
    logf_("serve: car_gps '%s', gps_file '%s', fixed %s %ld/%ld (1e-2 deg), every %d s, host %s", C.car_gps, C.gps_file,
          C.have_fixed ? "yes" : "no", C.lat_e2, C.lon_e2, C.interval, C.host);
    for (;;) {
        int ok = held() ? 1 : fetch_once();
        int wait = ok ? C.interval : 60;
        for (int s = 0; s < wait; s++) {
            sleep(1);
            path_in(path, sizeof path, "refresh");
            if (access(path, F_OK) == 0) { unlink(path); break; }
            path_in(path, sizeof path, "stop");
            if (access(path, F_OK) == 0) { unlink(path); logf_("stop"); return 0; }
            if (s % MOVE_CHECK_S == MOVE_CHECK_S - 1 && moved()) { logf_("place changed"); break; }
        }
    }
}

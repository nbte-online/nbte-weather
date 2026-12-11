/* netlink.c - NetLink daemon for NBT Evo: does this head unit have internet, and what is the weather where the car is?
 *
 * Each check walks the steps and records which one worked, on which io-pkt stack:
 *   1. route  - per stack (default /dev/socket and every /<prefix>/dev/socket): a UDP connect() to route_probe needs
 *               a route but sends nothing; getsockname() gives the local address (= the uplink interface)
 *   2. DNS    - the configured resolver (gethostbyname) first, then our own UDP A query to each `dns=` server
 *               (160.48.199.3 = QEMU's DNS in the emulator, then 1.1.1.1, 8.8.8.8)
 *   3. TCP    - connect to port 80, timed
 *   4. HTTP   - GET http://ip-api.com/json (public IP + IP location); plain HTTP, the head unit has no usable TLS setup
 * Location: lat/lon from netlink.conf (manual) > gps_file (NMEA $xxRMC/$xxGGA or "lat,lon") > IP geolocation.
 * Weather: http://api.open-meteo.com (no key), fallback http://wttr.in. Coordinates go out rounded to 0.01 deg.
 * The check itself writes nothing to the car or its buses. Setup (nl_setup_run.c, the four internet paths chosen on
 * the Setup screen) changes the network at runtime only - dhcp.client, wpa_supplicant, an io-pkt stack /nbte for the
 * ESP32, a pass rule in a pf anchor - and writes PAN_PROFILE coding only after Confirm, with backup and read-back.
 *
 *   netlink-qnx serve  [--state DIR] [--conf FILE]   loop: check, write screen.txt, sleep `refresh` s (foreground)
 *   netlink-qnx once   [--state DIR] [--conf FILE]   one check, print the screen text
 *   netlink-qnx stop   [--state DIR]
 *   netlink-qnx status [--state DIR]
 *   netlink-qnx slip --tty DEV --tun DEV [--state DIR]   the ESP32 USB-serial link (nl_slip.c), started by Setup
 * State dir (default /dev/shmem/netlink, RAM): netlink.pid, screen.txt, netlink.log; the HMI screen creates `refresh`
 * to ask for a check now; setup-request / setup.txt are the Setup screen's (see nl_setup_run.h). Other modules get the status as capability "internet" (/dev/shmem/nbte/internet, an nbus
 * state frame, see apps/sdk/nbte_bus.hpp) - not by parsing screen.txt.
 */
#include "nl_net.h"
#include "nl_core.h"
#include "nl_sys.h"
#include "nl_setup_run.h"
int nl_slip_run(const char *tty, const char *tun);   /* nl_slip.c */
#include "nbte_bus.hpp"          /* nbus: publish machine-readable status for other modules (apps/sdk) */

#define NL_VERSION "0.2.0"
#define UA "NetLink/0.1"
#define MAX_STACKS 6
#define RESP_CAP 16384
/* The head unit's own AP (uap0, 172.16.224.1): ConnMngr's config (opt/conn/data/ConfigGen_Options.ini,
 * NetworkingService_uap0.configpath) names /fs/sda0/opt/conn/data/hostapd.conf; the rest are fallbacks. Tried in
 * order, first source that yields a passphrase wins; the name is the first one found (hostapd), a source naming
 * another network (the hidden CarPlay one) gives no password. ';'-separated, override with `wifi_sources=` in netlink.conf:
 *   file:PATH      read a config file          cmd:PATH ARGS   run a read-only query tool, parse its output
 *   scan:DIR       look through DIR (3 levels) for files named like wlan/wifi/uap/hostapd/wpa/hotspot/wireless
 * Nothing is ever written to any of these. What was tried is listed in <state>/wifi.txt (without the password). */
#define WIFI_DEFAULT_SOURCES \
    "file:/fs/sda0/opt/conn/data/hostapd.conf;file:/net/hu-omap/fs/sda0/opt/conn/data/hostapd.conf;" \
    "file:/etc/hostapd.conf;file:/etc/hostapd/hostapd.conf;file:/etc/wlan/hostapd.conf;file:/etc/wlan/uap.conf;" \
    "file:/etc/uap.conf;file:/var/opt/wlan/uap.conf;file:/var/opt/wlan/hostapd.conf;" \
    "cmd:/usr/sbin/uaputl sys_config;cmd:/usr/bin/uaputl sys_config;cmd:/proc/boot/uaputl sys_config;" \
    "scan:/etc;scan:/var/opt;scan:/mnt"

static struct {
    char geo_host[64], geo_path[160];
    char wx_host[64], wx2_host[64];
    unsigned http_port;
    char dns[160];
    int dns_system;
    char route_probe[24];
    char gps_file[160];
    int have_manual;
    long lat_e4, lon_e4;
    char manual_name[48];
    long refresh_s, retry_s;
    int max_tries;                                   /* failed checks in a row before it stops trying, 0 = never */
    char only_stack[32];
    char wifi_sources[1024];
} C;

static char g_stacks[MAX_STACKS][32];
static int g_nstacks;
static NlState S;
static int g_checks;
static char g_plugin_dir[200];                                 /* finished checks, for Setup */
static char g_last_screen[2048];

static void conf_defaults(void) {
    memset(&C, 0, sizeof C);
    snprintf(C.geo_host, sizeof C.geo_host, "ip-api.com");
    snprintf(C.geo_path, sizeof C.geo_path, "/json/?fields=status,message,country,countryCode,city,lat,lon,query");
    snprintf(C.wx_host, sizeof C.wx_host, "api.open-meteo.com");
    snprintf(C.wx2_host, sizeof C.wx2_host, "wttr.in");
    C.http_port = 80;
    snprintf(C.dns, sizeof C.dns, "160.48.199.3,1.1.1.1,8.8.8.8");
    C.dns_system = 1;
    snprintf(C.route_probe, sizeof C.route_probe, "1.1.1.1");
    C.refresh_s = 300;
    C.retry_s = 60;
    C.max_tries = 10;
    snprintf(C.wifi_sources, sizeof C.wifi_sources, "%s", WIFI_DEFAULT_SOURCES);
}

static void conf_load(const char *path) {
    char buf[2048];
    if (nl_read_file(path, buf, sizeof buf) < 0) return;
    char *line = buf;
    long lat = 0, lon = 0;
    int have_lat = 0, have_lon = 0;
    while (line && *line) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *eq = strchr(line, '=');
        if (eq && line[0] != '#') {
            *eq = 0;
            char *k = line, *v = eq + 1;
            nl_trim(k);
            nl_trim(v);
#define STR(name, field) else if (!strcmp(k, name)) snprintf(C.field, sizeof C.field, "%s", v)
            if (0) {}
            STR("geo_host", geo_host); STR("geo_path", geo_path); STR("weather_host", wx_host);
            STR("weather2_host", wx2_host); STR("dns", dns); STR("route_probe", route_probe);
            STR("gps_file", gps_file); STR("name", manual_name); STR("stack", only_stack);
            STR("wifi_sources", wifi_sources);
            else if (nl_setup_conf_key(k, v)) {}
            else if (!strcmp(k, "http_port")) C.http_port = (unsigned)strtol(v, 0, 10);
            else if (!strcmp(k, "dns_system")) C.dns_system = (int)strtol(v, 0, 10);
            else if (!strcmp(k, "refresh")) C.refresh_s = strtol(v, 0, 10);
            else if (!strcmp(k, "retry")) C.retry_s = strtol(v, 0, 10);
            else if (!strcmp(k, "max_tries")) C.max_tries = (int)strtol(v, 0, 10);
            else if (!strcmp(k, "lat") || !strcmp(k, "lon")) {     /* reuse the "lat,lon" parser for one value */
                char t[64];
                long a, b;
                snprintf(t, sizeof t, k[1] == 'a' ? "%s,0" : "0,%s", v);
                if (nl_latlon_parse(t, &a, &b)) {
                    if (k[1] == 'a') { lat = a; have_lat = 1; } else { lon = b; have_lon = 1; }
                }
            }
#undef STR
        }
        line = next;
    }
    if (have_lat && have_lon) { C.have_manual = 1; C.lat_e4 = lat; C.lon_e4 = lon; }
    if (C.refresh_s < 30) C.refresh_s = 30;
    if (C.retry_s < 10) C.retry_s = 10;
}

/* ---- stacks ------------------------------------------------------------------------------------------------- */
static void find_stacks(void) {
    g_nstacks = 0;
    g_stacks[g_nstacks++][0] = 0;                    /* default: /dev/socket */
#ifdef QNX_TARGET
    DIR *d = opendir("/");
    if (d) {
        void *ent;
        char p[160];
        while ((ent = readdir(d)) && g_nstacks < MAX_STACKS) {
            const char *name = qm_dirent_name(ent);
            if (name[0] == '.' || !strcmp(name, "dev") || !strcmp(name, "proc") || !strcmp(name, "net")) continue;
            snprintf(p, sizeof p, "/%s/dev/socket", name);
            if (access(p, 0) == 0) snprintf(g_stacks[g_nstacks++], sizeof g_stacks[0], "/%s", name);
        }
        closedir(d);
    }
#endif
}

static const char *stack_name(const char *sock) { return sock[0] ? sock : "default"; }

static void use_stack(const char *sock) {
#ifdef QNX_TARGET
    if (sock[0]) setenv("SOCK", sock, 1); else unsetenv("SOCK");
#else
    (void)sock;
#endif
}

/* ---- sockets with timeouts (non-blocking connect + poll) ---------------------------------------------------- */
static int wait_fd(int fd, short ev, int ms) {
    struct pollfd p;
    p.fd = fd;
    p.events = ev;
    p.revents = 0;
    return poll(&p, 1, ms) > 0 ? p.revents : 0;
}

static int tcp_connect(uint32_t addr, unsigned port, int ms, long *took, int *err) {
    struct sockaddr_in a;
    *err = 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { *err = NL_ERRNO; return -1; }
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    nl_sockaddr(&a, addr, port);
    long t0 = nl_now_ms();
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        if (!wait_fd(fd, NL_POLLOUT, ms)) { close(fd); *err = -1; return -1; }    /* -1: timeout */
        int e = 0;
        socklen_t el = sizeof e;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) != 0 || e) { close(fd); *err = e ? e : NL_ERRNO; return -1; }
    }
    *took = nl_now_ms() - t0;
    fcntl(fd, F_SETFL, fl);
    return fd;
}

/* route check: UDP connect() needs a route, sends nothing */
static int route_local_ip(uint32_t probe, char *ip, size_t cap) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a, me;
    nl_sockaddr(&a, probe, 53);
    int r = connect(fd, (struct sockaddr *)&a, sizeof a);
    int err = r ? NL_ERRNO : 0;
    if (r == 0) {
        socklen_t ml = sizeof me;
        memset(&me, 0, sizeof me);
        if (getsockname(fd, (struct sockaddr *)&me, &ml) == 0) nl_ntoa(me.sin_addr.s_addr, ip, cap);
        else snprintf(ip, cap, "?");
    }
    close(fd);
    return r == 0 ? 0 : (err ? err : -1);
}

static int udp_dns(uint32_t server, unsigned port, const char *host, uint32_t *out) {
    uint8_t q[300], r[600];
    static uint16_t seq = 0x4e4c;
    uint16_t id = (uint16_t)(seq++ ^ (uint16_t)nl_now_ms());
    int qn = nl_dns_build(q, sizeof q, id, host);
    if (qn < 0) return 0;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    struct sockaddr_in a;
    nl_sockaddr(&a, server, port);
    int ok = 0;
    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
        if (sendto(fd, q, (size_t)qn, 0, (struct sockaddr *)&a, sizeof a) != qn) break;
        long until = nl_now_ms() + 2000;
        while (!ok) {
            long left = until - nl_now_ms();
            if (left <= 0 || !wait_fd(fd, NL_POLLIN, (int)left)) break;
            ssize_t k = recvfrom(fd, r, sizeof r, 0, 0, 0);
            if (k > 0 && nl_dns_parse_a(r, (int)k, id, out) == 1) ok = 1;
            else if (k > 0 && nl_dns_parse_a(r, (int)k, id, out) != -1) break;     /* answered: no A / NXDOMAIN */
        }
    }
    close(fd);
    return ok;
}

/* resolve host on the current stack; label = which method worked. Methods: 0 = system resolver, 1.. = the `dns=`
 * servers in order. The method that worked last is tried first next time (reset at the start of each check), so a
 * dead resolver costs its timeout once per check, not once per request. */
static int g_dns_good = -1;

static int try_dns(int m, const char *host, uint32_t *out, char *label, int cap, long *took) {
    long t0 = nl_now_ms();
    unsigned port;
    if (m == 0) {
        if (!C.dns_system) return 0;
        struct hostent *h = gethostbyname(host);
        if (h && h->h_length == 4 && h->h_addr_list && h->h_addr_list[0]) {
            memcpy(out, h->h_addr_list[0], 4);
            snprintf(label, (size_t)cap, "system resolver");
            *took = nl_now_ms() - t0;
            return 1;
        }
        nl_log("  dns: system resolver failed for %s", host);
        return 0;
    }
    char list[160];
    int i = 1;
    snprintf(list, sizeof list, "%s", C.dns);
    for (char *p = list; p && *p; i++) {
        char *comma = strchr(p, ',');
        if (comma) *comma++ = 0;
        if (i == m) {
            uint32_t srv;
            nl_trim(p);
            if (!nl_ipv4_parse(p, &srv, &port)) return 0;
            if (udp_dns(srv, port, host, out)) {
                snprintf(label, (size_t)cap, "%s (udp)", p);
                *took = nl_now_ms() - t0;
                return 1;
            }
            nl_log("  dns: %s no answer for %s", p, host);
            return 0;
        }
        p = comma;
    }
    return -1;                                       /* past the end of the list */
}

static int resolve(const char *host, uint32_t *out, char *label, int cap, long *took) {
    unsigned port;
    if (nl_ipv4_parse(host, out, &port)) { snprintf(label, (size_t)cap, "not needed"); *took = 0; return 1; }
    if (g_dns_good >= 0 && try_dns(g_dns_good, host, out, label, cap, took) == 1) return 1;
    for (int m = 0; m < 16; m++) {
        if (m == g_dns_good) continue;
        int r = try_dns(m, host, out, label, cap, took);
        if (r == 1) { g_dns_good = m; return 1; }
        if (r < 0) break;
    }
    return 0;
}

/* GET http://host:port/path on the current stack -> body in resp (NUL-terminated) */
static int http_get(const char *host, const char *path, char *resp, NlHttp *h, char *err, int errcap,
                    char *dnslabel, long *dns_ms, long *tcp_ms) {
    uint32_t addr;
    char label[48];
    long dt = 0, tt = 0;
    int e;
    if (!resolve(host, &addr, label, sizeof label, &dt)) { snprintf(err, (size_t)errcap, "DNS failed (%s)", host); return 0; }
    int fd = tcp_connect(addr, C.http_port, 5000, &tt, &e);
    if (fd < 0) {
        char ip[16];
        nl_ntoa(addr, ip, sizeof ip);
        if (e == -1) snprintf(err, (size_t)errcap, "TCP timeout %s", ip);
        else snprintf(err, (size_t)errcap, "TCP error %d %s", e, ip);
        return 0;
    }
    if (dnslabel) snprintf(dnslabel, 40, "%s", label);
    if (dns_ms) *dns_ms = dt;
    if (tcp_ms) *tcp_ms = tt;
    char req[512];
    int rn = snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: " UA "\r\nAccept: */*\r\n"
                      "Connection: close\r\n\r\n", path, host);
    if (send(fd, req, (size_t)rn, 0) != rn) { close(fd); snprintf(err, (size_t)errcap, "send failed"); return 0; }
    int n = 0;
    long until = nl_now_ms() + 8000;
    while (n < RESP_CAP - 1) {
        long left = until - nl_now_ms();
        if (left <= 0 || !wait_fd(fd, NL_POLLIN, (int)left)) break;
        ssize_t k = recv(fd, resp + n, (size_t)(RESP_CAP - 1 - n), 0);
        if (k <= 0) break;
        n += (int)k;
    }
    close(fd);
    if (!nl_http_parse(resp, n, h)) { snprintf(err, (size_t)errcap, n ? "bad HTTP reply" : "no HTTP reply"); return 0; }
    if (h->status != 200) { snprintf(err, (size_t)errcap, "HTTP %d from %s", h->status, host); return 0; }
    return 1;
}

/* POST a form to http://ip:port/path on stack `sock` -> 1 on HTTP 200 (Setup: hand the hotspot to the ESP32) */
static int http_post(const char *sock, const char *ip, unsigned port, const char *path, const char *body,
                     char *err, int errcap) {
    static char resp[2048];
    uint32_t addr;
    unsigned dummy;
    long took;
    int e, ok = 0;
    NlHttp h;
    if (!nl_ipv4_parse(ip, &addr, &dummy)) { snprintf(err, (size_t)errcap, "bad address %s", ip); return 0; }
    use_stack(sock);
    int fd = tcp_connect(addr, port, 4000, &took, &e);
    if (fd < 0) {
        snprintf(err, (size_t)errcap, e == -1 ? "TCP timeout %s" : "no connection to %s", ip);
    } else {
        char req[640];
        int rn = snprintf(req, sizeof req, "POST %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: " UA "\r\n"
                          "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %d\r\n"
                          "Connection: close\r\n\r\n%s", path, ip, (int)strlen(body), body);
        int n = 0;
        if (rn > 0 && rn < (int)sizeof req && send(fd, req, (size_t)rn, 0) == rn) {
            long until = nl_now_ms() + 5000;
            while (n < (int)sizeof resp - 1) {
                long left = until - nl_now_ms();
                if (left <= 0 || !wait_fd(fd, NL_POLLIN, (int)left)) break;
                ssize_t k = recv(fd, resp + n, sizeof resp - 1 - (size_t)n, 0);
                if (k <= 0) break;
                n += (int)k;
            }
        }
        memset(req, 0, sizeof req);
        close(fd);
        if (!nl_http_parse(resp, n, &h)) snprintf(err, (size_t)errcap, n ? "bad HTTP reply" : "no HTTP reply");
        else if (h.status != 200) snprintf(err, (size_t)errcap, "HTTP %d", h.status);
        else ok = 1;
    }
    use_stack("");
    return ok;
}

/* ---- screen ------------------------------------------------------------------------------------------------- */

/* Provide capability "internet" (nbtapp.ini provides=internet): which io-pkt stack reaches the internet right now,
 * so apps that declare requires=/optional=internet use that stack instead of walking all of them (SDK:
 * nbus_internet_stack, Python nbte.bus.use). Refreshed every cycle; nbus_provide adds "ts", so when NetLink stops
 * the value goes stale and consumers fall back on their own. The values here need no JSON escaping. */
static void provide_internet(void) {
    char args[600], place[48];
    int k = 0;
    for (const char *p = S.loc_name; *p && k < (int)sizeof place - 1; p++)     /* no JSON escaping needed after this */
        if (*p != '"' && *p != '\\' && (unsigned char)*p >= 0x20) place[k++] = *p;
    place[k] = 0;
    int n = snprintf(args, sizeof args,
                     "{\"online\":%s,\"stack\":\"%s\",\"dns\":\"%s\",\"local_ip\":\"%s\",\"public_ip\":\"%s\"",
                     S.online ? "true" : "false", S.stack, S.dns, S.local_ip, S.public_ip);
    /* where the car is, as NetLink found it (manual > GPS > IP): Weather and others use it instead of a fixed city */
    if (S.have_loc && n > 0 && n < (int)sizeof args)
        n += snprintf(args + n, sizeof args - (size_t)n, ",\"lat_e4\":%ld,\"lon_e4\":%ld,\"place\":\"%s\",\"loc_src\":\"%s\"",
                      S.lat_e4, S.lon_e4, place, S.loc_src);
    if (n > 0 && n < (int)sizeof args - 1) snprintf(args + n, sizeof args - (size_t)n, "}");
    nbus_provide("internet", args);
}

static void write_screen(void) {
    char text[2048], path[200];
    nl_screen(&S, text, sizeof text);
    provide_internet();                              /* every cycle, even when the screen text is unchanged */
    nl_state_path(path, sizeof path, "hold");        /* a screen review in the emulator writes its own text */
    if (access(path, 0) == 0) { g_last_screen[0] = 0; return; }
    if (!strcmp(text, g_last_screen)) return;
    snprintf(g_last_screen, sizeof g_last_screen, "%s", text);
    nl_state_path(path, sizeof path, "screen.txt");
    nl_write_file(path, text);
}

/* ---- head unit Wi-Fi AP (read-only) -------------------------------------------------------------------------- */
static char g_wifi_log[2048];
static int g_wifi_files;                             /* files examined by scan: in this lookup */

static void wifi_note(const char *what, const char *result) {
    int n = (int)strlen(g_wifi_log);
    if (n < (int)sizeof g_wifi_log - 2) snprintf(g_wifi_log + n, sizeof g_wifi_log - (size_t)n, "%s: %s\n", what, result);
    nl_log("wifi: %s: %s", what, result);
}

/* parse text; keep what is new; -> 1 when the passphrase is known */
static int wifi_take(const char *text, const char *src) {
    char ssid[40], pass[72];
    int f = nl_wifi_parse(text, ssid, sizeof ssid, pass, sizeof pass);
    int other = (f & 1) && S.wifi_ssid[0] && strcmp(ssid, S.wifi_ssid);   /* another network (CarPlay): not its password */
    if ((f & 1) && !S.wifi_ssid[0]) snprintf(S.wifi_ssid, sizeof S.wifi_ssid, "%s", ssid);
    if (other) {
        char r[80];
        snprintf(r, sizeof r, "another network \"%s\", skipped", ssid);
        memset(pass, 0, sizeof pass);
        wifi_note(src, r);
        return 0;
    }
    if ((f & 2) && !S.wifi_pass[0]) {
        snprintf(S.wifi_pass, sizeof S.wifi_pass, "%s", pass);
        snprintf(S.wifi_src, sizeof S.wifi_src, "%s", src);
    } else if ((f & 1) && !S.wifi_src[0]) snprintf(S.wifi_src, sizeof S.wifi_src, "%s", src);
    char r[80];
    if (f & 1) snprintf(r, sizeof r, "%s \"%s\"", f == 3 ? "ssid + passphrase" : "ssid only", ssid);
    else snprintf(r, sizeof r, "%s", f == 2 ? "passphrase" : "no wifi keys");
    memset(pass, 0, sizeof pass);
    wifi_note(src, r);
    return S.wifi_pass[0] != 0;
}

static int wifi_file(const char *path, const char *label) {
    static char buf[16384];
    int n = nl_read_file(path, buf, sizeof buf);
    if (n < 0) { wifi_note(label, "missing"); return 0; }
    return wifi_take(buf, label);
}

/* run a read-only query tool (no shell), at most 3 s */
static int wifi_cmd(char *cmdline, const char *label) {
    static char out[16384];
    const char *argv[8];
    int argc = 0;
    for (char *p = cmdline; *p && argc < 7;) {
        while (*p == ' ') *p++ = 0;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && *p != ' ') p++;
    }
    argv[argc] = 0;
    if (!argc || access(argv[0], X_OK) != 0) { wifi_note(label, "no such tool"); return 0; }
    int r = nl_run(argv, 0, 0, out, sizeof out, 3000);
    if (r == -1) { wifi_note(label, "timed out"); return 0; }
    if (r == -2) { wifi_note(label, "spawn failed"); return 0; }
    r = wifi_take(out, label);
    memset(out, 0, sizeof out);                      /* may hold the passphrase */
    return r;
}

static int wifi_name_hit(const char *name) {
    static const char *const pats[] = {"wlan", "wifi", "uap", "hostapd", "wpa", "hotspot", "wireless", "softap", 0};
    char low[96];
    int n = 0;
    for (; name[n] && n < (int)sizeof low - 1; n++) low[n] = (char)(name[n] >= 'A' && name[n] <= 'Z' ? name[n] + 32 : name[n]);
    low[n] = 0;
    for (int i = 0; pats[i]; i++) if (strstr(low, pats[i])) return 1;
    return 0;
}

static int wifi_scan(const char *dir, int depth, long t_end) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    void *ent;
    char path[256];
    int got = 0;
    while (!got && (ent = readdir(d)) && g_wifi_files < 400 && nl_now_ms() < t_end) {
        const char *name = qm_dirent_name(ent);
        if (name[0] == '.' || !strcmp(name, "net") || !strcmp(name, "dev") || !strcmp(name, "proc")) continue;
        snprintf(path, sizeof path, "%s/%s", dir, name);
        DIR *sub = opendir(path);
        if (sub) {
            closedir(sub);
            if (depth < 3) got = wifi_scan(path, depth + 1, t_end);
        } else if (wifi_name_hit(name)) {
            g_wifi_files++;
            got = wifi_file(path, path);
        }
    }
    closedir(d);
    return got;
}

static void wifi_lookup(void) {
    char list[sizeof C.wifi_sources], label[200], path[200];
    int tried = 0;
    g_wifi_log[0] = 0;
    S.wifi_ssid[0] = S.wifi_pass[0] = S.wifi_src[0] = 0;
    snprintf(list, sizeof list, "%s", C.wifi_sources);
    for (char *p = list; p && *p;) {
        char *semi = strchr(p, ';');
        if (semi) *semi++ = 0;
        nl_trim(p);
        int got = 0;
        if (!strncmp(p, "file:", 5)) { tried++; got = wifi_file(p + 5, p); }
        else if (!strncmp(p, "cmd:", 4)) { tried++; snprintf(label, sizeof label, "%s", p); got = wifi_cmd(p + 4, label); }
        else if (!strncmp(p, "scan:", 5)) {
            tried++;
            g_wifi_files = 0;
            got = wifi_scan(p + 5, 1, nl_now_ms() + 5000);
            if (!got) {
                char r[48];
                snprintf(r, sizeof r, "%d matching files, no passphrase", g_wifi_files);
                wifi_note(p, r);
            }
        } else if (p[0]) wifi_note(p, "unknown source type (use file:, cmd:, scan:)");
        if (got) break;
        p = semi;
    }
    S.wifi_looked = tried ? tried : 1;
    int n = (int)strlen(g_wifi_log);
    snprintf(g_wifi_log + n, sizeof g_wifi_log - (size_t)n, "result: %s%s%s\n",
             S.wifi_pass[0] ? "found in " : S.wifi_ssid[0] ? "ssid only, from " : "not found yet",
             S.wifi_src, "");
    nl_state_path(path, sizeof path, "wifi.txt");
    nl_write_file(path, g_wifi_log);
}

/* ---- one check ---------------------------------------------------------------------------------------------- */
static int gps_location(long *lat, long *lon) {
    char buf[4096];
    if (!C.gps_file[0] || nl_read_file(C.gps_file, buf, sizeof buf) <= 0) return 0;
    int found = 0;
    for (char *line = buf; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        nl_trim(line);
        if (nl_nmea_parse(line, lat, lon) || nl_latlon_parse(line, lat, lon)) found = 1;   /* last valid line wins */
        line = next;
    }
    return found;
}

static int weather(char *resp) {
    char path[256], la[16], lo[16], err[72];
    NlHttp h;
    long lat2 = S.lat_e4 >= 0 ? (S.lat_e4 + 50) / 100 : -((-S.lat_e4 + 50) / 100);          /* 0.01 deg */
    long lon2 = S.lon_e4 >= 0 ? (S.lon_e4 + 50) / 100 : -((-S.lon_e4 + 50) / 100);
    nl_fmt_fixed(la, sizeof la, lat2, 2);
    nl_fmt_fixed(lo, sizeof lo, lon2, 2);
    snprintf(path, sizeof path, "/v1/forecast?latitude=%s&longitude=%s&current=temperature_2m,relative_humidity_2m,"
             "weather_code,wind_speed_10m&timezone=auto", la, lo);
    if (http_get(C.wx_host, path, resp, &h, err, sizeof err, 0, 0, 0)) {
        long t, code, off = 0, v;
        if (nl_json_fixed(h.body, "current.temperature_2m", 1, &t) && nl_json_fixed(h.body, "current.weather_code", 0, &code)) {
            S.temp_e1 = t;
            snprintf(S.cond, sizeof S.cond, "%s", nl_wmo_text((int)code));
            S.wind_e1 = nl_json_fixed(h.body, "current.wind_speed_10m", 1, &v) ? v : -1;
            S.humidity = nl_json_fixed(h.body, "current.relative_humidity_2m", 0, &v) ? (int)v : -1;
            nl_json_fixed(h.body, "utc_offset_seconds", 0, &off);
            nl_local_hhmm(h.date_hhmm, off, S.updated);
            snprintf(S.wx_src, sizeof S.wx_src, "open-meteo");
            S.have_wx = 1;
            nl_log("weather open-meteo: %ld/10 C code %ld", t, code);
            return 1;
        }
        snprintf(err, sizeof err, "open-meteo: unexpected reply");
    }
    nl_log("weather %s: %s", C.wx_host, err);
    if (!C.wx2_host[0]) { snprintf(S.wx_fail, sizeof S.wx_fail, "%s", err); return 0; }
    snprintf(path, sizeof path, "/%s,%s?format=%%t|%%C|%%h", la, lo);
    if (http_get(C.wx2_host, path, resp, &h, err, sizeof err, 0, 0, 0)) {
        int hum;
        if (nl_wttr_parse(h.body, &S.temp_e1, S.cond, sizeof S.cond, &hum)) {
            S.humidity = hum;
            S.wind_e1 = -1;
            snprintf(S.wx_src, sizeof S.wx_src, "wttr.in, GMT");    /* wttr gives no UTC offset */
            nl_local_hhmm(h.date_hhmm, 0, S.updated);
            S.have_wx = 1;
            nl_log("weather wttr.in: %ld/10 C %s", S.temp_e1, S.cond);
            return 1;
        }
        snprintf(err, sizeof err, "wttr.in: unexpected reply");
    }
    nl_log("weather %s: %s", C.wx2_host, err);
    snprintf(S.wx_fail, sizeof S.wx_fail, "%s", err);
    return 0;
}

static void check(void) {
    static char resp[RESP_CAP + 1];
    char ip[16], err[72] = "", first_err[72] = "", tried[96] = "";
    uint32_t probe;
    unsigned dummy;
    NlState prev = S;

    S.phase = 1;
    S.next_s = -1;
    write_screen();
    find_stacks();
    if (!nl_ipv4_parse(C.route_probe, &probe, &dummy)) nl_ipv4_parse("1.1.1.1", &probe, &dummy);

    nl_state_init(&S);
    S.wifi_looked = prev.wifi_looked;
    snprintf(S.wifi_ssid, sizeof S.wifi_ssid, "%s", prev.wifi_ssid);
    snprintf(S.wifi_pass, sizeof S.wifi_pass, "%s", prev.wifi_pass);
    snprintf(S.wifi_src, sizeof S.wifi_src, "%s", prev.wifi_src);
    S.phase = 1;
    if (!S.wifi_pass[0]) wifi_lookup();             /* cheap; retried every check until found */
    int routed = 0, done = 0;
    g_dns_good = -1;
    for (int i = 0; i < g_nstacks && !done; i++) {
        const char *sk = g_stacks[i];
        if (C.only_stack[0] && strcmp(C.only_stack, stack_name(sk))) continue;
        use_stack(sk);
        g_dns_good = -1;
        int tl = (int)strlen(tried);
        snprintf(tried + tl, sizeof tried - (size_t)tl, "%s%s", tl ? "," : "", stack_name(sk));
        int r = route_local_ip(probe, ip, sizeof ip);
        if (r != 0) { nl_log("stack %s: no route (%d)", stack_name(sk), r); continue; }
        routed++;
        nl_log("stack %s: route, local %s", stack_name(sk), ip);
        NlHttp h;
        char dnsl[40];
        long dms = -1, tms = -1;
        if (!http_get(C.geo_host, C.geo_path, resp, &h, err, sizeof err, dnsl, &dms, &tms)) {
            nl_log("stack %s: %s", stack_name(sk), err);
            if (!first_err[0]) snprintf(first_err, sizeof first_err, "%s on %s", err, stack_name(sk));
            continue;
        }
        done = 1;
        S.online = 1;
        snprintf(S.stack, sizeof S.stack, "%s", stack_name(sk));
        snprintf(S.local_ip, sizeof S.local_ip, "%s", ip);
        snprintf(S.dns, sizeof S.dns, "%s", dnsl);
        S.dns_ms = dms;
        S.tcp_ms = tms;
        nl_json_str(h.body, "query", S.public_ip, sizeof S.public_ip);
        char st[16] = "";
        nl_json_str(h.body, "status", st, sizeof st);
        long lat, lon;
        if (!strcmp(st, "success") && nl_json_fixed(h.body, "lat", 4, &lat) && nl_json_fixed(h.body, "lon", 4, &lon)) {
            char city[40] = "", cc[40] = "";
            nl_json_str(h.body, "city", city, sizeof city);
            if (!nl_json_str(h.body, "country", cc, sizeof cc)) nl_json_str(h.body, "countryCode", cc, sizeof cc);
            snprintf(S.loc_name, sizeof S.loc_name, "%s%s%s", city, city[0] && cc[0] ? ", " : "", cc);
            S.lat_e4 = lat;
            S.lon_e4 = lon;
            S.have_loc = 1;
            snprintf(S.loc_src, sizeof S.loc_src, "IP");
        }
        nl_log("online via %s (%s), dns %s %ld ms, tcp %ld ms, public %s", S.stack, ip, dnsl, dms, tms, S.public_ip);
    }
    if (!done) {
        use_stack("");
        S.phase = 2;
        if (!routed) snprintf(S.fail, sizeof S.fail, "no route (stacks %s)", tried);
        else snprintf(S.fail, sizeof S.fail, "%s", first_err);
        if (prev.have_wx) {                       /* keep the last weather, marked by its old update time */
            S.have_wx = 1; S.temp_e1 = prev.temp_e1; S.wind_e1 = prev.wind_e1; S.humidity = prev.humidity;
            snprintf(S.cond, sizeof S.cond, "%s", prev.cond);
            snprintf(S.updated, sizeof S.updated, "%s", prev.updated);
            snprintf(S.wx_src, sizeof S.wx_src, "%s", prev.wx_src);
        }
        nl_log("offline: %s", S.fail);
        return;
    }
    /* location: manual > GPS > IP (already filled) */
    long lat, lon;
    if (C.have_manual) {
        S.lat_e4 = C.lat_e4; S.lon_e4 = C.lon_e4; S.have_loc = 1;
        snprintf(S.loc_src, sizeof S.loc_src, "manual");
        snprintf(S.loc_name, sizeof S.loc_name, "%s", C.manual_name[0] ? C.manual_name : "set in netlink.conf");
    } else if (gps_location(&lat, &lon)) {
        S.lat_e4 = lat; S.lon_e4 = lon; S.have_loc = 1;
        snprintf(S.loc_src, sizeof S.loc_src, "GPS");
        snprintf(S.loc_name, sizeof S.loc_name, "car position");
    }
    if (S.have_loc) weather(resp);
    else snprintf(S.wx_fail, sizeof S.wx_fail, "no location");
    use_stack("");
    S.phase = 2;
}

/* ---- commands ----------------------------------------------------------------------------------------------- */
static int pid_running(int *pid_out) {
    char path[200], buf[32];
    nl_state_path(path, sizeof path, "netlink.pid");
    if (nl_read_file(path, buf, sizeof buf) <= 0) return 0;
    int pid = (int)strtol(buf, 0, 10);
    if (pid_out) *pid_out = pid;
    return pid > 0 && kill(pid, 0) == 0;
}

static int cmd_stop(void) {
    int pid = 0;
    char path[200];
    if (!pid_running(&pid)) { printf("not running\n"); return 0; }
    kill(pid, 15);
    for (int i = 0; i < 30 && kill(pid, 0) == 0; i++) usleep(100000);
    nl_state_path(path, sizeof path, "netlink.pid");
    unlink(path);
    nbus_cap_path(path, sizeof path, "internet");      /* no provider any more: consumers degrade at once */
    unlink(path);
    nl_state_path(path, sizeof path, "screen.txt");
    char buf[2048], out[2100];
    if (nl_read_file(path, buf, sizeof buf) > 0) {        /* keep the last result, mark the daemon as stopped */
        char *last = buf;
        int lines = 0;
        for (char *p = buf; *p && lines < NL_SCREEN_LINES - 1; p++) if (*p == '\n') { lines++; last = p + 1; }
        *last = 0;
        snprintf(out, sizeof out, "%sStopped\n", buf);
        nl_write_file(path, out);
    }
    printf("stopped %d\n", pid);
    return 0;
}

static int cmd_status(void) {
    char path[200], buf[2048];
    nl_state_path(path, sizeof path, "screen.txt");
    int running = pid_running(0);
    if (nl_read_file(path, buf, sizeof buf) < 0) snprintf(buf, sizeof buf, "never started\n");
    printf("%s%s", running ? "" : "(not running)\n", buf);
    return running ? 0 : 1;
}

static int cmd_once(void) {
    nl_state_init(&S);
    mkdir(g_state, 0775);
    check();
    write_screen();
    char text[2048];
    nl_screen(&S, text, sizeof text);
    printf("%s", text);
    return S.online ? 0 : 2;
}

static int cmd_serve(void) {
    char path[200], buf[32];
    mkdir(g_state, 0775);
    int other = 0;
    if (pid_running(&other) && other != (int)getpid()) { printf("already running (pid %d)\n", other); return 0; }
    nl_state_path(path, sizeof path, "netlink.pid");
    snprintf(buf, sizeof buf, "%d\n", (int)getpid());
    nl_write_file(path, buf);
    nl_log("netlink " NL_VERSION " start: refresh %ld s, dns %s, weather %s / %s", C.refresh_s, C.dns, C.wx_host, C.wx2_host);
    nl_state_init(&S);
    char refresh[200];
    nl_state_path(refresh, sizeof refresh, "refresh");
    nl_setup_start(g_plugin_dir, http_post);
    int failed = 0;                                  /* checks in a row without internet */
    for (;;) {
        unlink(refresh);
        S.gave_up = 0;
        check();
        g_checks++;
        failed = S.online ? 0 : failed + 1;
        if (C.max_tries > 0 && failed >= C.max_tries) {
            /* stop knocking: Setup's own steps and the screen go on, the next check waits for "Check now" */
            nl_log("offline after %d checks: no more until Check now", failed);
            S.gave_up = failed;
            S.next_s = -1;
            while (access(refresh, F_OK) != 0) {
                write_screen();
                nl_setup_tick(S.online, S.local_ip, g_checks);
                sleep(1);
            }
            nl_log("refresh requested");
            failed = 0;
            continue;
        }
        long wait_s = S.online && S.have_wx ? C.refresh_s : C.retry_s;
        for (long left = wait_s; left > 0; left--) {
            S.next_s = left;
            write_screen();
            if (access(refresh, F_OK) == 0) { nl_log("refresh requested"); break; }
            if (nl_setup_tick(S.online, S.local_ip, g_checks)) { nl_log("check for setup"); break; }
            sleep(1);
        }
    }
}

int main(int argc, char **argv) {
    const char *cmd = argc > 1 ? argv[1] : "status";
    char conf[200] = "";
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--state") && i + 1 < argc) snprintf(g_state, sizeof g_state, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--conf") && i + 1 < argc) snprintf(conf, sizeof conf, "%s", argv[++i]);
        else if ((!strcmp(argv[i], "--tty") || !strcmp(argv[i], "--tun")) && i + 1 < argc) i++;   /* slip, below */
        else { printf("unknown option %s\n", argv[i]); return 64; }
    }
    conf_defaults();
    nl_setup_conf_defaults();
    if (!conf[0]) nl_state_path(conf, sizeof conf, "netlink.conf");
    snprintf(g_plugin_dir, sizeof g_plugin_dir, "%s", conf);                 /* Setup keeps its files by the conf */
    char *slash = strrchr(g_plugin_dir, '/');
    if (slash) *slash = 0; else snprintf(g_plugin_dir, sizeof g_plugin_dir, ".");
    conf_load(conf);
    if (!strcmp(cmd, "serve")) return cmd_serve();
    if (!strcmp(cmd, "once")) return cmd_once();
    if (!strcmp(cmd, "stop")) return cmd_stop();
    if (!strcmp(cmd, "status")) return cmd_status();
    if (!strcmp(cmd, "slip")) {
        const char *tty = 0, *tun = 0;
        for (int i = 2; i + 1 < argc; i++) {
            if (!strcmp(argv[i], "--tty")) tty = argv[i + 1];
            else if (!strcmp(argv[i], "--tun")) tun = argv[i + 1];
        }
        if (!tty || !tun) { printf("usage: netlink-qnx slip --tty DEV --tun DEV [--state DIR]\n"); return 2; }
        return nl_slip_run(tty, tun);
    }
    printf("netlink " NL_VERSION "\nusage: netlink-qnx serve|once|stop|status [--state DIR] [--conf FILE]\n");
    return 64;
}

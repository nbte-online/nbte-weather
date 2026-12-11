/* nl_setup_run.c - NetLink Setup in the daemon: probes, actions, requests, setup.txt; see nl_setup_run.h. */
#include "nl_sys.h"
#include "nl_setup.h"
#include "nl_setup_run.h"

#define BIG 65536
#define PROBE_MS 2000
#define FIREWALL_PROBE_MS 10000
#define OUR_RULE "pass quick on %s all\n"

static struct {
    char coding_shell[160];     /* the coding shell, reads commands on stdin */
    char pan_param[48];         /* the coding parameter of the PAN profile */
    char pan_on_value[64];      /* its "on" value when it cannot be derived from the "off" one */
    int coding_timeout_ms;
    char bt_iface[16];          /* prefix of the Bluetooth PAN interface */
    char wifi_iface[64];        /* prefixes of the Wi-Fi client interface, comma-separated */
    char wifi_sock[32];         /* io-pkt stack of the Wi-Fi client, "" default */
    char wifi_driver[32];       /* wpa_supplicant -D, "" not passed */
    char wpa_supplicant[160];
    char pf_anchor_bt[32], pf_anchor_wifi[32];
    char usb_sock[32];          /* our io-pkt stack for the ESP32 USB network */
    int usb_instance;           /* its io-pkt -i instance */
    char esp_addr[24];          /* the ESP32 on its USB network */
    unsigned esp_port;
    char esp_path[64];          /* takes ssid=...&psk=... */
    char esp_local[24];         /* our end of the USB-serial link (tun0 on /nbte) */
    unsigned serial_baud;       /* devc-serusb -b, the ESP32 firmware's SERIAL_BAUD */
    char slip_tun[64];          /* the tun device of /nbte, "" = <usb_sock>/dev/tun0 */
    char self[200];             /* netlink-qnx itself (for "slip"), "" = <plugin dir>/netlink-qnx */
    char tool_dir[160];         /* tests and the emulator: take the system tools only from here */
} K;

static char g_dir[200];
static NlPostFn g_post;
static int g_path;
static char g_ssid[40], g_psk[72];
static NlFacts F;
static char g_pan_raw[64];      /* PAN value as the coding shell printed it */
static char g_pan_full[112];    /* GROUP.FUNC for setc / caflist (from getc), else pan_param */
static char g_pan_group[64];
static int g_confirmed;
static char g_status[48];
static long g_next[NL_ACT_CHECK + 1];
static long g_next_probe, g_next_firewall_probe;
static int g_wpa_pid;
static char g_dhcp_ifaces[3][16];   /* interfaces we started dhcp.client for (stopped on reset) */
static int g_checks_at_ip = -1;
static char g_ip_seen[16];
static char g_last_screen[1024];
static char g_out[BIG];
static int g_serial, g_ser_vid, g_ser_did;  /* esp-usb: a USB-serial ESP32 (no CDC network): SLIP over tun0 */
static int g_serusb_pid, g_slip_pid, g_usb_kind_known;

void nl_setup_conf_defaults(void) {
    memset(&K, 0, sizeof K);
    snprintf(K.coding_shell, sizeof K.coding_shell, "/opt/sys/bin/sysetshellevo");
    snprintf(K.pan_param, sizeof K.pan_param, "PAN_PROFILE");
    K.coding_timeout_ms = 20000;
    snprintf(K.bt_iface, sizeof K.bt_iface, "pan");
    snprintf(K.wifi_iface, sizeof K.wifi_iface, "sta,mlan,wlan");
    snprintf(K.wpa_supplicant, sizeof K.wpa_supplicant, "/opt/conn/bin/wpa_supplicant");
    snprintf(K.pf_anchor_bt, sizeof K.pf_anchor_bt, "filter_BT1");
    snprintf(K.pf_anchor_wifi, sizeof K.pf_anchor_wifi, "filter_USB");
    snprintf(K.usb_sock, sizeof K.usb_sock, "/nbte");
    K.usb_instance = 5;
    snprintf(K.esp_addr, sizeof K.esp_addr, "192.168.7.1");
    K.esp_port = 80;
    snprintf(K.esp_path, sizeof K.esp_path, "/nbte/hotspot");
    snprintf(K.esp_local, sizeof K.esp_local, "192.168.7.2");
    K.serial_baud = 921600;
}

int nl_setup_conf_key(const char *k, const char *v) {
#define STR(name, field) if (!strcmp(k, name)) { snprintf(K.field, sizeof K.field, "%s", v); return 1; }
    STR("coding_shell", coding_shell) STR("pan_param", pan_param) STR("pan_on_value", pan_on_value)
    STR("bt_iface", bt_iface) STR("wifi_iface", wifi_iface) STR("wifi_sock", wifi_sock)
    STR("wifi_driver", wifi_driver) STR("wpa_supplicant", wpa_supplicant) STR("pf_anchor_bt", pf_anchor_bt)
    STR("pf_anchor_wifi", pf_anchor_wifi) STR("usb_sock", usb_sock) STR("esp_addr", esp_addr)
    STR("esp_path", esp_path) STR("tool_dir", tool_dir) STR("esp_local", esp_local) STR("slip_tun", slip_tun)
    STR("self", self)
#undef STR
    if (!strcmp(k, "coding_timeout")) { K.coding_timeout_ms = (int)strtol(v, 0, 10) * 1000; return 1; }
    if (!strcmp(k, "usb_instance")) { K.usb_instance = (int)strtol(v, 0, 10); return 1; }
    if (!strcmp(k, "esp_port")) { K.esp_port = (unsigned)strtol(v, 0, 10); return 1; }
    if (!strcmp(k, "serial_baud")) { K.serial_baud = (unsigned)strtol(v, 0, 10); return 1; }
    return 0;
}

/* ---- helpers ------------------------------------------------------------------------------------------------ */
static void status(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_status, sizeof g_status, fmt, ap);
    va_end(ap);
    nl_log("setup: %s", g_status);
}

/* full path of a system tool; four rotating buffers, so two argv arrays can be built side by side */
static const char *tool(const char *name) {
    static const char *const dirs[] = {"/bin", "/sbin", "/usr/bin", "/usr/sbin", "/proc/boot", 0};
    static char paths[4][224];
    static int next;
    char *path = paths[next++ & 3];
    if (K.tool_dir[0]) { snprintf(path, sizeof paths[0], "%s/%s", K.tool_dir, name); return path; }
    for (int i = 0; dirs[i]; i++) {
        snprintf(path, sizeof paths[0], "%s/%s", dirs[i], name);
        if (access(path, X_OK) == 0) return path;
    }
    snprintf(path, sizeof paths[0], "/bin/%s", name);
    return path;
}

static const char *path_sock(void) {
    if (g_path == NL_PATH_ESP_USB) return K.usb_sock;
    if (g_path == NL_PATH_WIFI) return K.wifi_sock;
    return "";
}

static const char *path_anchor(void) {
    if (nl_path_uses_pan(g_path)) return K.pf_anchor_bt;
    if (g_path == NL_PATH_WIFI) return K.pf_anchor_wifi;
    return "";
}

/* run a tool on io-pkt stack `sock`: the "SOCK=..." env entry, or none */
static int run_on(const char *sock, const char *const argv[], const char *input, char *out, int cap, int ms) {
    char env0[48];
    const char *env[2] = {0, 0};
    if (sock && sock[0]) { snprintf(env0, sizeof env0, "SOCK=%s", sock); env[0] = env0; }
    return nl_run(argv, env, input, out, cap, ms);
}

static int spawn_on(const char *sock, const char *const argv[]) {
    char env0[48];
    const char *env[2] = {0, 0};
    if (sock && sock[0]) { snprintf(env0, sizeof env0, "SOCK=%s", sock); env[0] = env0; }
    return nl_spawn(argv, env);
}

static void marker_path(char *dst, int cap) { nl_state_path(dst, cap, "coding-written"); }

static void conf_path(char *dst, int cap) { snprintf(dst, (size_t)cap, "%s/setup.conf", g_dir); }

static void save_conf(void) {
    char path[240], text[256];
    conf_path(path, sizeof path);
    snprintf(text, sizeof text, "path=%s\nssid=%s\npsk=%s\n", nl_path_key(g_path), g_ssid, g_psk);
    if (nl_write_private(path, text) != 0) status("Cannot save setup.conf");
}

static void load_conf(void) {
    char path[240], text[512];
    conf_path(path, sizeof path);
    if (nl_read_file(path, text, sizeof text) < 0) return;
    for (char *line = text; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *eq = strchr(line, '=');
        if (eq) {
            *eq = 0;
            if (!strcmp(line, "path")) g_path = nl_path_parse(eq + 1);
            else if (!strcmp(line, "ssid")) snprintf(g_ssid, sizeof g_ssid, "%s", eq + 1);
            else if (!strcmp(line, "psk")) snprintf(g_psk, sizeof g_psk, "%s", eq + 1);
        }
        line = next;
    }
    memset(text, 0, sizeof text);
}

/* ---- coding ------------------------------------------------------------------------------------------------- */
static int coding(const char *script) {
    const char *argv[] = {K.coding_shell, 0};
    int r = nl_run(argv, 0, script, g_out, sizeof g_out, K.coding_timeout_ms);
    if (r < 0) nl_log("setup: coding shell %s: %s", K.coding_shell, r == -1 ? "timed out" : "cannot start");
    return r;
}

/* getc -> 1 on, 0 off, -1 unreadable; `raw` gets the printed value */
static int coding_get(char *raw, int cap) {
    char script[96];
    snprintf(script, sizeof script, "getc %s\nexit\n", K.pan_param);
    if (coding(script) < 0) return -1;
    int v = nl_coding_value(g_out, K.pan_param, raw, cap);
    if (strchr(K.pan_param, '.')) snprintf(g_pan_full, sizeof g_pan_full, "%s", K.pan_param);
    else if (nl_coding_group(g_out, K.pan_param, g_pan_group, sizeof g_pan_group))
        snprintf(g_pan_full, sizeof g_pan_full, "%s.%s", g_pan_group, K.pan_param);
    if (v < 0) nl_log("setup: getc %s gave no readable value: %.120s", K.pan_param, g_out);
    return v;
}

static int coding_set(const char *value) {
    char script[160];
    snprintf(script, sizeof script, "setc %s=%s\nstore\nexit\n", g_pan_full[0] ? g_pan_full : K.pan_param, value);
    return coding(script);
}

static void read_coding(void) {
    int v = coding_get(g_pan_raw, sizeof g_pan_raw);
    F.coding_error = v < 0;
    F.pan_coded = v;
    if (v >= 0) {                                    /* the screen line is short; the raw value goes to the log */
        nl_log("setup: %s = %s", K.pan_param, g_pan_raw);
        status("PAN profile: %s", v ? "on" : "off");
    }
}

static int save_backup(void) {
    char dir[240], path[280];
    char script[96];
    snprintf(script, sizeof script, "dumpc %s\nexit\n", g_pan_group);   /* the group of the PAN profile */
    if (coding(script) < 0 || strlen(g_out) < 64) return 0;
    snprintf(dir, sizeof dir, "%s/backups", g_dir);
    mkdir(dir, 0700);
    snprintf(path, sizeof path, "%s/coding-%ld.txt", dir, (long)time(0));
    if (nl_write_private(path, g_out) != 0) return 0;
    nl_log("setup: coding backup %s (%d bytes)", path, (int)strlen(g_out));
    snprintf(path, sizeof path, "%s/pan-before.txt", dir);
    if (access(path, F_OK) != 0) {                   /* the value before our first write stays the restore point */
        char line[80];
        snprintf(line, sizeof line, "%s\n", g_pan_raw);
        if (nl_write_private(path, line) != 0) return 0;
    }
    return 1;
}

static int on_value(char *on, int cap) {
    if (K.pan_on_value[0]) { snprintf(on, (size_t)cap, "%s", K.pan_on_value); return 1; }
    if (nl_coding_on_from_off(g_pan_raw, on, cap)) return 1;
    char script[140];
    snprintf(script, sizeof script, "caflist %s.*\nexit\n", g_pan_full[0] ? g_pan_full : K.pan_param);
    if (coding(script) < 0) return 0;
    return nl_coding_on_value(g_out, K.pan_param, on, cap);
}

static void mark_written(void) {
    char path[200];
    marker_path(path, sizeof path);
    nl_write_file(path, "1\n");
}

/* backup -> setc + store -> read back -> rollback when it did not stick */
static void write_coding(void) {
    char on[64], raw[64];
    g_confirmed = 0;                                 /* one attempt per Confirm */
    if (!g_pan_raw[0]) { status("PAN value unknown: not written"); return; }
    if (!save_backup()) { status("Coding backup failed: not written"); return; }
    if (!on_value(on, sizeof on)) { status("No PAN on value: set pan_on_value"); return; }
    nl_log("setup: writing %s=%s (was %s)", K.pan_param, on, g_pan_raw);
    coding_set(on);
    if (coding_get(raw, sizeof raw) == 1) {
        mark_written();
        F.pan_coded = 1;
        snprintf(g_pan_raw, sizeof g_pan_raw, "%s", raw);
        nl_log("setup: %s = %s", K.pan_param, raw);
        status("Coding written: PAN on");
        return;
    }
    coding_set(g_pan_raw);
    F.pan_coded = -1;
    status("Coding did not take: rolled back");
}

/* ---- network ------------------------------------------------------------------------------------------------ */
static int find_iface(const char *text) {
    char list[64];
    snprintf(list, sizeof list, "%s", g_path == NL_PATH_WIFI ? K.wifi_iface :
                                      g_path == NL_PATH_ESP_USB ? "ecm,tun" : K.bt_iface);
    for (char *p = list; p && *p;) {
        char *comma = strchr(p, ',');
        if (comma) *comma++ = 0;
        if (nl_ifconfig_find(text, p, 0, F.iface, sizeof F.iface, F.iface_ip, sizeof F.iface_ip)) return 1;
        p = comma;
    }
    return 0;
}

static int usb_scan(int *bus, int *dev) {
    static char pidin[16384];
    const char *ps[] = {tool("pidin"), "arg", 0};
    const char *usb[] = {tool("usb"), "-v", 0};
    int busy[8];
    nl_run(ps, 0, 0, pidin, sizeof pidin, 3000);
    int nbusy = nl_pidin_usb_busy(pidin, busy, 8);
    if (nl_run(usb, 0, 0, g_out, sizeof g_out, 3000) < 0) return 0;
    if (nl_usb_find_net(g_out, busy, nbusy, bus, dev)) { g_serial = 0; return 1; }
    g_serial = nl_usb_find_serial(g_out, &g_ser_vid, &g_ser_did);
    return 0;
}

/* esp-usb over a USB-serial cable: the pump runs and the link has our address */
static int serial_up(void) { return g_serial && nl_pid_alive(g_slip_pid); }

/* the ESP32 already keeps our hotspot (NVS, survives its restarts): no need to send the password again */
static int esp_has_hotspot(void) {
    char path[200], text[512], want[64];
    if (!g_ssid[0]) return 0;
    nl_state_path(path, sizeof path, "esp-status");
    if (nl_read_file(path, text, sizeof text) <= 0) return 0;
    snprintf(want, sizeof want, " ssid=%s ", g_ssid);
    return strstr(text, want) != 0;
}

/* the ESP32 is already online (wifi=up): it keeps a hotspot of its own, the hotspot steps are done (T39) */
static int esp_online(void) {
    char path[200], text[512];
    nl_state_path(path, sizeof path, "esp-status");
    return nl_read_file(path, text, sizeof text) > 0 && strstr(text, " wifi=up") != 0;
}

/* what the ESP32 reports (the pump keeps its last replies in <state>), shown on the status row */
static void esp_note(void) {
    char path[200], text[512], note[48] = "";
    nl_state_path(path, sizeof path, "esp-status");
    if (nl_read_file(path, text, sizeof text) > 0) {
        const char *ip = strstr(text, " ip=");
        if (strstr(text, "wifi=up") && ip) snprintf(note, sizeof note, "ESP32 online %.*s", (int)strcspn(ip + 4, " "), ip + 4);
        else if (strstr(text, "wifi=connecting")) snprintf(note, sizeof note, "ESP32 joining the hotspot...");
    }
    nl_state_path(path, sizeof path, "esp-scan");
    if (!note[0] && nl_read_file(path, text, sizeof text) > 0) {
        char *list = strchr(text, ':');                  /* "ok scan 2: My iPhone (-48) | Home (-80)" */
        if (list && g_ssid[0] && !strstr(list, g_ssid)) snprintf(note, sizeof note, "ESP32 does not see %s", g_ssid);
        else if (list) snprintf(note, sizeof note, "Seen:%s", list + 1);
    }
    if (note[0] && strcmp(note, g_status)) snprintf(g_status, sizeof g_status, "%s", note);
}

static int firewall_has_rule(void) {
    const char *argv[] = {tool("pfctl"), "-a", path_anchor(), "-s", "rules", 0};
    if (run_on("", argv, 0, g_out, sizeof g_out, 3000) != 0) return 0;
    return nl_pf_has_pass(g_out, F.iface);
}

static void probe(int online, const char *local_ip, int checks) {
    char path[200], sockdir[64];
    const char *ifc[] = {tool("ifconfig"), "-a", 0};
    marker_path(path, sizeof path);
    F.coding_written = access(path, F_OK) == 0;
    snprintf(path, sizeof path, "%s/backups/pan-before.txt", g_dir);
    F.coding_backup = access(path, F_OK) == 0;
    F.hotspot_known = g_ssid[0] && g_psk[0];
    F.iface[0] = F.iface_ip[0] = 0;
    if (run_on(path_sock(), ifc, 0, g_out, sizeof g_out, 3000) == 0) find_iface(g_out);
    if (g_path == NL_PATH_ESP_USB) {
        int bus, dev;
        snprintf(sockdir, sizeof sockdir, "%s/dev/socket", K.usb_sock);
        F.usb_stack = access(sockdir, F_OK) == 0;
        /* a restarted daemon finds /nbte already up and would skip the scan: learn the device kind once anyway,
         * else a serial ESP32 is taken for a CDC one (TCP to 192.168.7.1, no pump) - car run 2026-12-10 */
        if (F.usb_stack && !g_serial && !g_usb_kind_known) g_usb_kind_known = usb_scan(&bus, &dev) || g_serial;
        if (g_serial) F.usb_stack = F.usb_stack && serial_up();
        F.usb_found = F.usb_stack || usb_scan(&bus, &dev) || g_serial;
        if (g_serial && F.usb_stack && !F.esp_told) F.esp_told = esp_has_hotspot();
        if (g_serial && F.usb_stack && esp_online()) F.hotspot_known = F.esp_told = 1;
        if (g_serial && F.usb_stack && !F.online) esp_note();
    }
    if (g_path == NL_PATH_WIFI) F.joined = nl_pid_alive(g_wpa_pid);
    if (!F.iface[0]) F.firewall_open = 0;
    else if (path_anchor()[0] && nl_now_ms() >= g_next_firewall_probe) {
        F.firewall_open = firewall_has_rule();       /* the BT stack may reload its anchor: look again */
        g_next_firewall_probe = nl_now_ms() + FIREWALL_PROBE_MS;
    }
    if (strcmp(g_ip_seen, F.iface_ip)) {             /* a new address: older checks do not count */
        snprintf(g_ip_seen, sizeof g_ip_seen, "%s", F.iface_ip);
        g_checks_at_ip = checks;
    }
    F.online = online && F.iface_ip[0] && local_ip && !strcmp(local_ip, F.iface_ip);
    F.checked = F.iface_ip[0] && checks > g_checks_at_ip;
}

static void start_dhcp(void) {
    static char pidin[16384];
    char flag[24];
    const char *ps[] = {tool("pidin"), "arg", 0};
    int pids[4];
    snprintf(flag, sizeof flag, "-i %s", F.iface);
    nl_run(ps, 0, 0, pidin, sizeof pidin, 3000);
    if (nl_pidin_find(pidin, "dhcp.client", flag, pids, 4)) { status("dhcp.client runs on %s", F.iface); return; }
    /* -n: keep the head unit's own resolver settings; NetLink and its consumers query DNS servers directly */
    const char *argv[] = {tool("dhcp.client"), "-i", F.iface, "-n", 0};
    if (spawn_on(path_sock(), argv) < 0) { status("Cannot start dhcp.client"); return; }
    for (int i = 0; i < 3; i++) {
        if (!strcmp(g_dhcp_ifaces[i], F.iface)) break;
        if (!g_dhcp_ifaces[i][0]) { snprintf(g_dhcp_ifaces[i], sizeof g_dhcp_ifaces[i], "%s", F.iface); break; }
    }
    status("dhcp.client started on %s", F.iface);
}

static void orig_path(char *dst, int cap, const char *anchor) {
    char name[64];
    snprintf(name, sizeof name, "pf-%s.orig", anchor);
    nl_state_path(dst, cap, name);
}

/* the anchor's rules plus ours; what was there before is kept in RAM for reset */
static void open_firewall(void) {
    static char rules[16384];
    char orig[200], file[200], ours[48];
    const char *anchor = path_anchor();
    const char *show[] = {tool("pfctl"), "-a", anchor, "-s", "rules", 0};
    if (run_on("", show, 0, g_out, sizeof g_out, 3000) != 0) { status("pfctl cannot read %s", anchor); return; }
    nl_pf_rules_only(g_out, rules, sizeof rules - 64);
    orig_path(orig, sizeof orig, anchor);
    if (access(orig, F_OK) != 0) nl_write_private(orig, rules);
    snprintf(ours, sizeof ours, OUR_RULE, F.iface);
    snprintf(rules + strlen(rules), 64, "%s", ours);
    nl_state_path(file, sizeof file, "pf-load.rules");
    nl_write_private(file, rules);
    const char *load[] = {tool("pfctl"), "-a", anchor, "-f", file, 0};
    int r = run_on("", load, 0, g_out, sizeof g_out, 3000);
    unlink(file);
    F.firewall_open = r == 0 && firewall_has_rule();
    if (F.firewall_open) status("Firewall: %s open in %s", F.iface, anchor);
    else status("pfctl failed (%d) for %s", r, anchor);
}

static void restore_firewall(const char *anchor) {
    char orig[200];
    if (!anchor[0]) return;
    orig_path(orig, sizeof orig, anchor);
    if (access(orig, F_OK) != 0) return;
    const char *load[] = {tool("pfctl"), "-a", anchor, "-f", orig, 0};
    const char *flush[] = {tool("pfctl"), "-a", anchor, "-F", "rules", 0};
    char text[64];
    int r = nl_read_file(orig, text, sizeof text) > 0 ? run_on("", load, 0, 0, 0, 3000) : run_on("", flush, 0, 0, 0, 3000);
    nl_log("setup: anchor %s restored (%d)", anchor, r);
    unlink(orig);
}

/* /dev/serusbN of the USB-serial driver, "" none */
static int find_serusb(char *tty, int cap) {
    char dir[200];
    snprintf(dir, sizeof dir, "%s/dev", K.tool_dir[0] ? K.tool_dir : "");
    DIR *d = opendir(dir);
    void *ent;
    tty[0] = 0;
    if (!d) return 0;
    while ((ent = readdir(d))) {
        const char *name = qm_dirent_name(ent);
        if (!strncmp(name, "serusb", 6)) { snprintf(tty, (size_t)cap, "%s/%s", dir, name); break; }
    }
    closedir(d);
    return tty[0] != 0;
}

/* One piece per call, the next tick does the next: USB-serial driver, our io-pkt stack /nbte, tun0 with the link
 * addresses and the default route to the ESP32, then the pump (netlink-qnx slip) between the serial port and tun0. */
static void start_serial(void) {
    char tty[96], arg[48], baud[16], inst[12], prefix[48], sockdir[64], tun[96], self[224];
    if (!find_serusb(tty, sizeof tty)) {
        if (nl_pid_alive(g_serusb_pid)) { status("Waiting for the USB serial port"); return; }
        snprintf(arg, sizeof arg, "vid=0x%04x,did=0x%04x", g_ser_vid, g_ser_did);
        snprintf(baud, sizeof baud, "-b%u", K.serial_baud);
        const char *drv[] = {tool("devc-serusb"), "-E", "-F", baud, "-d", arg, 0};
        g_serusb_pid = nl_spawn(drv, 0);
        if (g_serusb_pid < 0) status("Cannot start devc-serusb");
        else status("USB serial %04x:%04x", g_ser_vid, g_ser_did);
        return;
    }
    snprintf(sockdir, sizeof sockdir, "%s/dev/socket", K.usb_sock);
    if (access(sockdir, F_OK) != 0) {
        snprintf(inst, sizeof inst, "-i%d", K.usb_instance);
        snprintf(prefix, sizeof prefix, "prefix=%s", K.usb_sock);
        const char *pkt[] = {tool("io-pkt-v4-hc"), inst, "-ptcpip", prefix, 0};
        if (nl_spawn(pkt, 0) < 0) status("Cannot start io-pkt");
        else status("Network stack %s started", K.usb_sock);
        return;
    }
    const char *show[] = {tool("ifconfig"), "tun0", 0};
    const char *create[] = {tool("ifconfig"), "tun0", "create", 0};
    const char *addr[] = {tool("ifconfig"), "tun0", K.esp_local, K.esp_addr, "netmask", "255.255.255.252", "up", 0};
    const char *route[] = {tool("route"), "add", "default", K.esp_addr, 0};
    if (run_on(K.usb_sock, show, 0, 0, 0, 3000) != 0) run_on(K.usb_sock, create, 0, g_out, sizeof g_out, 3000);
    run_on(K.usb_sock, addr, 0, g_out, sizeof g_out, 3000);
    run_on(K.usb_sock, route, 0, g_out, sizeof g_out, 3000);         /* "exists" on the second pass is fine */
    if (K.slip_tun[0]) snprintf(tun, sizeof tun, "%s", K.slip_tun);
    else snprintf(tun, sizeof tun, "%s/dev/tun0", K.usb_sock);
    if (access(tun, F_OK) != 0) { status("No %s", tun); return; }
    if (nl_pid_alive(g_slip_pid)) return;
    if (K.self[0]) snprintf(self, sizeof self, "%s", K.self);
    else snprintf(self, sizeof self, "%s/netlink-qnx", g_dir);
    char state[200];
    nl_state_path(state, sizeof state, "");
    if (state[0] && state[strlen(state) - 1] == '/') state[strlen(state) - 1] = 0;
    const char *pump[] = {self, "slip", "--tty", tty, "--tun", tun, "--state", state, 0};
    g_slip_pid = nl_spawn(pump, 0);
    if (g_slip_pid < 0) status("Cannot start the SLIP pump");
    else status("ESP32 link %s <-> %s", tty, tun);
}

static void start_usb_stack(void) {
    int bus, dev;
    char inst[12], devarg[80], prefix[48];
    if (!usb_scan(&bus, &dev)) {
        if (g_serial) start_serial();
        else status("No free USB network device");
        return;
    }
    snprintf(inst, sizeof inst, "-i%d", K.usb_instance);
    snprintf(devarg, sizeof devarg, "path=/dev/io-usb/io-usb,busnum=%d,devnum=%d", bus, dev);
    snprintf(prefix, sizeof prefix, "prefix=%s", K.usb_sock);
    const char *argv[] = {tool("io-pkt-v4-hc"), inst, "-d", "/lib/devnp-ecm.so", devarg, "-ptcpip", prefix, 0};
    if (nl_spawn(argv, 0) < 0) { status("Cannot start io-pkt"); return; }
    status("USB network %s: bus %d dev %d", K.usb_sock, bus, dev);
}

/* over the serial link: the pump sends <state>/esp-cmd as a 'C' frame and keeps the reply in <state>/esp-reply */
static void tell_esp_serial(void) {
    char reply_path[200], cmd_path[200], reply[256], cmd[200];
    nl_state_path(reply_path, sizeof reply_path, "esp-reply");
    nl_state_path(cmd_path, sizeof cmd_path, "esp-cmd");
    if (nl_read_file(reply_path, reply, sizeof reply) > 0 && strstr(reply, "ok wifi")) {
        F.esp_told = 1;
        unlink(reply_path);
        status("ESP32 has the hotspot");
        return;
    }
    unlink(reply_path);
    snprintf(cmd, sizeof cmd, "wifi \"%s\" \"%s\"", g_ssid, g_psk);
    int ok = nl_write_private(cmd_path, cmd) == 0;
    memset(cmd, 0, sizeof cmd);
    status(ok ? "Sending the hotspot to the ESP32" : "Cannot write esp-cmd");
}

static void tell_esp(void) {
    char ssid[128], psk[200], body[360], err[64] = "";
    if (g_serial) { tell_esp_serial(); return; }
    if (!g_post) { status("No HTTP client"); return; }
    nl_form_encode(g_ssid, ssid, sizeof ssid);
    nl_form_encode(g_psk, psk, sizeof psk);
    snprintf(body, sizeof body, "ssid=%s&psk=%s", ssid, psk);
    F.esp_told = g_post(K.usb_sock, K.esp_addr, K.esp_port, K.esp_path, body, err, sizeof err);
    memset(body, 0, sizeof body);
    memset(psk, 0, sizeof psk);
    if (F.esp_told) status("ESP32 has the hotspot");
    else status("ESP32: %s", err);
}

static void join_hotspot(void) {
    char conf[512], path[200];
    if (nl_pid_alive(g_wpa_pid)) return;
    if (!F.iface[0]) {
        nl_log("setup: none of the Wi-Fi client interfaces %s is up", K.wifi_iface);
        status("No Wi-Fi client found");
        return;
    }
    if (nl_wpa_conf(g_ssid, g_psk, conf, sizeof conf) < 0) { status("Hotspot name or password invalid"); return; }
    nl_state_path(path, sizeof path, "wpa.conf");
    int ok = nl_write_private(path, conf) == 0;
    memset(conf, 0, sizeof conf);
    if (!ok) { status("Cannot write wpa.conf"); return; }
    const char *argv[8] = {K.wpa_supplicant, "-i", F.iface, "-c", path, 0, 0, 0};
    if (K.wifi_driver[0]) { argv[5] = "-D"; argv[6] = K.wifi_driver; }
    g_wpa_pid = spawn_on(K.wifi_sock, argv);
    if (g_wpa_pid < 0) status("Cannot start wpa_supplicant");
    else status("wpa_supplicant on %s", F.iface);
}

/* undo the runtime changes of the current path */
static void reset(void) {
    static char pidin[16384];
    char path[200], flag[24];
    const char *ps[] = {tool("pidin"), "arg", 0};
    int pids[8];
    nl_pid_stop(g_wpa_pid);
    g_wpa_pid = 0;
    nl_state_path(path, sizeof path, "wpa.conf");
    unlink(path);
    nl_run(ps, 0, 0, pidin, sizeof pidin, 3000);
    for (int i = 0; i < 3; i++) {
        if (!g_dhcp_ifaces[i][0]) continue;
        snprintf(flag, sizeof flag, "-i %s", g_dhcp_ifaces[i]);
        int n = nl_pidin_find(pidin, "dhcp.client", flag, pids, 8);
        for (int j = 0; j < n; j++) nl_pid_stop(pids[j]);
        g_dhcp_ifaces[i][0] = 0;
    }
    char prefix[48];
    snprintf(prefix, sizeof prefix, "prefix=%s", K.usb_sock);
    nl_pid_stop(g_slip_pid);
    g_slip_pid = 0;
    int n = nl_pidin_find(pidin, "io-pkt", prefix, pids, 8);
    for (int j = 0; j < n; j++) nl_pid_stop(pids[j]);
    nl_pid_stop(g_serusb_pid);
    g_serusb_pid = 0;
    g_serial = g_usb_kind_known = 0;
    nl_state_path(path, sizeof path, "esp-cmd");
    unlink(path);
    restore_firewall(K.pf_anchor_bt);
    restore_firewall(K.pf_anchor_wifi);
    nl_log("setup: reset (%s)", nl_path_key(g_path));
}

static void restore_coding(void) {
    char path[240], before[80], raw[64];
    snprintf(path, sizeof path, "%s/backups/pan-before.txt", g_dir);
    if (nl_read_file(path, before, sizeof before) <= 0) { status("No coding backup to restore"); return; }
    nl_trim(before);
    coding_set(before);
    int v = coding_get(raw, sizeof raw);
    if (v >= 0 && !strcmp(raw, before)) {
        mark_written();
        nl_log("setup: %s = %s", K.pan_param, raw);
        status("Coding restored: PAN %s", v ? "on" : "off");
    } else {
        status("Restore did not take (see log)");
    }
    F.pan_coded = -1;
}

/* ---- requests from the HMI ---------------------------------------------------------------------------------- */
static void choose(int path) {
    if (g_path != NL_PATH_NONE) reset();
    g_path = path;
    nl_facts_init(&F);
    g_confirmed = 0;
    memset(g_next, 0, sizeof g_next);
    g_next_probe = g_next_firewall_probe = 0;
    g_ip_seen[0] = 0;
    g_status[0] = 0;
    save_conf();
    nl_log("setup: path %s", nl_path_key(path));
}

static void handle_request(void) {
    char path[200], text[256];
    nl_state_path(path, sizeof path, "setup-request");
    if (nl_read_file(path, text, sizeof text) < 0) return;
    unlink(path);
    char *arg = strchr(text, '\n');
    if (arg) *arg++ = 0;
    nl_trim(text);
    if (!strncmp(text, "path ", 5)) {
        choose(nl_path_parse(text + 5));
    } else if (!strcmp(text, "confirm")) {
        g_confirmed = 1;
        g_next[NL_ACT_WRITE_CODING] = 0;
    } else if (!strcmp(text, "retry")) {               /* Try again: the current step's action now */
        memset(g_next, 0, sizeof g_next);
        g_status[0] = 0;
    } else if (!strcmp(text, "reset")) {
        choose(NL_PATH_NONE);
    } else if (!strcmp(text, "restore-coding")) {
        choose(NL_PATH_NONE);
        restore_coding();
    } else if (!strcmp(text, "hotspot") && arg) {
        char *pass = strchr(arg, '\n'), conf[512];
        if (pass) *pass++ = 0;
        if (pass) nl_trim(pass);
        if (!pass || nl_wpa_conf(arg, pass, conf, sizeof conf) < 0) {
            status("Hotspot: name 1-32, password 8-63");
        } else {
            snprintf(g_ssid, sizeof g_ssid, "%s", arg);
            snprintf(g_psk, sizeof g_psk, "%s", pass);
            F.esp_told = 0;
            if (nl_pid_alive(g_wpa_pid)) { nl_pid_stop(g_wpa_pid); g_wpa_pid = 0; }    /* rejoin with the new one */
            save_conf();
            status("Hotspot saved: %s", g_ssid);
        }
        memset(conf, 0, sizeof conf);
    } else {
        nl_log("setup: unknown request '%s'", text);
    }
    memset(text, 0, sizeof text);
    g_next_probe = 0;
}

/* ---- loop --------------------------------------------------------------------------------------------------- */
void nl_setup_start(const char *plugin_dir, NlPostFn post) {
    snprintf(g_dir, sizeof g_dir, "%s", plugin_dir);
    g_post = post;
    nl_facts_init(&F);
    load_conf();
    if (g_path != NL_PATH_NONE) nl_log("setup: reapplying %s", nl_path_key(g_path));
}

static long retry_ms(int action) {
    switch (action) {
    case NL_ACT_READ_CODING: return 30000;
    case NL_ACT_DHCP: return 30000;
    case NL_ACT_JOIN: return 20000;
    case NL_ACT_CHECK: return 20000;
    default: return 15000;
    }
}

static void write_screen(const NlPlan *p) {
    char text[1024], path[200];
    nl_setup_screen(g_path, p, F.coding_backup, g_status, text, sizeof text);
    if (!strcmp(text, g_last_screen)) return;
    snprintf(g_last_screen, sizeof g_last_screen, "%s", text);
    nl_state_path(path, sizeof path, "setup.txt");
    nl_write_file(path, text);
}

int nl_setup_tick(int online, const char *local_ip, int checks) {
    NlPlan p;
    int want_check = 0;
    handle_request();
    long now = nl_now_ms();
    if (g_path != NL_PATH_NONE && now >= g_next_probe) {
        probe(online, local_ip, checks);
        g_next_probe = now + PROBE_MS;
    }
    nl_setup_plan(g_path, &F, g_confirmed, &p);
    if (!p.needs_confirm) g_confirmed = 0;
    if (g_path != NL_PATH_NONE && p.action && now >= g_next[p.action]) {
        g_next[p.action] = now + retry_ms(p.action);
        switch (p.action) {
        case NL_ACT_READ_CODING: read_coding(); break;
        case NL_ACT_WRITE_CODING: write_coding(); break;
        case NL_ACT_USB_STACK: start_usb_stack(); break;
        case NL_ACT_TELL_ESP: tell_esp(); break;
        case NL_ACT_JOIN: join_hotspot(); break;
        case NL_ACT_DHCP: start_dhcp(); break;
        case NL_ACT_FIREWALL: open_firewall(); break;
        case NL_ACT_CHECK: want_check = 1; break;
        }
        g_next_probe = 0;                            /* see the result on the next tick */
        nl_setup_plan(g_path, &F, g_confirmed, &p);
    }
    write_screen(&p);
    return want_check;
}

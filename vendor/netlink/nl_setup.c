/* nl_setup.c - steps of the four internet paths and parsers for the tool output; see nl_setup.h. */
#include "qnxmini.h"
#include "nl_setup.h"

static const char *const kKeys[NL_PATH_COUNT] = {"none", "bt-phone", "wifi", "esp-usb", "esp-bt"};
static const char *const kTitles[NL_PATH_COUNT] = {"No setup", "iPhone via Bluetooth", "iPhone Wi-Fi hotspot",
                                                   "ESP32 via USB", "ESP32 via Bluetooth"};

const char *nl_path_key(int path) { return path > 0 && path < NL_PATH_COUNT ? kKeys[path] : kKeys[0]; }
const char *nl_path_title(int path) { return path > 0 && path < NL_PATH_COUNT ? kTitles[path] : kTitles[0]; }

int nl_path_parse(const char *key) {
    for (int i = 1; key && i < NL_PATH_COUNT; i++)
        if (!strcmp(key, kKeys[i])) return i;
    return NL_PATH_NONE;
}

int nl_path_uses_pan(int path) { return path == NL_PATH_BT_PHONE || path == NL_PATH_ESP_BT; }
int nl_path_needs_hotspot(int path) { return path == NL_PATH_WIFI || path == NL_PATH_ESP_USB; }

void nl_facts_init(NlFacts *f) {
    memset(f, 0, sizeof *f);
    f->pan_coded = -1;
}

/* ---- plans -------------------------------------------------------------------------------------------------- */
/* Steps are added in order; the first one not done is the current step and decides the action and the hints. */
typedef struct {
    NlPlan *p;
    int found;                  /* the current step has been reached */
} Builder;

/* -> 1 when this step is the current one (the caller then fills action and hints) */
static int step(Builder *b, const char *label, int done) {
    NlPlan *p = b->p;
    if (p->nsteps >= NL_SETUP_MAX_STEPS) return 0;
    int i = p->nsteps++;
    p->label[i] = label;
    if (b->found) { p->state[i] = NL_STEP_TODO; return 0; }
    if (done) { p->state[i] = NL_STEP_OK; return 0; }
    p->state[i] = NL_STEP_NOW;
    p->current = i;
    b->found = 1;
    return 1;
}

static void hints(NlPlan *p, const char *first, const char *second) {
    p->hint[0] = first;
    p->hint[1] = second;
}

static const char *const kWait = "Automatic, please wait...";

static void coding_step(Builder *b, const NlFacts *f, int confirmed) {
    NlPlan *p = b->p;
    if (!step(b, "Coding: Bluetooth PAN", f->pan_coded == 1 && !f->coding_written)) return;
    if (f->coding_written) {
        hints(p, "Coded. Restart the head unit:", "hold the volume knob ~30 s");
    } else if (f->pan_coded < 0) {
        p->action = NL_ACT_READ_CODING;
        if (f->coding_error) {
            hints(p, "Could not read the coding.", "Press Try again");
            p->user = NL_USER_RETRY;
        } else {
            hints(p, "Reading the coding...", 0);
        }
    } else {
        p->needs_confirm = 1;
        if (confirmed) {
            p->action = NL_ACT_WRITE_CODING;
            hints(p, "Writing the coding...", "A backup is saved first");
        } else {
            hints(p, "Needs one coding change (PAN).", "Backed up first, can be undone");
            p->user = NL_USER_CODING;
        }
    }
}

static void address_step(Builder *b, const NlFacts *f) {
    if (!step(b, "Get an address", f->iface_ip[0] != 0)) return;
    b->p->action = NL_ACT_DHCP;
    hints(b->p, kWait, 0);
}

static void firewall_step(Builder *b, const NlFacts *f) {
    if (!step(b, "Open the firewall", f->firewall_open || f->online)) return;
    b->p->action = NL_ACT_FIREWALL;
    hints(b->p, kWait, 0);
}

static void internet_step(Builder *b, const NlFacts *f, const char *fail1, const char *fail2) {
    if (!step(b, "Check the internet", f->online)) return;
    b->p->action = NL_ACT_CHECK;
    if (f->checked) {
        hints(b->p, fail1, fail2);
        b->p->user = NL_USER_RETRY;
    } else {
        hints(b->p, "Checking the internet...", 0);
    }
}

static void hotspot_step(Builder *b, const NlFacts *f) {
    if (!step(b, "Choose the hotspot", f->hotspot_known)) return;
    hints(b->p, "Turn on the iPhone hotspot,", "choose it, type the password");
    b->p->user = NL_USER_HOTSPOT;
}

static void plan_pan(Builder *b, const NlFacts *f, int confirmed, int esp) {
    coding_step(b, f, confirmed);
    if (step(b, esp ? "Connect the ESP32" : "Connect the iPhone", f->iface[0] != 0)) {
        if (esp) hints(b->p, "Power on the ESP32 NBTE-Link,", "pair it in Mobile devices");
        else hints(b->p, "iPhone: Personal Hotspot on,", "then pair in Mobile devices");
    }
    address_step(b, f);
    firewall_step(b, f);
    internet_step(b, f, "No internet over Bluetooth:", esp ? "is the ESP32 online?" : "is mobile data on?");
}

static void plan_wifi(Builder *b, const NlFacts *f) {
    hotspot_step(b, f);
    if (step(b, "Join the hotspot", f->joined)) {
        b->p->action = NL_ACT_JOIN;
        hints(b->p, "Joining the iPhone hotspot...", "Wrong password? Enter it again");
        b->p->user = NL_USER_HOTSPOT;
    }
    address_step(b, f);
    firewall_step(b, f);
    internet_step(b, f, "No internet over Wi-Fi:", "is mobile data on?");
}

static void plan_esp_usb(Builder *b, const NlFacts *f) {
    if (step(b, "Plug in the ESP32", f->usb_found)) hints(b->p, "Plug the ESP32 into a car", "USB port");
    if (step(b, "Start the USB network", f->usb_stack)) {
        b->p->action = NL_ACT_USB_STACK;
        hints(b->p, kWait, 0);
    }
    address_step(b, f);
    hotspot_step(b, f);
    if (step(b, "Send it to the ESP32", f->esp_told)) {
        b->p->action = NL_ACT_TELL_ESP;
        hints(b->p, kWait, 0);
    }
    internet_step(b, f, "ESP32 has no internet: is the", "iPhone hotspot on?");
}

void nl_setup_plan(int path, const NlFacts *f, int confirmed, NlPlan *p) {
    memset(p, 0, sizeof *p);
    Builder b = {p, 0};
    switch (path) {
    case NL_PATH_BT_PHONE: plan_pan(&b, f, confirmed, 0); break;
    case NL_PATH_ESP_BT: plan_pan(&b, f, confirmed, 1); break;
    case NL_PATH_WIFI: plan_wifi(&b, f); break;
    case NL_PATH_ESP_USB: plan_esp_usb(&b, f); break;
    default: hints(p, "Choose how the internet comes in", 0); break;     /* row 2: the status */
    }
    if (!b.found) {
        p->current = p->nsteps;
        if (p->nsteps) hints(p, "Kept after a restart.", 0);
    }
}

static const char *user_key(int user) {
    switch (user) {
    case NL_USER_CODING: return "coding";
    case NL_USER_HOTSPOT: return "hotspot";
    case NL_USER_RETRY: return "retry";
    default: return "";
    }
}

int nl_setup_screen(int path, const NlPlan *p, int can_undo, const char *status, char *out, int cap) {
    static const char *const marks[] = {"--", ">>", "ok", "!!"};
    if (!status) status = "";
    int k = snprintf(out, (size_t)cap, "%s\n", nl_path_title(path));
    for (int i = 0; i < NL_SETUP_MAX_STEPS && k < cap; i++) {
        if (i < p->nsteps) k += snprintf(out + k, (size_t)(cap - k), "%s %s\n", marks[p->state[i]], p->label[i]);
        else k += snprintf(out + k, (size_t)(cap - k), "\n");
    }
    if (k < cap) k += snprintf(out + k, (size_t)(cap - k), "%s\n%s\n%s\n", p->hint[0] ? p->hint[0] : "",
                               p->hint[1] ? p->hint[1] : status, status);
    if (k < cap) {
        if (!p->nsteps) k += snprintf(out + k, (size_t)(cap - k), "No path chosen\n");
        else if (p->current >= p->nsteps) k += snprintf(out + k, (size_t)(cap - k), "Done: the internet works\n");
        else k += snprintf(out + k, (size_t)(cap - k), "Step %d/%d: %s\n", p->current + 1, p->nsteps,
                           p->label[p->current]);
    }
    if (k < cap) k += snprintf(out + k, (size_t)(cap - k), "%s\n%s\n", user_key(p->user), can_undo ? "undo" : "");
    return k < cap ? k : cap - 1;
}

/* ---- tool output -------------------------------------------------------------------------------------------- */
static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int contains_ci(const char *s, const char *word) {
    for (; *s; s++) {
        int i = 0;
        while (word[i] && lower((unsigned char)s[i]) == word[i]) i++;
        if (!word[i]) return 1;
    }
    return 0;
}

static int equals_ci(const char *s, const char *word) {
    while (*s && *word && lower((unsigned char)*s) == *word) { s++; word++; }
    return !*s && !*word;
}

/* 1 on, 0 off, -1 unclear */
static int classify(const char *v) {
    static const char *const off_words[] = {"nicht", "not_", "not ", "inactive", "deaktiv", "disabled", 0};
    static const char *const off_values[] = {"0", "00", "0x0", "0x00", "off", "no", "false", 0};
    static const char *const on_values[] = {"1", "01", "0x1", "0x01", "on", "yes", "true", 0};
    for (int i = 0; off_words[i]; i++) if (contains_ci(v, off_words[i])) return 0;
    for (int i = 0; off_values[i]; i++) if (equals_ci(v, off_values[i])) return 0;
    for (int i = 0; on_values[i]; i++) if (equals_ci(v, on_values[i])) return 1;
    if (contains_ci(v, "aktiv") || contains_ci(v, "active") || contains_ci(v, "enabled") || contains_ci(v, "va_"))
        return 1;
    return -1;
}

static int is_command_echo(const char *line, const char *at) {
    static const char *const cmds[] = {"getc", "setc", "caflist", "dumpc", 0};
    for (int i = 0; cmds[i]; i++) {
        const char *c = strstr(line, cmds[i]);
        if (c && c < at) return 1;
    }
    return 0;
}

/* "  KEY: value" of sysetshellevo's getc block -> value (trimmed) or 0 */
static const char *block_field(char *line, const char *key) {
    while (*line == ' ' || *line == '\t') line++;
    size_t k = strlen(key);
    if (strncmp(line, key, k) || line[k] != ':') return 0;
    char *v = line + k + 1;
    while (*v == ' ' || *v == '\t') v++;
    int n = (int)strlen(v);
    while (n && (v[n - 1] == '\r' || v[n - 1] == ' ' || v[n - 1] == '\t')) v[--n] = 0;
    return v;
}

/* the block of `name` (" NAME: group / FUNC: name / ... / VALUE: x"): -> 1 found, group and value copied */
static int coding_block(const char *text, const char *name, char *group, int gcap, char *value, int vcap) {
    char cur_group[64] = "";
    int in_block = 0;
    for (const char *line = text; line && *line;) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        char buf[256];
        const char *v;
        if (len >= sizeof buf) len = sizeof buf - 1;
        memcpy(buf, line, len);
        buf[len] = 0;
        line = end ? end + 1 : 0;
        if ((v = block_field(buf, "NAME"))) { snprintf(cur_group, sizeof cur_group, "%s", v); in_block = 0; }
        else if ((v = block_field(buf, "FUNC"))) in_block = !strcmp(v, name);
        else if (in_block && (v = block_field(buf, "VALUE")) && *v) {
            if (group) snprintf(group, (size_t)gcap, "%s", cur_group);
            if (value) snprintf(value, (size_t)vcap, "%s", v);
            return 1;
        }
    }
    return 0;
}

int nl_coding_group(const char *text, const char *name, char *group, int cap) {
    char value[64];
    group[0] = 0;
    return coding_block(text, name, group, cap, value, sizeof value) && group[0];
}

int nl_coding_value(const char *text, const char *name, char *raw, int cap) {
    size_t nlen = strlen(name);
    char value[64];
    if (coding_block(text, name, 0, 0, value, sizeof value)) {
        if (raw) snprintf(raw, (size_t)cap, "%s", value);
        return classify(value);
    }
    for (const char *line = text; line && *line;) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        char buf[256];
        if (len >= sizeof buf) len = sizeof buf - 1;
        memcpy(buf, line, len);
        buf[len] = 0;
        line = end ? end + 1 : 0;
        char *at = strstr(buf, name);
        if (!at || is_command_echo(buf, at)) continue;
        if (at > buf && (at[-1] == '_' || (at[-1] >= 'A' && at[-1] <= 'Z'))) continue;    /* another parameter */
        char *v = at + nlen;
        if (*v == '_' || (*v >= 'A' && *v <= 'Z')) continue;
        while (*v == ' ' || *v == '\t') v++;
        if (*v == '=' || *v == ':') v++;
        while (*v == ' ' || *v == '\t' || *v == '"' || *v == '\'') v++;
        int n = (int)strlen(v);
        while (n && (v[n - 1] == '\r' || v[n - 1] == ' ' || v[n - 1] == '\t' || v[n - 1] == '"' || v[n - 1] == '\'')) v[--n] = 0;
        if (!n) continue;
        if (raw) snprintf(raw, (size_t)cap, "%s", v);
        return classify(v);
    }
    if (raw && cap) raw[0] = 0;
    return -1;
}

static int is_sep(int c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',' || c == ';' || c == '=' || c == ':' ||
           c == '(' || c == ')' || c == '"' || c == '\'' || c == '<' || c == '>' || c == '[' || c == ']';
}

int nl_coding_on_value(const char *text, const char *name, char *out, int cap) {
    char fallback[48] = "";
    size_t nlen = strlen(name);
    for (const char *s = text; *s;) {
        while (*s && is_sep((unsigned char)*s)) s++;
        const char *start = s;
        while (*s && !is_sep((unsigned char)*s)) s++;
        size_t len = (size_t)(s - start);
        char tok[64];
        if (!len || len >= sizeof tok) continue;
        memcpy(tok, start, len);
        tok[len] = 0;
        if (classify(tok) == 0 || !strcmp(tok, name)) continue;
        char *at = strstr(tok, name);
        if (at && at[nlen] == '.' && at[nlen + 1] && classify(at + nlen + 1) == 1) {   /* caflist GROUP.FUNC.AKTIV */
            snprintf(out, (size_t)cap, "%s", at + nlen + 1);
            return 1;
        }
        if (at && at > tok && at[-1] != '.' && !at[nlen]) {       /* "va_PAN_PROFILE", not "GROUP.PAN_PROFILE" */
            snprintf(out, (size_t)cap, "%s", tok);
            return 1;
        }
        if (!fallback[0] && (equals_ci(tok, "aktiv") || equals_ci(tok, "active")))
            snprintf(fallback, sizeof fallback, "%s", tok);
    }
    if (!fallback[0]) return 0;
    snprintf(out, (size_t)cap, "%s", fallback);
    return 1;
}

int nl_ifconfig_find(const char *text, const char *prefix, const char *skip, char *name, int ncap, char *ip, int icap) {
    size_t plen = strlen(prefix);
    int found = 0;
    name[0] = ip[0] = 0;
    for (const char *line = text; line && *line;) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        if (line[0] != ' ' && line[0] != '\t' && len) {             /* "pan0: flags=..." starts an interface */
            if (found) break;
            const char *colon = memchr(line, ':', len);
            size_t nl = colon ? (size_t)(colon - line) : 0;
            if (nl && nl < (size_t)ncap && !strncmp(line, prefix, plen)) {
                char cand[32];
                snprintf(cand, sizeof cand, "%.*s", (int)nl, line);
                if (!skip || strcmp(cand, skip)) {
                    snprintf(name, (size_t)ncap, "%s", cand);
                    found = 1;
                }
            }
        } else if (found) {
            const char *in = strstr(line, "inet ");
            if (in && in < line + len && !ip[0]) {
                in += 5;
                int i = 0;
                while (i + 1 < icap && ((in[i] >= '0' && in[i] <= '9') || in[i] == '.')) { ip[i] = in[i]; i++; }
                ip[i] = 0;
            }
        }
        line = end ? end + 1 : 0;
    }
    return found;
}

/* "Key   : 0x02 (...)" -> the number after the colon when the line starts with `key`, else -1 */
static long field(const char *line, const char *key) {
    line += strspn(line, " \t");
    if (strncmp(line, key, strlen(key))) return -1;
    const char *c = strchr(line, ':');
    return c ? strtol(c + 1, 0, 0) : -1;
}

static int is_net_device(long cls, long vendor) { return cls == 0x02 || cls == 0xef || vendor == 0x303a; }

static int is_busy(int bus, int dev, const int *busy, int nbusy) {
    for (int i = 0; i < nbusy; i++) if (busy[i] == NL_USB_ID(bus, dev)) return 1;
    return 0;
}

int nl_usb_find_net(const char *text, const int *busy, int nbusy, int *bus, int *dev) {
    int cur_bus = 0, cur_dev = -1;
    long vendor = -1, cls = -1;
    for (const char *line = text; line;) {
        const char *end = strchr(line, '\n');
        char buf[160];
        size_t len = end ? (size_t)(end - line) : strlen(line);
        if (len >= sizeof buf) len = sizeof buf - 1;
        memcpy(buf, line, len);
        buf[len] = 0;
        line = end ? end + 1 : 0;
        long address = field(buf, "Device Address");
        int new_bus = !strncmp(buf, "USB ", 4);
        if (address >= 0 || new_bus || !line) {                /* the previous device is complete */
            if (cur_dev >= 0 && !is_busy(cur_bus, cur_dev, busy, nbusy) && is_net_device(cls, vendor)) {
                *bus = cur_bus;
                *dev = cur_dev;
                return 1;
            }
            vendor = cls = -1;
            cur_dev = (int)address;
            if (new_bus) cur_bus = (int)strtol(buf + 4, 0, 10);
            continue;
        }
        if (field(buf, "Vendor") >= 0) vendor = field(buf, "Vendor");
        else if (field(buf, "Class") >= 0) cls = field(buf, "Class");
    }
    return 0;
}

int nl_usb_find_serial(const char *text, int *vendor, int *product) {
    long v = -1, pr = -1;
    for (const char *line = text; line;) {
        const char *end = strchr(line, '\n');
        char buf[160];
        size_t len = end ? (size_t)(end - line) : strlen(line);
        if (len >= sizeof buf) len = sizeof buf - 1;
        memcpy(buf, line, len);
        buf[len] = 0;
        line = end ? end + 1 : 0;
        if (field(buf, "Device Address") >= 0 || !strncmp(buf, "USB ", 4)) v = pr = -1;
        else if (field(buf, "Vendor") >= 0) v = field(buf, "Vendor");
        else if (field(buf, "Product") >= 0) pr = field(buf, "Product");
        if (pr >= 0 && (v == 0x10c4 || v == 0x1a86 || v == 0x0403)) {
            *vendor = (int)v;
            *product = (int)pr;
            return 1;
        }
    }
    return 0;
}

int nl_slip_encode(int kind, const unsigned char *in, int n, unsigned char *out, int cap) {
    int k = 0;
    if (cap < 3) return -1;
    out[k++] = 0xC0;
    for (int i = -1; i < n; i++) {
        unsigned char b = i < 0 ? (unsigned char)kind : in[i];
        if (k + 3 > cap) return -1;
        if (b == 0xC0) { out[k++] = 0xDB; out[k++] = 0xDC; }
        else if (b == 0xDB) { out[k++] = 0xDB; out[k++] = 0xDD; }
        else out[k++] = b;
    }
    out[k++] = 0xC0;
    return k;
}

int nl_slip_feed(NlSlip *s, unsigned char b) {
    if (b == 0xC0) {
        int n = s->over ? 0 : s->len;
        s->len = s->esc = s->over = 0;
        return n;
    }
    if (s->esc) {
        s->esc = 0;
        b = b == 0xDC ? 0xC0 : b == 0xDD ? 0xDB : b;
    } else if (b == 0xDB) {
        s->esc = 1;
        return 0;
    }
    if (s->len < (int)sizeof s->buf) s->buf[s->len++] = b;
    else s->over = 1;
    return 0;
}

int nl_esp_reply_check(char *text) {
    size_t n = strlen(text);
    unsigned x = 0;
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r')) text[--n] = 0;
    if (n < 4 || text[n - 4] != ' ' || text[n - 3] != '*') return 0;
    char *end;
    long want = strtol(text + n - 2, &end, 16);
    if (*end) return 0;
    for (size_t i = 0; i < n - 4; i++) x ^= (unsigned char)text[i];
    if ((long)x != want) return 0;
    text[n - 4] = 0;
    return 1;
}

const char *nl_esp_reply_file(const char *text) {
    if (!strncmp(text, "ok nbt_esp32 ", 13)) return "esp-status";
    if (!strncmp(text, "ok scan", 7) || !strncmp(text, "err scan", 8)) return "esp-scan";
    return "esp-reply";
}

/* the number after `key` in `s`, -1 when missing */
static long after(const char *s, const char *key) {
    const char *k = strstr(s, key);
    return k ? strtol(k + strlen(key), 0, 10) : -1;
}

/* Each pidin line holds one process: "<pid> <path> <args>". */
#define FOR_EACH_LINE(text, buf)                                                                                  \
    for (const char *line_ = (text), *end_; line_ && *line_; line_ = end_ ? end_ + 1 : 0)                        \
        if ((end_ = strchr(line_, '\n')), snprintf(buf, sizeof buf, "%.*s",                                      \
                                                   (int)(end_ ? end_ - line_ : (long)strlen(line_)), line_) >= 0)

int nl_pidin_usb_busy(const char *text, int *busy, int max) {
    char buf[512];
    int n = 0;
    FOR_EACH_LINE(text, buf) {
        if (n >= max || !strstr(buf, "devnp-ecm") || !strstr(buf, "devnum=")) continue;
        long b = after(buf, "busnum="), d = after(buf, "devnum=");
        busy[n++] = NL_USB_ID(b < 0 ? 0 : (int)b, (int)d);
    }
    return n;
}

int nl_pidin_find(const char *text, const char *word1, const char *word2, int *pids, int max) {
    char buf[512];
    int n = 0;
    FOR_EACH_LINE(text, buf) {
        if (n >= max || !strstr(buf, word1) || (word2 && !strstr(buf, word2))) continue;
        long pid = strtol(buf, 0, 10);
        if (pid > 0) pids[n++] = (int)pid;
    }
    return n;
}

int nl_pf_has_pass(const char *text, const char *iface) {
    char buf[512], on[40];
    snprintf(on, sizeof on, " on %s ", iface);
    FOR_EACH_LINE(text, buf) {
        size_t n = strlen(buf);
        if (n + 1 < sizeof buf) { buf[n] = ' '; buf[n + 1] = 0; }       /* "pass quick on pan0" at the line end */
        if (!strncmp(buf, "pass", 4) && strstr(buf, on)) return 1;
    }
    return 0;
}

int nl_pf_rules_only(const char *text, char *out, int cap) {
    static const char *const kinds[] = {"pass", "block", "match", "anchor", "scrub", "antispoof", 0};
    char buf[512];
    int n = 0;
    out[0] = 0;
    FOR_EACH_LINE(text, buf) {
        int rule = 0;
        for (int i = 0; kinds[i] && !rule; i++) {
            size_t k = strlen(kinds[i]);
            rule = !strncmp(buf, kinds[i], k) && (buf[k] == ' ' || buf[k] == 0);
        }
        int len = (int)strlen(buf);
        if (!rule || n + len + 2 > cap) continue;
        memcpy(out + n, buf, (size_t)len);
        n += len;
        out[n++] = '\n';
        out[n] = 0;
    }
    return n;
}

int nl_form_encode(const char *in, char *out, int cap) {
    static const char hex[] = "0123456789ABCDEF";
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        int plain = (*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || *p == '-' || *p == '_' || *p == '.' || *p == '~';
        if (n + (plain || *p == ' ' ? 1 : 3) >= cap) { if (cap > 0) out[0] = 0; return -1; }
        if (plain) out[n++] = (char)*p;
        else if (*p == ' ') out[n++] = '+';
        else { out[n++] = '%'; out[n++] = hex[*p >> 4]; out[n++] = hex[*p & 15]; }
    }
    if (cap > 0) out[n] = 0;
    return n;
}

int nl_coding_on_from_off(const char *raw, char *out, int cap) {
    static const char *const suffixes[] = {"_nicht_aktiv", "_not_active", "_inactive", 0};
    size_t n = strlen(raw);
    for (int i = 0; suffixes[i]; i++) {
        size_t s = strlen(suffixes[i]);
        if (n > s && !strcmp(raw + n - s, suffixes[i])) {
            snprintf(out, (size_t)cap, "%.*s", (int)(n - s), raw);
            return 1;
        }
    }
    return 0;
}

int nl_wpa_conf(const char *ssid, const char *psk, char *out, int cap) {
    size_t sl = strlen(ssid), pl = strlen(psk);
    if (!sl || sl > 32 || pl < 8 || pl > 63) return -1;
    if (strpbrk(ssid, "\"\n\r") || strpbrk(psk, "\"\n\r")) return -1;
    int n = snprintf(out, (size_t)cap,
                     "network={\n\tssid=\"%s\"\n\tpsk=\"%s\"\n\tkey_mgmt=WPA-PSK\n\tscan_ssid=1\n}\n", ssid, psk);
    return n < cap ? n : -1;
}

int nl_speller_text(const unsigned char *p, unsigned n, char *out, int cap) {
    if (!p || n < 4 || cap < 1) return -1;
    unsigned units = (unsigned)p[2] << 8 | p[3];
    if (n != 4 + 2 * units) return -1;
    int len = 0;
    for (unsigned i = 0; i < units; i++) {
        unsigned long cp = (unsigned)p[4 + 2 * i] << 8 | p[5 + 2 * i];
        if (cp >= 0xD800 && cp < 0xDC00) {                         /* high surrogate: needs the low one next */
            if (i + 1 >= units) return -1;
            unsigned lo = (unsigned)p[6 + 2 * i] << 8 | p[7 + 2 * i];
            if (lo < 0xDC00 || lo >= 0xE000) return -1;
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            i++;
        } else if (cp >= 0xDC00 && cp < 0xE000) {
            return -1;
        }
        unsigned char b[4];
        int k;
        if (cp < 0x80) { b[0] = (unsigned char)cp; k = 1; }
        else if (cp < 0x800) { b[0] = (unsigned char)(0xC0 | cp >> 6); b[1] = (unsigned char)(0x80 | (cp & 0x3F)); k = 2; }
        else if (cp < 0x10000) {
            b[0] = (unsigned char)(0xE0 | cp >> 12); b[1] = (unsigned char)(0x80 | (cp >> 6 & 0x3F));
            b[2] = (unsigned char)(0x80 | (cp & 0x3F)); k = 3;
        } else {
            b[0] = (unsigned char)(0xF0 | cp >> 18); b[1] = (unsigned char)(0x80 | (cp >> 12 & 0x3F));
            b[2] = (unsigned char)(0x80 | (cp >> 6 & 0x3F)); b[3] = (unsigned char)(0x80 | (cp & 0x3F)); k = 4;
        }
        if (len + k >= cap) return -1;
        for (int j = 0; j < k; j++) out[len++] = (char)b[j];
    }
    out[len] = 0;
    return len;
}

int nl_scan_names(const char *reply, char names[][NL_SSID_BYTES], int max) {
    const char *p = reply ? strchr(reply, ':') : 0;
    int count = 0;
    if (!p || strncmp(reply, "ok scan", 7)) return 0;
    p++;
    while (*p && count < max) {
        const char *end = strstr(p, " | "), *stop;
        if (!end) end = p + strlen(p);
        while (p < end && *p == ' ') p++;
        stop = end;
        while (stop > p && (stop[-1] == '\n' || stop[-1] == '\r' || stop[-1] == ' ')) stop--;
        if (stop > p && stop[-1] == ')') {                       /* " (-48)" */
            const char *open_paren = stop - 1;
            while (open_paren > p && *open_paren != '(') open_paren--;
            if (*open_paren == '(' && open_paren == p) stop = p;          /* a hidden network: no name */
            else if (*open_paren == '(' && open_paren[-1] == ' ') stop = open_paren - 1;
        }
        size_t n = (size_t)(stop - p);
        if (n > 0 && n < NL_SSID_BYTES) {
            int seen = 0;
            for (int i = 0; i < count && !seen; i++) seen = strlen(names[i]) == n && !strncmp(names[i], p, n);
            if (!seen) {
                memcpy(names[count], p, n);
                names[count++][n] = 0;
            }
        }
        p = *end ? end + 3 : end;
    }
    return count;
}

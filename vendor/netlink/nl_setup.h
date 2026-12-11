/* nl_setup.h - the Setup screen of NetLink: four ways to bring internet into the head unit, each a list of steps.
 *
 * Pure logic, no processes or files, so the host tests run it as-is. The daemon (netlink.c) probes the head unit
 * into NlFacts once a second, asks nl_setup_plan() what the current step is and what to do about it, does that
 * action, and writes nl_setup_screen() for the HMI.
 *
 *   path       key        how the internet gets in
 *   iPhone BT  bt-phone   iPhone Personal Hotspot over Bluetooth PAN (needs PAN_PROFILE in the coding)
 *   Wi-Fi      wifi       the head unit joins the iPhone hotspot as a Wi-Fi client
 *   ESP32 USB  esp-usb    an ESP32-S3 in the car USB port shows up as a USB network (CDC-ECM) device and routes to
 *                         the iPhone hotspot over its own Wi-Fi; NetLink runs its own network stack /nbte for it
 *   ESP32 BT   esp-bt     an ESP32 offers Bluetooth PAN like a phone (needs PAN_PROFILE too)
 *
 * Parsers for the tool output the daemon reads (coding shell, ifconfig, usb) live here too.
 */
#ifndef NL_SETUP_H
#define NL_SETUP_H

enum { NL_PATH_NONE, NL_PATH_BT_PHONE, NL_PATH_WIFI, NL_PATH_ESP_USB, NL_PATH_ESP_BT, NL_PATH_COUNT };

const char *nl_path_key(int path);              /* "bt-phone" ... ; "none" */
const char *nl_path_title(int path);            /* "iPhone via Bluetooth" ... ; fits a screen row */
int nl_path_parse(const char *key);             /* -> NL_PATH_*, NL_PATH_NONE for unknown */
int nl_path_uses_pan(int path);                 /* the paths that need PAN_PROFILE coded */
int nl_path_needs_hotspot(int path);            /* the paths that need the hotspot name and password */

/* What the daemon found on the head unit for the chosen path. */
typedef struct {
    int pan_coded;              /* PAN_PROFILE: 1 on, 0 off, -1 not read (yet or failed) */
    int coding_error;           /* the coding shell did not answer or wrote nothing readable */
    int coding_written;         /* PAN was written in this boot: the head unit has to restart */
    int hotspot_known;          /* hotspot name and password are saved */
    int usb_found;              /* esp-usb: a USB network device is on the bus */
    int usb_stack;              /* esp-usb: a network stack serves it */
    int joined;                 /* wifi: wpa_supplicant runs for the hotspot */
    char iface[16];             /* the path's uplink interface, "" not there */
    char iface_ip[16];          /* its IPv4 address, "" none yet */
    int esp_told;               /* esp-usb: the ESP32 has the hotspot name and password */
    int firewall_open;          /* our pass rule for the interface is loaded */
    int online;                 /* the last internet check went through this path */
    int checked;                /* an internet check finished after the interface got its address */
    int coding_backup;          /* backups/pan-before.txt exists: the coding change can be undone */
} NlFacts;

void nl_facts_init(NlFacts *f);

/* What the daemon does for the current step (it rate-limits retries itself). */
enum {
    NL_ACT_NONE,
    NL_ACT_READ_CODING,         /* getc PAN_PROFILE */
    NL_ACT_WRITE_CODING,        /* backup, setc PAN_PROFILE=<on>, store, read back; only after Confirm */
    NL_ACT_USB_STACK,           /* start io-pkt with devnp-ecm.so for the device, prefix /nbte */
    NL_ACT_TELL_ESP,            /* send the hotspot name and password to the ESP32 */
    NL_ACT_JOIN,                /* start wpa_supplicant for the hotspot */
    NL_ACT_DHCP,                /* start dhcp.client on the interface */
    NL_ACT_FIREWALL,            /* add "pass quick on <iface>" to the path's pf anchor (runtime) */
    NL_ACT_CHECK                /* ask for an internet check now */
};

enum { NL_STEP_TODO, NL_STEP_NOW, NL_STEP_OK, NL_STEP_FAIL };

/* The one thing the user can do on the current step: the HMI shows the matching button, the others are hidden. */
enum {
    NL_USER_NONE,               /* nothing to press: the user does something outside (pairs, plugs in) or waits */
    NL_USER_CODING,             /* "Change the coding": the user's yes for the coding write */
    NL_USER_HOTSPOT,            /* "Choose the hotspot": the scanned list (or the speller), then the password */
    NL_USER_RETRY               /* "Try again": do the step's action now */
};

#define NL_SETUP_MAX_STEPS 6
#define NL_SETUP_LINES 13       /* see nl_setup_screen() */

typedef struct {
    int nsteps;
    const char *label[NL_SETUP_MAX_STEPS];
    int state[NL_SETUP_MAX_STEPS];
    int current;                /* index of the step in work, nsteps when all are done */
    int action;                 /* NL_ACT_* for the daemon */
    int needs_confirm;          /* the action writes the coding: the user presses Change the coding first */
    int user;                   /* NL_USER_*: the button of the current step */
    const char *hint[2];        /* what the user does now (one screen row each), 0 = empty */
} NlPlan;

/* `confirmed`: the user pressed Confirm for the pending coding write. */
void nl_setup_plan(int path, const NlFacts *f, int confirmed, NlPlan *p);

/* NL_SETUP_LINES lines, '\n' after each:
 *    0      the path's title
 *    1..6   the steps, "ok" / ">>" / "--" / "!!" + label (the All steps screen)
 *    7, 8   what to do now; line 8 is `status` when the step has a single hint row
 *    9      `status`, the daemon's last message ("Writing the coding...", "dhcp.client started" ...)
 *    10     the heading of the current step: "Step 2/5: Connect the iPhone", or "Done: the internet works"
 *    11     the button to show: "coding", "hotspot", "retry" or ""
 *    12     "undo" when the coding change can be undone, else "" */
int nl_setup_screen(int path, const NlPlan *p, int can_undo, const char *status, char *out, int cap);

/* ---- tool output -------------------------------------------------------------------------------------------- */
/* Value of coding parameter `name` in the coding shell output: VALUE of its getc block (sysetshellevo:
 * " NAME: TELEFON_TELEMATIK_ONLINE / FUNC: PAN_PROFILE / ... / VALUE: AKTIV"), else the text after '=' or ':' on the
 * first line naming it.
 * -> 1 on, 0 off ("nicht_aktiv", "not_active", "inactive", "0", "0x00", "off", "disabled"), -1 not found / unclear.
 * `raw` (may be 0) gets the value as printed. */
int nl_coding_value(const char *text, const char *name, char *raw, int cap);
/* The group (block NAME) of coding parameter `name` in getc output: setc / dumpc / caflist need "GROUP.FUNC". */
int nl_coding_group(const char *text, const char *name, char *group, int cap);
/* The "on" value of `name` among the values the coding shell lists (caflist / dumpc): "GROUP.FUNC.AKTIV=0x01" -> AKTIV,
 * else the first token that names the parameter's active state ("va_PAN_PROFILE", "aktiv", "active"). -> 1 found. */
int nl_coding_on_value(const char *text, const char *name, char *out, int cap);

/* First interface in `ifconfig -a` output whose name starts with `prefix` (e.g. "pan", "ecm"); `skip` (may be 0 or
 * "") is a name to pass over. -> 1 found; `ip` gets its "inet" address or "". */
int nl_ifconfig_find(const char *text, const char *prefix, const char *skip, char *name, int ncap, char *ip, int icap);

/* A USB network device in `usb -v` output: class 0x02 (Communication) or 0xef (Misc, used by composite gadgets) or
 * Espressif vendor 0x303a, other than the `busy` ones (NL_USB_ID, already served by a network stack).
 * -> 1 found, *bus and *dev for devnp-ecm.so. */
#define NL_USB_ID(bus, dev) ((bus) * 256 + (dev))
int nl_usb_find_net(const char *text, const int *busy, int nbusy, int *bus, int *dev);
/* A USB-serial bridge of an ESP32 dev board in `usb -v` output: Silicon Labs CP210x (0x10c4), WCH CH34x (0x1a86),
 * FTDI (0x0403). -> 1 found, *vendor and *product for devc-serusb ("-d vid=0x10c4,did=0xea60"). */
int nl_usb_find_serial(const char *text, int *vendor, int *product);
/* USB devices that devnp-ecm.so already serves, from `pidin arg` ("busnum=B,devnum=D"). -> count. */
int nl_pidin_usb_busy(const char *text, int *busy, int max);
/* pids of the `pidin arg` lines that contain `word1` and `word2` (may be 0). -> count. */
int nl_pidin_find(const char *text, const char *word1, const char *word2, int *pids, int max);

/* `pfctl -a ANCHOR -s rules` output has a pass rule on `iface`. */
int nl_pf_has_pass(const char *text, const char *iface);
/* Only the rule lines of `pfctl -s rules` output (pfctl warnings dropped), ready for `pfctl -f`. -> length. */
int nl_pf_rules_only(const char *text, char *out, int cap);

/* application/x-www-form-urlencoded value. -> length, -1 when it does not fit. */
int nl_form_encode(const char *in, char *out, int cap);

/* The text of an RHMI speller Parcel (<input> action / resultAction): 2 header bytes (02 cc letter, 02 cd result),
 * a big-endian u16 count, then that many UTF-16BE units; written as UTF-8. -> length, -1 when malformed or too long.
 * A letter event carries one letter, "del" for the delete key; the result carries the whole text. */
int nl_speller_text(const unsigned char *p, unsigned n, char *out, int cap);

/* The networks of an ESP32 `scan` reply ("ok scan 3: My iPhone (-48) | Home (-80) | My iPhone (-90)", strongest
 * first) for the "Choose the hotspot" list (T39): names without the signal, no repeats, at most `max`. -> count. */
#define NL_SCAN_MAX 6
#define NL_SSID_BYTES 33
int nl_scan_names(const char *reply, char names[][NL_SSID_BYTES], int max);

/* The "on" value from the printed "off" one: "va_PAN_PROFILE_nicht_aktiv" -> "va_PAN_PROFILE". -> 1 derived. */
int nl_coding_on_from_off(const char *raw, char *out, int cap);

/* SLIP (RFC 1055) between the head unit and an ESP32 on a USB-serial cable: END 0xC0, ESC 0xDB, 0xDC / 0xDD.
 * A frame's first byte is its kind (esp32/nbt_esp32.ino): 'P' an IPv4 packet, 'C' a command to the ESP32,
 * 'R' its reply, 'L' / 'D' other traffic the head unit ignores. */
#define NL_SLIP_MAX 1600
/* END, kind, the escaped payload, END. -> length, -1 when it does not fit. */
int nl_slip_encode(int kind, const unsigned char *in, int n, unsigned char *out, int cap);
typedef struct {
    unsigned char buf[NL_SLIP_MAX];
    int len, esc, over;
} NlSlip;
/* Feed one received byte. -> length of a complete frame now in s->buf (kind first), 0 not yet; an overlong frame
 * is dropped whole. The next call starts a new frame. */
int nl_slip_feed(NlSlip *s, unsigned char b);

/* An 'R' reply of the ESP32 ends in " *XX", the XOR of the text before it. Cuts it off in place.
 * -> 1 intact, 0 damaged or without the checksum. */
int nl_esp_reply_check(char *text);
/* Which <state> file keeps a reply: "esp-status" (status), "esp-scan" (scan), "esp-reply" (the rest). */
const char *nl_esp_reply_file(const char *text);

/* The wpa_supplicant config for a WPA2 hotspot. -> length, -1 when it does not fit or a value has a '"' / newline. */
int nl_wpa_conf(const char *ssid, const char *psk, char *out, int cap);

#endif

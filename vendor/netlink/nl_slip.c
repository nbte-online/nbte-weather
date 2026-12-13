/* nl_slip.c - `netlink-qnx slip`: the pump between the ESP32's USB serial port and tun0 of the io-pkt stack /nbte.
 *
 * The ESP32 (esp32/nbt_esp32, 1.1.0+) is on the phone hotspot and routes 192.168.7.0/30 with NAPT; this side is
 * 192.168.7.2 on tun0 with the default route to 192.168.7.1. On the wire both ways: SLIP frames, the first byte is
 * the kind (nl_setup.h): 'P' an IPv4 packet; 'C' a command, 'R' its reply. 'L' / 'D' frames are ignored here.
 *
 * Files in <state> (the daemon, nl_setup_run.c, reads and writes them):
 *   esp-cmd      written by the daemon (0600, may hold the hotspot password): sent once as a 'C' frame, then deleted
 *   esp-reply    the last reply to such a command ("ok wifi set, connecting to ...")
 *   esp-status   the last `status` reply, asked every 10 s
 *   esp-scan     the last `scan` reply (networks the ESP32 sees), asked every 60 s until the ESP32 is online
 * Exits when the serial port goes away (cable pulled); the daemon starts it again when the ESP32 comes back.
 */
#include "nl_net.h"
#include "nl_setup.h"
#include "nl_sys.h"

#define STATUS_EVERY 10
#define SCAN_EVERY 60

static int write_all(int fd, const unsigned char *p, int n) {
    while (n > 0) {
        int k = (int)write(fd, p, (size_t)n);
        if (k <= 0) return -1;
        p += k;
        n -= k;
    }
    return 0;
}

static int send_frame(int tty, int kind, const unsigned char *data, int n) {
    static unsigned char out[2 * NL_SLIP_MAX + 4];
    int k = nl_slip_encode(kind, data, n, out, (int)sizeof out);
    return k < 0 ? 0 : write_all(tty, out, k);
}

static int send_cmd(int tty, const char *cmd) {
    return send_frame(tty, 'C', (const unsigned char *)cmd, (int)strlen(cmd));
}

static void on_reply(const unsigned char *data, int n, int *online) {
    char text[NL_SLIP_MAX], path[200];
    memcpy(text, data, (size_t)n);
    text[n] = 0;
    if (!nl_esp_reply_check(text)) { nl_log("slip: damaged reply"); return; }
    const char *file = nl_esp_reply_file(text);
    if (!strcmp(file, "esp-status")) *online = strstr(text, " wifi=up") != 0;
    else nl_log("slip: esp32: %s", text);
    nl_state_path(path, sizeof path, file);
    nl_write_private(path, text);
}

int nl_slip_run(const char *tty_path, const char *tun_path) {
    static unsigned char buf[NL_SLIP_MAX + 16];
    static NlSlip in;
    char path[200], cmd[256];
    int tty = open(tty_path, O_RDWR);
    if (tty < 0) { nl_log("slip: cannot open %s", tty_path); return 1; }
    int tun = open(tun_path, O_RDWR);
    if (tun < 0) { nl_log("slip: cannot open %s", tun_path); close(tty); return 1; }
    nl_log("slip: %s <-> %s", tty_path, tun_path);
    unsigned long to_esp = 0, from_esp = 0;
    int online = 0;
    long last_status = 0, last_scan = -SCAN_EVERY, last_cmd = 0, last_note = 0;
    send_cmd(tty, "status");
    for (;;) {
        struct pollfd p[2] = {{tty, NL_POLLIN, 0}, {tun, NL_POLLIN, 0}};
        int r = poll(p, 2, 250);
        if (r < 0) break;
        if (p[0].revents) {
            int n = (int)read(tty, buf, sizeof buf);
            if (n <= 0) { nl_log("slip: serial port closed"); break; }
            for (int i = 0; i < n; i++) {
                int len = nl_slip_feed(&in, buf[i]);
                if (len < 2) continue;
                if (in.buf[0] == 'P') {
                    if (write(tun, in.buf + 1, (size_t)(len - 1)) > 0) from_esp++;
                } else if (in.buf[0] == 'R') {
                    on_reply(in.buf + 1, len - 1, &online);
                }
            }
        }
        if (p[1].revents) {
            int n = (int)read(tun, buf, sizeof buf);
            if (n > 0 && send_frame(tty, 'P', buf, n) == 0) to_esp++;
            else if (n <= 0) { nl_log("slip: %s closed", tun_path); break; }
        }
        long now = (long)time(0);
        if (now != last_cmd) {                                /* once a second: a command from the daemon */
            last_cmd = now;
            nl_state_path(path, sizeof path, "esp-cmd");
            if (nl_read_file(path, cmd, sizeof cmd) > 0) {
                unlink(path);
                send_cmd(tty, cmd);
                memset(cmd, 0, sizeof cmd);
                last_scan = now - SCAN_EVERY + 15;            /* look again once it had time to join */
            }
        }
        if (now - last_status >= STATUS_EVERY) { last_status = now; send_cmd(tty, "status"); }
        if (!online && now - last_scan >= SCAN_EVERY) { last_scan = now; send_cmd(tty, "scan"); }
        if (now - last_note >= 300) {
            last_note = now;
            nl_log("slip: packets to esp32 %lu, from esp32 %lu", to_esp, from_esp);
        }
    }
    close(tun);
    close(tty);
    return 1;
}

/* nl_setup_run.h - the daemon side of NetLink Setup: probes the head unit into NlFacts, runs the action of the
 * current step (nl_setup.h), keeps the chosen path across restarts and writes the Setup screen.
 *
 * Files:
 *   <plugin dir>/setup.conf             path, hotspot name and password (0600); read at start, so the path is
 *                                       reapplied after every head unit restart
 *   <plugin dir>/backups/coding-*.txt   the whole coding (dumpc) before each coding write
 *   <plugin dir>/backups/pan-before.txt the PAN value before our first write (kept, never overwritten)
 *   <state>/setup-request               from the HMI, one request per write:
 *                                         "path <key>"   choose a path (bt-phone, wifi, esp-usb, esp-bt, none)
 *                                         "confirm"      allow the pending coding write
 *                                         "hotspot\n<name>\n<password>"
 *                                         "reset"        undo the runtime changes, forget the path
 *                                         "restore-coding"  write pan-before.txt back
 *   <state>/setup.txt                   the Setup screen, NL_SETUP_LINES lines
 *   <state>/coding-written              RAM marker: the coding changed in this boot, restart needed
 *
 * Runtime changes only (gone after a restart, reapplied by the daemon): dhcp.client, wpa_supplicant, the io-pkt
 * stack /nbte for the ESP32 and our pass rule in a pf anchor. The coding write is the only persistent change, and
 * it happens only after Confirm, with a backup, a read-back check and a rollback when the value did not stick.
 */
#ifndef NL_SETUP_RUN_H
#define NL_SETUP_RUN_H

#ifdef __cplusplus
extern "C" {
#endif

/* POST `body` (application/x-www-form-urlencoded) to http://ip:port/path on io-pkt stack `sock` ("" default).
 * -> 1 when the reply is HTTP 200; `err` says why not. Provided by netlink.c (it owns the socket code). */
typedef int (*NlPostFn)(const char *sock, const char *ip, unsigned port, const char *path, const char *body,
                        char *err, int errcap);

void nl_setup_conf_defaults(void);
int nl_setup_conf_key(const char *key, const char *value);          /* netlink.conf keys; -> 1 consumed */
void nl_setup_start(const char *plugin_dir, NlPostFn post);         /* loads setup.conf */

/* Once a second from the daemon loop. `online` / `local_ip`: the last internet check; `checks`: how many checks have
 * finished so far. -> 1 when Setup wants an internet check now. */
int nl_setup_tick(int online, const char *local_ip, int checks);

#ifdef __cplusplus
}
#endif
#endif

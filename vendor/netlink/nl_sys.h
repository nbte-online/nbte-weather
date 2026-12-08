/* nl_sys.h - small process and file helpers shared by the NetLink daemon parts (netlink.c, nl_setup_run.c).
 *
 * Tools are started with spawn() (QNX) or fork/exec (host build), never through a shell: system() fails inside
 * HmiMain3D, and argv keeps user text (hotspot name) away from shell parsing.
 */
#ifndef NL_SYS_H
#define NL_SYS_H

#include "qnxmini.h"

#ifdef __cplusplus
extern "C" {
#endif

extern char g_state[160];                       /* RAM state dir, default /dev/shmem/netlink */

void nl_state_path(char *dst, int cap, const char *name);
void nl_log(const char *fmt, ...);              /* <state>/netlink.log (64 KB, then restarted) and stderr */
int nl_read_file(const char *path, char *buf, int cap);              /* -> bytes, -1 missing; always 0-terminated */
void nl_write_file(const char *path, const char *text);              /* replace the content (atomic where possible) */
int nl_write_private(const char *path, const char *text);            /* mode 0600 (passwords), -> 0 ok */
long nl_now_ms(void);
void nl_trim(char *s);

/* Run a tool and wait at most `timeout_ms`. `env` (0-terminated, may be 0) is added to the base PATH and
 * LD_LIBRARY_PATH, which already cover /opt/sys and /opt/conn. `input` (may be 0) is fed on stdin; stdout and stderr
 * go to `out` (may be 0). -> exit status, -1 timed out (killed), -2 could not start. */
int nl_run(const char *const argv[], const char *const env[], const char *input, char *out, int cap, int timeout_ms);

/* Start a long-running tool (stdio on /dev/null, own process group) and do not wait. -> pid, -1 failed. */
int nl_spawn(const char *const argv[], const char *const env[]);
int nl_pid_alive(int pid);
void nl_pid_stop(int pid);                      /* SIGTERM, up to 2 s, then SIGKILL; reaps it */

#ifdef __cplusplus
}
#endif
#endif

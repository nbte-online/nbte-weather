/* nl_sys.c - process and file helpers of the NetLink daemon; see nl_sys.h. */
#include "nl_sys.h"
#include "nl_net.h"              /* clock_gettime, NL_CLOCK_MONOTONIC */
#ifndef QNX_TARGET
#include <sys/wait.h>
#endif

char g_state[160] = "/dev/shmem/netlink";

#define BASE_PATH "PATH=/proc/boot:/bin:/usr/bin:/sbin:/usr/sbin:/opt/sys/bin:/opt/conn/bin"
#define BASE_LIBS "LD_LIBRARY_PATH=/proc/boot:/lib:/usr/lib:/lib/dll:/opt/sys/lib:/opt/conn/lib"
#define MAX_ENV 8
#define MAX_ARGS 16

void nl_state_path(char *dst, int cap, const char *name) { snprintf(dst, (size_t)cap, "%s/%s", g_state, name); }

void nl_log(const char *fmt, ...) {
    char line[320], path[200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    nl_state_path(path, sizeof path, "netlink.log");
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        if (lseek(fd, 0, SEEK_END) > 64 * 1024) {
            close(fd);
            fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        }
        if (fd >= 0) { write(fd, line, (size_t)n); close(fd); }
    }
    write(2, line, (size_t)n);
}

int nl_read_file(const char *path, char *buf, int cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { buf[0] = 0; return -1; }
    int n = 0;
    for (;;) {
        int r = (int)read(fd, buf + n, (size_t)(cap - 1 - n));
        if (r <= 0) break;
        n += r;
        if (n >= cap - 1) break;
    }
    close(fd);
    buf[n] = 0;
    return n;
}

/* /dev/shmem on QNX 6.5 has no rename(): overwrite in place with one write() and cut the tail (see RCDash). */
void nl_write_file(const char *path, const char *text) {
    char tmp[220];
    size_t n = strlen(text);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        int ok = write(fd, text, n) == (ssize_t)n;
        close(fd);
        if (ok && rename(tmp, path) == 0) return;
        unlink(tmp);
    }
    fd = open(path, O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return;
    write(fd, text, n);
    ftruncate(fd, (off_t)n);
    close(fd);
}

int nl_write_private(const char *path, const char *text) {
    size_t n = strlen(text);
    unlink(path);                                    /* open() keeps the mode of an existing file */
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    int ok = write(fd, text, n) == (ssize_t)n;
    close(fd);
    return ok ? 0 : -1;
}

long nl_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(NL_CLOCK_MONOTONIC, &ts) != 0 && clock_gettime(0, &ts) != 0) return (long)time(0) * 1000;
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void nl_trim(char *s) {
    int n = (int)strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
    int i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    if (i) memmove(s, s + i, (size_t)(n - i + 1));
}

/* ---- processes ---------------------------------------------------------------------------------------------- */
static int start(const char *const argv[], const char *const env[], int in_fd, int out_fd) {
    char *args[MAX_ARGS + 1], *envp[MAX_ENV + 3];
    int na = 0, ne = 0;
    for (; argv[na] && na < MAX_ARGS; na++) args[na] = (char *)argv[na];
    args[na] = 0;
    envp[ne++] = (char *)BASE_PATH;
    envp[ne++] = (char *)BASE_LIBS;
    for (int i = 0; env && env[i] && ne < MAX_ENV + 2; i++) envp[ne++] = (char *)env[i];
    envp[ne] = 0;
#ifdef QNX_TARGET
    int map[3] = {in_fd, out_fd, out_fd};
    struct qm_inheritance inh;
    memset(&inh, 0, sizeof inh);
    inh.flags = QM_SPAWN_SETGROUP | QM_SPAWN_SETSIGDEF | QM_SPAWN_SETSIGMASK;
    inh.pgroup = QM_SPAWN_NEWPGROUP;
    inh.sigdefault[0] = inh.sigdefault[1] = ~0ul;
    return spawn(args[0], 3, map, &inh, args, envp);
#else
    int pid = fork();
    if (pid == 0) {
        dup2(in_fd, 0);
        dup2(out_fd, 1);
        dup2(out_fd, 2);
        setpgid(0, 0);
        execve(args[0], args, envp);
        _exit(127);
    }
    return pid;
#endif
}

static int reap(int pid, int *status, int wait) {
#ifdef QNX_TARGET
    return waitpid(pid, status, wait ? 0 : QM_WNOHANG) == pid;
#else
    return waitpid(pid, status, wait ? 0 : WNOHANG) == pid;
#endif
}

static int exit_code(int status) { return (status >> 8) & 0xff; }    /* QNX and POSIX hosts: WEXITSTATUS */

int nl_run(const char *const argv[], const char *const env[], const char *input, char *out, int cap, int timeout_ms) {
    static int seq;
    char in_path[200], out_path[200], name[32];
    if (out && cap > 0) out[0] = 0;
    if (!argv[0] || access(argv[0], X_OK) != 0) return -2;
    snprintf(name, sizeof name, "run-in.%d", ++seq);
    nl_state_path(in_path, sizeof in_path, name);
    snprintf(name, sizeof name, "run-out.%d", seq);
    nl_state_path(out_path, sizeof out_path, name);
    int in_fd;
    if (input) {                                     /* a file, not a pipe: the coding shell reads its script */
        if (nl_write_private(in_path, input) != 0) return -2;
        in_fd = open(in_path, O_RDONLY);
    } else {
        in_fd = open("/dev/null", O_RDONLY);
    }
    unlink(out_path);
    int out_fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    int pid = in_fd >= 0 && out_fd >= 0 ? start(argv, env, in_fd, out_fd) : -1;
    if (in_fd >= 0) close(in_fd);
    if (out_fd >= 0) close(out_fd);
    int status = 0, done = 0, result;
    if (pid > 0) {
        for (int waited = 0; !done && waited <= timeout_ms; waited += 50) {
            done = reap(pid, &status, 0);
            if (!done) usleep(50000);
        }
        if (!done) {
            kill(pid, 9);
            reap(pid, &status, 1);
        }
        result = done ? exit_code(status) : -1;
    } else {
        result = -2;
    }
    if (out && cap > 0) nl_read_file(out_path, out, cap);
    unlink(in_path);                                 /* both may hold the hotspot password: not left in RAM */
    unlink(out_path);
    return result;
}

int nl_spawn(const char *const argv[], const char *const env[]) {
    if (!argv[0] || access(argv[0], X_OK) != 0) return -1;
    int nul = open("/dev/null", O_RDWR);
    if (nul < 0) return -1;
    int pid = start(argv, env, nul, nul);
    close(nul);
    return pid > 0 ? pid : -1;
}

int nl_pid_alive(int pid) {
    int status;
    if (pid <= 0) return 0;
    if (reap(pid, &status, 0)) return 0;             /* our child that has exited */
    return kill(pid, 0) == 0;
}

void nl_pid_stop(int pid) {
    int status;
    if (!nl_pid_alive(pid)) return;
    kill(pid, 15);
    for (int i = 0; i < 20; i++) {
        if (reap(pid, &status, 0) || kill(pid, 0) != 0) return;
        usleep(100000);
    }
    kill(pid, 9);
    reap(pid, &status, 1);
}

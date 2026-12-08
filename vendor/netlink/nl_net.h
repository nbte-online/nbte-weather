/* nl_net.h - the socket / resolver / clock subset netlink-qnx needs. QNX 6.5 io-pkt is NetBSD-derived: BSD sockaddr_in
 * with a length byte, SOL_SOCKET 0xffff, SO_ERROR 0x1007. The car's libsocket.so.3 has no htons/inet_addr: own
 * helpers. Host build: system headers. (Same conventions as RCDash/src/rcd_net.h, plus TCP and the resolver.) */
#ifndef NL_NET_H
#define NL_NET_H

#include "qnxmini.h"

#ifdef QNX_TARGET
#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned socklen_t;
struct in_addr { uint32_t s_addr; };
struct sockaddr { uint8_t sa_len; uint8_t sa_family; char sa_data[14]; };
struct sockaddr_in { uint8_t sin_len; uint8_t sin_family; uint16_t sin_port; struct in_addr sin_addr; char sin_zero[8]; };
struct hostent { char *h_name; char **h_aliases; int h_addrtype; int h_length; char **h_addr_list; };
struct timespec { long tv_sec; long tv_nsec; };

#define AF_INET       2
#define SOCK_STREAM   1
#define SOCK_DGRAM    2
#define SOL_SOCKET    0xffff
#define SO_ERROR      0x1007

int socket(int domain, int type, int proto);
int connect(int fd, const struct sockaddr *a, socklen_t n);
int getsockname(int fd, struct sockaddr *a, socklen_t *n);
int getsockopt(int fd, int level, int name, void *v, socklen_t *n);
ssize_t send(int fd, const void *b, size_t n, int flags);
ssize_t recv(int fd, void *b, size_t n, int flags);
ssize_t sendto(int fd, const void *b, size_t n, int flags, const struct sockaddr *to, socklen_t tolen);
ssize_t recvfrom(int fd, void *b, size_t n, int flags, struct sockaddr *from, socklen_t *fromlen);
struct hostent *gethostbyname(const char *name);
struct pollfd { int fd; short events; short revents; };
int poll(struct pollfd *fds, unsigned nfds, int timeout_ms);
int clock_gettime(int clock_id, struct timespec *ts);
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
#define NL_POLLIN  0x0005          /* QNX: RDNORM|RDBAND */
#define NL_POLLOUT 0x0002          /* QNX: WRNORM */
#define NL_CLOCK_MONOTONIC 2
#define NL_HAS_SIN_LEN 1
#define NL_ERRNO qm_errno

#ifdef __cplusplus
}
#endif
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#define NL_POLLIN POLLIN
#define NL_POLLOUT POLLOUT
#define NL_CLOCK_MONOTONIC CLOCK_MONOTONIC
#ifdef __APPLE__
#define NL_HAS_SIN_LEN 1
#else
#define NL_HAS_SIN_LEN 0
#endif
#define NL_ERRNO errno
#endif

static inline void nl_sockaddr(struct sockaddr_in *a, uint32_t addr_be, unsigned port) {
    memset(a, 0, sizeof *a);
#if NL_HAS_SIN_LEN
    a->sin_len = sizeof *a;
#endif
    a->sin_family = AF_INET;
    const uint8_t pb[2] = {(uint8_t)(port >> 8), (uint8_t)port};
    memcpy(&a->sin_port, pb, 2);
    a->sin_addr.s_addr = addr_be;
}

static inline void nl_ntoa(uint32_t addr_be, char *out, size_t cap) {
    uint8_t b[4];
    memcpy(b, &addr_be, 4);
    snprintf(out, cap, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

#endif

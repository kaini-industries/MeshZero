/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * libmzbind.so: preloaded into the radio daemon (packaging/radio-start) so
 * that its own API port can be reached from this device only.
 *
 * meshtasticd listens on every interface and has no option to change that.
 * It also serves a single client and drops the one it has when another
 * connects. Left alone, any device on the network could connect to that port,
 * take the radio away from MeshZero and use it while "Network access" is
 * switched off.
 *
 * A bind() to MESHZERO_RADIO_PORT on the wildcard address is rewritten to the
 * loopback address. Every other bind() is passed through unchanged.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

typedef int (*bind_fn)(int, const struct sockaddr*, socklen_t);

static int radio_port(void)
{
    const char* value = getenv("MESHZERO_RADIO_PORT");
    const int port    = value && value[0] ? atoi(value) : 0;
    return port > 0 && port < 65536 ? port : 4404;
}

int bind(int fd, const struct sockaddr* addr, socklen_t len)
{
    static bind_fn real_bind;
    if (!real_bind) real_bind = (bind_fn)dlsym(RTLD_NEXT, "bind");
    if (!real_bind) {
        errno = ENOSYS;
        return -1;
    }
    if (!addr) return real_bind(fd, addr, len);

    const in_port_t port = htons((in_port_t)radio_port());
    if (addr->sa_family == AF_INET && len >= (socklen_t)sizeof(struct sockaddr_in)) {
        struct sockaddr_in in4;
        memcpy(&in4, addr, sizeof(in4));
        if (in4.sin_port == port && in4.sin_addr.s_addr == htonl(INADDR_ANY)) {
            in4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            return real_bind(fd, (const struct sockaddr*)&in4, sizeof(in4));
        }
    } else if (addr->sa_family == AF_INET6 && len >= (socklen_t)sizeof(struct sockaddr_in6)) {
        struct sockaddr_in6 in6;
        memcpy(&in6, addr, sizeof(in6));
        if (in6.sin6_port == port && IN6_IS_ADDR_UNSPECIFIED(&in6.sin6_addr)) {
            /* MeshZero connects over IPv4. A dual-stack socket keeps taking
             * that when it is bound to the IPv4 loopback address in its
             * IPv6-mapped form; an IPv6-only socket cannot be, and gets ::1. */
            int v6only        = 0;
            socklen_t optlen  = sizeof(v6only);
            const int has_opt = getsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, &optlen) == 0;
            if (has_opt && !v6only) {
                memset(&in6.sin6_addr, 0, sizeof(in6.sin6_addr));
                in6.sin6_addr.s6_addr[10] = 0xff;
                in6.sin6_addr.s6_addr[11] = 0xff;
                in6.sin6_addr.s6_addr[12] = 127;
                in6.sin6_addr.s6_addr[15] = 1;
            } else {
                in6.sin6_addr = in6addr_loopback;
            }
            return real_bind(fd, (const struct sockaddr*)&in6, sizeof(in6));
        }
    }
    return real_bind(fd, addr, len);
}

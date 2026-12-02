#include "discovery.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "config.h"
#include "util.h"

int discovery_responder_open(uint16_t udp_port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;

    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on);
#endif
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof on);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(udp_port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

int discovery_responder_handle(int fd, uint16_t tcp_port, char *peer_ip, size_t cap)
{
    char buf[128];
    struct sockaddr_in peer;
    socklen_t plen = sizeof peer;

    ssize_t n = recvfrom(fd, buf, sizeof buf - 1, 0, (struct sockaddr *)&peer, &plen);
    if (n < 0)
        return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
    buf[n] = '\0';

    size_t req_len = strlen(DISCOVERY_REQUEST);
    if ((size_t)n != req_len || memcmp(buf, DISCOVERY_REQUEST, req_len) != 0)
        return 0;

    char reply[64];
    int rlen = snprintf(reply, sizeof reply, "%s%u", DISCOVERY_REPLY_PREFIX, (unsigned)tcp_port);
    if (sendto(fd, reply, (size_t)rlen, 0, (struct sockaddr *)&peer, plen) < 0)
        return -1;

    if (peer_ip && cap > 0 && !inet_ntop(AF_INET, &peer.sin_addr, peer_ip, (socklen_t)cap))
        peer_ip[0] = '\0';
    return 1;
}

static void send_probe(int fd, in_addr_t addr_be, uint16_t udp_port)
{
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = addr_be;
    dst.sin_port = htons(udp_port);
    // Errors are expected on some networks (no route, broadcast blocked).
    (void)sendto(fd, DISCOVERY_REQUEST, strlen(DISCOVERY_REQUEST), 0,
                 (struct sockaddr *)&dst, sizeof dst);
}

static void send_all_probes(int fd, uint16_t udp_port)
{
    send_probe(fd, htonl(INADDR_BROADCAST), udp_port);

    /* macOS (and some Linux setups) only deliver subnet-directed
     * broadcasts reliably, so also hit each interface's broadcast address. */
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) == 0) {
        for (struct ifaddrs *i = ifs; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
                continue;
            if (!(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_BROADCAST))
                continue;
            if (!i->ifa_broadaddr)
                continue;
            const struct sockaddr_in *b = (const struct sockaddr_in *)i->ifa_broadaddr;
            send_probe(fd, b->sin_addr.s_addr, udp_port);
        }
        freeifaddrs(ifs);
    }

    // Scheduler on this same machine.
    send_probe(fd, htonl(INADDR_LOOPBACK), udp_port);
}

// 1 = valid reply parsed, 0 = ignore this datagram.
static int parse_reply(const char *buf, uint16_t *port_out)
{
    size_t plen = strlen(DISCOVERY_REPLY_PREFIX);
    if (strncmp(buf, DISCOVERY_REPLY_PREFIX, plen) != 0)
        return 0;
    return parse_port(buf + plen, port_out) == 0;
}

int discovery_find(uint16_t udp_port, char *ip_out, size_t cap, uint16_t *port_out)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof on);

    for (int attempt = 0; attempt < DISCOVERY_RETRIES; attempt++) {
        send_all_probes(fd, udp_port);

        uint64_t deadline = now_ms() + DISCOVERY_TIMEOUT_MS;
        for (;;) {
            uint64_t now = now_ms();
            if (now >= deadline)
                break;

            struct pollfd p = { .fd = fd, .events = POLLIN, .revents = 0 };
            int rc = poll(&p, 1, (int)(deadline - now));
            if (rc < 0 && errno == EINTR)
                continue;
            if (rc <= 0)
                break;

            char buf[128];
            struct sockaddr_in from;
            socklen_t flen = sizeof from;
            ssize_t n = recvfrom(fd, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &flen);
            if (n <= 0)
                continue;
            buf[n] = '\0';

            uint16_t port;
            if (!parse_reply(buf, &port))
                continue;
            if (!inet_ntop(AF_INET, &from.sin_addr, ip_out, (socklen_t)cap))
                continue;
            *port_out = port;
            close(fd);
            return 0;
        }
    }
    close(fd);
    return -1;
}

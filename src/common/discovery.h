/*
 * discovery.h - Finding the scheduler over UDP broadcast (Section 2C).
 *
 * Request  (worker/client -> broadcast):  "OSN_DISCOVER v1"
 * Reply    (scheduler -> requester):      "OSN_SCHEDULER v1 <tcp_port>"
 *
 * The scheduler's IP is taken from the reply's source address.
 */
#ifndef OSN_DISCOVERY_H
#define OSN_DISCOVERY_H

#include <stddef.h>
#include <stdint.h>

#define DISCOVERY_REQUEST       "OSN_DISCOVER v1"
#define DISCOVERY_REPLY_PREFIX  "OSN_SCHEDULER v1 "

/* Scheduler: UDP socket bound to udp_port with SO_REUSEADDR/SO_REUSEPORT.
 * Add it to your poll() set. Returns fd or -1. */
int discovery_responder_open(uint16_t udp_port);

/* Scheduler: call when the responder fd is readable. Answers one valid
 * request with tcp_port. Returns 1 if it replied (peer_ip filled in when
 * non-NULL), 0 if the datagram was ignored, -1 on socket error. */
int discovery_responder_handle(int fd, uint16_t tcp_port, char *peer_ip, size_t cap);

/* Worker/client: broadcast up to DISCOVERY_RETRIES times, waiting up to
 * DISCOVERY_TIMEOUT_MS each time. Probes 255.255.255.255, every
 * interface's broadcast address, and 127.0.0.1. Blocks for at most ~6 s.
 * Returns 0 and fills ip_out/port_out on success, -1 if nobody answered.
 * Does not log: the caller logs the outcome (found / fallback). */
int discovery_find(uint16_t udp_port, char *ip_out, size_t cap, uint16_t *port_out);

#endif // OSN_DISCOVERY_H

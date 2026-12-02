// main.c - Scheduler entry point: parse the command line, start the server.
#include <stdio.h>
#include <string.h>

#include "sched.h"
#include "util.h"

static void usage(const char *prog)
{
    fprintf(stderr, "Usage: %s <port> <FIFO|PRIORITY> [-discovery-port <port>]\n", prog);
}

int main(int argc, char **argv)
{
    uint16_t     port;
    uint16_t     discovery_port = DEFAULT_DISCOVERY_PORT;
    sched_algo_t algo;

    if (argc != 3 && argc != 5) {
        usage(argv[0]);
        return 1;
    }
    if (parse_port(argv[1], &port) != 0) {
        fprintf(stderr, "Invalid port '%s' (expected 1-65535).\n", argv[1]);
        return 1;
    }
    if (sched_algo_parse(argv[2], &algo) != 0) {
        fprintf(stderr, "Unknown scheduling algorithm '%s' (use FIFO or PRIORITY).\n", argv[2]);
        return 1;
    }
    if (argc == 5) {
        if (strcmp(argv[3], "-discovery-port") != 0) {
            usage(argv[0]);
            return 1;
        }
        if (parse_port(argv[4], &discovery_port) != 0) {
            fprintf(stderr, "Invalid discovery port '%s' (expected 1-65535).\n", argv[4]);
            return 1;
        }
    }

    net_ignore_sigpipe();
    log_set_tag("SCHEDULER");

    g_sched.algo = algo;
    g_sched.tcp_port = port;
    g_sched.discovery_port = discovery_port;
    g_sched.next_worker_id = FIRST_WORKER_ID;
    g_sched.next_client_id = 1;

    return server_run() == 0 ? 0 : 1;
}

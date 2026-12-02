// main.c - Client entry point: arguments, discovery, login and the prompt loop.
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "client.h"
#include "discovery.h"
#include "log.h"
#include "util.h"

client_state_t g_client;

static volatile sig_atomic_t g_interrupted;

static void on_sigint(int sig) {
    (void)sig;
    g_interrupted = 1;
}

static void usage(const char *prog) {
    fprintf(stderr, "Usage: %s [<scheduler_ip> <scheduler_port>] "
                    "[-user <username>] [-discovery-port <port>]\n", prog);
}


static int parse_args(int argc, char **argv, const char **ip, uint16_t *port,
                      int *have_addr, const char **user, uint16_t *discovery_port) {
    *ip = NULL;
    *port = 0;
    *have_addr = 0;
    *user = NULL;
    *discovery_port = DEFAULT_DISCOVERY_PORT;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-user") == 0) {
            if (++i >= argc) return -1;
            *user = argv[i];
        } else if (strcmp(argv[i], "-discovery-port") == 0) {
            if (++i >= argc || parse_port(argv[i], discovery_port) != 0) return -1;
        } else if (!*have_addr) {
            if (i + 1 >= argc) return -1;
            *ip = argv[i];
            if (parse_port(argv[i + 1], port) != 0) return -1;
            *have_addr = 1;
            i++;
        } else {
            return -1;
        }
    }
    return 0;
}


static int read_username(char *buf, size_t cap) {
    // a line far longer than a username, so a long name is seen whole and
    // rejected instead of being cut down to one that fits
    char line[256];

    for (;;) {
        printf("Username: ");
        fflush(stdout);
        if (fgets(line, sizeof line, stdin) == NULL) return -1;

        size_t n = strlen(line);
        int whole = n > 0 && line[n - 1] == '\n';

        // even longer than the buffer: drop the rest of it, it can't be valid
        if (!whole && !feof(stdin)) {
            int ch;
            while ((ch = getchar()) != EOF && ch != '\n')
                ;
        }

        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';

        if ((whole || feof(stdin)) && username_valid(line) && n < cap) {
            memcpy(buf, line, n + 1);
            return 0;
        }

        // keep asking until it fits
        printf("[Client] Invalid username. Use 1-31 letters, digits, '_', '-', '.'.\n");
    }
}

static void copy_str(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int connect_and_login(const char *ip, uint16_t port, const char *user,
                             int reconnecting) {
    int fd = net_connect_tcp(ip, port);
    if (fd < 0) {
        log_line("Cannot connect to %s:%u.", ip, (unsigned)port);
        return -1;
    }

    msg_client_hello_t hello;
    memset(&hello, 0, sizeof hello);
    copy_str(hello.username, sizeof hello.username, user);

    wbuf_t hello_buf;
    wbuf_init(&hello_buf);
    msg_encode_client_hello(&hello_buf, &hello);

    if (net_send_wbuf(fd, MSG_CLIENT_HELLO, &hello_buf) != 0) {
        wbuf_free(&hello_buf);
        close(fd);
        return -1;
    }
    wbuf_free(&hello_buf);

    // wait for the hello ack before switching to the poll loop
    msg_t m;
    if (net_recv_msg(fd, &m) != 1) {
        close(fd);
        return -1;
    }

    if (m.type != MSG_CLIENT_HELLO_ACK) {
        log_line("Scheduler sent %s instead of a login reply.", msg_type_name(m.type));
        msg_free(&m);
        close(fd);
        return -1;
    }

    msg_client_hello_ack_t ack;
    int ok = msg_decode_client_hello_ack(&m, &ack);
    msg_free(&m);

    if (ok != 0 || !ack.ok) {
        close(fd);
        log_line("Login rejected: %s", ok == 0 ? ack.message : "malformed reply");
        return -1;
    }

    if (reconnecting) {
        printf("[Client] Reconnected.\n");
    } else {
        printf("[Client] Connected to Scheduler.\n");
        printf("Logged in as %s.\n", user);
    }
    fflush(stdout);

    net_set_nonblocking(fd);
    conn_init(&g_client.conn, fd);

    copy_str(g_client.user, sizeof g_client.user, user);
    copy_str(g_client.ip, sizeof g_client.ip, ip);
    g_client.port = port;
    g_client.following = 0;
    g_client.prompted = 0;
    client_prompt();

    return 0;
}


int client_send(uint16_t type, const wbuf_t *payload) {
    if (g_client.conn.fd < 0) return -1;

    if (conn_send_wbuf(&g_client.conn, type, payload) != 0) {
        log_line("Client send failed: %s", strerror(errno));
        conn_close(&g_client.conn);
        return -1;
    }

    return 0;
}


static void send_unfollow(void) {
    msg_id_req_t r = { .id = g_client.following };
    wbuf_t b;
    wbuf_init(&b);
    msg_encode_id_req(&b, &r);
    client_send(MSG_LOGS_UNFOLLOW, &b);
    wbuf_free(&b);
}


int client_loop(void) {
    char line[4096];

    for (;;) {
        if (g_client.conn.fd < 0)
            return -1;

        if (g_interrupted) {
            g_interrupted = 0;

            if (g_client.following != 0) {
                send_unfollow();
                g_client.following = 0;
                printf("\n");
                g_client.prompted = 0;
            }

            client_prompt();
        }

        struct pollfd pfd[2];
        pfd[0].fd = STDIN_FILENO;
        pfd[0].events = POLLIN;
        pfd[1].fd = g_client.conn.fd;
        pfd[1].events = POLLIN | (conn_has_pending(&g_client.conn) ? POLLOUT : 0);

        int rc = poll(pfd, 2, -1);

        if (rc < 0) {
            if (errno == EINTR) continue;
            log_line("poll() failed: %s", strerror(errno));
            return -1;
        }

        if (pfd[1].revents & POLLOUT) {
            if (conn_flush(&g_client.conn) < 0) return -1;
        }

        if (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            int r = conn_read(&g_client.conn);

            for (;;) {
                msg_t m;
                int got = conn_next_msg(&g_client.conn, &m);

                if (got == 0) break;

                if (got < 0) {
                    log_line("Malformed message from scheduler.");
                    return -1;
                }

                client_print_message(&m);
                msg_free(&m);
            }

            if (r <= 0) return -1;
        }

        // a closed pipe reports only POLLHUP: read it so fgets() sees the end
        if (pfd[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (fgets(line, sizeof line, stdin) == NULL) return 0;

            size_t n = strlen(line);
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
                line[--n] = '\0';

            if (n == 0) {
                client_prompt();
                continue;
            }

            (void)client_handle_command(line);
            client_prompt();
        }
    }
}


int main(int argc, char **argv) {
    const char *ip_arg;
    const char *user_arg;
    uint16_t port_arg;
    uint16_t discovery_port;
    int have_addr;

    if (parse_args(argc, argv, &ip_arg, &port_arg, &have_addr,
                   &user_arg, &discovery_port) != 0) {
        usage(argv[0]);
        return 1;
    }

    net_ignore_sigpipe();
    log_set_tag("CLIENT");
    signal(SIGINT, on_sigint);

    // unbuffered: lines fgets() hasn't read yet stay in the fd, so poll()
    // still sees them (several commands pasted at once all run)
    setvbuf(stdin, NULL, _IONBF, 0);

    char user[USERNAME_MAX + 1];
    if (user_arg != NULL) {
        if (!username_valid(user_arg)) {
            fprintf(stderr, "client: invalid username '%s'\n", user_arg);
            return 1;
        }
        copy_str(user, sizeof user, user_arg);
    } else if (read_username(user, sizeof user) != 0) {
        return 1;
    }

    int attempts = 0;
    int reconnecting = 0;

    for (;;) {
        char ip[64];
        uint16_t port;

        log_line("Looking for scheduler via UDP discovery (port %u)...",
                 (unsigned)discovery_port);

        if (discovery_find(discovery_port, ip, sizeof ip, &port) == 0) {
            log_line("Scheduler found at %s:%u.", ip, (unsigned)port);
        } else if (have_addr) {
            copy_str(ip, sizeof ip, ip_arg);
            port = port_arg;
            log_line("No discovery reply, using fallback %s:%u.", ip, (unsigned)port);
        } else {
            log_line("No discovery reply and no fallback address.");
            return 1;
        }

        if (connect_and_login(ip, port, user, reconnecting) == 0) {
            attempts = 0;

            int rc = client_loop();
            conn_close(&g_client.conn);
            g_client.following = 0;
            g_client.prompted = 0;

            if (rc == 0) return 0;

            printf("\n[Client] Connection lost. Reconnecting...\n");
            fflush(stdout);
            reconnecting = 1;
        } else {
            log_line("Connection failed.");
        }

        if (++attempts >= 3) {
            log_line("Giving up after %d attempts.", attempts);
            return 1;
        }

        sleep(1);
    }
}

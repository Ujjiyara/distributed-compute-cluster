#ifndef CLIENT_H
#define CLIENT_H

#include <stdint.h>

#include "config.h"
#include "net.h"
#include "protocol.h"


typedef struct {
    conn_t   conn;
    char     user[USERNAME_MAX + 1];
    char     ip[64];
    uint16_t port;
    uint32_t following;   // job id for logs -f, 0 = none
    int      prompted;    // client prompt is on screen
} client_state_t;

extern client_state_t g_client;

void client_prompt(void);
int  client_send(uint16_t type, const wbuf_t *payload);
int  client_handle_command(char *line);
void client_print_message(const msg_t *m);
int  client_loop(void);

#endif // CLIENT_H

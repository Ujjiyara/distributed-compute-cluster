// commands.c - Parse a client command line and send the matching request.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "client.h"
#include "util.h"

static void usage_submit(void) {
    printf("[Client] Usage: submit <binary> -cores <n> -ram <MB> -time <sec> "
           "-prio <1-3> [-gpu <n>] [-depends-on <ids>] [-group <id>] "
           "[-preemptible] [-every <sec>]\n");
}

static int send_id(uint16_t type, uint32_t id) {
    msg_id_req_t r = { .id = id };
    wbuf_t b;
    wbuf_init(&b);
    msg_encode_id_req(&b, &r);
    int rc = client_send(type, &b);
    wbuf_free(&b);
    return rc;
}

static int parse_u32_arg(char **save, uint32_t *out, int allow_zero) {
    char *v = strtok_r(NULL, " \t", save);

    if (v == NULL || parse_u32(v, out) != 0) return -1;
    if (!allow_zero && *out == 0) return -1;
    return 0;
}

static int command_submit(char *save) {
    msg_submit_t req;
    char *binary = strtok_r(NULL, " \t", &save);

    if (binary == NULL) {
        usage_submit();
        return -1;
    }

    memset(&req, 0, sizeof req);
    snprintf(req.binary, sizeof req.binary, "%s", binary);

    int have_cores = 0, have_ram = 0, have_time = 0, have_prio = 0;

    for (char *tok = strtok_r(NULL, " \t", &save); tok != NULL;
         tok = strtok_r(NULL, " \t", &save)) {
        if (strcmp(tok, "-cores") == 0) {
            if (parse_u32_arg(&save, &req.cores, 0) != 0) { usage_submit(); return -1; }
            have_cores = 1;
        } else if (strcmp(tok, "-ram") == 0) {
            if (parse_u32_arg(&save, &req.ram_mb, 0) != 0) { usage_submit(); return -1; }
            have_ram = 1;
        } else if (strcmp(tok, "-time") == 0) {
            if (parse_u32_arg(&save, &req.time_sec, 0) != 0) { usage_submit(); return -1; }
            have_time = 1;
        } else if (strcmp(tok, "-prio") == 0) {
            uint32_t n;
            if (parse_u32_arg(&save, &n, 0) != 0) { usage_submit(); return -1; }
            if (n < 1 || n > 3) { usage_submit(); return -1; }
            req.prio = (uint8_t)n;
            have_prio = 1;
        } else if (strcmp(tok, "-gpu") == 0) {
            if (parse_u32_arg(&save, &req.gpu, 1) != 0) { usage_submit(); return -1; }
        } else if (strcmp(tok, "-group") == 0) {
            if (parse_u32_arg(&save, &req.group_id, 0) != 0) { usage_submit(); return -1; }
        } else if (strcmp(tok, "-every") == 0) {
            if (parse_u32_arg(&save, &req.every_sec, 0) != 0) { usage_submit(); return -1; }
        } else if (strcmp(tok, "-preemptible") == 0) {
            req.preemptible = 1;
        } else if (strcmp(tok, "-depends-on") == 0) {
            char *v = strtok_r(NULL, " \t", &save);
            if (v == NULL || parse_depends(v, req.deps, MAX_DEPS, &req.n_deps) != 0) {
                usage_submit();
                return -1;
            }
        } else {
            usage_submit();
            return -1;
        }
    }

    // every flag is in separate branches above
    if (!have_cores || !have_ram || !have_time || !have_prio) {
        usage_submit();
        return -1;
    }

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_submit(&b, &req);
    int rc = client_send(MSG_SUBMIT, &b);
    wbuf_free(&b);

    return rc;
}


int client_handle_command(char *line) {
    char *save = NULL;
    char *cmd = strtok_r(line, " \t", &save);

    if (cmd == NULL) return 0;

    if (strcmp(cmd, "nodes") == 0) {
        wbuf_t b;
        wbuf_init(&b);
        int rc = client_send(MSG_NODES_REQ, &b);
        wbuf_free(&b);
        return rc;
    }

    if (strcmp(cmd, "submit") == 0) return command_submit(save);

    if (strcmp(cmd, "status") == 0) {
        uint32_t id;
        if (parse_u32_arg(&save, &id, 0) != 0) {
            printf("[Client] Usage: status <job_id>\n");
            return -1;
        }
        return send_id(MSG_STATUS_REQ, id);
    }

    if (strcmp(cmd, "logs") == 0) {
        uint32_t id;
        if (parse_u32_arg(&save, &id, 0) != 0) {
            printf("[Client] Usage: logs <job_id> [-f]\n");
            return -1;
        }

        char *flag = strtok_r(NULL, " \t", &save);
        int follow = (flag != NULL && strcmp(flag, "-f") == 0);

        if (flag != NULL && !follow) {
            printf("[Client] Usage: logs <job_id> [-f]\n");
            return -1;
        }

        msg_logs_req_t r = { .job_id = id, .follow = (uint8_t)follow };

        if (follow) g_client.following = id;

        wbuf_t b;
        wbuf_init(&b);
        msg_encode_logs_req(&b, &r);
        int rc = client_send(MSG_LOGS_REQ, &b);
        wbuf_free(&b);

        if (rc != 0) g_client.following = 0;
        return rc;
    }

    if (strcmp(cmd, "cancel") == 0) {
        uint32_t id;
        if (parse_u32_arg(&save, &id, 0) != 0) {
            printf("[Client] Usage: cancel <job_id>\n");
            return -1;
        }
        return send_id(MSG_CANCEL_REQ, id);
    }

    if (strcmp(cmd, "migrate") == 0) {
        uint32_t id;
        if (parse_u32_arg(&save, &id, 0) != 0) {
            printf("[Client] Usage: migrate <job_id>\n");
            return -1;
        }
        return send_id(MSG_MIGRATE_REQ, id);
    }

    if (strcmp(cmd, "crons") == 0) {
        wbuf_t b;
        wbuf_init(&b);
        int rc = client_send(MSG_CRONS_REQ, &b);
        wbuf_free(&b);
        return rc;
    }

    if (strcmp(cmd, "cancel-cron") == 0) {
        uint32_t id;
        if (parse_u32_arg(&save, &id, 0) != 0) {
            printf("[Client] Usage: cancel-cron <template_id>\n");
            return -1;
        }
        return send_id(MSG_CANCEL_CRON_REQ, id);
    }

    printf("[Client] Unknown command '%s'.\n", cmd);
    return -1;
}

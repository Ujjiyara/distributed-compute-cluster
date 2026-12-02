// print.c - Print scheduler replies, events and job output on the client.
#include <stdio.h>
#include <string.h>

#include "client.h"
#include "log.h"
#include "states.h"

void client_prompt(void) {
    if (g_client.following != 0 || g_client.prompted)
        return;

    printf("client> ");
    fflush(stdout);
    g_client.prompted = 1;
}

static void print_reply(const msg_reply_t *r) {
    if (r->text_len > 0)
        fwrite(r->text, 1, r->text_len, stdout);

    if (r->text_len == 0 || r->text[r->text_len - 1] != '\n')
        putchar('\n');

    fflush(stdout);
}


static void print_submit_resp(const msg_submit_resp_t *r) {
    switch (r->status) {
    case SUBMIT_OK:
        printf("[Client] Job ID assigned: %u\n", r->job_id);
        if (r->state == JOB_WAITING && r->message[0] != '\0')
            printf("[Client] %s\n", r->message);
        break;

    case SUBMIT_QUEUE_FULL:
        printf("[Client] Queue is full. Try again later.\n");
        break;

    case SUBMIT_CRON_REGISTERED:
        printf("[Client] Cron template ID assigned: %u\n", r->template_id);
        break;

    case SUBMIT_BAD_REQUEST:
    case SUBMIT_BAD_DEPENDENCY:
    default:
        printf("[Client] %s\n", r->message[0] ? r->message : "Submit failed.");
        break;
    }
    fflush(stdout);
}


void client_print_message(const msg_t *m) {
    // output takes over the prompt line; a fresh prompt follows below
    g_client.prompted = 0;

    switch (m->type) {
    case MSG_REPLY: {
        msg_reply_t r;
        if (msg_decode_reply(m, &r) == 0) print_reply(&r);
        break;
    }

    case MSG_EVENT: {
        msg_event_t e;
        if (msg_decode_event(m, &e) == 0) {
            printf("\r[Event] %s\n", e.text);
            fflush(stdout);
        }
        break;
    }

    case MSG_SUBMIT_RESP: {
        msg_submit_resp_t r;
        if (msg_decode_submit_resp(m, &r) == 0) print_submit_resp(&r);
        break;
    }

    case MSG_LOG_DATA: {
        msg_job_data_t d;
        if (msg_decode_job_data(m, &d) == 0) {
            fwrite(d.data, 1, d.data_len, stdout);
            fflush(stdout);
        }
        break;
    }

    case MSG_LOG_END: {
        msg_log_end_t e;
        if (msg_decode_log_end(m, &e) == 0) {
            if (e.reason == LOGEND_FINISHED)
                printf("\n-- Job %u finished --\n", e.job_id);
            else if (e.reason == LOGEND_NO_SUCH_JOB)
                printf("[Client] No such job.\n");

            fflush(stdout);

            // a snapshot ends only itself; a terminal stream ends the follow
            if (e.reason != LOGEND_SNAPSHOT && e.job_id == g_client.following)
                g_client.following = 0;
        }
        break;
    }

    default:
        log_line("Unexpected message %s.", msg_type_name(m->type));
        break;
    }

    // the socket can receive events while the prompt is sitting there
    if (m->type != MSG_LOG_DATA && g_client.following == 0)
        client_prompt();
}

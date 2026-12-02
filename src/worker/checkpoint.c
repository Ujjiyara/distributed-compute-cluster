/*
 * checkpoint.c - Job checkpoints (Section 14, worker side).
 *
 * Every job gets OSN_CHECKPOINT_DIR (<job folder>/checkpoint). A job that
 * wants to survive a move saves its progress in $OSN_CHECKPOINT_DIR/state
 * (temp file + rename) and reads it back when it starts.
 *
 * Every CHECKPOINT_POLL_MS the worker stat()s that file. When it changed,
 * the worker reads it and sends it to the scheduler, which keeps the
 * latest one. When the job starts again (migration, preemption, dead
 * worker), the scheduler sends CHECKPOINT_RESTORE just before ASSIGN_JOB;
 * the worker holds it until the assign arrives, and the job's child
 * writes it into the new checkpoint folder before exec.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log.h"
#include "sha256.h"
#include "worker.h"

#define MAX_HELD 16   // restores waiting for their ASSIGN_JOB

static ckpt_restore_t *g_held[MAX_HELD];

void checkpoint_free(ckpt_restore_t *r)
{
    if (r) {
        free(r->data);
        free(r);
    }
}

void checkpoint_hold(const msg_checkpoint_t *m)
{
    if (m->data_len > CHECKPOINT_MAX_BYTES) {
        log_line("Job %u: checkpoint #%u to restore is %u bytes, over the limit; ignoring it.",
                 m->job_id, m->seq, m->data_len);
        return;
    }

    ckpt_restore_t *r = calloc(1, sizeof *r);
    uint8_t *data = malloc(m->data_len ? m->data_len : 1);
    if (!r || !data) {
        free(r);
        free(data);
        log_line("Job %u: out of memory for its checkpoint; it will start from scratch.", m->job_id);
        return;
    }
    memcpy(data, m->data, m->data_len);
    r->job_id = m->job_id;
    r->seq = m->seq;
    r->data = data;
    r->len = m->data_len;

    // A newer restore for the same job replaces the old one; else take a free slot.
    int slot = -1;
    for (int i = 0; i < MAX_HELD && slot < 0; i++) {
        if (g_held[i] && g_held[i]->job_id == m->job_id)
            slot = i;
    }
    for (int i = 0; i < MAX_HELD && slot < 0; i++) {
        if (!g_held[i])
            slot = i;
    }
    if (slot < 0)
        slot = 0;   // all full of restores whose assign never came: drop one
    checkpoint_free(g_held[slot]);
    g_held[slot] = r;

    log_line("Job %u: holding checkpoint #%u (%u bytes) until the job is assigned.", r->job_id,
             r->seq, r->len);
}

ckpt_restore_t *checkpoint_take(uint32_t job_id)
{
    for (int i = 0; i < MAX_HELD; i++) {
        if (g_held[i] && g_held[i]->job_id == job_id) {
            ckpt_restore_t *r = g_held[i];
            g_held[i] = NULL;
            return r;
        }
    }
    return NULL;
}

void checkpoint_clear_held(void)
{
    for (int i = 0; i < MAX_HELD; i++) {
        checkpoint_free(g_held[i]);
        g_held[i] = NULL;
    }
}

void checkpoint_job_started(wjob_t *j, const ckpt_restore_t *r)
{
    // Numbering carries on from the restored checkpoint, and an unchanged
    // copy of it is never sent back as if it were new.
    j->ckpt_seq = r ? r->seq : 0;
    j->ckpt_hash[0] = '\0';
    if (r)
        sha256_buf_hex(r->data, r->len, j->ckpt_hash);
}

// Read at most cap bytes. Returns the count, or -1 on error.
static ssize_t read_up_to(int fd, uint8_t *buf, size_t cap)
{
    size_t got = 0;
    while (got < cap) {
        ssize_t n = read(fd, buf + got, cap - got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return -1;
        if (n == 0)
            break;
        got += (size_t)n;
    }
    return (ssize_t)got;
}

void checkpoint_poll(wjob_t *j)
{
    char path[sizeof j->dir + sizeof JOB_CHECKPOINT_SUBDIR + sizeof CHECKPOINT_FILE + 2];
    snprintf(path, sizeof path, "%s/%s/%s", j->dir, JOB_CHECKPOINT_SUBDIR, CHECKPOINT_FILE);

    struct stat st;
    if (lstat(path, &st) != 0)
        return;   // no checkpoint written yet
    struct timespec mt = STAT_MTIME(st);
    if (mt.tv_sec == j->ckpt_mtime.tv_sec && mt.tv_nsec == j->ckpt_mtime.tv_nsec &&
        (uint64_t)st.st_ino == j->ckpt_ino && (int64_t)st.st_size == j->ckpt_size)
        return;   // unchanged since the last look
    j->ckpt_mtime = mt;
    j->ckpt_ino = (uint64_t)st.st_ino;
    j->ckpt_size = (int64_t)st.st_size;

    /* The worker may be root: only read a plain file the job itself wrote,
     * so a planted symlink or hard link can't make it send someone else's
     * file to the scheduler. */
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 ||
        (g_worker.is_root && st.st_uid != g_worker.job_uid)) {
        log_line("Job %u: ignoring its checkpoint file (not a plain file of its own).", j->job_id);
        return;
    }
    if (st.st_size > CHECKPOINT_MAX_BYTES) {
        log_line("Job %u: checkpoint is %lld bytes, over the %d-byte limit; not sent.", j->job_id,
                 (long long)st.st_size, CHECKPOINT_MAX_BYTES);
        return;
    }

    static uint8_t buf[CHECKPOINT_MAX_BYTES + 1];
    ssize_t n = -1;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd >= 0) {
        struct stat fst;
        if (fstat(fd, &fst) == 0 && fst.st_ino == st.st_ino && S_ISREG(fst.st_mode))
            n = read_up_to(fd, buf, sizeof buf);
        close(fd);
    }
    if (n < 0 || n > CHECKPOINT_MAX_BYTES)
        return;   // replaced in between (seen next time), or grew past the limit

    char hash[HASH_HEX_LEN + 1];
    sha256_buf_hex(buf, (size_t)n, hash);
    if (strcmp(hash, j->ckpt_hash) == 0)
        return;   // same contents as the last one sent or restored

    j->ckpt_seq++;
    memcpy(j->ckpt_hash, hash, sizeof hash);

    msg_checkpoint_t c = { .job_id = j->job_id, .seq = j->ckpt_seq, .data = buf,
                           .data_len = (uint32_t)n };
    wbuf_t b;
    wbuf_init(&b);
    msg_encode_checkpoint(&b, &c);
    link_send(MSG_CHECKPOINT, &b);
    wbuf_free(&b);

    log_line("Job %u checkpoint #%u (%zd bytes) sent to the scheduler.", j->job_id, j->ckpt_seq, n);
}

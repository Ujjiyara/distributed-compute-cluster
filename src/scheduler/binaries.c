// binaries.c - Send each job's executable to the worker that runs it.
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "sched.h"
#include "sha256.h"
#include "util.h"

// Hashes of the binaries one worker reported, from its CACHE_INVENTORY.
struct worker_cache {
    char    (*hashes)[HASH_HEX_LEN + 1];
    uint32_t n;
    uint32_t cap;
};

// Read a whole file into a fresh buffer. 0 ok, -1 on error.
static int read_file(const char *path, uint8_t **out, size_t *len) {
    FILE *f = fopen(path, "rb");

    if (f == NULL)
        return -1;

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }

    long n = ftell(f);

    if (n < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -1;
    }

    uint8_t *buf = malloc(n > 0 ? (size_t)n : 1);

    if (buf == NULL) {
        fclose(f);
        return -1;
    }

    if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return -1;
    }

    fclose(f);

    *out = buf;
    *len = (size_t)n;
    return 0;
}

// 1 if the worker's list holds this hash.
static int cache_has(const struct worker_cache *c, const char *hash) {
    if (c == NULL || hash == NULL || hash[0] == '\0')
        return 0;

    for (uint32_t i = 0; i < c->n; i++) {
        if (strcmp(c->hashes[i], hash) == 0)
            return 1;
    }

    return 0;
}

// Remember that the worker now has this hash (it was just sent the file).
static void cache_add(worker_t *w, const char *hash) {
    if (cache_has(w->cache, hash))
        return;

    if (w->cache == NULL) {
        w->cache = calloc(1, sizeof *w->cache);
        if (w->cache == NULL)
            return;
    }

    struct worker_cache *c = w->cache;

    if (c->n == c->cap) {
        uint32_t cap = c->cap ? c->cap * 2 : 8;
        char (*p)[HASH_HEX_LEN + 1] = realloc(c->hashes, cap * sizeof *p);
        if (p == NULL)
            return;
        c->hashes = p;
        c->cap = cap;
    }

    snprintf(c->hashes[c->n], sizeof c->hashes[c->n], "%s", hash);
    c->n++;
}

// Forget one hash. 1 if it was there.
static int cache_drop(struct worker_cache *c, const char *hash) {
    if (c == NULL || hash == NULL)
        return 0;

    for (uint32_t i = 0; i < c->n; i++) {
        if (strcmp(c->hashes[i], hash) != 0)
            continue;

        memmove(c->hashes[i], c->hashes[i + 1],
                (c->n - i - 1) * sizeof *c->hashes);
        c->n--;
        return 1;
    }

    return 0;
}

void binaries_prepare_job(job_t *job) {
    if (job == NULL) return;

    job->bin_mode = BIN_PATH;
    job->bin_hash[0] = '\0';
    job->bin_size = 0;

    // a bare name is looked up in PATH by the worker
    if (strchr(job->binary, '/') == NULL) {
        log_line("Job %u: binary %s (PATH).", job->id, job->binary);
        return;
    }

    struct stat st;

    if (stat(job->binary, &st) != 0) {
        log_line("Job %u: cannot stat %s (%s), assuming PATH.", job->id,
                 job->binary, strerror(errno));
        return;
    }

    if (!S_ISREG(st.st_mode)) {
        log_line("Job %u: %s is not a regular file, assuming PATH.",
                 job->id, job->binary);
        return;
    }

    char hash[HASH_HEX_LEN + 1];

    if (sha256_file_hex(job->binary, hash) != 0) {
        log_line("Job %u: cannot hash %s, assuming PATH.", job->id,
                 job->binary);
        return;
    }

    job->bin_mode = BIN_FILE;
    memcpy(job->bin_hash, hash, sizeof hash);
    job->bin_size = (uint64_t)st.st_size;

    log_line("Job %u: binary %s (file, %llu bytes, sha %s).", job->id,
             job->binary, (unsigned long long)job->bin_size, job->bin_hash);
}

int binaries_worker_has(const worker_t *w, const job_t *job) {
    if (w == NULL || job == NULL)
        return 0;

    if (job->bin_mode != BIN_FILE)
        return 0;

    return cache_has(w->cache, job->bin_hash);
}

int binaries_send_assign(job_t *job, worker_t *w) {
    if (job == NULL || w == NULL) return -1;

    // only a file job can be cached; a hit sends the hash alone
    int cached = job->bin_mode == BIN_FILE && cache_has(w->cache, job->bin_hash);
    int transfer = job->bin_mode == BIN_FILE && !cached;

    msg_assign_job_t a;
    memset(&a, 0, sizeof a);

    a.job_id = job->id;
    a.attempt = job->attempt;
    a.cores = job->cores;
    a.ram_mb = job->ram_mb;
    a.time_sec = job->time_sec;
    a.gpu = job->gpu;
    a.prio = job->prio;
    a.bin_mode = cached ? BIN_CACHED : job->bin_mode;

    snprintf(a.name, sizeof a.name, "%s", path_basename(job->binary));

    if (job->bin_mode == BIN_FILE)
        snprintf(a.hash, sizeof a.hash, "%s", job->bin_hash);

    uint8_t *data = NULL;
    size_t len = 0;

    if (transfer) {
        if (read_file(job->binary, &data, &len) != 0) {
            log_line("Job %u: cannot read %s for Worker %u.", job->id,
                     job->binary, w->id);
            return -1;
        }

        if (len > UINT32_MAX) {
            log_line("Job %u: %s is too large to send.", job->id, job->binary);
            free(data);
            return -1;
        }

        a.data = data;
        a.data_len = (uint32_t)len;
    }

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_assign_job(&b, &a);

    int rc = worker_send(w, MSG_ASSIGN_JOB, &b);

    wbuf_free(&b);
    free(data);

    if (rc != 0)
        return -1;

    // the spec's wording: the path as submitted and a short hash
    if (cached) {
        log_line("Job %u: %s already cached (sha %.12s...) on Worker %u, not sending",
                 job->id, job->binary, a.hash, w->id);
    } else if (job->bin_mode == BIN_FILE) {
        log_line("Job %u: sent %s (%u bytes, sha %.12s...) -> Worker %u", job->id,
                 job->binary, a.data_len, a.hash, w->id);
        // it has the file now, so the next job from it is a cache hit even
        // before the worker's next inventory arrives
        cache_add(w, job->bin_hash);
    } else {
        log_line("Job %u: %s runs by name (PATH), nothing sent -> Worker %u", job->id,
                 job->binary, w->id);
    }

    return 0;
}

void binaries_on_inventory(worker_t *w, const msg_cache_inventory_t *m) {
    if (w == NULL || m == NULL)
        return;

    // the decoded hashes die with the message, so copy them now
    char (*hashes)[HASH_HEX_LEN + 1] = NULL;

    if (m->n > 0) {
        hashes = calloc(m->n, sizeof *hashes);
        if (hashes == NULL) {
            log_line("Worker %u: out of memory for the cache inventory.", w->id);
            return;
        }

        for (uint32_t i = 0; i < m->n; i++)
            snprintf(hashes[i], sizeof hashes[i], "%s", m->hashes[i]);
    }

    if (w->cache == NULL) {
        w->cache = calloc(1, sizeof *w->cache);
        if (w->cache == NULL) {
            log_line("Worker %u: out of memory for the cache list.", w->id);
            free(hashes);
            return;
        }
    }

    // the inventory is the whole truth, so the old list goes
    free(w->cache->hashes);
    w->cache->hashes = hashes;
    w->cache->n = m->n;
    w->cache->cap = m->n;

    log_line("Worker %u: cache inventory, %u hashes.", w->id, m->n);
}

void binaries_on_cache_miss(worker_t *w, const msg_cache_miss_t *m) {
    if (w == NULL || m == NULL)
        return;

    // the worker no longer has it, whatever the job does next
    cache_drop(w->cache, m->hash);

    job_t *job = job_find(m->job_id);

    if (job == NULL || job->worker_id != w->id || job->state != JOB_RUNNING)
        return;

    if (job->bin_mode != BIN_FILE || strcmp(m->hash, job->bin_hash) != 0)
        return;

    // a miss is not a failed attempt: same attempt, same worker, full file
    log_line("Worker %u: cache miss on %s, resending Job %u.", w->id,
             m->hash, job->id);

    if (binaries_send_assign(job, w) != 0)
        log_line("Job %u: resend to Worker %u failed.", job->id, w->id);
}

void binaries_worker_free(worker_t *w) {
    if (w == NULL || w->cache == NULL)
        return;

    free(w->cache->hashes);
    free(w->cache);
    w->cache = NULL;
}

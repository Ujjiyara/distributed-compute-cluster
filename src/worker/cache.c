/*
 * cache.c - The worker's executable cache (Section 13, worker side).
 *
 * Programs are identified by content: each one is stored once in the
 * cache folder ($OSN_CACHE_DIR, default ./cache) as "<name>-<sha256>".
 * A file's modification time is when a job last started from it, so the
 * least-recently-used order survives a worker restart.
 *
 * When a new program pushes the folder over $OSN_CACHE_SIZE_MB (default
 * 512), least recently used programs are deleted until it fits, except
 * the one just stored and any a running job uses. The scheduler is told
 * what is left (CACHE_INVENTORY) after every change and on connect.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log.h"
#include "sha256.h"
#include "util.h"
#include "worker.h"

#define CACHE_NAME_PART_MAX 100   // keeps "<name>-<hash>" under the 255-byte file name limit
#define CACHE_DIR_MAX       512   // so "<dir>/<file>" always fits in MAX_PATH_LEN

static struct {
    int      enabled;
    char     dir[CACHE_DIR_MAX];  // absolute: job children chdir before copying from it
    uint64_t limit_bytes;
} g_cache;

typedef struct {
    char            file[CACHE_NAME_PART_MAX + HASH_HEX_LEN + 2];
    char            hash[HASH_HEX_LEN + 1];
    uint64_t        size;
    struct timespec used;
    int             gone;
} entry_t;

// "<name>-<64 lowercase hex>": copy out the hash. 0 if the name fits.
static int parse_cache_name(const char *file, char *hash)
{
    size_t len = strlen(file);
    if (file[0] == '.' || len < HASH_HEX_LEN + 2 || file[len - HASH_HEX_LEN - 1] != '-')
        return -1;
    const char *h = file + len - HASH_HEX_LEN;
    for (int i = 0; i < HASH_HEX_LEN; i++) {
        if (!((h[i] >= '0' && h[i] <= '9') || (h[i] >= 'a' && h[i] <= 'f')))
            return -1;
    }
    memcpy(hash, h, HASH_HEX_LEN + 1);
    return 0;
}

// Every cached program. Returns the count; *out is malloc'd (free it).
static int scan(entry_t **out)
{
    *out = NULL;
    DIR *d = opendir(g_cache.dir);
    if (!d)
        return 0;

    int n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        char hash[HASH_HEX_LEN + 1];
        if (strlen(de->d_name) >= sizeof (*out)->file || parse_cache_name(de->d_name, hash) != 0)
            continue;

        char path[MAX_PATH_LEN];
        struct stat st;
        snprintf(path, sizeof path, "%s/%s", g_cache.dir, de->d_name);
        if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode))
            continue;

        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            entry_t *p = realloc(*out, (size_t)cap * sizeof *p);
            if (!p)
                break;
            *out = p;
        }
        entry_t *e = &(*out)[n++];
        memset(e, 0, sizeof *e);
        snprintf(e->file, sizeof e->file, "%s", de->d_name);
        memcpy(e->hash, hash, sizeof e->hash);
        e->size = (uint64_t)st.st_size;
        e->used = STAT_MTIME(st);
    }
    closedir(d);
    return n;
}

static int older(struct timespec a, struct timespec b)
{
    return a.tv_sec != b.tv_sec ? a.tv_sec < b.tv_sec : a.tv_nsec < b.tv_nsec;
}

// A running job was started from this program.
static int in_use(const char *hash)
{
    for (int i = 0; i < MAX_JOBS_PER_WORKER; i++) {
        if (g_jobs[i].used && strcmp(g_jobs[i].bin_hash, hash) == 0)
            return 1;
    }
    return 0;
}

// Delete least recently used programs until the folder fits the limit.
static void enforce_limit(const char *keep_hash)
{
    entry_t *e;
    int n = scan(&e);
    uint64_t total = 0;
    for (int i = 0; i < n; i++)
        total += e[i].size;

    while (total > g_cache.limit_bytes) {
        int victim = -1;
        for (int i = 0; i < n; i++) {
            if (e[i].gone || strcmp(e[i].hash, keep_hash) == 0 || in_use(e[i].hash))
                continue;
            if (victim < 0 || older(e[i].used, e[victim].used))
                victim = i;
        }
        if (victim < 0) {
            log_line("Cache is %llu KB, over its %llu KB limit, but everything left is in use.",
                     (unsigned long long)(total / 1024),
                     (unsigned long long)(g_cache.limit_bytes / 1024));
            break;
        }

        char path[MAX_PATH_LEN];
        snprintf(path, sizeof path, "%s/%s", g_cache.dir, e[victim].file);
        if (unlink(path) != 0 && errno != ENOENT) {
            log_line("Cannot evict %s from the cache: %s", e[victim].file, strerror(errno));
            break;
        }
        e[victim].gone = 1;
        total -= e[victim].size;
        log_line("Cache over its %llu KB limit: evicted %s (least recently used, %llu KB).",
                 (unsigned long long)(g_cache.limit_bytes / 1024), e[victim].file,
                 (unsigned long long)(e[victim].size / 1024));
    }
    free(e);
}

void cache_init(void)
{
    const char *dir = getenv(CACHE_DIR_ENV);
    if (!dir || !*dir)
        dir = CACHE_DIR_DEFAULT;

    uint32_t mb = CACHE_SIZE_DEFAULT_MB;
    const char *size = getenv(CACHE_SIZE_ENV);
    if (size && *size && (parse_u32(size, &mb) != 0 || mb == 0)) {
        log_line("WARNING: %s=%s is not a size in MB; using %d MB.", CACHE_SIZE_ENV, size,
                 CACHE_SIZE_DEFAULT_MB);
        mb = CACHE_SIZE_DEFAULT_MB;
    }
    g_cache.limit_bytes = (uint64_t)mb * 1024 * 1024;

    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        log_line("WARNING: cannot create cache folder %s (%s); programs won't be cached.", dir,
                 strerror(errno));
        return;
    }
    char *abs = realpath(dir, NULL);
    const char *why = !abs                               ? strerror(errno)
                      : strlen(abs) >= sizeof g_cache.dir ? "path too long"
                      : access(abs, W_OK | X_OK) != 0     ? strerror(errno)
                                                          : NULL;
    if (why) {
        log_line("WARNING: cache folder %s is not usable (%s); programs won't be cached.", dir, why);
        free(abs);
        return;
    }
    snprintf(g_cache.dir, sizeof g_cache.dir, "%s", abs);
    free(abs);
    g_cache.enabled = 1;

    // Half-written files from a worker that died mid-store
    DIR *d = opendir(g_cache.dir);
    struct dirent *de;
    while (d && (de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, ".tmp-", 5) == 0) {
            char path[MAX_PATH_LEN];
            snprintf(path, sizeof path, "%s/%s", g_cache.dir, de->d_name);
            unlink(path);
        }
    }
    if (d)
        closedir(d);

    entry_t *e;
    int n = scan(&e);
    uint64_t total = 0;
    for (int i = 0; i < n; i++)
        total += e[i].size;
    free(e);
    log_line("Cache: %s (limit %u MB), %d program%s already cached (%llu KB).", g_cache.dir, mb,
             n, n == 1 ? "" : "s", (unsigned long long)(total / 1024));
}

void cache_send_inventory(void)
{
    if (g_worker.conn.fd < 0)
        return;

    entry_t *e = NULL;
    int n = g_cache.enabled ? scan(&e) : 0;
    char (*hashes)[HASH_HEX_LEN + 1] = calloc(n > 0 ? (size_t)n : 1, sizeof *hashes);
    uint32_t k = 0;

    for (int i = 0; hashes && i < n; i++) {
        int dup = 0;   // same program stored under two names
        for (uint32_t j = 0; j < k && !dup; j++)
            dup = strcmp(hashes[j], e[i].hash) == 0;
        if (!dup)
            memcpy(hashes[k++], e[i].hash, sizeof hashes[0]);
    }

    msg_cache_inventory_t inv = { .n = k, .hashes = hashes };
    wbuf_t b;
    wbuf_init(&b);
    msg_encode_cache_inventory(&b, &inv);
    link_send(MSG_CACHE_INVENTORY, &b);
    wbuf_free(&b);
    free(hashes);
    free(e);

    log_line("Cache inventory sent to the scheduler: %u program%s.", k, k == 1 ? "" : "s");
}

int cache_lookup(const char *hash, char *path, size_t cap)
{
    if (!g_cache.enabled)
        return -1;

    entry_t *e;
    int n = scan(&e);
    int found = -1;
    for (int i = 0; i < n && found < 0; i++) {
        if (strcmp(e[i].hash, hash) == 0)
            found = i;
    }
    if (found >= 0)
        snprintf(path, cap, "%s/%s", g_cache.dir, e[found].file);
    free(e);
    return found >= 0 ? 0 : -1;
}

int cache_store(const char *name, const char *hash, const uint8_t *data, uint32_t len,
                char *path, size_t cap)
{
    if (!g_cache.enabled)
        return -1;

    // Identify by content: the bytes must really be the program the scheduler hashed.
    char actual[HASH_HEX_LEN + 1];
    sha256_buf_hex(data, len, actual);
    if (strcmp(actual, hash) != 0) {
        log_line("WARNING: %s does not match its hash (got %.12s..., expected %.12s...); "
                 "running it without caching.", name, actual, hash);
        return -1;
    }
    if (cache_lookup(hash, path, cap) == 0)
        return 0;   // already here, maybe under another name

    char tmp[MAX_PATH_LEN];
    snprintf(path, cap, "%s/%.*s-%s", g_cache.dir, CACHE_NAME_PART_MAX, name, hash);
    snprintf(tmp, sizeof tmp, "%s/.tmp-%s-%d", g_cache.dir, hash, (int)getpid());

    // Write to a temporary name, then rename: never a half-written cached program.
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
    int ok = fd >= 0 && net_write_all(fd, data, len) == 0;
    if (fd >= 0 && close(fd) != 0)
        ok = 0;
    if (!ok || rename(tmp, path) != 0) {
        log_line("WARNING: cannot store %s in the cache (%s); running it without caching.", name,
                 strerror(errno));
        unlink(tmp);
        return -1;
    }

    enforce_limit(hash);
    cache_send_inventory();
    return 1;
}

void cache_mark_used(const char *path)
{
    if (path && *path)
        utimensat(AT_FDCWD, path, NULL, 0);   // modification time = now
}

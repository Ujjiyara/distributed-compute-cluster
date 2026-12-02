/*
 * test_common.c - Tests for the shared code: serialization, every message
 * codec, framing over real sockets, SHA-256, parsers and UDP discovery.
 */
#include <pthread.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "discovery.h"
#include "log.h"
#include "net.h"
#include "protocol.h"
#include "sha256.h"
#include "util.h"
#include "wire.h"

static int g_failures;
static int g_checks;

#define CHECK(cond)                                                        \
    do {                                                                   \
        g_checks++;                                                        \
        if (!(cond)) {                                                     \
            g_failures++;                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                  \
    } while (0)

// Wrap an encoded payload as a received message.
static msg_t as_msg(uint16_t type, const wbuf_t *b)
{
    msg_t m = { type, (uint32_t)b->len, b->data };
    return m;
}

static void test_wire(void)
{
    wbuf_t b;
    wbuf_init(&b);
    wbuf_u8(&b, 0xab);
    wbuf_u16(&b, 0x1234);
    wbuf_u32(&b, 0xdeadbeef);
    wbuf_u64(&b, 0x0102030405060708ull);
    wbuf_i32(&b, -42);
    wbuf_str(&b, "hello");
    wbuf_str(&b, NULL);
    CHECK(!b.err);
    CHECK(b.data[1] == 0x12 && b.data[2] == 0x34); // big-endian

    rbuf_t r;
    rbuf_init(&r, b.data, b.len);
    CHECK(rbuf_u8(&r) == 0xab);
    CHECK(rbuf_u16(&r) == 0x1234);
    CHECK(rbuf_u32(&r) == 0xdeadbeef);
    CHECK(rbuf_u64(&r) == 0x0102030405060708ull);
    CHECK(rbuf_i32(&r) == -42);
    char s[8];
    CHECK(rbuf_str(&r, s, sizeof s) == 0 && strcmp(s, "hello") == 0);
    CHECK(rbuf_str(&r, s, sizeof s) == 0 && s[0] == '\0');
    CHECK(rbuf_done(&r));

    // Reading past the end is a sticky error, not a crash.
    CHECK(rbuf_u32(&r) == 0);
    CHECK(r.err);

    // Formatted text appends without a NUL.
    wbuf_t t;
    wbuf_init(&t);
    wbuf_printf(&t, "Job %u [%s]\n", 1u, "RUNNING");
    wbuf_printf(&t, "-CPU Time: %.1fs", 2.1);
    CHECK(!t.err);
    CHECK(t.len == strlen("Job 1 [RUNNING]\n-CPU Time: 2.1s"));
    CHECK(memcmp(t.data, "Job 1 [RUNNING]\n-CPU Time: 2.1s", t.len) == 0);
    wbuf_free(&t);

    // A string that doesn't fit is an error.
    rbuf_init(&r, b.data, b.len);
    r.pos = 1 + 2 + 4 + 8 + 4;
    char tiny[3];
    CHECK(rbuf_str(&r, tiny, sizeof tiny) == -1);
    wbuf_free(&b);
}

static void test_codecs(void)
{
    wbuf_t b;
    wbuf_init(&b);

    // submit, with deps
    msg_submit_t sub;
    memset(&sub, 0, sizeof sub);
    strcpy(sub.binary, "./tests/hello");
    sub.cores = 2;
    sub.ram_mb = 1024;
    sub.time_sec = 10;
    sub.gpu = 1;
    sub.prio = 1;
    sub.preemptible = 1;
    sub.group_id = 3;
    sub.every_sec = 0;
    sub.n_deps = 2;
    sub.deps[0] = (dep_ref_t){ 0, 7 };
    sub.deps[1] = (dep_ref_t){ 1, 3 };
    msg_encode_submit(&b, &sub);
    msg_t m = as_msg(MSG_SUBMIT, &b);
    msg_submit_t sub2;
    CHECK(msg_decode_submit(&m, &sub2) == 0);
    CHECK(strcmp(sub2.binary, sub.binary) == 0);
    CHECK(sub2.cores == 2 && sub2.ram_mb == 1024 && sub2.time_sec == 10);
    CHECK(sub2.gpu == 1 && sub2.prio == 1 && sub2.preemptible == 1);
    CHECK(sub2.group_id == 3 && sub2.n_deps == 2);
    CHECK(sub2.deps[1].is_group == 1 && sub2.deps[1].id == 3);

    // Truncated payload must be rejected.
    m.len -= 1;
    CHECK(msg_decode_submit(&m, &sub2) == -1);
    // Trailing garbage must be rejected too.
    wbuf_u8(&b, 0);
    m = as_msg(MSG_SUBMIT, &b);
    CHECK(msg_decode_submit(&m, &sub2) == -1);

    // heartbeat with telemetry
    wbuf_reset(&b);
    msg_heartbeat_t hb;
    memset(&hb, 0, sizeof hb);
    hb.cpu_load = 61;
    hb.draining = 1;
    hb.n_jobs = 2;
    hb.jobs[0] = (job_telemetry_t){ 4, 45000, 50000, 142, 2100 };
    hb.jobs[1] = (job_telemetry_t){ 5, 1, 2, 3, 4 };
    msg_encode_heartbeat(&b, &hb);
    m = as_msg(MSG_HEARTBEAT, &b);
    msg_heartbeat_t hb2;
    CHECK(msg_decode_heartbeat(&m, &hb2) == 0);
    CHECK(hb2.cpu_load == 61 && hb2.draining == 1 && hb2.n_jobs == 2);
    CHECK(hb2.jobs[0].rss_kb == 45000 && hb2.jobs[0].page_faults == 142);
    CHECK(hb2.jobs[1].cpu_ms == 4);

    // assign with file data
    wbuf_reset(&b);
    static const uint8_t blob[] = { 0x7f, 'E', 'L', 'F', 0, 1, 2 };
    msg_assign_job_t as;
    memset(&as, 0, sizeof as);
    as.job_id = 9;
    as.attempt = 2;
    as.cores = 1;
    as.ram_mb = 100;
    as.time_sec = 5;
    as.prio = 2;
    as.bin_mode = BIN_FILE;
    strcpy(as.name, "hello");
    memset(as.hash, 'a', HASH_HEX_LEN);
    as.data = blob;
    as.data_len = sizeof blob;
    msg_encode_assign_job(&b, &as);
    m = as_msg(MSG_ASSIGN_JOB, &b);
    msg_assign_job_t as2;
    CHECK(msg_decode_assign_job(&m, &as2) == 0);
    CHECK(as2.job_id == 9 && as2.attempt == 2 && as2.bin_mode == BIN_FILE);
    CHECK(strcmp(as2.name, "hello") == 0 && strlen(as2.hash) == HASH_HEX_LEN);
    CHECK(as2.data_len == sizeof blob && memcmp(as2.data, blob, sizeof blob) == 0);

    // job finished
    wbuf_reset(&b);
    msg_job_finished_t jf = { 10, OUTCOME_FAILED, -1, 11, 900, 1500, "" };
    strcpy(jf.reason, "Terminated by signal 11 (SIGSEGV - Segmentation Fault)");
    msg_encode_job_finished(&b, &jf);
    m = as_msg(MSG_JOB_FINISHED, &b);
    msg_job_finished_t jf2;
    CHECK(msg_decode_job_finished(&m, &jf2) == 0);
    CHECK(jf2.term_signal == 11 && jf2.exit_code == -1);
    CHECK(strcmp(jf2.reason, jf.reason) == 0);

    // reply text is zero-copy and not NUL-terminated
    wbuf_reset(&b);
    const char *txt = "--- Cluster Status ---\n";
    msg_reply_t rp = { MSG_NODES_REQ, 0, txt, (uint32_t)strlen(txt) };
    msg_encode_reply(&b, &rp);
    m = as_msg(MSG_REPLY, &b);
    msg_reply_t rp2;
    CHECK(msg_decode_reply(&m, &rp2) == 0);
    CHECK(rp2.req_type == MSG_NODES_REQ && rp2.text_len == strlen(txt));
    CHECK(memcmp(rp2.text, txt, rp2.text_len) == 0);

    // cache inventory: heap-allocated on decode
    wbuf_reset(&b);
    char hashes[3][HASH_HEX_LEN + 1];
    sha256_buf_hex("a", 1, hashes[0]);
    sha256_buf_hex("b", 1, hashes[1]);
    sha256_buf_hex("c", 1, hashes[2]);
    msg_cache_inventory_t inv = { 3, hashes };
    msg_encode_cache_inventory(&b, &inv);
    m = as_msg(MSG_CACHE_INVENTORY, &b);
    msg_cache_inventory_t inv2;
    CHECK(msg_decode_cache_inventory(&m, &inv2) == 0);
    CHECK(inv2.n == 3 && strcmp(inv2.hashes[2], hashes[2]) == 0);
    msg_cache_inventory_free(&inv2);

    // empty inventory
    wbuf_reset(&b);
    msg_cache_inventory_t inv0 = { 0, NULL };
    msg_encode_cache_inventory(&b, &inv0);
    m = as_msg(MSG_CACHE_INVENTORY, &b);
    CHECK(msg_decode_cache_inventory(&m, &inv2) == 0 && inv2.n == 0);
    msg_cache_inventory_free(&inv2);

    // the small ones
    wbuf_reset(&b);
    msg_client_hello_t ch;
    strcpy(ch.username, "lordz");
    msg_encode_client_hello(&b, &ch);
    m = as_msg(MSG_CLIENT_HELLO, &b);
    msg_client_hello_t ch2;
    CHECK(msg_decode_client_hello(&m, &ch2) == 0 && strcmp(ch2.username, "lordz") == 0);

    wbuf_reset(&b);
    msg_checkpoint_t cp = { 1, 5, (const uint8_t *)"step=80", 7 };
    msg_encode_checkpoint(&b, &cp);
    m = as_msg(MSG_CHECKPOINT, &b);
    msg_checkpoint_t cp2;
    CHECK(msg_decode_checkpoint(&m, &cp2) == 0 && cp2.seq == 5 && cp2.data_len == 7);

    wbuf_reset(&b);
    msg_submit_resp_t sr = { SUBMIT_QUEUE_FULL, 0, 0, JOB_QUEUED, "Queue is full" };
    msg_encode_submit_resp(&b, &sr);
    m = as_msg(MSG_SUBMIT_RESP, &b);
    msg_submit_resp_t sr2;
    CHECK(msg_decode_submit_resp(&m, &sr2) == 0 && sr2.status == SUBMIT_QUEUE_FULL);

    wbuf_reset(&b);
    msg_kill_job_t kj = { 3, KILL_MIGRATE };
    msg_encode_kill_job(&b, &kj);
    m = as_msg(MSG_KILL_JOB, &b);
    msg_kill_job_t kj2;
    CHECK(msg_decode_kill_job(&m, &kj2) == 0 && kj2.reason == KILL_MIGRATE);

    // Too many deps is refused at encode time.
    wbuf_reset(&b);
    sub.n_deps = MAX_DEPS + 1;
    msg_encode_submit(&b, &sub);
    CHECK(b.err);

    wbuf_free(&b);
}

// Messages survive being written one byte at a time through a socket.
static void test_conn_framing(void)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    wbuf_t b;
    wbuf_init(&b);
    msg_event_t ev = { 2, "Job 2 RUNNING on Worker 1001." };
    msg_encode_event(&b, &ev);

    // Build two framed messages in memory with a sending conn.
    int pipefd[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pipefd) == 0);
    conn_t tx;
    conn_init(&tx, pipefd[0]);
    CHECK(conn_send_wbuf(&tx, MSG_EVENT, &b) == 0);
    CHECK(conn_send(&tx, MSG_NODES_REQ, NULL, 0) == 0);
    CHECK(!conn_has_pending(&tx));
    uint8_t framed[256];
    ssize_t total = read(pipefd[1], framed, sizeof framed);
    CHECK(total == (ssize_t)(2 * PROTO_HEADER_SIZE + b.len));
    conn_close(&tx);
    close(pipefd[1]);

    // Drip-feed them into the receiver.
    net_set_nonblocking(sv[1]);
    conn_t rx;
    conn_init(&rx, sv[1]);
    int got = 0;
    for (ssize_t i = 0; i < total; i++) {
        CHECK(write(sv[0], framed + i, 1) == 1);
        CHECK(conn_read(&rx) == 1);
        msg_t m;
        while (conn_next_msg(&rx, &m) == 1) {
            if (got == 0) {
                msg_event_t ev2;
                CHECK(m.type == MSG_EVENT);
                CHECK(msg_decode_event(&m, &ev2) == 0);
                CHECK(strcmp(ev2.text, ev.text) == 0);
                CHECK(i == (ssize_t)(PROTO_HEADER_SIZE + b.len) - 1);
            } else {
                CHECK(m.type == MSG_NODES_REQ && m.len == 0);
            }
            got++;
            msg_free(&m);
        }
    }
    CHECK(got == 2);

    // Peer close is reported as 0.
    close(sv[0]);
    CHECK(conn_read(&rx) == 0);
    conn_close(&rx);

    // Bad magic is a protocol error.
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    conn_init(&rx, sv[1]);
    CHECK(write(sv[0], "GARBAGE-HEADER", 14) == 14);
    CHECK(conn_read(&rx) == 1);
    msg_t m;
    CHECK(conn_next_msg(&rx, &m) == -1);
    close(sv[0]);
    conn_close(&rx);
    wbuf_free(&b);
}

// A large message (like a binary transfer) over real TCP, blocking API.
struct tcp_srv {
    int lfd;
    size_t size;
    int ok;
};

static void *tcp_server(void *arg)
{
    struct tcp_srv *s = arg;
    int fd = accept(s->lfd, NULL, NULL);
    msg_t m;
    if (fd >= 0 && net_recv_msg(fd, &m) == 1) {
        msg_assign_job_t a;
        if (m.type == MSG_ASSIGN_JOB && msg_decode_assign_job(&m, &a) == 0 &&
            a.data_len == s->size) {
            int good = 1;
            for (size_t i = 0; i < a.data_len; i++)
                if (a.data[i] != (uint8_t)(i * 7))
                    good = 0;
            s->ok = good;
        }
        msg_free(&m);
        // Next read sees the clean close.
        s->ok = s->ok && net_recv_msg(fd, &m) == 0;
    }
    if (fd >= 0)
        close(fd);
    return NULL;
}

static void test_tcp_large(void)
{
    uint16_t port = (uint16_t)(30000 + getpid() % 20000);
    int lfd = net_listen_tcp(port, 4);
    CHECK(lfd >= 0);
    if (lfd < 0)
        return;

    struct tcp_srv s = { lfd, 5u * 1024u * 1024u, 0 };
    pthread_t th;
    pthread_create(&th, NULL, tcp_server, &s);

    int fd = net_connect_tcp("127.0.0.1", port);
    CHECK(fd >= 0);

    uint8_t *blob = malloc(s.size);
    for (size_t i = 0; i < s.size; i++)
        blob[i] = (uint8_t)(i * 7);
    msg_assign_job_t a;
    memset(&a, 0, sizeof a);
    a.job_id = 1;
    a.bin_mode = BIN_FILE;
    strcpy(a.name, "big");
    a.data = blob;
    a.data_len = (uint32_t)s.size;

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_assign_job(&b, &a);
    CHECK(net_send_wbuf(fd, MSG_ASSIGN_JOB, &b) == 0);
    close(fd);
    pthread_join(th, NULL);
    CHECK(s.ok);

    close(lfd);
    wbuf_free(&b);
    free(blob);
}

static void test_sha256(void)
{
    char h[HASH_HEX_LEN + 1];
    sha256_buf_hex("", 0, h);
    CHECK(strcmp(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    sha256_buf_hex("abc", 3, h);
    CHECK(strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
    const char *two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256_buf_hex(two, strlen(two), h);
    CHECK(strcmp(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1") == 0);

    // Streaming in odd-sized pieces equals one-shot.
    static uint8_t big[100000];
    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (uint8_t)(i * 31 + 7);
    char one[HASH_HEX_LEN + 1], parts[HASH_HEX_LEN + 1];
    sha256_buf_hex(big, sizeof big, one);
    sha256_ctx_t c;
    sha256_init(&c);
    for (size_t off = 0; off < sizeof big;) {
        size_t n = (off % 97) + 1;
        if (n > sizeof big - off)
            n = sizeof big - off;
        sha256_update(&c, big + off, n);
        off += n;
    }
    uint8_t d[SHA256_DIGEST_LEN];
    sha256_final(&c, d);
    sha256_to_hex(d, parts);
    CHECK(strcmp(one, parts) == 0);

    // File hashing matches buffer hashing.
    char path[] = "/tmp/osn_sha_test_XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    CHECK(write(fd, big, sizeof big) == (ssize_t)sizeof big);
    close(fd);
    CHECK(sha256_file_hex(path, h) == 0 && strcmp(h, one) == 0);
    unlink(path);
    CHECK(sha256_file_hex("/nonexistent/file", h) == -1);
}

static void test_parsers(void)
{
    CHECK(username_valid("lordz"));
    CHECK(username_valid("kg"));
    CHECK(username_valid("a.b-c_9"));
    CHECK(!username_valid(""));
    CHECK(!username_valid("has space"));
    CHECK(!username_valid("semi;colon"));
    CHECK(username_valid("abcdefghijklmnopqrstuvwxyz01234"));   // 31
    CHECK(!username_valid("abcdefghijklmnopqrstuvwxyz012345")); // 32

    uint32_t v;
    CHECK(parse_u32("1024", &v) == 0 && v == 1024);
    CHECK(parse_u32("4294967295", &v) == 0 && v == 4294967295u);
    CHECK(parse_u32("4294967296", &v) == -1);
    CHECK(parse_u32("-1", &v) == -1);
    CHECK(parse_u32("12x", &v) == -1);
    CHECK(parse_u32("", &v) == -1);

    uint16_t p;
    CHECK(parse_port("8080", &p) == 0 && p == 8080);
    CHECK(parse_port("0", &p) == -1);
    CHECK(parse_port("65536", &p) == -1);

    dep_ref_t deps[MAX_DEPS];
    uint32_t n;
    CHECK(parse_depends("1,2,3", deps, MAX_DEPS, &n) == 0 && n == 3 && deps[2].id == 3);
    CHECK(parse_depends("1,g3", deps, MAX_DEPS, &n) == 0 && n == 2);
    CHECK(deps[1].is_group == 1 && deps[1].id == 3 && deps[0].is_group == 0);
    CHECK(parse_depends("7", deps, MAX_DEPS, &n) == 0 && n == 1);
    CHECK(parse_depends("1,,2", deps, MAX_DEPS, &n) == -1);
    CHECK(parse_depends("1,", deps, MAX_DEPS, &n) == -1);
    CHECK(parse_depends("g", deps, MAX_DEPS, &n) == -1);
    CHECK(parse_depends("0", deps, MAX_DEPS, &n) == -1);
    CHECK(parse_depends("x1", deps, MAX_DEPS, &n) == -1);
    CHECK(parse_depends("1,2,3", deps, 2, &n) == -1);

    CHECK(strcmp(path_basename("./tests/hello"), "hello") == 0);
    CHECK(strcmp(path_basename("ls"), "ls") == 0);

    sched_algo_t a;
    CHECK(sched_algo_parse("FIFO", &a) == 0 && a == ALGO_FIFO);
    CHECK(sched_algo_parse("PRIORITY", &a) == 0 && a == ALGO_PRIORITY);
    CHECK(sched_algo_parse("fifo", &a) == -1);
    CHECK(job_state_is_terminal(JOB_FAILED_PERMANENT));
    CHECK(!job_state_is_terminal(JOB_LOST));
    CHECK(strcmp(job_state_name(JOB_FAILED_PERMANENT), "FAILED_PERMANENT") == 0);
}

// Discovery over loopback, with the responder in a thread.
struct disc_srv {
    int fd;
    int replied;
};

static void *disc_server(void *arg)
{
    struct disc_srv *s = arg;
    uint64_t end = now_ms() + 4000;
    while (!s->replied && now_ms() < end) {
        struct pollfd p = { s->fd, POLLIN, 0 };
        if (poll(&p, 1, 200) > 0) {
            char ip[64];
            if (discovery_responder_handle(s->fd, 8080, ip, sizeof ip) == 1)
                s->replied = 1;
        }
    }
    return NULL;
}

static void test_discovery(void)
{
    uint16_t port = (uint16_t)(20000 + getpid() % 10000);
    struct disc_srv s = { discovery_responder_open(port), 0 };
    CHECK(s.fd >= 0);
    if (s.fd < 0)
        return;

    // Rebinding the same port right away must work (SO_REUSEADDR/PORT).
    int again = discovery_responder_open(port);
    CHECK(again >= 0);
    if (again >= 0)
        close(again);

    pthread_t th;
    pthread_create(&th, NULL, disc_server, &s);
    char ip[64];
    uint16_t tcp = 0;
    int rc = discovery_find(port, ip, sizeof ip, &tcp);
    pthread_join(th, NULL);
    CHECK(rc == 0);
    CHECK(tcp == 8080);
    CHECK(s.replied);
    close(s.fd);

    // Nobody listening: gives up (this takes ~6 s by design).
    uint64_t t0 = now_ms();
    CHECK(discovery_find((uint16_t)(port + 1), ip, sizeof ip, &tcp) == -1);
    uint64_t took = now_ms() - t0;
    CHECK(took >= (uint64_t)DISCOVERY_RETRIES * DISCOVERY_TIMEOUT_MS - 100);
}

int main(void)
{
    net_ignore_sigpipe();
    log_set_tag("TEST");

    test_wire();
    test_codecs();
    test_conn_framing();
    test_tcp_large();
    test_sha256();
    test_parsers();
    test_discovery();

    log_line("%d checks, %d failures", g_checks, g_failures);
    log_set_tag("WORKER %u", 1001u);
    log_line("Registered successfully. ID: %u.", 1001u);
    return g_failures ? 1 : 0;
}

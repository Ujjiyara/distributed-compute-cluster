# Wire Protocol

Everything shared lives in `src/common/`. Read this page once, then use the headers as reference.

| File | What it gives you |
|---|---|
| `config.h` | Every constant (timeouts, limits, env var names) |
| `states.h` | Job/worker states and the small enums sent on the wire |
| `protocol.h` | Message types, payload structs, `msg_encode_*` / `msg_decode_*` |
| `net.h` | TCP helpers, blocking send/recv, buffered `conn_t` for `poll()` loops |
| `wire.h` | Low-level serialization (you rarely need it directly) |
| `log.h` | `log_line()`, the one logger everything must use |
| `discovery.h` | UDP discovery: responder for the scheduler, finder for worker/client |
| `sha256.h` | Content hashing for the executable cache |
| `util.h` | `now_ms()`, username check, number/port/depends parsing |

## Framing

Every TCP message is a 12-byte header and a payload:

```
u32 magic   0x4F534E43 ("OSNC")
u8  version 1
u8  reserved
u16 type    msg_type_t
u32 length  payload size, at most 64 MB
```

All integers are big-endian. Strings and blobs are a `u32` length followed by the bytes, with no NUL. A bad magic, a bad version or an oversized length means the peer is broken: close the connection.

## Sending and receiving

```c
/* send */
msg_event_t ev = { .job_id = 2 };
snprintf(ev.text, sizeof ev.text, "Job %u RUNNING on Worker %u.", 2, 1001);
wbuf_t b; wbuf_init(&b);
msg_encode_event(&b, &ev);
conn_send_wbuf(&client->conn, MSG_EVENT, &b);    /* or net_send_wbuf(fd, ...) */
wbuf_free(&b);

/* receive, inside a poll() loop */
if (conn_read(&c) <= 0) { /* peer gone: handle disconnect */ }
msg_t m;
while (conn_next_msg(&c, &m) == 1) {
    switch (m.type) {
    case MSG_HEARTBEAT: {
        msg_heartbeat_t hb;
        if (msg_decode_heartbeat(&m, &hb) == 0) { /* use hb */ }
        break;
    }
    }
    msg_free(&m);
}
```

Fields marked *zero-copy* in `protocol.h` (`data`, `text`) point into `m.payload`. Copy them before `msg_free(&m)` if you need to keep them.

## Messages

### Client and scheduler

| Type | Direction | Payload | When |
|---|---|---|---|
| `CLIENT_HELLO` | C→S | username | First message, and again automatically after every reconnect |
| `CLIENT_HELLO_ACK` | S→C | ok, message | Answer to hello |
| `SUBMIT` | C→S | binary, cores, ram, time, gpu, prio, preemptible, group, every, deps | `submit ...` |
| `SUBMIT_RESP` | S→C | status, job_id, template_id, state, message | Answer to submit. `QUEUE_FULL`, `BAD_DEPENDENCY` and so on are status codes |
| `STATUS_REQ` / `CANCEL_REQ` / `MIGRATE_REQ` | C→S | job id | `status`, `cancel`, `migrate` |
| `NODES_REQ` / `CRONS_REQ` | C→S | empty | `nodes`, `crons` |
| `CANCEL_CRON_REQ` | C→S | template id | `cancel-cron` |
| `REPLY` | S→C | req_type, code, text | Answer to all of the above. The scheduler formats the text and the client prints it |
| `EVENT` | S→C | job_id, text | Any time. The client prints `[Event] <text>`. Only the job's owner gets job events |
| `LOGS_REQ` | C→S | job_id, follow | `logs <id>` or `logs <id> -f` |
| `LOG_DATA` | S→C | job_id, bytes | The buffered output first, then live chunks while following |
| `LOG_END` | S→C | job_id, reason, state | `SNAPSHOT` ends a plain `logs`. `FINISHED` ends a follow (print `-- Job N finished --`). `NO_SUCH_JOB` means the job doesn't exist |
| `LOGS_UNFOLLOW` | C→S | job id | Ctrl+C during `logs -f` |

### Worker and scheduler

| Type | Direction | Payload | When |
|---|---|---|---|
| `WORKER_REGISTER` | W→S | cores, ram, gpu (already clamped), hostname | First message after connecting |
| `REGISTER_ACK` | S→W | worker_id | The worker now logs as `[WORKER <id>]` |
| `CACHE_INVENTORY` | W→S | list of hashes | Right after the ack (from a scan of `cache/`), and after every eviction |
| `HEARTBEAT` | W→S | cpu_load, draining, per-job telemetry | Every 2 s |
| `CHECKPOINT_RESTORE` | S→W | job_id, seq, data | Before `ASSIGN_JOB` if the job has a saved checkpoint. The worker holds it until the matching assign arrives |
| `ASSIGN_JOB` | S→W | job, attempt, limits, bin_mode, name, hash, file data | Start a job |
| `CACHE_MISS` | W→S | job_id, hash | The assign said `BIN_CACHED` but the file is gone. The scheduler forgets that hash for this worker and resends with `BIN_FILE`. This does not count as an attempt |
| `JOB_STARTED` | W→S | job_id, pid | After a successful `fork` |
| `JOB_OUTPUT` | W→S | job_id, bytes | New bytes of `output.log`, about every 500 ms |
| `CHECKPOINT` | W→S | job_id, seq, data | The job wrote a new `$OSN_CHECKPOINT_DIR/state` |
| `JOB_FINISHED` | W→S | outcome, exit_code, signal, peak RSS, CPU, reason | After the last `JOB_OUTPUT`. `reason` holds the crash diagnosis text |
| `KILL_JOB` | S→W | job_id, reason | `CANCEL`/`PREEMPT`: SIGKILL. `MIGRATE`: SIGTERM, then SIGKILL after 2 s |
| `DRAIN_NOTICE` | W→S | empty | `drain` or Ctrl+C on the worker. Keep sending heartbeats, then disconnect when idle |

### Executable modes in `ASSIGN_JOB`

- `BIN_PATH`: the scheduler couldn't read the file (for example `ls`), so the worker runs `execvp(name)`.
- `BIN_FILE`: `data` holds the whole file and `hash` is its SHA-256. The worker stores it in the cache, then runs it.
- `BIN_CACHED`: no data is sent. The worker runs its cached copy of `hash`, or replies with `CACHE_MISS`.

## UDP discovery

The worker or client broadcasts `OSN_DISCOVER v1` to the discovery port (default 9999). The scheduler replies `OSN_SCHEDULER v1 <tcp_port>` to the sender, and the scheduler's IP is the reply's source address. There are 3 attempts with 2 s timeouts, then the command-line fallback is used. `discovery_find()` does this. Callers log the outcome.

## Gotchas

- Call `net_ignore_sigpipe()` at the start of `main` in every program.
- **Worker:** ignored signals survive `execvp()`, so in the forked child reset `SIGPIPE` (and `SIGINT`, if you handle it) to `SIG_DFL` before exec.
- **Threads sharing a socket:** wrap each `net_send_*` call in a mutex, or two messages can interleave on the wire.
- **Changing a message:** edit the struct, the encoder and the decoder together, and run `make test`.

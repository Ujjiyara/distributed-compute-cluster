# Distributed Compute Cluster

A small batch-computing cluster written in C: a **scheduler** hands out jobs,
**workers** run them in a sandbox, and **clients** submit jobs and watch them.
Everything talks over one custom binary TCP protocol, and the scheduler is
found automatically with UDP broadcast. No external libraries are used. That
includes SHA-256, which is implemented here.

```
             submit / status / logs -f                 ASSIGN_JOB + binary
  client  <---------------------------->  scheduler  <--------------------->  worker  --fork/exec-->  job
  client  <---------------------------->   (poll)    <--------------------->  worker  --fork/exec-->  job
                                            UDP discovery, heartbeats, checkpoints
```

## Features

**Scheduling**
- Two policies: `FIFO`, or `PRIORITY` with aging (a queued job gains one priority level every 10 s).
- Placement is resource-aware (cores, RAM, GPUs) and load-aware. Among workers that fit, the least loaded one is chosen.
- Fair share: if a user holds more than 50% of the cluster's cores, other users' jobs go first.
- Preemption: a priority-1 job can evict lower-priority jobs that were submitted with `-preemptible`.
- Dependencies (`-depends-on 1,2,g3`) and groups (`-group <id>`). If a job fails or is cancelled, every job waiting on it is cancelled too.
- Recurring jobs: `-every <sec>` registers a cron template that submits a fresh copy of the job on a fixed schedule.

**Fault tolerance**
- Heartbeats every 2 s carry live CPU and RAM telemetry for each job. A worker that misses heartbeats becomes `SUSPECTED`, then `DEAD`.
- Jobs on a dead worker are rescheduled. After 3 attempts a job is marked `FAILED_PERMANENT`.
- Workers rediscover the scheduler and register again when it restarts.
- Checkpoints: a job writes its state into `$OSN_CHECKPOINT_DIR`, and the worker sends it to the scheduler. A rerun or `migrate`d job resumes from its latest checkpoint.

**Job sandbox (worker)**
- Each job runs in its own folder, `/tmp/osn_job_<id>`, with stdout and stderr captured to `output.log`.
- Programs are started with `fork` + `execvp`, never through a shell.
- When the worker runs as root, the job folder is `chown`ed to `nobody` and the job drops to `nobody`. The worker checks that root cannot be regained.
- Limits: `RLIMIT_CPU`, `RLIMIT_AS` (the `-ram` limit), `RLIMIT_NPROC`, and a wall-clock timeout. On Linux the job also gets `PR_SET_PDEATHSIG`.
- Crash diagnosis explains in plain words how a job ended, for example `SIGSEGV - Segmentation Fault`, a wall-clock timeout, or a memory limit.

**Executable cache**
- Binaries are identified by SHA-256 and sent to a worker only once.
- Each worker keeps an LRU cache on disk (`OSN_CACHE_DIR`, `OSN_CACHE_SIZE_MB`) and reports what it holds to the scheduler.

**Operations**
- `logs <id> -f` streams a running job's output live. The scheduler keeps the last 64 KB of output per job.
- Graceful drain: typing `drain` in a worker's terminal, or pressing Ctrl+C, stops new work. The worker exits once its running jobs finish.
- Each program runs as a single thread with one `poll()` loop and non-blocking sockets.

## Building

Requirements: a C11 compiler and `make`. Linux and macOS are supported.

```sh
make                 # builds ./scheduler, ./worker and ./client
make test            # runs the protocol, codec, SHA-256 and discovery tests
make -C tests/jobs   # builds the sample job programs
make clean
```

## Running

Start the three programs in separate terminals. On one machine you can drop
the address arguments, because UDP discovery finds the scheduler. Use them
as a fallback when broadcast is blocked.

```sh
# 1. Scheduler: TCP port and policy
./scheduler 8080 PRIORITY            # or FIFO; optional: -discovery-port <port>

# 2. One or more workers: what they offer to the cluster
sudo ./worker -cores 4 -ram 2048     # optional: <ip> <port>, -gpu <n>, -discovery-port <port>

# 3. A client
./client -user alice                 # optional: <ip> <port>, -discovery-port <port>
```

Running the worker without `sudo` also works. In that case jobs run as the
same user as the worker, without dropping privileges, and the worker prints
a warning.

### Client commands

| Command | What it does |
|---|---|
| `submit <binary> -cores <n> -ram <MB> -time <sec> -prio <1-3> [-gpu <n>] [-depends-on <ids>] [-group <id>] [-preemptible] [-every <sec>]` | Submit a job. `<binary>` is a path, which is hashed and shipped to the worker, or a bare name looked up in `PATH`. |
| `status <id>` | State, worker, attempts, and RAM/CPU usage of a job |
| `logs <id> [-f]` | Print a job's output; `-f` follows it live (Ctrl+C to stop) |
| `cancel <id>` | Cancel a waiting, queued or running job |
| `migrate <id>` | Stop a running job and resume it from its checkpoint on another worker |
| `nodes` | List workers with their state, free resources and load |
| `crons` / `cancel-cron <id>` | List or stop recurring job templates |

### Worker commands (stdin)

| Input | Effect |
|---|---|
| `drain` or Ctrl+C | Finish running jobs, accept no new ones, then exit |
| `help` | List commands |
| `SIGTERM` / `SIGHUP` | Kill running jobs and exit immediately; the scheduler reruns them elsewhere |

### Environment

| Variable | Default | Used by |
|---|---|---|
| `OSN_CACHE_DIR` | `./cache` | Worker: where cached executables are stored |
| `OSN_CACHE_SIZE_MB` | `512` | Worker: cache size limit before LRU eviction |
| `OSN_CHECKPOINT_DIR` | set per job | Job: the folder to write checkpoint state into |

## Example session

```text
client> submit tests/jobs/hello -cores 1 -ram 64 -time 10 -prio 2
[Client] Job ID assigned: 1
[Event] Job 1 RUNNING on Worker 1001.
[Event] Job 1 COMPLETED successfully.
client> logs 1
Hello from a job! pid 48213, uid 65534
Working directory: /tmp/osn_job_1
This line was written to stderr.
client> submit tests/jobs/infinite_loop -cores 1 -ram 64 -time 2 -prio 2
[Client] Job ID assigned: 2
[Event] Job 2 FAILED. Reason: Wall-clock timeout exceeded (2s limit).
```

`tests/jobs/` has programs for exercising each feature: `hello`, `sleeper`,
`infinite_loop` (timeouts, cancel, preemption), `memleak` (RAM limit),
`write_outside` (sandbox), `segfault` and `divzero` (crash diagnosis),
`big_a/b/c` (executable cache), and `checkpoint_counter` (checkpoints and
migration).

## Project layout

```
src/common/      shared by all three programs
  protocol.h     message types and payloads      messages.c  encoders/decoders
  net.c          TCP framing, buffered conn_t     wire.c      big-endian serialization
  discovery.c    UDP broadcast discovery          sha256.c    FIPS 180-4 SHA-256
  log.c          central logger                   config.h    every tunable constant
src/scheduler/
  server.c       the poll() event loop            policy.c    scheduling pass
  jobs.c         job table and state machine      deps.c      dependencies and groups
  workers.c      registration and heartbeats      clients.c   client requests, output buffers
  binaries.c     executable transfer              checkpoint.c  stored checkpoints
  cron.c         recurring jobs
src/worker/
  main.c         arguments, signals, main loop    link.c      discovery, register, heartbeats
  exec.c         sandboxed job start              monitor.c   reaping, timeouts, kills
  telemetry.c    per-job CPU/RAM (/proc, libproc) diag.c      crash diagnosis
  cache.c        content-addressed LRU cache      checkpoint.c  checkpoint capture and restore
  admin.c        stdin commands and drain
src/client/      prompt, command parsing, output
tests/           shared-code tests and sample jobs
docs/PROTOCOL.md the wire protocol
```

## Protocol

Every message is a 12-byte header (magic `OSNC`, version, type, length)
followed by a big-endian payload. See [docs/PROTOCOL.md](docs/PROTOCOL.md)
for the framing, the message list, and how to send and receive messages
inside a `poll()` loop.

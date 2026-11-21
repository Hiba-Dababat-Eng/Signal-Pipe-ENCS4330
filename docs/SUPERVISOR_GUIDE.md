# Supervisor Code Guide

A walk through the Supervisor of the olive press simulation (Member 1's part),
in the order things happen when the program runs.

## The processes and files

```
                        Supervisor (parent)
   ┌──────────┬──────────┬────────┼─────────┬────────────┬──────────┬────────┐
Reception  Cleaning  Washing  Crushing  Malaxation  Pressing   QC     Viewer
  (7 workers: production stages + Quality Control)              (OpenGL)
```

| File | Responsibility |
|---|---|
| `src/main.c` | Where the program starts: load the configuration, run, return the exit code |
| `src/config.c` | Read and check `config/machine.txt` (`key = value`) |
| `src/process_manager.c` | Signal handlers, `fork()` of the 8 children, reaping with `waitpid()`, signalling |
| `src/ipc.c` | The 15 pipes: creating them, closing unused ends, sending/receiving whole items |
| `src/supervisor.c` | The event loop, executing Member 2's decisions, and shutdown |
| `src/logger.c` | The event log `logs/events.log` |
| `src/control/`, `src/monitoring/` | **Member 2**: system state, sensor/timeout monitoring, decisions |

Headers: `common.h` (constants, enums), `protocol.h` (what travels through the pipes),
`supervisor.h` (Member 2's interface + the loop/log functions), `process_manager.h`,
`ipc.h`, `config.h`.

## Function-call flow

```
main()                                          main.c
├── config_load()                               config.c
├── supervisor_run()                            supervisor.c
│   ├── start_supervisor()
│   │   ├── system_state_init()                 Member 2
│   │   ├── pm_start_children()                 process_manager.c
│   │   │   ├── setup_supervisor_signals()
│   │   │   ├── ipc_create_pipes()              ipc.c
│   │   │   ├── fork() x 7 → run_worker_child() → ipc_keep_worker_fds() → xxx_main()
│   │   │   ├── fork()     → run_viewer_child() → ipc_keep_viewer_fds() → viewer_main()
│   │   │   └── ipc_keep_supervisor_fds()       ipc.c
│   │   └── log_open()                          logger.c
│   └── loop:
│       ├── poll()                              (sleep until data, max 100 ms)
│       ├── read_viewer()                       ('R' ready / 'C' close)
│       ├── reap_pending() and ipc_count_queued_reports()
│       ├── read_reports() → handle_report() → supervisor_decide() → execute_action()
│       ├── classify_exits() → supervisor_worker_exited()
│       ├── user shutdown: drain (CMD_SHUTDOWN to Reception) or force stop
│       ├── release() once everyone is ready, else supervisor_check_timeouts()
│       └── publish_snapshot()                  (10 per second)
└── supervisor_finish(result)                   supervisor.c
    ├── send_command() / close_snapshot_pipe()
    ├── wait_for_exits() (→ reap_and_log_exit()) → escalate() → pm_signal_all(SIGTERM)
    │                                                         → pm_kill_and_reap_all()
    ├── ipc_close_all(), system_state_destroy()
    └── log_close()  → exit code
```

## 1. Where execution starts

`main()` loads the configuration **once, before any `fork()`**: every child is a copy
of the parent. `pm_start_children(const Config *config)` passes the pointer to each
worker. A bad file stops the
program with exit code 2 before anything is started. Then `supervisor_run()` runs
until production ends (or must stop), and `supervisor_finish()` shuts down and
returns the final exit code (0 = production completed cleanly, 1 = it did not).

## 2. How children are created (`process_manager.c`)

`pm_start_children()` does three things in a fixed order:

1. **Install the Supervisor's signal handlers** first, so that a child that dies
   immediately is still noticed.
2. **Create all 15 pipes** (`ipc_create_pipes()`). This must happen *before*
   `fork()`: a child only inherits descriptors that already exist when it is created.
3. **Fork the 7 workers and the viewer** using the `switch (fork())` pattern from the
   course examples (`pipe1.c`, `pipe2.c`):
   - `case -1`: fork failed → `abort_startup()` kills and reaps the children already
     made and closes all pipes.
   - `case 0`: we are the child → `run_worker_child()` / `run_viewer_child()`. It sets
     the child's signals, keeps only its own pipe ends, calls the stage function
     (e.g. `cleaning_main()`), and ends with `_exit()` so the child can never continue
     the parent's loop.
   - `default`: we are the parent → store the PID in the child table.

Every child is recorded in `workers[]` (7 workers) or `viewer` with its `pid`, its
`state` (`PROC_NOT_STARTED`, `PROC_RUNNING`, `PROC_REAPED`) and its exit `status`.
This table is the only record of the children.

**Startup release**: Reception starts with `pause_requested = 1`. It injects no batch
until every worker has reported `MSG_WORKER_READY` and the viewer has sent `'R'`;
then `release()` sends it `SIGUSR2`.

## 3. How pipes are connected (`ipc.c`)

| Pipes | Direction | Carries |
|---|---|---|
| `stage_pipe[0..4]` | stage k → stage k+1 | `Batch` |
| `report_pipe` | all 7 workers → Supervisor | `Message` (reports) |
| `cmd_pipe[0..6]` | Supervisor → one worker | `CommandType` (`CMD_STOP`, `CMD_SHUTDOWN`) |
| `snapshot_pipe` | Supervisor → viewer | `Snapshot` |
| `close_pipe` | viewer → Supervisor | one byte: `'R'` ready, `'C'` close |

After `fork()`, each process closes every pipe end it does not use
(`ipc_keep_worker_fds()`, `ipc_keep_viewer_fds()`, `ipc_keep_supervisor_fds()`).
This is essential for **EOF**: a reader only sees EOF when *every* copy of the write
end is closed. When Reception closes its output, Cleaning sees EOF, finishes, closes
its own output, and so on down to Pressing.

Supervisor readers, command and snapshot writers, worker command readers,
and worker batch and report writers use nonblocking I/O. The viewer's
snapshot reader is nonblocking as well. Batch readers remain blocking.

Workers poll input and commands together and handle commands first. When
a batch or report write returns `IPC_NONE`, keep the whole record and poll
the output for `POLLOUT` alongside the command reader before retrying.
A graceful Reception shutdown finishes already accepted work before
sending end-of-input and finish reports. Emergency `CMD_STOP` can discard
pending work. Workers must keep polling commands while paused.

Every item is smaller than `PIPE_BUF`, so one `write()` puts it into the pipe
**atomically** (all or nothing). That is why seven workers can share one report pipe
without their reports getting mixed. The receivers still handle **partial reads**
(`read_whole_item()` keeps the bytes received so far), and both sides handle:
- `EINTR` (a signal interrupted the call): just try again;
- `EPIPE` (the reader is gone): reported as `IPC_EOF` instead of killing the process,
  because `SIGPIPE` is ignored.

## 4. How signals are processed

| Signal | Who gets it | Handler / effect |
|---|---|---|
| `SIGINT` (Ctrl+C) | Supervisor | `shutdown_requested` counts 1, 2 (workers ignore it) |
| `SIGCHLD` | Supervisor | `child_exited = 1` |
| `SIGUSR1` / `SIGUSR2` | a worker | `pause_requested = 1` / `0` |
| `SIGPIPE` | everyone | ignored → write returns `EPIPE` |
| `SIGTERM` / `SIGKILL` | children | shutdown escalation only |

A handler can interrupt the program anywhere, so it **only sets a
`volatile sig_atomic_t` flag** — no `printf`, no `waitpid`, no logging. The event
loop checks the flags. Handlers are installed with `sigaction()` **without
`SA_RESTART`**, so a blocking call such as `poll()` returns with `EINTR` and the
loop can recheck its flags. Ordinary signals can coalesce. The counter
records observed SIGINT deliveries, and pause/resume signals may arrive in
a different order when both are pending. A successful send confirms
delivery was requested. The worker applies it at its next safe point, and
timeout accounting uses the time of the Supervisor's decision. Once
end of input has been accepted, Cleaning stays available to drain.

## 5. How reports reach the Supervisor

1. A worker fills a `Message` and calls `ipc_send_report()` (one atomic write).
2. In the loop, `poll()` sleeps until the report pipe has data (or 100 ms pass) —
   no busy waiting.
3. `read_reports()` takes up to 64 reports per pass (so a flood cannot freeze the
   loop). `ipc_recv_report()` checks the basic fields (`IPC_INVALID` reports are only
   logged).
4. `handle_report()` logs the report and gives it to Member 2 as a
   `SupervisorEvent` with the `CLOCK_MONOTONIC` time it was received.

**Child exits.** `reap_pending()` collects every available exit with
`waitpid(WNOHANG)`. A single SIGCHLD can represent several exits. The
Supervisor takes a count of the records already queued with `FIONREAD`
after reaping. A child's last successful write precedes its exit, so
consuming that prefix is enough to classify the pending exits. The loop
processes at most 64 records per pass and keeps the pending children
until the prefix is consumed. Periodic timeout checks also run after the
queued prefix, so waiting completions can clear their timers first.

## 6. How Member 2's decisions are executed

Member 2 **decides**; Member 1 **executes**. `execute_action()` turns each
`SupervisorAction` into an operation:

| Action | What the Supervisor does |
|---|---|
| `ACTION_NONE` | nothing |
| `ACTION_LOG_WARNING` | log line |
| `ACTION_PAUSE_STAGE` / `ACTION_RESUME_STAGE` | `SIGUSR1` / `SIGUSR2` to the worker (only if running and READY, and only on a real change) |
| `ACTION_STOP_INPUT` | `CMD_SHUTDOWN` to Reception |
| `ACTION_EMERGENCY_STOP` | loop ends with `LOOP_EMERGENCY` |
| `ACTION_SHUTDOWN` | loop ends with `LOOP_PRODUCTION_DONE` |

## 7. How snapshots reach OpenGL

About 10 times per second, `publish_snapshot()` builds a `Snapshot` from Member 2's
state (mode, worker states, counters, latest sensor readings) and Member 1's child
table (`worker_alive`), and sends it with a **nonblocking** write. If the viewer is
slow and the pipe is full, that snapshot is skipped — the next one is newer anyway.
The viewer keeps only the newest complete snapshot it has received.

If the viewer crashes, the crash is logged and production continues without graphics.
If it never sends `'R'`, startup is aborted.

There is no separate "viewer gone" flag: when the viewer exits, a snapshot cannot be
delivered, or shutdown begins, `close_snapshot_pipe()` closes the Supervisor's write
end, and `snapshot_pipe[1] == -1` then simply means "send no more snapshots".

## 8. How shutdown works (`supervisor_finish()`)

Cooperative and TERM waits use `CLOCK_MONOTONIC` deadlines, which are
independent of wall-clock changes.

**User request (Ctrl+C or window close)** — handled inside the loop:
- 1st request: only Reception gets `CMD_SHUTDOWN` (no new input). The other stages
  finish the batches they already accepted and stop through EOF. When Member 2 sees
  all batches completed, the loop returns `LOOP_PRODUCTION_DONE` → normal shutdown.
- 2nd request, or the drain takes more than 60 s → `LOOP_USER_SHUTDOWN` → forced stop.

**Normal shutdown** (`LOOP_PRODUCTION_DONE`):
1. Send the final snapshot and close the snapshot pipe so the viewer sees EOF.
2. Send a fresh token with QC’s `CMD_SHUTDOWN`.
3. For up to 5 seconds, validate terminal reports through report EOF and reap children.
4. Require consistent production counts, a matching QC token, and an accepted
   FINISHED report and exit code 0 for every worker. The viewer can crash after readiness without failing production.
   A second observed shutdown request can still force a stop during this wait.

QC reads both command kinds with `ipc_recv_qc_command()`. A STOP record has
a zero token. On SHUTDOWN, QC completes its shutdown work, copies the command's
nonzero `shutdown_token` into `MSG_WORKER_FINISHED`, sends the report, and
exits successfully. It retries the same report on `IPC_NONE` while servicing
commands. The process exit status also reflects any error closing the log.

**Emergency shutdown** (emergency, IPC error, or a user shutdown that could not drain):
1. `CMD_STOP` to every running worker (stop now, forward nothing more);
2. close the snapshot pipe;
3. wait up to 2 s.

**Escalation** (`escalate()`), for any child still running:
`SIGTERM` → wait 2 seconds → `SIGKILL` and a blocking reap. SIGKILL cannot
be ignored, though a child stuck in the kernel can delay the final reap.
Already-reaped children are skipped.

**Finally**: close every pipe (`ipc_close_all()`), free Member 2's state
(`system_state_destroy()`), write `SHUTDOWN_COMPLETE … pre_close_status=N` and close the log.
Exit code 0 requires validated worker completion and successful cleanup.
Failures before log initialization, including partial fork rollback, go to
stderr. The logger creates its immediate parent directory and reports a
write, flush or close failure to stderr.

## Debugging with gdb

```
gdb ./test_supervisor          # or a program that calls supervisor_run()
(gdb) handle SIGPIPE nostop noprint pass
(gdb) handle SIGCHLD nostop noprint pass
(gdb) break release
(gdb) run
(gdb) print worker_ready
(gdb) print workers[CLEANING]
```

gdb stops on `SIGPIPE` and `SIGCHLD` by default, even though the Supervisor handles
them; the two `handle` lines let the program run normally.

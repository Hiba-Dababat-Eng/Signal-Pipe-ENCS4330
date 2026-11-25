/*
 * mock_workers.c - TEST ONLY, not part of the final program.
 *
 * Stand-ins for the real stage, QC and viewer entry functions, so the
 * Supervisor and process code can be tested with scripted, deterministic
 * worker behaviour (crashes, hangs, wrong reports). Linked only into the
 * test programs, never into olive_press.
 *
 * mock_mode:
 *   MOCK_IDLE      - child stays idle in pause() until it is killed
 *   MOCK_RETURN    - child returns MOCK_EXIT_CODE immediately
 *   MOCK_EOF       - Reception exits at once; every other child reads one
 *                    descriptor until EOF and returns 0
 *                    (stages: in_fd, QC: sensor_fd, viewer: snapshot_fd)
 *   MOCK_LIFECYCLE - all children exit at once: worker w returns
 *                    MOCK_EXIT_BASE + w, viewer returns MOCK_VIEWER_EXIT,
 *                    Crushing kills itself with SIGTERM (a "crash")
 *   MOCK_PAUSE     - Cleaning waits for pause_requested to become 1, then 0,
 *                    then returns 0; all other children stay idle
 *   MOCK_TRANSPORT - workers send READY + numbered reports, then exit with
 *                    the command they receive; the viewer answers its first
 *                    snapshot with a close request (see transport_worker/viewer)
 *   MOCK_PIPELINE and MOCK_PIPE_* - a minimal pipeline for the Component 5
 *                    event loop (see mock_workers.h); no real processing
 */

#include <unistd.h>
#include <signal.h>
#include <string.h>
#include <errno.h>
#include <poll.h>
#include "process_manager.h"
#include "ipc.h"
#include "mock_workers.h"

int mock_mode = MOCK_IDLE;

/* If a write would block, service commands before retrying the same record.
 * A graceful command is remembered until the accepted work has been sent. */
static int mock_wait_writable(int fd, int cmd_fd, int *shutdown)
{
    struct pollfd watched[] = {
        { .fd = cmd_fd, .events = POLLIN },
        { .fd = fd, .events = POLLOUT }
    };
    int ready = poll(watched, 2, 100);

    if (ready < 0)
        return errno == EINTR;
    if (watched[0].revents) {
        CommandType command;
        int result = ipc_recv_command(cmd_fd, &command);
        if (result == IPC_OK && command == CMD_SHUTDOWN && shutdown != NULL)
            *shutdown = 1;
        else if (result != IPC_NONE)
            return 0;
    }
    return 1;
}

static int mock_send_report(int fd, int cmd_fd, int *shutdown, const Message *message)
{
    int result;
    while ((result = ipc_send_report(fd, message)) == IPC_NONE)
        if (!mock_wait_writable(fd, cmd_fd, shutdown))
            return IPC_EOF;
    return result;
}

static int mock_forward(int fd, int cmd_fd, int *shutdown, const Batch *batch)
{
    int result;
    while ((result = ipc_send_batch(fd, batch)) == IPC_NONE)
        if (!mock_wait_writable(fd, cmd_fd, shutdown))
            return IPC_EOF;
    return result;
}

/* MOCK_TRANSPORT worker: READY, then MOCK_REPORTS numbered reports, then
 * wait for one command and exit with MOCK_CMD_EXIT + command */
static int transport_worker(int id, int cmd_fd, int report_fd)
{
    Message m;
    CommandType cmd;
    struct pollfd p;
    int k, r;

    memset(&m, 0, sizeof(m));
    m.type = MSG_WORKER_READY;
    m.source = id;
    if (mock_send_report(report_fd, cmd_fd, NULL, &m) != IPC_OK)
        return 90;

    for (k = 0; k < MOCK_REPORTS; k++) {
        memset(&m, 0, sizeof(m));
        m.type = MSG_STAGE_STARTED;
        m.source = id;
        m.batch_id = k;                 /* lets the Supervisor check order */
        if (mock_send_report(report_fd, cmd_fd, NULL, &m) != IPC_OK)
            return 91;
    }

    p.fd = cmd_fd;
    p.events = POLLIN;
    while (1) {
        if (poll(&p, 1, -1) == -1 && errno != EINTR)
            return 92;
        if (id == QUALITY_CONTROL) {
            SensorMessage observation;
            r = ipc_recv_sensor(cmd_fd, &observation);
            if (r == IPC_EOF)
                return 0;
            if (r == IPC_OK || r == IPC_NONE)
                continue;
            return 93;
        }
        r = ipc_recv_command(cmd_fd, &cmd);
        if (r == IPC_OK)
            return MOCK_CMD_EXIT + cmd;
        if (r != IPC_NONE)
            return 93;
    }
}

/* MOCK_TRANSPORT viewer: wait for a snapshot, send a close request, wait
 * for snapshot EOF, exit with MOCK_VIEW_EXIT + snapshot.injected */
static int transport_viewer(int snapshot_fd, int close_fd)
{
    Snapshot s;
    struct pollfd p;
    int r, got = 0;

    p.fd = snapshot_fd;
    p.events = POLLIN;
    while (1) {
        if (poll(&p, 1, -1) == -1 && errno != EINTR)
            return 94;
        r = ipc_recv_snapshot(snapshot_fd, &s);
        if (r == IPC_OK && !got) {
            got = 1;
            if (ipc_send_close_request(close_fd) != IPC_OK)
                return 95;
        }
        if (r == IPC_EOF)
            return got ? MOCK_VIEW_EXIT + s.injected : 96;
        if (r == IPC_ERROR)
            return 97;
    }
}

/* ---------------- MOCK_PIPELINE modes (Component 5) ---------------- */

/* One fully initialized report */
static void mock_report(int fd, int cmd_fd, int *shutdown, MessageType type,
                        int id, int batch_id, int count)
{
    Message m;

    memset(&m, 0, sizeof(m));
    m.type = type;
    m.source = id;
    m.batch_id = batch_id;
    m.count = count;
    m.quantity = 100.0f;
    int result = mock_send_report(fd, cmd_fd, shutdown, &m);
    if (result != IPC_OK)
        _exit(result == IPC_EOF ? 0 : 1);
}

/* Wait up to ms for a command. 1 = command or Supervisor gone, 0 = none */
static int mock_command(int cmd_fd, int ms)
{
    struct pollfd p;
    CommandType c;
    int r;

    p.fd = cmd_fd;
    p.events = POLLIN;
    if (poll(&p, 1, ms) <= 0)
        return 0;                       /* timeout, or EINTR from a signal */
    r = ipc_recv_command(cmd_fd, &c);
    return (r == IPC_OK || r == IPC_EOF);
}

/* Which command arrived within ms: 0 none, 1 CMD_SHUTDOWN, 2 CMD_STOP or
 * Supervisor gone */
static int mock_which_command(int cmd_fd, int ms)
{
    struct pollfd p;
    CommandType c;
    int r;

    p.fd = cmd_fd;
    p.events = POLLIN;
    if (poll(&p, 1, ms) <= 0)
        return 0;
    r = ipc_recv_command(cmd_fd, &c);
    if (r == IPC_OK)
        return (c == CMD_SHUTDOWN) ? 1 : 2;
    return (r == IPC_EOF) ? 2 : 0;
}

/* Reception's graceful end (shutdown contract): EOI with the real count,
 * FINISHED, then close out_fd so the other stages drain through EOF */
static int reception_end(int out_fd, int cmd_fd, int report_fd, int injected)
{
    int count = injected;

    if (mock_mode == MOCK_PIPE_MISMATCH || mock_mode == MOCK_PIPE_STUCK ||
        mock_mode == MOCK_PIPE_STUBBORN || mock_mode == MOCK_PIPE_FLOOD_STOP)
        count = injected + 1;           /* wrong count -> Member 2 emergency */
    if (mock_mode == MOCK_PIPE_BACKLOG)
        for (int i = 0; i < MOCK_BACKLOG_REPORTS; i++)
            mock_report(report_fd, cmd_fd, NULL, MSG_CONVEYOR_STARTED, RECEPTION, 0, 0);
    mock_report(report_fd, cmd_fd, NULL, MSG_END_OF_INPUT, RECEPTION, 0, count);
    if (mock_mode == MOCK_CONFLICTING_EOI)
        mock_report(report_fd, cmd_fd, NULL, MSG_END_OF_INPUT, RECEPTION, 0, count + 1);
    if (mock_mode == MOCK_DUPLICATE_EOI)
        mock_report(report_fd, cmd_fd, NULL, MSG_END_OF_INPUT, RECEPTION, 0, count);
    if (mock_mode == MOCK_WRONG_EOI_SOURCE)
        mock_report(report_fd, cmd_fd, NULL, MSG_END_OF_INPUT, CLEANING, 0, count);
    mock_report(report_fd, cmd_fd, NULL, MSG_WORKER_FINISHED, RECEPTION, 0, 0);
    close(out_fd);
    return 0;
}

static int pipeline_reception(int out_fd, int cmd_fd, int report_fd)
{
    Batch b;
    int k, c, total;
    int shutdown = 0;

    if (mock_mode == MOCK_PIPE_PRE_READY) {
        mock_report(report_fd, cmd_fd, NULL, MSG_CONVEYOR_STOPPED, RECEPTION, 0, 0);
        mock_report(report_fd, cmd_fd, NULL, MSG_CONVEYOR_STARTED, RECEPTION, 0, 0);
    }
    mock_report(report_fd, cmd_fd, NULL, MSG_WORKER_READY, RECEPTION, 0, 0);

    while (pause_requested) {           /* startup release: wait for SIGUSR2 */
        c = mock_which_command(cmd_fd, 100);
        if (c == 1)
            return reception_end(out_fd, cmd_fd, report_fd, 0);
        if (c == 2)
            return 0;
    }

    if (mock_mode == MOCK_PIPE_IPC_ERROR) {
        mock_report(report_fd, cmd_fd, NULL, MSG_BATCH_RECEIVED, RECEPTION, -1, 0);
        return 0;
    }

    if (mock_mode == MOCK_PIPE_VIEWCRASH)   /* let the viewer crash first */
        mock_which_command(cmd_fd, 500);

    if (mock_mode == MOCK_DRAIN_NO_EOI) {
        while (mock_which_command(cmd_fd, 100) != 2)
            ;
        return 0;
    }

    if (mock_mode == MOCK_PIPE_HOLD ||   /* inject nothing, wait for a command */
        mock_mode == MOCK_PIPE_CLOSE) {
        while ((c = mock_which_command(cmd_fd, 100)) == 0)
            ;
        return (c == 1) ? reception_end(out_fd, cmd_fd, report_fd, 0) : 0;
    }

    if (mock_mode == MOCK_PIPE_PAUSED_STOP || mock_mode == MOCK_PIPE_RAPID_CONTROL) {
        mock_report(report_fd, cmd_fd, NULL, MSG_CONVEYOR_STOPPED, RECEPTION, 0, 0);
        if (mock_mode == MOCK_PIPE_RAPID_CONTROL) {
            mock_report(report_fd, cmd_fd, NULL, MSG_CONVEYOR_STARTED, RECEPTION, 0, 0);
            mock_report(report_fd, cmd_fd, NULL, MSG_END_OF_INPUT, RECEPTION, 0, 1);
        }
        while (!mock_command(cmd_fd, 100))
            ;
        return 0;
    }

    if (mock_mode >= MOCK_CONFLICTING_EOI && mock_mode <= MOCK_WRONG_EOI_SOURCE)
        return reception_end(out_fd, cmd_fd, report_fd, 0);

    int slow = mock_mode == MOCK_PIPE_SLOW || mock_mode == MOCK_DRAIN_CRASH;
    total = slow ? MOCK_SLOW_BATCHES : MOCK_BATCHES;
    if (mock_mode == MOCK_PIPE_BACKLOG)
        total = 1;
    for (k = 1; k <= total; k++) {
        /* a command is checked before each new batch */
        c = mock_which_command(cmd_fd, slow ? MOCK_SLOW_MS : 0);
        if (c == 1) {
            if (mock_mode == MOCK_DRAIN_CRASH)
                raise(SIGSEGV);
            return reception_end(out_fd, cmd_fd, report_fd, k - 1);
        }
        if (c == 2)
            return 0;                   /* CMD_STOP: forward nothing more */

        memset(&b, 0, sizeof(b));
        b.batch_id = k;
        b.original_quantity = b.current_quantity = 100.0f;
        b.current_stage = RECEPTION;
        mock_report(report_fd, cmd_fd, &shutdown, MSG_BATCH_RECEIVED, RECEPTION, k, 0);
        mock_report(report_fd, cmd_fd, &shutdown, MSG_STAGE_STARTED, RECEPTION, k, 0);
        mock_report(report_fd, cmd_fd, &shutdown, MSG_STAGE_COMPLETED, RECEPTION, k, 0);
        if (mock_forward(out_fd, cmd_fd, &shutdown, &b) != IPC_OK)
            return 1;
        if (shutdown)
            return reception_end(out_fd, cmd_fd, report_fd, k);
    }
    return reception_end(out_fd, cmd_fd, report_fd, total);
}

/* Cleaning ... Pressing: poll input and commands, forward each batch */
static int pipeline_stage(int id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd)
{
    struct pollfd p[2];
    CommandType c;
    Batch b;
    int r;

    if (id == CRUSHING &&
        (mock_mode == MOCK_PIPE_STUCK || mock_mode == MOCK_PIPE_STUBBORN)) {
        if (mock_mode == MOCK_PIPE_STUBBORN)
            signal(SIGTERM, SIG_IGN);   /* only SIGKILL can stop it */
        mock_report(report_fd, cmd_fd, NULL, MSG_WORKER_READY, id, 0, 0);
        while (1)
            pause();                    /* never reads input or commands */
    }

    mock_report(report_fd, cmd_fd, NULL, MSG_WORKER_READY, id, 0, 0);

    p[0].fd = in_fd;
    p[0].events = POLLIN;
    p[1].fd = cmd_fd;
    p[1].events = POLLIN;

    while (1) {
        if (mock_mode == MOCK_PIPE_PAUSED_STOP && id == CLEANING && pause_requested) {
            /* Induce an emergency only after the worker applied the pause. */
            mock_report(report_fd, cmd_fd, NULL, MSG_WORKER_FINISHED, id, 0, 0);
            while (!mock_command(cmd_fd, 100))
                ;
            return 0;
        }
        p[0].fd = pause_requested ? -1 : in_fd;
        if (poll(p, 2, 200) == -1 && errno != EINTR)
            return 1;

        if (p[1].revents) {
            r = ipc_recv_command(cmd_fd, &c);
            if (r == IPC_OK || r == IPC_EOF)
                return 0;
        }
        if (!pause_requested && p[0].revents) {
            r = ipc_recv_batch(in_fd, &b);
            if (r == IPC_EOF) {         /* upstream finished: finish too */
                if (id == PRESSING && mock_mode == MOCK_PIPE_LATE_BAD_YIELD) {
                    Message invalid = { .type = MSG_STAGE_COMPLETED, .source = PRESSING,
                                        .batch_id = MOCK_BATCHES, .oil = -1.0f };
                    if (mock_send_report(report_fd, cmd_fd, NULL, &invalid) != IPC_OK)
                        return 1;
                }
                if (id != PRESSING || mock_mode != MOCK_PIPE_NO_FINISH)
                    mock_report(report_fd, cmd_fd, NULL, MSG_WORKER_FINISHED, id, 0, 0);
                if (id == PRESSING && mock_mode == MOCK_PIPE_HANG_FINISHED)
                    for (;;)
                        pause();
                if (id == PRESSING && mock_mode == MOCK_PIPE_LATE_SIGNAL)
                    raise(SIGSEGV);
                if (id == PRESSING && mock_mode == MOCK_PIPE_LATE_NONZERO)
                    return 7;
                if (out_fd != -1)
                    close(out_fd);
                return 0;
            }
            if (r != IPC_OK)
                return 1;
            if (mock_mode == MOCK_PIPE_CRASH && id == WASHING)
                raise(SIGSEGV);
            if (mock_mode == MOCK_PIPE_HANG_IDLE && id == WASHING) {
                while (!mock_command(cmd_fd, 100))
                    ;                       /* stalled: no STAGE_STARTED */
                return 0;
            }
            if (mock_mode == MOCK_PIPE_WORKER_ERROR && id == CRUSHING) {
                mock_report(report_fd, cmd_fd, NULL, MSG_ERROR, id, b.batch_id, 0);
                while (!mock_command(cmd_fd, 100))
                    ;                       /* only MSG_ERROR can cause the stop */
                return 1;
            }
            mock_report(report_fd, cmd_fd, NULL, MSG_STAGE_STARTED, id, b.batch_id, 0);
            if (mock_mode == MOCK_PIPE_HANG_ACTIVE && id == WASHING) {
                while (!mock_command(cmd_fd, 100))
                    ;                       /* stuck while processing */
                return 0;
            }
            if (mock_mode == MOCK_PIPE_CLOSED_QC && id == PRESSING) {
                SensorMessage sensor = { .stage = id, .batch_id = b.batch_id };
                if (ipc_send_sensor(sensor_fd, &sensor) != IPC_EOF)
                    return 2;
                mock_report(report_fd, cmd_fd, NULL, MSG_ERROR, id, b.batch_id, 0);
                return 1;
            }
            if (mock_mode == MOCK_PIPE_SLOW)
                usleep(MOCK_SLOW_MS * 1000);   /* "processing" */
            b.current_stage = id;
            mock_report(report_fd, cmd_fd, NULL, MSG_STAGE_COMPLETED, id, b.batch_id, 0);
            if (mock_mode == MOCK_WRONG_IDS && id == MALAXATION)
                b.batch_id += 100;
            if (out_fd != -1 && mock_forward(out_fd, cmd_fd, NULL, &b) != IPC_OK)
                return 1;
        }
    }
}

static int pipeline_qc(int feed_fd, int report_fd)
{
    if (mock_mode == MOCK_PIPE_CLOSED_QC)
        close(feed_fd);
    mock_report(report_fd, -1, NULL, MSG_WORKER_READY, QUALITY_CONTROL, 0, 0);
    if (mock_mode == MOCK_PIPE_CLOSED_QC)
        for (;;)
            pause();
    if (mock_mode == MOCK_QC_PREMATURE) {
        mock_report(report_fd, -1, NULL, MSG_WORKER_FINISHED, QUALITY_CONTROL, 0, 0);
        return 0;
    }
    if (mock_mode == MOCK_QC_EARLY_EXIT)
        return 0;
    if (mock_mode == MOCK_PIPE_FLOOD_STOP) {
        Message reading = { .type = MSG_SENSOR_UPDATE, .source = QUALITY_CONTROL,
                            .count = PRESSING + 1, .level = LEVEL_NORMAL };
        signal(SIGTERM, SIG_IGN);
        while (mock_send_report(report_fd, -1, NULL, &reading) == IPC_OK)
            ;
        return 1;
    }

    struct pollfd feed = { .fd = feed_fd, .events = POLLIN };
    for (;;) {
        if (poll(&feed, 1, mock_mode == MOCK_PIPE_FLOOD ? 0 : 100) == -1) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        if (feed.revents) {
            SensorMessage observed;
            int result = ipc_recv_sensor(feed_fd, &observed);
            if (result == IPC_EOF)
                break;
            if (result != IPC_OK && result != IPC_NONE)
                return 1;
        }
        if (mock_mode == MOCK_PIPE_FLOOD) {
            Message reading = { .type = MSG_SENSOR_UPDATE, .source = QUALITY_CONTROL,
                                .count = RECEPTION + 1, .temperature = 25.0f,
                                .pressure = 2.0f, .level = LEVEL_NORMAL };
            int result = ipc_send_report(report_fd, &reading);
            if (result != IPC_OK && result != IPC_NONE)
                return 1;
        }
    }

    if (mock_mode == MOCK_PIPE_FORCED_FINAL)
        usleep(300000);                 /* allow the viewer to request a stop during finalization */
    if (mock_mode == MOCK_QC_DELAYED_FINAL)
        sleep(6);
    if (mock_mode == MOCK_QC_NO_FINISH)
        return 0;
    if (mock_mode == MOCK_QC_LATE_CRASH)
        raise(SIGSEGV);
    if (mock_mode == MOCK_QC_LATE_CRITICAL) {
        Message reading = { .type = MSG_SENSOR_UPDATE, .source = QUALITY_CONTROL,
                            .batch_id = MOCK_BATCHES, .count = PRESSING + 1,
                            .temperature = 35.0f, .pressure = 3.0f, .level = LEVEL_WARNING };
        if (mock_send_report(report_fd, -1, NULL, &reading) != IPC_OK)
            return 1;
        reading.temperature = 45.0f;
        reading.level = LEVEL_CRITICAL;
        if (mock_send_report(report_fd, -1, NULL, &reading) != IPC_OK)
            return 1;
    }
    Message finished = { .type = MSG_WORKER_FINISHED, .source = QUALITY_CONTROL };
    if (mock_send_report(report_fd, -1, NULL, &finished) != IPC_OK)
        return 1;
    if (mock_mode == MOCK_QC_DUPLICATE_FINISH)
        return mock_send_report(report_fd, -1, NULL, &finished) == IPC_OK ? 0 : 1;
    return 0;
}

/* Viewer: 'R', then read snapshots until EOF */
static int pipeline_viewer(int snapshot_fd, int close_fd)
{
    Snapshot s;
    struct pollfd p;
    int got = 0, last_mode = -1, r;

    if (mock_mode == MOCK_PIPE_NOVIEW)
        return 1;                       /* "OpenGL initialization failed" */

    ipc_send_viewer_ready(close_fd);
    if (mock_mode == MOCK_PIPE_FLOOD_STOP)
        for (;;)
            pause();

    p.fd = snapshot_fd;
    p.events = POLLIN;
    while (1) {
        if (poll(&p, 1, -1) == -1 && errno != EINTR)
            return 1;
        r = ipc_recv_snapshot(snapshot_fd, &s);
        if (r == IPC_OK) {
            got++;
            last_mode = s.mode;
            if (s.mode == SYSTEM_FINISHED &&
                (s.worker_state[QUALITY_CONTROL] != MS_FINISHED ||
                 s.worker_alive[QUALITY_CONTROL]))
                return 2;
            if (mock_mode == MOCK_PIPE_CLOSE && got == 3)
                ipc_send_close_request(close_fd);
            if (mock_mode == MOCK_PIPE_FORCED_FINAL && s.mode == SYSTEM_DRAINING &&
                s.injected == s.completed) {
                ipc_send_close_request(close_fd);
                ipc_send_close_request(close_fd);
            }
            if (mock_mode == MOCK_PIPE_VIEWCRASH && got == 1)
                raise(SIGSEGV);
        } else if (r == IPC_EOF) {
            switch (mock_mode) {
            case MOCK_PIPELINE:
                return last_mode == SYSTEM_FINISHED ? 0 : 3;
            case MOCK_PIPE_CRASH:
            case MOCK_QC_LATE_CRITICAL:
                return last_mode == SYSTEM_EMERGENCY ? 0 : 3;
            case MOCK_PIPE_FORCED_FINAL:
            case MOCK_PIPE_LATE_BAD_YIELD:
            case MOCK_PIPE_IPC_ERROR:
                return last_mode == SYSTEM_SHUTTING_DOWN ? 0 : 3;
            default:
                return 0;
            }
        } else if (r == IPC_ERROR) {
            return 1;
        }
    }
}

/* Behaviour shared by all mocks. id = ProcessType, or -1 for the viewer.
 * eof_fd is the descriptor read in MOCK_EOF. */
static int mock_body(int id, int eof_fd)
{
    char c;
    ssize_t n;
    struct pollfd p;

    switch (mock_mode) {
    case MOCK_RETURN:
        return MOCK_EXIT_CODE;

    case MOCK_EOF:
        if (eof_fd == -1)
            return 0;                   /* Reception: exiting closes its output */
        /* QC's feed and the viewer's snapshot_fd are nonblocking
         * (Component 4), so wait with poll() before each read */
        p.fd = eof_fd;
        p.events = POLLIN;
        while (1) {
            if (poll(&p, 1, -1) == -1 && errno != EINTR)
                return 1;
            n = read(eof_fd, &c, 1);
            if (n == 0)
                return 0;               /* clean EOF */
            if (n == -1 && errno != EAGAIN && errno != EINTR)
                return 1;               /* read error */
        }

    case MOCK_LIFECYCLE:
        if (id == -1)
            return MOCK_VIEWER_EXIT;
        if (id == CRUSHING)
            raise(SIGTERM);             /* default action: terminate */
        return MOCK_EXIT_BASE + id;

    case MOCK_PAUSE:
        if (id != CLEANING)
            break;
        while (!pause_requested)        /* sleep() returns early on a signal */
            sleep(1);
        while (pause_requested)
            sleep(1);
        return 0;
    }

    while (1)
        pause();                        /* idle, like the child in kill.c */
    return 0;
}

int reception_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *config)
{ (void) sensor_fd; (void) in_fd; (void) out_fd; (void) cmd_fd; (void) report_fd;
  if (mock_mode == MOCK_TRANSPORT && (config->total_batches != 23 || config->batch_size != 55.5f)) return 99;
  if (mock_mode == MOCK_TRANSPORT) return transport_worker(id, cmd_fd, report_fd);
  if (mock_mode >= MOCK_PIPELINE) return pipeline_reception(out_fd, cmd_fd, report_fd);
  return mock_body(id, -1); }

int cleaning_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *config)
{ (void) out_fd; (void) cmd_fd; (void) report_fd;
  (void) config;
  if (mock_mode == MOCK_TRANSPORT) return transport_worker(id, cmd_fd, report_fd);
  if (mock_mode >= MOCK_PIPELINE) return pipeline_stage(id, in_fd, out_fd, cmd_fd, report_fd, sensor_fd);
  return mock_body(id, in_fd); }

int washing_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *config)
{ (void) out_fd; (void) cmd_fd; (void) report_fd;
  if (mock_mode == MOCK_TRANSPORT && (config->stage_timeout[WASHING] != 19)) return 99;
  if (mock_mode == MOCK_TRANSPORT) return transport_worker(id, cmd_fd, report_fd);
  if (mock_mode >= MOCK_PIPELINE) return pipeline_stage(id, in_fd, out_fd, cmd_fd, report_fd, sensor_fd);
  return mock_body(id, in_fd); }

int crushing_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *config)
{ (void) out_fd; (void) cmd_fd; (void) report_fd;
  (void) config;
  if (mock_mode == MOCK_TRANSPORT) return transport_worker(id, cmd_fd, report_fd);
  if (mock_mode >= MOCK_PIPELINE) return pipeline_stage(id, in_fd, out_fd, cmd_fd, report_fd, sensor_fd);
  return mock_body(id, in_fd); }

int malaxation_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *config)
{ (void) out_fd; (void) cmd_fd; (void) report_fd;
  (void) config;
  if (mock_mode == MOCK_TRANSPORT) return transport_worker(id, cmd_fd, report_fd);
  if (mock_mode >= MOCK_PIPELINE) return pipeline_stage(id, in_fd, out_fd, cmd_fd, report_fd, sensor_fd);
  return mock_body(id, in_fd); }

int pressing_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *config)
{ (void) out_fd; (void) cmd_fd; (void) report_fd;
  (void) config;
  if (mock_mode == MOCK_TRANSPORT) return transport_worker(id, cmd_fd, report_fd);
  if (mock_mode >= MOCK_PIPELINE) return pipeline_stage(id, in_fd, out_fd, cmd_fd, report_fd, sensor_fd);
  return mock_body(id, in_fd); }

int quality_control_main(int feed_fd, int report_fd, const Config *config)
{
    if (mock_mode == MOCK_TRANSPORT && config->temp_crit != 77.0f)
        return 99;
    if (mock_mode == MOCK_TRANSPORT)
        return transport_worker(QUALITY_CONTROL, feed_fd, report_fd);
    if (mock_mode >= MOCK_PIPELINE)
        return pipeline_qc(feed_fd, report_fd);
    return mock_body(QUALITY_CONTROL, feed_fd);
}

int viewer_main(int snapshot_fd, int close_fd)
{ if (mock_mode == MOCK_TRANSPORT) return transport_viewer(snapshot_fd, close_fd);
  if (mock_mode >= MOCK_PIPELINE) return pipeline_viewer(snapshot_fd, close_fd);
  return mock_body(-1, snapshot_fd); }

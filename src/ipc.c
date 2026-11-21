/*
 * ipc.c - Member 1: the 15 unnamed pipes and everything sent through them.
 *
 * Part 1 - pipe setup: create all pipes before fork(), then every process
 *          closes the pipe ends it does not use.
 * Part 2 - transport: send / receive one whole item (report, command,
 *          batch, snapshot, viewer byte) and return an IPC_ code.
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>

#include "ipc.h"

_Static_assert(sizeof(Batch) <= PIPE_BUF, "Batch must fit in PIPE_BUF");
_Static_assert(sizeof(CommandType) <= PIPE_BUF, "Command must fit in PIPE_BUF");

/* All -1 ("not open") from the start, so ipc_close_all() is safe even if
 * startup fails before ipc_create_pipes() runs (0 would be stdin). */
int stage_pipe[NUM_STAGES - 1][2] = {
    {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}
};
int report_pipe[2] = {-1, -1};
int cmd_pipe[NUM_WORKERS][2] = {
    {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}
};
int snapshot_pipe[2] = {-1, -1};
int close_pipe[2] = {-1, -1};

/* ================================================================== */
/* Part 1: pipe setup and descriptor ownership                        */
/* ================================================================== */

/* Close one pipe end if it is open, and mark it closed (-1), so it can
 * never be closed twice */
static int close_pipe_end(int *fd)
{
    if (*fd == -1)
        return 0;

    int result = close(*fd);
    *fd = -1;  /* On Linux the descriptor is released even if close reports EINTR. */
    if (result == -1)
        perror("close pipe");
    return result;
}

/*
 * Make one pipe end nonblocking: read() on an empty pipe or write() on a
 * full pipe then returns at once with EAGAIN instead of waiting.
 * Returns 0, or -1 if fcntl() fails.
 */
static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);

    if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
        perror("fcntl");
        return -1;
    }
    return 0;
}

/* Close every pipe end still open in this process (safe at any time) */
int ipc_close_all(void)
{
    int i;
    int result = 0;

    for (i = 0; i < NUM_STAGES - 1; i++) {
        result |= close_pipe_end(&stage_pipe[i][0]);
        result |= close_pipe_end(&stage_pipe[i][1]);
    }
    for (i = 0; i < NUM_WORKERS; i++) {
        result |= close_pipe_end(&cmd_pipe[i][0]);
        result |= close_pipe_end(&cmd_pipe[i][1]);
    }
    result |= close_pipe_end(&report_pipe[0]);
    result |= close_pipe_end(&report_pipe[1]);
    result |= close_pipe_end(&snapshot_pipe[0]);
    result |= close_pipe_end(&snapshot_pipe[1]);
    result |= close_pipe_end(&close_pipe[0]);
    result |= close_pipe_end(&close_pipe[1]);
    return result;
}

/*
 * Create all 15 pipes. Called BEFORE any fork(): a child only inherits
 * descriptors that already exist when it is created.
 * Returns 0, or -1 with every pipe that was created closed again.
 */
int ipc_create_pipes(void)
{
    int i;
    int ok = 1;                         /* becomes 0 at the first failure */

    /* Every descriptor is already -1 here (set where the arrays are
     * defined), and a failed pipe() leaves its two slots unchanged, so
     * ipc_close_all() below only closes the pipes that really exist. */
    for (i = 0; i < NUM_STAGES - 1 && ok; i++)
        ok = (pipe(stage_pipe[i]) == 0);
    for (i = 0; i < NUM_WORKERS && ok; i++)
        ok = (pipe(cmd_pipe[i]) == 0);
    if (ok)
        ok = (pipe(report_pipe) == 0);
    if (ok)
        ok = (pipe(snapshot_pipe) == 0);
    if (ok)
        ok = (pipe(close_pipe) == 0);

    if (!ok) {
        perror("pipe");
        ipc_close_all();                /* close the pipes already created */
        return -1;
    }

    /* Nonblocking ends:
     *   writes: the Supervisor's command and snapshot writers, so a full
     *           pipe (slow worker or viewer) never freezes the Supervisor
     *   reads:  report, close-request, command and snapshot readers, so a
     *           receiver returns at once instead of waiting for the rest of
     *           a partial message
     * Batch and report writers must also stay responsive to commands
     * when their consumer falls behind. Batch readers stay blocking. */
    for (i = 0; i < NUM_WORKERS && ok; i++)
        ok = (set_nonblocking(cmd_pipe[i][1]) == 0 &&
              set_nonblocking(cmd_pipe[i][0]) == 0);
    for (i = 0; i < NUM_STAGES - 1 && ok; i++)
        ok = (set_nonblocking(stage_pipe[i][1]) == 0);
    if (ok)
        ok = (set_nonblocking(report_pipe[1]) == 0);
    if (ok)
        ok = (set_nonblocking(snapshot_pipe[1]) == 0 &&
              set_nonblocking(snapshot_pipe[0]) == 0);
    if (ok)
        ok = (set_nonblocking(report_pipe[0]) == 0 &&
              set_nonblocking(close_pipe[0]) == 0);

    if (!ok) {
        ipc_close_all();
        return -1;
    }

    return 0;
}

/*
 * In worker `worker`, right after fork(): keep only
 *   stage_pipe[worker-1][0]  its batch input   (not Reception, not QC)
 *   stage_pipe[worker][1]    its batch output  (not Pressing, not QC)
 *   cmd_pipe[worker][0]      its own commands
 *   report_pipe[1]           the shared report pipe
 * and close everything else. This matters for EOF: a reader only sees
 * EOF when EVERY copy of the pipe's write end is closed, so a forgotten
 * write end in any process would keep the next stage waiting forever.
 */
void ipc_keep_worker_fds(int worker)
{
    int i;

    for (i = 0; i < NUM_STAGES - 1; i++) {
        if (i != worker - 1)
            close_pipe_end(&stage_pipe[i][0]);
        if (i != worker)
            close_pipe_end(&stage_pipe[i][1]);
    }
    for (i = 0; i < NUM_WORKERS; i++) {
        close_pipe_end(&cmd_pipe[i][1]);    /* no worker writes commands */
        if (i != worker)
            close_pipe_end(&cmd_pipe[i][0]);
    }
    close_pipe_end(&report_pipe[0]);
    close_pipe_end(&snapshot_pipe[0]);
    close_pipe_end(&snapshot_pipe[1]);
    close_pipe_end(&close_pipe[0]);
    close_pipe_end(&close_pipe[1]);
}

/* In the viewer, right after fork(): keep only snapshot_pipe[0] and
 * close_pipe[1] */
void ipc_keep_viewer_fds(void)
{
    int i;

    for (i = 0; i < NUM_STAGES - 1; i++) {
        close_pipe_end(&stage_pipe[i][0]);
        close_pipe_end(&stage_pipe[i][1]);
    }
    for (i = 0; i < NUM_WORKERS; i++) {
        close_pipe_end(&cmd_pipe[i][0]);
        close_pipe_end(&cmd_pipe[i][1]);
    }
    close_pipe_end(&report_pipe[0]);
    close_pipe_end(&report_pipe[1]);
    close_pipe_end(&snapshot_pipe[1]);
    close_pipe_end(&close_pipe[0]);
}

/*
 * In the Supervisor, after ALL children are forked: keep report_pipe[0],
 * every cmd_pipe[w][1], snapshot_pipe[1] and close_pipe[0]. Closing
 * report_pipe[1] and all stage pipes here is what makes EOF possible:
 * otherwise the Supervisor itself would still hold a writer.
 */
void ipc_keep_supervisor_fds(void)
{
    int i;

    for (i = 0; i < NUM_STAGES - 1; i++) {
        close_pipe_end(&stage_pipe[i][0]);
        close_pipe_end(&stage_pipe[i][1]);
    }
    for (i = 0; i < NUM_WORKERS; i++)
        close_pipe_end(&cmd_pipe[i][0]);
    close_pipe_end(&report_pipe[1]);
    close_pipe_end(&snapshot_pipe[0]);
    close_pipe_end(&close_pipe[1]);
}

/* ================================================================== */
/* Part 2: transport                                                  */
/* ================================================================== */

/*
 * Send one whole item with a single write().
 * Every item is at most PIPE_BUF bytes, so the kernel writes it
 * atomically: all bytes or none, never mixed with another writer's data
 * (important for the shared report pipe).
 * EINTR (a signal arrived before anything was written) is simply retried.
 * A partial write is reported as an error and never "completed" with a
 * second write, because that second part could land between another
 * worker's reports.
 * Returns IPC_OK, IPC_NONE (nonblocking pipe full: NOT sent),
 * IPC_EOF (reader gone: EPIPE, since SIGPIPE is ignored) or IPC_ERROR.
 */
static int write_whole_item(int fd, const void *item, size_t size)
{
    ssize_t bytes_written;

    do {
        bytes_written = write(fd, item, size);
    } while (bytes_written == -1 && errno == EINTR);

    if (bytes_written == (ssize_t) size)
        return IPC_OK;
    if (bytes_written == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return IPC_NONE;
    if (bytes_written == -1 && errno == EPIPE)
        return IPC_EOF;
    if (bytes_written >= 0)
        errno = 0;                      /* partial write */
    return IPC_ERROR;
}

/*
 * Collect one item of `size` bytes in `buffer`, possibly over several
 * calls: a read() may return only part of an item, so *bytes_received
 * remembers how much has arrived so far.
 * Returns IPC_OK (item complete, *bytes_received reset to 0),
 * IPC_NONE (still incomplete, or nothing to read on a nonblocking end),
 * IPC_EOF (writer closed, between two items) or
 * IPC_ERROR (read error, or EOF in the middle of an item: errno 0).
 */
static int read_whole_item(int fd, char *buffer, size_t size, size_t *bytes_received)
{
    ssize_t bytes_read;

    do {
        bytes_read = read(fd, buffer + *bytes_received, size - *bytes_received);
    } while (bytes_read == -1 && errno == EINTR);

    if (bytes_read > 0) {
        *bytes_received += bytes_read;
        if (*bytes_received < size)
            return IPC_NONE;
        *bytes_received = 0;
        return IPC_OK;
    }
    if (bytes_read == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return IPC_NONE;
    if (bytes_read == 0 && *bytes_received == 0)
        return IPC_EOF;
    if (bytes_read == 0)
        errno = 0;                      /* item cut off by EOF */
    *bytes_received = 0;
    return IPC_ERROR;
}

/* Basic transport check of a received report: known type, a worker as
 * source, and the fields that type requires. What the report MEANS is
 * checked by Member 2. Returns 1 if valid, 0 if not. */
static int message_is_valid(const Message *message)
{
    if (message->type < MSG_BATCH_RECEIVED || message->type > MSG_WORKER_READY)
        return 0;
    if (message->source < RECEPTION || message->source > QUALITY_CONTROL)
        return 0;

    switch (message->type) {
    case MSG_BATCH_RECEIVED:
    case MSG_STAGE_STARTED:
    case MSG_STAGE_COMPLETED:
        return message->batch_id >= 0;
    case MSG_SENSOR_UPDATE:
        return message->section >= RECEPTION && message->section <= PRESSING &&
               message->level >= LEVEL_NORMAL && message->level <= LEVEL_CRITICAL;
    case MSG_END_OF_INPUT:
        return message->count >= 0;
    default:
        return 1;                       /* only source is required */
    }
}

/* --- Reports: workers -> Supervisor (one shared pipe) --- */

int ipc_send_report(int report_fd, const Message *message)
{
    return write_whole_item(report_fd, message, sizeof(Message));
}

static size_t report_bytes_received;

int ipc_count_queued_reports(int report_fd, size_t *count)
{
    int queued_bytes;

    *count = 0;
    if (report_fd == -1)
        return 0;
    if (ioctl(report_fd, FIONREAD, &queued_bytes) == -1) {
        perror("report pipe FIONREAD");
        return -1;
    }
    /* Include the buffered prefix, and exclude any incomplete tail. */
    *count = ((size_t) queued_bytes + report_bytes_received) / sizeof(Message);
    return 0;
}

int ipc_recv_report(int report_fd, Message *message)
{
    static char buffer[sizeof(Message)];    /* a partly received report waits here */
    int result;

    result = read_whole_item(report_fd, buffer, sizeof(Message), &report_bytes_received);
    if (result != IPC_OK)
        return result;

    memcpy(message, buffer, sizeof(Message));
    return message_is_valid(message) ? IPC_OK : IPC_INVALID;
}

/* --- Commands: Supervisor -> one worker --- */

int ipc_send_command(int cmd_fd, CommandType command)
{
    if (command != CMD_STOP && command != CMD_SHUTDOWN) {
        errno = EINVAL;
        return IPC_ERROR;
    }
    return write_whole_item(cmd_fd, &command, sizeof(command));
}

int ipc_recv_command(int cmd_fd, CommandType *command)
{
    static char buffer[sizeof(CommandType)];   /* each worker has one cmd_fd */
    static size_t bytes_received = 0;
    int result;

    result = read_whole_item(cmd_fd, buffer, sizeof(CommandType), &bytes_received);
    if (result != IPC_OK)
        return result;

    memcpy(command, buffer, sizeof(CommandType));
    return (*command == CMD_STOP || *command == CMD_SHUTDOWN) ? IPC_OK : IPC_INVALID;
}

_Static_assert(sizeof(QcCommand) <= PIPE_BUF, "QC command must fit in PIPE_BUF");

static int valid_qc_command(const QcCommand *command)
{
    return (command->type == CMD_STOP && command->shutdown_token == 0) ||
           (command->type == CMD_SHUTDOWN && command->shutdown_token != 0);
}

int ipc_send_qc_command(int cmd_fd, CommandType type, uint64_t shutdown_token)
{
    QcCommand command;
    memset(&command, 0, sizeof(command));
    command.type = type;
    command.shutdown_token = shutdown_token;
    if (!valid_qc_command(&command)) {
        errno = EINVAL;
        return IPC_ERROR;
    }
    return write_whole_item(cmd_fd, &command, sizeof(command));
}

int ipc_recv_qc_command(int cmd_fd, QcCommand *command)
{
    static char buffer[sizeof(QcCommand)];
    static size_t bytes_received;
    int result = read_whole_item(cmd_fd, buffer, sizeof(buffer), &bytes_received);
    if (result != IPC_OK)
        return result;

    memcpy(command, buffer, sizeof(*command));
    return valid_qc_command(command) ? IPC_OK : IPC_INVALID;
}

/* --- Batches: stage k -> stage k+1 (one atomic write per batch) --- */

int ipc_send_batch(int out_fd, const Batch *batch)
{
    return write_whole_item(out_fd, batch, sizeof(Batch));
}

/* Read one whole Batch. On this blocking pipe, IPC_NONE from
 * read_whole_item() only means "part of a batch so far": keep reading. */
int ipc_recv_batch(int in_fd, Batch *batch)
{
    size_t bytes_received = 0;
    int result;

    do {
        result = read_whole_item(in_fd, (char *) batch, sizeof(Batch), &bytes_received);
    } while (result == IPC_NONE);

    return result;
}

/* --- Snapshots: Supervisor -> viewer (best-effort) --- */

int ipc_send_snapshot(int snapshot_fd, const Snapshot *snapshot)
{
    return write_whole_item(snapshot_fd, snapshot, sizeof(Snapshot));  /* IPC_NONE = skipped */
}

/* Read every complete snapshot that is waiting and keep only the newest
 * in *latest: an old picture of the machine is not worth drawing. */
int ipc_recv_snapshot(int snapshot_fd, Snapshot *latest)
{
    static char buffer[sizeof(Snapshot)];
    static size_t bytes_received = 0;
    int got_one = 0;
    int result;

    while ((result = read_whole_item(snapshot_fd, buffer, sizeof(Snapshot),
                                     &bytes_received)) == IPC_OK) {
        memcpy(latest, buffer, sizeof(Snapshot));
        got_one = 1;
    }

    if (result == IPC_ERROR)
        return IPC_ERROR;
    return got_one ? IPC_OK : result;   /* result is IPC_NONE or IPC_EOF */
}

/* --- Viewer -> Supervisor: one byte, 'R' (ready) or 'C' (close) --- */

int ipc_send_viewer_ready(int close_fd)
{
    char byte = VIEWER_READY;

    return write_whole_item(close_fd, &byte, 1);
}

int ipc_send_close_request(int close_fd)
{
    char byte = CLOSE_REQUEST;

    return write_whole_item(close_fd, &byte, 1);
}

int ipc_recv_viewer_msg(int close_fd, char *message)
{
    size_t bytes_received = 0;
    int result;

    result = read_whole_item(close_fd, message, 1, &bytes_received);
    if (result != IPC_OK)
        return result;                  /* IPC_EOF = viewer gone, NOT a request */
    return (*message == VIEWER_READY || *message == CLOSE_REQUEST) ? IPC_OK : IPC_INVALID;
}

#ifndef IPC_H
#define IPC_H

#include <stddef.h>

#include "common.h"
#include "protocol.h"

/*
 * The 15 unnamed pipes. [0] = read end, [1] = write end
 * A descriptor is -1 when it is not open in the current process.
 *
 *   stage_pipe[k]     stage k  -> stage k+1   (k = RECEPTION ... MALAXATION) send batches between consecutive production stages
 *   report_pipe       all 7 workers -> Supervisor workers send reports to the supervisor
 *   cmd_pipe[w]       Supervisor -> worker w  (w = RECEPTION ... QUALITY_CONTROL) supervisor sends commands to individual workers
 *   snapshot_pipe     Supervisor -> OpenGL viewer supervisor sends updates to the viewer
 *   close_pipe        OpenGL viewer -> Supervisor (window-close request) viewer sends a close request to the supervisor
 */
extern int stage_pipe[NUM_STAGES - 1][2];
extern int report_pipe[2];
extern int cmd_pipe[NUM_WORKERS][2];
extern int snapshot_pipe[2];
extern int close_pipe[2];

/* Create all 15 pipes (before any fork because when the supervisor creates a child using fork(), the child inherits the parent's open file descriptors). Returns 0, or -1 with nothing left open. */
int ipc_create_pipes(void);

/* After fork(): each process closes every pipe end it does not use */
void ipc_keep_worker_fds(int worker); //executed inside each worker child after fork(), the purpose is to close all pipe ends that the worker doesn't need
void ipc_keep_viewer_fds(void); //OpenGL viewer doesn't need production pipes, command pipes, or worker report pipes so this function closes them in the viewer process
void ipc_keep_supervisor_fds(void); //after creating all children, the supervisor also has many pipe descriptors it doesn't need, so this function closes the unused ends.

/* Close every pipe end still open. Returns -1 if a close failed. */
int ipc_close_all(void);

/*
 * Component 4: transport. Every function returns one of these codes.
 *   IPC_OK       one whole item sent / received (and valid)
 *   IPC_INVALID  a whole item was received but failed the basic check;
 *                it is still copied out so the caller can log it
 *   IPC_NONE     nothing complete available now (receive), or the pipe is
 *                full and nothing was written (nonblocking send)
 *   IPC_EOF      the other side closed: EOF on read, EPIPE on write
 *   IPC_ERROR    system-call error (errno set), or an item cut off by EOF
 *                or a partial write (errno 0)
 */
#define IPC_OK       1
#define IPC_INVALID  2
#define IPC_NONE     0
#define IPC_EOF     (-1)
#define IPC_ERROR   (-2)

#define CLOSE_REQUEST 'C'       /* the one-byte window-close request    */
#define VIEWER_READY  'R'       /* viewer: GLUT/OpenGL started correctly */

/* Reports, shared pipe. Fill the whole Message (memset to 0 first).
 * Send: one nonblocking atomic write. On IPC_NONE retain the same record
 * and retry after polling report_fd for POLLOUT and cmd_fd for commands.
 * A short write is a fatal stream error. Never resend its remaining bytes.
 * Receive (Supervisor, nonblocking): at most one report per call.
 * The report, command and snapshot receivers each buffer fragments for
 * one stream per receiving process. Consume it through EOF before reuse. */
int ipc_send_report(int report_fd, const Message *msg);
int ipc_recv_report(int report_fd, Message *msg);
/* Count complete reports already available, including buffered fragments. */
int ipc_count_queued_reports(int report_fd, size_t *count);

/* Commands. Send (Supervisor, nonblocking): always writes; IPC_NONE means
 * the pipe was full and the command was NOT sent. Avoiding repeats is the
 * caller's job. Receive (worker, nonblocking): IPC_NONE = no command,
 * IPC_EOF = Supervisor gone (exit safely).
 *
 * SHUTDOWN CONTRACT FOR THE STAGES, QC AND VIEWER (Component 6):
 *   Reception, CMD_SHUTDOWN (graceful; also while paused):
 *     1. start no new batch   2. finish forwarding a batch already accepted
 *     3. MSG_END_OF_INPUT, count = batches actually injected
 *     4. MSG_WORKER_FINISHED   5. close out_fd and exit(0)
 *   Other stages never get CMD_SHUTDOWN in a drain: they finish their
 *     accepted batches and exit through upstream EOF (see batch rules).
 *   QC, CMD_SHUTDOWN: finish the current reading, MSG_WORKER_FINISHED, exit.
 *   Any worker, CMD_STOP (emergency): stop at once, forward nothing more,
 *     close descriptors and exit. A worker that does not stop within 2 s
 *     gets SIGTERM, then SIGKILL 2 s later.
 *   Viewer: EOF on snapshot_fd means "the run is over": exit. */
int ipc_send_command(int cmd_fd, CommandType cmd);
int ipc_recv_command(int cmd_fd, CommandType *cmd);
/* QC uses this fixed record for both commands. STOP has token zero.
 * After processing SHUTDOWN, copy the nonzero token into MSG_WORKER_FINISHED. */
int ipc_send_qc_command(int cmd_fd, CommandType type, uint64_t shutdown_token);
int ipc_recv_qc_command(int cmd_fd, QcCommand *command);


/* Batches between stages (one writer per pipe).
 * Send: nonblocking and atomic, like reports. IPC_NONE means retain the
 * batch and poll out_fd for POLLOUT alongside cmd_fd before retrying.
 * Handle commands before retrying even when both descriptors are ready.
 * STOP may discard pending work. Reception's SHUTDOWN must finish any
 * accepted batch, then send END_OF_INPUT and FINISHED in that order.
 *
 * Receive: poll in_fd and cmd_fd first. Handle commands first and check
 * pause_requested on each bounded poll wakeup, even while paused.
 * Only call ipc_recv_batch() after input POLLIN or POLLHUP. The sole
 * writer sends whole atomic batches, so this blocking read can finish.
 * IPC_EOF is clean between batches. Truncated records return IPC_ERROR.
 * Send FINISHED before closing output so downstream EOF preserves the
 * order of finish reports. */
int ipc_send_batch(int out_fd, const Batch *b);
int ipc_recv_batch(int in_fd, Batch *b);

/* Snapshots (best-effort). Send (Supervisor, nonblocking): IPC_NONE =
 * viewer is behind, this snapshot was skipped. Receive (viewer,
 * nonblocking): keeps only the newest complete snapshot in *latest. */
int ipc_send_snapshot(int snapshot_fd, const Snapshot *s);
int ipc_recv_snapshot(int snapshot_fd, Snapshot *latest);

/* Viewer -> Supervisor on close_pipe, one byte each:
 *   ipc_send_viewer_ready()   once, after GLUT/OpenGL initialized
 *   ipc_send_close_request()  when the user closes the window
 * Receive (Supervisor, nonblocking): IPC_OK with *msg = VIEWER_READY or
 * CLOSE_REQUEST; IPC_EOF means the viewer exited WITHOUT asking. */
int ipc_send_viewer_ready(int close_fd);
int ipc_send_close_request(int close_fd);
int ipc_recv_viewer_msg(int close_fd, char *msg);

#endif

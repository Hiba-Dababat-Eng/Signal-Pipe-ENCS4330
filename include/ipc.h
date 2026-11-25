#ifndef IPC_H
#define IPC_H

#include "common.h"
#include "protocol.h"

/*
 * The 15 unnamed pipes. [0] = read end, [1] = write end
 * A descriptor is -1 when it is not open in the current process.
 *
 *   stage_pipe[k]   (5)  stage k -> stage k+1 (k = RECEPTION ... MALAXATION): Batch
 *   report_pipe     (1)  all 7 workers -> Supervisor: Message
 *   cmd_pipe[w]     (6)  Supervisor -> production stage w: CommandType
 *   qc_sensor_pipe  (1)  all 6 stages -> Quality Control: SensorMessage
 *   snapshot_pipe   (1)  Supervisor -> OpenGL viewer: Snapshot
 *   close_pipe      (1)  OpenGL viewer -> Supervisor: 'R' ready / 'C' close
 */

extern int stage_pipe[NUM_STAGES - 1][2];  // Batches between production stages.
extern int report_pipe[2];                 // Workers and QC report to Supervisor.
extern int qc_sensor_pipe[2];              // Production stages send readings to QC.
extern int cmd_pipe[NUM_STAGES][2];        // Supervisor sends commands to stages.
extern int snapshot_pipe[2];               // Supervisor sends updates to viewer.
extern int close_pipe[2];                  // Viewer sends ready/close notifications.

// Create all pipes before forking the children.
int ipc_create_pipes(void);

// Each process closes the pipe ends it doesn't need.
void ipc_keep_worker_fds(int worker);
void ipc_keep_viewer_fds(void);
void ipc_keep_supervisor_fds(void);

// Close all remaining pipe descriptors.
int ipc_close_all(void);

// Results returned by the IPC functions.
#define IPC_OK       1     // A complete record was sent or received.
#define IPC_INVALID  2     // Received a record with invalid contents.
#define IPC_NONE     0     // No data available, or the pipe is full.
#define IPC_EOF     (-1)   // The other end of the pipe is closed.
#define IPC_ERROR   (-2)   // A system error or incomplete record.

#define CLOSE_REQUEST 'C'   // Viewer requests shutdown.
#define VIEWER_READY  'R'   // Viewer has finished initializing.

// Workers send reports to the Supervisor through a shared pipe.
// If the pipe is full, the sender keeps the report and retries.
int ipc_send_report(int report_fd, const Message *msg);
int ipc_recv_report(int report_fd, Message *msg);

// Production stages send sensor readings directly to QC.
// QC reads until all writers close and EOF is reached.
int ipc_send_sensor(int sensor_fd, const SensorMessage *sensor);
int ipc_recv_sensor(int sensor_fd, SensorMessage *sensor);

// Supervisor sends STOP or SHUTDOWN commands to production stages.
// IPC_NONE means the command wasn't sent and must be retried.
int ipc_send_command(int cmd_fd, CommandType command);
int ipc_recv_command(int cmd_fd, CommandType *command);

// Transfer batches between neighboring production stages.
// If the pipe is full, keep the batch and retry after polling.
int ipc_send_batch(int out_fd, const Batch *b);
int ipc_recv_batch(int in_fd, Batch *b);

// Supervisor sends snapshots to the viewer.
// Older snapshots may be skipped if the viewer is behind.
int ipc_send_snapshot(int snapshot_fd, const Snapshot *s);
int ipc_recv_snapshot(int snapshot_fd, Snapshot *latest);

// Viewer sends 'R' when ready and 'C' when the window closes.
int ipc_send_viewer_ready(int close_fd);
int ipc_send_close_request(int close_fd);
int ipc_recv_viewer_msg(int close_fd, char *msg);

#endif


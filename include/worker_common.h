
#ifndef OLIVE_WORKER_COMMON_H
#define OLIVE_WORKER_COMMON_H

// Shared helpers for the six production stages.
// Waiting helpers check commands and retry when pipes are full.
// CMD_STOP stops immediately; CMD_SHUTDOWN allows accepted work to finish.

#include "process_manager.h"
#include "protocol.h"

#define WORKER_OK    0      //Operation succeeded. Continue working.
#define WORKER_STOP  1      //Emergency STOP or Supervisor disconnected. Stop immediately.
#define WORKER_END   2      //Upstream pipe reached EOF. No more batches are coming.
#define WORKER_FAIL  (-1)   //transport or protocol error

//Creates a message with its source, type, and batch ID. Sets the unused fields to zero.
Message worker_message(ProcessType id, MessageType type, int batch_id);

//Read waiting commands without blocking: WORKER_OK, WORKER_STOP or WORKER_FAIL
int worker_check_commands(int cmd_fd);
// Returns 1 once CMD_SHUTDOWN has been received (Reception then admits nothing new).
int worker_shutdown_requested(void);

//Sends a report to the Supervisor.
int worker_send_report(int report_fd, int cmd_fd, const Message *message);

// Report batch start and send the initial sensor reading.
int worker_begin_batch(int report_fd, int cmd_fd, int sensor_fd, ProcessType id, const Batch *batch);

// Report completion, forward the batch if needed, and send the final sensor reading.
int worker_end_batch(int out_fd, int report_fd, int cmd_fd, int sensor_fd, ProcessType id, Batch *batch);

// Calculate a repeatable processing time within the configured range.
double worker_processing_time(const Config *cfg, ProcessType id, int batch_id);

// Wait for active processing time, excluding pauses.
// If shutdown_ends_wait is set, graceful shutdown can end the wait.
int worker_wait(double seconds, int cmd_fd, int shutdown_ends_wait);

// Wait for a valid batch from the previous stage, respecting pauses and commands.
int worker_receive_batch(int in_fd, int cmd_fd, ProcessType previous, Batch *batch);

// Report FINISHED before closing outputs, or MSG_ERROR on failure.
// Returns the worker's exit code.
int worker_finish(ProcessType id, int result, int count,
                  int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd);

#endif

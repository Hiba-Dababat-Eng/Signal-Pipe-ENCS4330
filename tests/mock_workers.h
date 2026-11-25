#ifndef MOCK_WORKERS_H
#define MOCK_WORKERS_H

/* TEST ONLY - see mock_workers.c */

#define MOCK_IDLE      0
#define MOCK_RETURN    1
#define MOCK_EOF       2
#define MOCK_LIFECYCLE 3
#define MOCK_PAUSE     4
#define MOCK_TRANSPORT 5        /* Component 4: reports, commands, snapshot, close */

/* Component 5: a minimal pipeline (MOCK_BATCHES batches, no processing) */
#define MOCK_PIPELINE        6  /* normal run to production complete        */
#define MOCK_PIPE_CLOSE      7  /* no batches; viewer closes at 3rd snapshot */
#define MOCK_PIPE_CRASH      8  /* Washing crashes on its first batch       */
#define MOCK_PIPE_HOLD       9  /* Reception injects nothing (for Ctrl+C)   */
#define MOCK_PIPE_NOVIEW    10  /* viewer fails before sending 'R'          */
#define MOCK_PIPE_VIEWCRASH 11  /* viewer crashes after its first snapshot  */
#define MOCK_PIPE_MISMATCH  12  /* Reception reports a wrong END_OF_INPUT   */
#define MOCK_PIPE_SLOW      13  /* 40 batches, 100 ms gaps/processing (drain) */
#define MOCK_PIPE_STUCK     14  /* Crushing ignores commands; wrong EOI -> SIGTERM */
#define MOCK_PIPE_STUBBORN  15  /* as STUCK and ignores SIGTERM -> SIGKILL       */
#define MOCK_PIPE_LATE_NONZERO 16
#define MOCK_PIPE_LATE_SIGNAL  17
#define MOCK_PIPE_NO_FINISH    18
#define MOCK_PIPE_PRE_READY    19
#define MOCK_PIPE_FLOOD        20
#define MOCK_PIPE_FORCED_FINAL 21
#define MOCK_PIPE_PAUSED_STOP  22
#define MOCK_PIPE_RAPID_CONTROL 23
#define MOCK_PIPE_CLOSED_QC     24
#define MOCK_PIPE_FLOOD_STOP    26

#define MOCK_WRONG_IDS 27
#define MOCK_CONFLICTING_EOI 28
#define MOCK_DUPLICATE_EOI 29
#define MOCK_WRONG_EOI_SOURCE 30

#define MOCK_QC_NO_FINISH 31
#define MOCK_QC_EARLY_EXIT 32
#define MOCK_QC_DUPLICATE_FINISH 33
#define MOCK_QC_LATE_CRASH 34
#define MOCK_QC_PREMATURE 35

#define MOCK_PIPE_HANG_ACTIVE   38  /* Washing hangs after STAGE_STARTED (stage timeout) */
#define MOCK_PIPE_HANG_IDLE     39  /* Washing takes a batch, hangs before STAGE_STARTED */
#define MOCK_PIPE_WORKER_ERROR  40  /* Crushing reports MSG_ERROR, then waits for STOP   */

#define MOCK_PIPE_BACKLOG       43  /* Reception exits behind a full pass of reports */
#define MOCK_BACKLOG_REPORTS    70
#define MOCK_PIPE_LATE_BAD_YIELD 44  /* invalid Pressing report after the final batch */

#define MOCK_QC_DELAYED_FINAL   46
#define MOCK_PIPE_HANG_FINISHED 47
#define MOCK_DRAIN_NO_EOI       48
#define MOCK_DRAIN_CRASH        49
#define MOCK_QC_LATE_CRITICAL   50
#define MOCK_PIPE_IPC_ERROR     51

#define MOCK_BATCHES   5
#define MOCK_SLOW_BATCHES 40
#define MOCK_SLOW_MS   100

#define MOCK_REPORTS   200      /* MOCK_TRANSPORT: numbered reports per worker */
#define MOCK_CMD_EXIT  50       /* MOCK_TRANSPORT: worker exits 50 + command    */
#define MOCK_VIEW_EXIT 60       /* MOCK_TRANSPORT: viewer exits 60 + injected   */

#define MOCK_EXIT_CODE   7      /* MOCK_RETURN exit code              */
#define MOCK_EXIT_BASE   10     /* MOCK_LIFECYCLE: worker w exits 10+w */
#define MOCK_VIEWER_EXIT 20     /* MOCK_LIFECYCLE: viewer exits 20     */

extern int mock_mode;

#endif

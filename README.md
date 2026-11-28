# Olive Press Simulation

ENCS4330 Project 1 is a Linux C simulation of an olive production line. Six concurrent stages process batches of olives while a Supervisor coordinates the run, Quality Control (QC) evaluates simulated sensor readings, and a separate viewer displays factory state. The project demonstrates process management with `fork()` and `waitpid()`, unnamed pipes, signals, and `poll()`. Crushing can also use OpenMP for its per-olive computation.

## Build and run
**((A full guide on how to run the program starting from the zipped folder to running all tests and modes is in file RUN GUIDE in the main branch
<ins>IMPORTANT: open with a web browser<ins>))**

Use Linux, GNU Make, and GCC. The default build uses OpenMP and compiles with `-g -Wall -Wextra -Werror`. On Debian-based systems, `build-essential` supplies the headless build tools. The graphical build also uses `libx11-dev` and `libgl-dev`. Graphical tests use `xvfb` and `xauth`. Application tests use `timeout`, `ps`, and `pgrep`.

```sh
make
./olive_press config/quick_test.txt
./olive_press_headless
```

Plain `make` builds both executables and the non-graphical test programs. `olive_press` uses the X11/GLX OpenGL viewer by default. When graphical initialization is unavailable, it can fall back to the headless viewer. Set `OLIVE_REQUIRE_OPENGL=1` when a run must initialize graphics.

```sh
make olive_press_headless
./olive_press_headless config/quick_test.txt

make OPENGL=0 olive_press
make OPENMP=0 olive_press_headless
```

Use `PARTICLE_MODEL=0` for a fixed pit fraction, `DEBUG=1` or `CRUSHING_DIAGNOSTICS=1` for Crushing diagnostics, and `WERROR=` to keep warnings enabled without treating them as errors.

## System architecture and IPC

The Supervisor loads the configuration, creates **15 unnamed pipes**, and forks **eight children** for a total of **nine processes**. The children are the six production stages, QC, and the viewer. They inherit the configuration and close unused pipe ends. If a fork fails, the Supervisor terminates and reaps the children already started.

| Pipe | Count | Direction and payload |
|---|---:|---|
| Batch | 5 | Each stage sends a `Batch` to the next stage |
| Report | 1 | The six stages and QC send `Message` records to the Supervisor |
| Command | 6 | The Supervisor sends `CommandType` values to individual stages |
| Sensor | 1 | All six stages send `SensorMessage` records directly to QC |
| Snapshot | 1 | The Supervisor sends `Snapshot` records to the viewer |
| Viewer control | 1 | The viewer sends `R` when ready and `C` when requesting shutdown |

Records defined in [include/protocol.h](include/protocol.h) fit within `PIPE_BUF` and are written atomically. QC alone reads the sensor pipe. The Supervisor and viewer close both sensor ends, so QC receives EOF after the six stage writers close. Workers retain pending records and check commands while waiting for pipe space. A closed sensor reader, a transport error, or two seconds without sensor delivery fails the stage.

The Supervisor waits up to five seconds for worker readiness and the viewer’s `R`, then releases Reception with `SIGUSR2`. Its event loop polls the report and viewer-control pipes, processes up to 64 reports per pass, applies monitoring and control decisions, and reaps children. After reaping, it checks for unread reports before deciding that a worker missed its `FINISHED` report. A missing exit status is a lifecycle error and prevents further signals to that PID.

## Production workflow

Each stage handles one batch at a time. Reception assigns successive batch IDs and reports each admission before sending the batch downstream. Stages report processing start and completion to the Supervisor and send a sensor sample directly to QC at both transitions.

| Stage | Work |
|---|---|
| Reception | Loads batches from a container. When it cannot supply another batch, Reception stops the conveyor and replaces the container in the configured Reception maximum processing time. |
| Cleaning | Removes 2% of incoming mass as debris. |
| Washing | Removes 1% of remaining mass as soil. Wash water is outside the dry-mass calculation. |
| Crushing | Computes a model pit fraction for roughly 250 olives per kg. The OpenMP path uses a four-thread reduction for at least 5,000 modeled olives when enabled. Paste mass stays constant. |
| Malaxation | Simulates timed mixing of the paste. |
| Pressing | Splits the remaining mass into 20% oil, 45% vegetable water, and the remainder as pomace. |

The Supervisor counts each admitted batch and valid Pressing completion once. Duplicate Pressing completions leave totals unchanged. Conflicting admissions or end-of-input counts, unmatched completions, and invalid yields fail the run.

## Monitoring and shutdown

- **Sensors.** QC classifies temperature and pressure against the configured warning and critical thresholds. QC is the report sender and puts the one-based stage number in `Message.count` alongside the batch ID and classification. The Supervisor tracks consecutive critical readings per stage. A normal or warning reading resets that stage’s streak.
- **Timeouts and conveyor.** A monotonic timer measures each stage’s active time from its start report to its completion report. Time spent paused or waiting to hand off a completed batch is excluded. Reception’s conveyor stop pauses Cleaning with `SIGUSR1`. Restart or end of input resumes it with `SIGUSR2`. A stalled container replacement uses Reception’s configured timeout. Outside intentional pauses, the pipeline watchdog detects outstanding batches with no valid production progress within the largest configured stage timeout.
- **Graceful stop.** Once production starts, the first Ctrl+C or viewer close request tells Reception to stop admitting batches with `CMD_SHUTDOWN`. Accepted batches drain through EOF. The watchdogs remain active and catch a missing end-of-input acknowledgment even if all admitted batches have completed. A second observed shutdown request forces a stop.
- **Normal completion.** Reception reports `END_OF_INPUT` with its admission count. Each stage reports `FINISHED` before closing its output and sensor writer. QC drains the sensor pipe through EOF, reports `FINISHED`, and exits. The Supervisor processes reports through EOF, including late critical readings. A successful run requires matching batch counts, a valid `FINISHED` from each worker, and worker exit statuses of zero. During finalization, new valid QC readings, finish reports, and worker exits refresh the inactivity window.
- **Emergency or forced stop.** The Supervisor sends `CMD_STOP` to stages and `SIGTERM` to QC. It escalates to `SIGTERM` for remaining children after two seconds and to `SIGKILL` after another two seconds if needed, then reaps them with `waitpid()`.

The viewer receives machine state and liveness, batch counts, sensor readings, and production totals. `SENSOR_NO_READING` marks a stage whose first reading has yet to arrive. Snapshots are best-effort and published roughly every 100 ms. Before closing the stream, the Supervisor attempts a final snapshot with `SYSTEM_FINISHED`, `SYSTEM_EMERGENCY`, or `SYSTEM_SHUTTING_DOWN`, as appropriate. EOF ends the viewer’s snapshot loop. If the viewer exits after readiness without a close request, production continues.

## Configuration

Run from the project root. The default file is [config/machine.txt](config/machine.txt), which processes 10 batches. Pass an alternate file as the first argument, such as [config/quick_test.txt](config/quick_test.txt) for three batches. Files use `key = value` syntax and `#` comments. All keys are required. Stage lists contain six values in pipeline order.

| Settings | Meaning |
|---|---|
| `total_batches`, `batch_size` | Up to 1,000,000 batches and 40,000 kg per batch |
| `container_capacity` | Kilograms per container, at least one batch |
| `stage_time_min`, `stage_time_max` | Per-stage processing range in seconds |
| `stage_timeout` | Whole seconds per stage, greater than its configured maximum processing time |
| `temp_warn`, `temp_crit`, `pressure_warn`, `pressure_crit` | Warning and critical thresholds in °C and bar |
| `critical_limit` | Consecutive critical readings from one stage required for an emergency stop |
| `use_openmp` | `1` enables parallel Crushing in an OpenMP build. `0` uses serial computation. |

## Testing

```sh
make test
make OPENGL=0 test
make stress RUNS=3
./crushing_benchmark
make clean
```

`make test` runs unit and integration tests for processes, IPC, configuration, monitoring, production stages, and QC, followed by full application scenarios. With OpenGL enabled and `xvfb-run` available, it also runs graphical tests. The stress target repeats timing-sensitive drain, conveyor, and final-sensor scenarios. The Crushing benchmark compares serial and parallel results and reports timing. `make clean` removes executables and the `logs/` directory.

## Logging and output

The Supervisor opens `logs/events.log` after forking. It logs events in the form `[time] [source] [event] [details]`. The terminal summary reports admitted and completed batches and the kilograms of oil, vegetable water, and pomace produced. Exit status `0` means clean completion, `1` means a failed or forced run, and `2` means invalid configuration.

## Project layout

| Path | Purpose |
|---|---|
| `src/`, `include/` | Supervisor, process management, IPC, configuration, logging, and shared interfaces |
| `src/control/`, `src/monitoring/` | Production accounting, decisions, sensors, and timeouts |
| `src/stages/`, `src/quality_control.c` | Production workers and QC |
| `src/visualization/` | X11/GLX and headless viewers |
| `config/`, `tests/` | Example configurations, tests, and fixtures |

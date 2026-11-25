# ENCS4330 Olive Press Simulation

CC      = gcc
WERROR ?= -Werror
CFLAGS  = -g -Wall -Wextra $(WERROR) -Iinclude
DEBUG  ?= 0
ifeq ($(DEBUG),1)
CFLAGS += -DDEBUG=1
endif

OPENMP               ?= 1
PARTICLE_MODEL       ?= 1
CRUSHING_DIAGNOSTICS ?= 0
OPENGL               ?= 1
RUNS                 ?= 50
OMP_FLAGS      = $(if $(filter 1,$(OPENMP)),-fopenmp,)
CRUSHING_FLAGS = -DCRUSHING_ENABLE_PARTICLE_MODEL=$(PARTICLE_MODEL) \
                 -DCRUSHING_ENABLE_DIAGNOSTICS=$(CRUSHING_DIAGNOSTICS)
APP_FLAGS      = $(OMP_FLAGS) $(CRUSHING_FLAGS)

# Sources
PROCESS_SRC    = src/process_manager.c src/ipc.c
SUPERVISOR_SRC = src/supervisor.c src/logger.c src/config.c
CONTROL_SRC    = src/control/action_handler.c src/control/production_status.c \
                 src/control/system_state.c src/monitoring/sensor_monitor.c \
                 src/monitoring/timeout_monitor.c
STAGE_SRC      = src/stages/worker_common.c src/stages/reception_cleaning.c \
                 src/stages/washing.c src/stages/crushing.c \
                 src/stages/malaxation_pressing.c
QC_SRC         = src/quality_control.c
APP_SRC        = src/main.c $(PROCESS_SRC) $(SUPERVISOR_SRC) $(CONTROL_SRC) $(STAGE_SRC) $(QC_SRC)

GL_VIEWER       = src/visualization/viewer_opengl.c
HEADLESS_VIEWER = src/visualization/viewer_headless.c
GL_VIEWER_FLAGS = -DOLIVE_OPENGL_VIEWER
GL_VIEWER_LIBS  = -l:libGL.so.1 -lX11

VIEWER_SRC = $(HEADLESS_VIEWER)
ifeq ($(OPENGL),1)
VIEWER_SRC   += $(GL_VIEWER)
VIEWER_FLAGS  = $(GL_VIEWER_FLAGS)
VIEWER_LIBS   = $(GL_VIEWER_LIBS)
endif

HDR          = $(wildcard include/*.h)
MOCK_HEADERS = $(HDR) tests/mock_workers.h
MOCK_SRC     = tests/mock_workers.c

.PHONY: all test stress clean FORCE

UNIT_TESTS = test_pm test_ipc test_integration test_config test_supervisor \
             test_member2 test_stages test_quality_control crushing_benchmark

FAULT_TESTS = olive_press_fault_washing olive_press_fault_last_pressing

all: olive_press olive_press_headless $(UNIT_TESTS)

# Rebuild targets that depend on compile-time options.
FORCE:

# Applications
olive_press: $(APP_SRC) $(VIEWER_SRC) $(HDR) FORCE
	$(CC) $(CFLAGS) $(APP_FLAGS) $(VIEWER_FLAGS) -o $@ $(filter %.c,$^) -lm $(VIEWER_LIBS)

# Inject sensor faults only in these test builds.
olive_press_fault_washing: FAULT_FLAGS = -DSENSOR_FAULT_STAGE=WASHING -DSENSOR_FAULT_BATCH=0
olive_press_fault_last_pressing: FAULT_FLAGS = -DSENSOR_FAULT_STAGE=PRESSING -DSENSOR_FAULT_BATCH=3

olive_press_headless $(FAULT_TESTS): $(APP_SRC) $(HEADLESS_VIEWER) $(HDR) FORCE
	$(CC) $(CFLAGS) $(APP_FLAGS) $(FAULT_FLAGS) -o $@ $(filter %.c,$^) -lm

# Test executables
test_pm: $(PROCESS_SRC) $(MOCK_SRC) tests/test_process_manager.c $(MOCK_HEADERS)
	$(CC) $(CFLAGS) -Itests -Wl,--wrap=fork -o $@ $(filter %.c,$^)

test_ipc: $(PROCESS_SRC) $(MOCK_SRC) tests/test_ipc.c $(MOCK_HEADERS)
	$(CC) $(CFLAGS) -Itests -o $@ $(filter %.c,$^)

test_integration: $(PROCESS_SRC) $(CONTROL_SRC) $(MOCK_SRC) tests/test_integration.c $(MOCK_HEADERS)
	$(CC) $(CFLAGS) -Itests -o $@ $(filter %.c,$^)

test_supervisor: $(PROCESS_SRC) $(CONTROL_SRC) $(SUPERVISOR_SRC) $(MOCK_SRC) tests/test_supervisor.c $(MOCK_HEADERS)
	$(CC) $(CFLAGS) -Itests -Wl,--wrap=kill,--wrap=clock_gettime,--wrap=log_event -o $@ $(filter %.c,$^)

test_config: src/config.c tests/test_config.c $(HDR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

test_member2: tests/test_member2.c $(CONTROL_SRC) $(HDR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) -lm

test_stages: tests/test_stages.c $(STAGE_SRC) src/ipc.c $(HDR) FORCE
	$(CC) $(CFLAGS) $(APP_FLAGS) -o $@ $(filter %.c,$^) -lm

test_quality_control: tests/test_quality_control.c $(QC_SRC) src/config.c src/ipc.c $(HDR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) -lm

crushing_benchmark: src/stages/crushing.c src/stages/worker_common.c src/ipc.c tests/test_crushing_compute.c $(HDR) FORCE
	$(CC) $(CFLAGS) $(APP_FLAGS) -o $@ $(filter %.c,$^) -lm

test_viewer_opengl: tests/test_viewer_opengl.c $(GL_VIEWER) $(HEADLESS_VIEWER) src/ipc.c $(HDR)
	$(CC) $(CFLAGS) $(GL_VIEWER_FLAGS) -o $@ $(filter %.c,$^) $(GL_VIEWER_LIBS)

# Test runs and cleanup
test: $(UNIT_TESTS) olive_press_headless $(FAULT_TESTS)
	./test_pm return && ./test_pm eof && ./test_pm lifecycle && ./test_pm pause
	./test_pm fork_failure
	./test_ipc
	./test_integration
	./test_config
	./test_member2
	./test_stages
	./test_quality_control
	./crushing_benchmark
	./test_supervisor
	sh tests/app_tests.sh
	@if [ "$(OPENGL)" = 1 ] && command -v xvfb-run >/dev/null 2>&1; then \
		$(MAKE) --no-print-directory olive_press test_viewer_opengl && \
		xvfb-run -a env OLIVE_REQUIRE_OPENGL=1 ./test_viewer_opengl && \
		xvfb-run -a env OLIVE_REQUIRE_OPENGL=1 sh tests/app_tests.sh opengl; \
	else echo 'SKIP: OpenGL run (OPENGL=0 or xvfb-run not installed)'; fi
	@echo 'PASS: all automated tests'

stress: olive_press_headless olive_press_fault_last_pressing
	sh tests/app_tests.sh stress $(RUNS)

clean:
	rm -f olive_press olive_press_headless $(FAULT_TESTS) $(UNIT_TESTS) test_viewer_opengl
	rm -rf logs

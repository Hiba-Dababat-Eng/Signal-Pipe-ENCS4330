CC      = gcc
CFLAGS  = -g -Wall -Wextra -Iinclude -Itests

# Member 1: process management + IPC
M1_SRC = src/process_manager.c src/ipc.c
CONFIG_SRC = src/config.c

# Member 1: event loop, logger (Component 5)
LOOP_SRC = src/supervisor.c src/logger.c $(CONFIG_SRC)

# Member 2: monitoring + control logic
M2_SRC = src/control/action_handler.c src/control/production_status.c \
         src/control/system_state.c src/monitoring/sensor_monitor.c \
         src/monitoring/timeout_monitor.c

HDR = $(wildcard include/*.h) tests/mock_workers.h

TESTS = test_pm test_ipc test_integration test_config test_supervisor \
        test_person2 test_person2_emergency test_person2_final

all: $(TESTS) main.o

# Member 1 tests (mock workers instead of the real stages/OpenGL)
test_pm: $(M1_SRC) tests/mock_workers.c tests/test_process_manager.c $(HDR)
	$(CC) $(CFLAGS) -o $@ $(M1_SRC) tests/mock_workers.c tests/test_process_manager.c

test_ipc: $(M1_SRC) tests/mock_workers.c tests/test_ipc.c $(HDR)
	$(CC) $(CFLAGS) -o $@ $(M1_SRC) tests/mock_workers.c tests/test_ipc.c

# Member 1 + Member 2 linked together
test_integration: $(M1_SRC) $(M2_SRC) tests/mock_workers.c tests/test_integration.c $(HDR)
	$(CC) $(CFLAGS) -o $@ $(M1_SRC) $(M2_SRC) tests/mock_workers.c tests/test_integration.c

# Configuration loader (Member 1)
test_config: $(CONFIG_SRC) tests/test_config.c $(HDR)
	$(CC) $(CFLAGS) -o $@ $(CONFIG_SRC) tests/test_config.c

# Event loop scenarios (Member 1 + Member 2 + pipeline mocks)
test_supervisor: $(M1_SRC) $(M2_SRC) $(LOOP_SRC) tests/mock_workers.c tests/test_supervisor.c $(HDR)
	$(CC) $(CFLAGS) -o $@ $(M1_SRC) $(M2_SRC) $(LOOP_SRC) tests/mock_workers.c tests/test_supervisor.c

# main.c compiles now; olive_press links once the real stages
# (stages/*.c) and viewer (visualization/*.c) exist
main.o: src/main.c $(HDR)
	$(CC) $(CFLAGS) -c -o $@ src/main.c

# Member 2 tests (unchanged)
test_person2 test_person2_emergency test_person2_final: %: tests/%.c $(M2_SRC) $(HDR)
	$(CC) $(CFLAGS) -o $@ tests/$@.c $(M2_SRC)

clean:
	rm -f $(TESTS) main.o

.PHONY: all clean

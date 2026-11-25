#!/bin/sh
# Application tests: the real olive_press (six stages, QC, Supervisor) with
# the headless viewer, checked through its exit status and logs/events.log.
#
#   sh tests/app_tests.sh            functional scenarios (make test)
#   sh tests/app_tests.sh opengl     one run of ./olive_press with OpenGL
#   sh tests/app_tests.sh stress N   N repetitions of the timing-sensitive runs
#
# Expects ./olive_press_headless, ./olive_press_fault_washing and
# ./olive_press_fault_last_pressing (built by `make test`).
set -u
LOG=logs/events.log
APP=./olive_press_headless
mkdir -p logs

fail() { echo "FAIL: $*" >&2; [ -f "$LOG" ] && cp "$LOG" logs/failed_events.log; exit 1; }
has() { grep -q -- "$1" "$LOG"; }
count() { grep -c -- "$1" "$LOG"; }
line_of() { grep -n -- "$1" "$LOG" | head -1 | cut -d: -f1; }

# The run ended with every child reaped and no process of ours left
no_leftovers() {
    [ "$(count '\] \[EXITED\]')" -eq 8 ] || fail "$1: not all 8 children reaped"
    pgrep olive_press >/dev/null 2>&1 && fail "$1: processes left behind"
    return 0
}

# Write a test configuration: base file, then key=value replacements
make_config() {
    out=$1; shift
    cp config/quick_test.txt "$out"
    for kv in "$@"; do
        key=$(echo "${kv%%=*}" | tr -d ' ')
        sed -i "s/^$key[ =].*/$kv/" "$out"
        grep -q "^$key" "$out" || echo "$kv" >> "$out"
    done
}
make_config logs/test_critical1.txt "critical_limit = 1"
# Only Pressing reaches this pressure, on both its start and end readings.
make_config logs/test_critical_pressure.txt "pressure_warn = 3.10" "pressure_crit = 3.15"
make_config logs/test_long_swap.txt "container_capacity = 100.0" \
    "stage_time_min = 0.10 0.05 0.05 0.05 0.05 0.05" "stage_time_max = 0.10 0.10 0.10 0.10 0.10 0.10" \
    "stage_timeout  = 4 4 4 4 4 4" "total_batches = 4"
sed -i 's/^stage_time_max .*/stage_time_max = 2.0 0.10 0.10 0.10 0.10 0.10/' logs/test_long_swap.txt
make_config logs/test_rapid.txt "total_batches = 20" "container_capacity = 100.0" \
    "stage_time_min = 0.01 0.01 0.01 0.01 0.01 0.01" "stage_time_max = 0.02 0.02 0.02 0.02 0.02 0.02"

# Run the program in the background; send SIGINT when the log shows $2
# (or after $2 seconds if it is a number); optional second SIGINT
run_with_sigint() {
    cfg=$1; when=$2; second=${3:-}
    rm -f "$LOG"
    $APP "$cfg" >/dev/null 2>&1 &
    pid=$!
    case "$when" in
        [0-9]*) sleep "$when" ;;
        *) n=0; until [ -f "$LOG" ] && grep -q -- "$when" "$LOG"; do
               n=$((n + 1)); [ $n -gt 200 ] && break; sleep 0.05; done ;;
    esac
    kill -INT $pid 2>/dev/null
    if [ -n "$second" ]; then sleep "$second"; kill -INT $pid 2>/dev/null; fi
    wait $pid
}

# Signal one child (fork order: 0 Reception ... 6 QC), optionally resume it.
run_and_signal_child() {
    cfg=$1; index=$2; at=$3; sig=$4; hold=${5:-}
    rm -f "$LOG"
    $APP "$cfg" >/dev/null 2>&1 &
    pid=$!
    sleep "$at"
    child=$(ps -o pid= --ppid $pid | sort -n | sed -n "$((index + 1))p")
    [ -n "$child" ] && kill -"$sig" "$child" || fail "could not signal child $index"
    if [ -n "$hold" ]; then
        sleep "$hold"
        kill -CONT "$child" || fail "could not resume child $index"
    fi
    wait $pid
}

assert_sensor_drain() {
    expected=$1
    qc_finished=$(line_of '\[QUALITY_CONTROL\] \[WORKER_FINISHED\]')
    [ -n "$qc_finished" ] || fail "QC did not report FINISHED"
    for stage in RECEPTION CLEANING WASHING CRUSHING MALAXATION PRESSING; do
        [ "$(count "\[QUALITY_CONTROL\] \[SENSOR_UPDATE\] \[section=$stage ")" -eq "$((2 * expected))" ] ||
            fail "$stage: QC did not evaluate two readings per batch"
        has "\[$stage\] \[SENSOR_UPDATE\]" && fail "$stage: raw reading on report pipe"
        stage_finished=$(line_of "\[$stage\] \[WORKER_FINISHED\]")
        [ -n "$stage_finished" ] && [ "$qc_finished" -gt "$stage_finished" ] ||
            fail "QC finished before $stage"
    done
    last_reading=$(grep -n '\[QUALITY_CONTROL\] \[SENSOR_UPDATE\]' "$LOG" | tail -1 | cut -d: -f1)
    [ "$qc_finished" -gt "$last_reading" ] ||
        fail "QC finished before its final reading"
}

normal_run() {
    cfg=$1; batches=$2
    rm -f "$LOG"
    timeout 90s $APP "$cfg" >logs/stdout.txt 2>&1
    status=$?
    [ $status -eq 0 ] || fail "normal run ($cfg) exited $status"
    has "\[SHUTDOWN_COMPLETE\].*pre_close_status=0" || fail "normal run: no clean shutdown"
    has "\[PRESSING\] \[STAGE_COMPLETED\] \[batch=$batches .*oil=" || fail "normal run: last batch/oil missing"
    has "\[QUALITY_CONTROL\] \[WORKER_FINISHED\]" || fail "normal run: no QC FINISHED"
    has "level=WARNING\|level=CRITICAL" && fail "normal run: default readings are not NORMAL"
    assert_sensor_drain "$batches"
    # container: stop -> Cleaning paused -> start -> Cleaning resumed
    stop=$(line_of '\[RECEPTION\] \[CONVEYOR_STOPPED\]')
    pause=$(line_of '\[PAUSE_STAGE\] \[target=CLEANING\]')
    start=$(grep -n '\[RECEPTION\] \[CONVEYOR_STARTED\]' "$LOG" | sed -n 2p | cut -d: -f1)
    resume=$(line_of '\[RESUME_STAGE\] \[target=CLEANING\]')
    [ -n "$stop" ] && [ -n "$pause" ] && [ -n "$start" ] && [ -n "$resume" ] &&
        [ "$stop" -lt "$pause" ] && [ "$pause" -lt "$start" ] && [ "$start" -lt "$resume" ] ||
        fail "normal run: container replacement did not pause/resume Cleaning"
    # production summary: every batch counted once, totals = sum of the
    # per-batch Pressing outputs, and printed for the user
    has "\[PRODUCTION_SUMMARY\] \[completed=$batches admitted=$batches " ||
        fail "normal run: summary batch count"
    sums=$(grep '\[PRESSING\] \[STAGE_COMPLETED\]' "$LOG" | awk '{
        for (i = 1; i <= NF; i++) { split($i, kv, "=");
            if (kv[1] == "oil") o += kv[2]; if (kv[1] == "water") w += kv[2];
            if (kv[1] == "pomace") p += kv[2] }
    } END { printf "%.2f %.2f %.2f", o, w, p }')
    summary=$(grep '\[PRODUCTION_SUMMARY\]' "$LOG" |
        sed 's/.*oil=\([0-9.]*\) water=\([0-9.]*\) pomace=\([0-9.]*\).*/\1 \2 \3/')
    awk -v a="$sums" -v b="$summary" 'BEGIN { split(a, x); split(b, y);
        for (i = 1; i <= 3; i++) if (x[i] - y[i] > 0.05 || y[i] - x[i] > 0.05) exit 1 }' ||
        fail "normal run: summary ($summary) != per-batch sum ($sums)"
    grep -q "^Total olive oil: " logs/stdout.txt && grep -q "^Batches completed: $batches " logs/stdout.txt ||
        fail "normal run: production summary not printed"
    no_leftovers "normal run"
}

functional() {
    normal_run config/quick_test.txt 3
    echo "PASS: normal run (quick_test.txt): QC saw every reading, container pause/resume, production totals"
    normal_run config/machine.txt 10
    echo "PASS: normal run (machine.txt, 10 batches)"

    run_with_sigint config/quick_test.txt '\[RECEPTION\] \[BATCH_RECEIVED\] \[batch=1\]'
    [ $? -eq 0 ] || fail "Ctrl+C drain exited nonzero"
    has "\[DRAIN_STARTED\] \[Ctrl+C\]" || fail "Ctrl+C: no drain"
    n=$(grep '\[END_OF_INPUT\]' "$LOG" | sed 's/.*count=\([0-9]*\).*/\1/')
    [ "$(count '\[PRESSING\] \[STAGE_COMPLETED\]')" -eq "$n" ] || fail "Ctrl+C: admitted batches lost"
    assert_sensor_drain "$n"
    has "\[QUALITY_CONTROL\] \[EXITED\] \[exit=0\]" || fail "Ctrl+C: QC did not drain to EOF"
    no_leftovers "Ctrl+C"
    echo "PASS: Ctrl+C drains the $n admitted batch(es) and exits 0"

    run_with_sigint logs/test_long_swap.txt '\[PAUSE_STAGE\] \[target=CLEANING\]'
    [ $? -eq 0 ] || fail "Ctrl+C during container replacement exited nonzero"
    has "\[END_OF_INPUT\] \[count=1\]" || fail "Ctrl+C during replacement: wrong END_OF_INPUT"
    [ "$(line_of '\[RESUME_STAGE\] \[target=CLEANING\]')" -gt "$(line_of '\[PAUSE_STAGE\]')" ] ||
        fail "Ctrl+C during replacement: Cleaning not resumed"
    no_leftovers "Ctrl+C while paused"
    echo "PASS: Ctrl+C while Cleaning is paused (container replacement) drains and exits 0"

    run_with_sigint config/machine.txt 1 0.3
    [ $? -eq 1 ] || fail "second Ctrl+C did not force a stop"
    has "\[FORCED_STOP\]" || fail "second Ctrl+C: no FORCED_STOP"
    no_leftovers "forced stop"
    echo "PASS: a second Ctrl+C forces a stop (exit 1)"

    rm -f "$LOG"
    timeout 60s ./olive_press_fault_washing config/quick_test.txt >/dev/null 2>&1
    [ $? -eq 0 ] || fail "interrupted Washing streak caused an emergency"
    washing_critical='\[QUALITY_CONTROL\] \[SENSOR_UPDATE\].*section=WASHING.*level=CRITICAL'
    [ "$(count "$washing_critical")" = 3 ] || fail "expected three spaced critical Washing readings"
    assert_sensor_drain 3
    no_leftovers "Washing fault"
    echo "PASS: three nonconsecutive critical Washing readings allow normal completion"

    rm -f "$LOG"
    timeout 60s $APP logs/test_critical_pressure.txt >/dev/null 2>&1
    [ $? -eq 1 ] || fail "Pressing critical streak did not cause an emergency"
    before_stop=$(awk '
        /\[SUPERVISOR\] \[EMERGENCY_STOP\]/ { print critical + 0; exit }
        /\[QUALITY_CONTROL\] \[SENSOR_UPDATE\].*section=PRESSING.*level=CRITICAL/ { critical++ }
    ' "$LOG")
    [ "$before_stop" = 3 ] || fail "emergency did not follow the third critical Pressing reading"
    no_leftovers "Pressing critical streak"
    echo "PASS: three consecutive critical Pressing readings cause an emergency"

    last_pressing_critical
    echo "PASS: a critical LAST Pressing reading is evaluated before success is declared (exit 1)"

    run_and_signal_child config/machine.txt 2 2 KILL
    [ $? -eq 1 ] || fail "killed Washing did not end in an emergency"
    # The first evidence may be Washing's exit or Crushing's early FINISHED
    # (it saw EOF); either way it is an emergency
    has "\[WASHING\] \[EXITED\] \[signal=9\]" && has "\[EMERGENCY_STOP\]" ||
        fail "killed Washing: no emergency"
    no_leftovers "worker crash"
    echo "PASS: a crashed worker causes an emergency; every child is reaped"

    run_and_signal_child config/quick_test.txt 6 0.3 STOP 0.4
    [ $? -eq 0 ] || fail "delayed QC: run exited nonzero"
    assert_sensor_drain 3
    no_leftovers "delayed QC"
    echo "PASS: delayed QC drains every sample and exits 0"

    run_and_signal_child config/machine.txt 6 2 KILL
    [ $? -eq 1 ] || fail "killed QC did not end in an emergency"
    has "\[QUALITY_CONTROL\] \[EXITED\] \[signal=9\]" && has "\[EMERGENCY_STOP\]" ||
        fail "killed QC: no emergency"
    no_leftovers "QC crash"
    echo "PASS: a crashed QC causes an emergency"

    run_and_signal_child config/quick_test.txt 2 0.5 STOP
    [ $? -eq 1 ] || fail "hung Washing did not end in an emergency"
    has "\[EMERGENCY_STOP\]" && has "\[WASHING\] \[SIGKILL\]" || fail "hung Washing: not escalated to SIGKILL"
    no_leftovers "hung worker"
    echo "PASS: a hung worker (SIGSTOP) times out and is killed; nothing is left behind"

    $APP logs/no_such_config.txt >/dev/null 2>&1
    [ $? -eq 2 ] || fail "missing configuration did not exit 2"
    echo "PASS: invalid configuration exits 2 before starting anything"
}

last_pressing_critical() {
    rm -f "$LOG"
    timeout 60s ./olive_press_fault_last_pressing logs/test_critical1.txt >/dev/null 2>&1
    status=$?
    [ $status -eq 1 ] || fail "last Pressing reading critical: exited $status (expected 1)"
    has "\[QUALITY_CONTROL\] \[SENSOR_UPDATE\] \[section=PRESSING temp=100.0.*level=CRITICAL" ||
        fail "last Pressing reading not evaluated by QC"
    last_critical=$(line_of 'section=PRESSING temp=100.0.*level=CRITICAL batch=3')
    [ "$(line_of '\[EMERGENCY_STOP\]')" -gt "$last_critical" ] ||
        fail "last Pressing reading: no emergency after the final critical result"
    has "\[SHUTDOWN_COMPLETE\].*pre_close_status=1" || fail "last Pressing reading: success declared"
    no_leftovers "last Pressing reading"
}

stress() {
    runs=$1; i=1
    while [ $i -le "$runs" ]; do
        delay=$(awk -v s="$i" 'BEGIN { srand(s); printf "%.2f", 0.2 + rand() * 1.5 }')
        run_with_sigint config/quick_test.txt "$delay"
        [ $? -eq 0 ] || fail "stress $i: Ctrl+C at ${delay}s exited nonzero"
        no_leftovers "stress Ctrl+C $i"

        delay=$(awk -v s="$i" 'BEGIN { srand(s * 7); printf "%.2f", 0.3 + rand() * 2.5 }')
        run_with_sigint logs/test_long_swap.txt "$delay"
        [ $? -eq 0 ] || fail "stress $i: Ctrl+C at ${delay}s (long replacement) exited nonzero"
        no_leftovers "stress Ctrl+C while paused $i"

        rm -f "$LOG"
        timeout 60s $APP logs/test_rapid.txt >/dev/null 2>&1 || fail "stress $i: rapid conveyor run failed"
        [ "$(count '\[PAUSE_STAGE\] \[target=CLEANING\]')" -eq 19 ] || fail "stress $i: rapid conveyor pauses"
        no_leftovers "stress rapid conveyor $i"

        last_pressing_critical
        echo "PASS: stress iteration $i/$runs"
        i=$((i + 1))
    done
    echo "PASS: $runs stress iterations (Ctrl+C drain, Ctrl+C while paused, rapid conveyor, late critical reading)"
}

case "${1:-}" in
    stress) stress "${2:-50}" ;;
    opengl)
        rm -f "$LOG"
        timeout 60s ./olive_press config/quick_test.txt >/dev/null || fail "OpenGL run failed"
        has "\[SHUTDOWN_COMPLETE\].*pre_close_status=0" || fail "OpenGL run: no clean shutdown"
        echo "PASS: complete application with the OpenGL viewer" ;;
    *) functional ;;
esac

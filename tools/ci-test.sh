#!/bin/sh
# Boot NSK in QEMU and wait for the self tests' summary line.
#   tools/ci-test.sh [board] [seconds]     (default: virt, 900)
# Runs with the deterministic clock (ICOUNT=1), so the timing tests do not
# depend on how busy the machine is. Exits 0 only on "all passed". The
# boot log is left in build/<board>-test.log. Extra settings (SMP, EL2,
# QEMU) are passed on to run.sh.
BOARD=${1:-virt}
LIMIT=${2:-900}
LOG=build/$BOARD-test.log

mkdir -p build
make -s BOARD=$BOARD >/dev/null || exit 1
ICOUNT=1 NET_PORT=0 ./run.sh $BOARD </dev/null >"$LOG" 2>&1 &
PID=$!

result=2
i=0
while [ $i -lt "$LIMIT" ]; do
  if grep -aq "init: .* tests, all passed" "$LOG"; then result=0; break; fi
  if grep -aq "init: .* tests, SELF TEST FAILED" "$LOG"; then result=1; break; fi
  kill -0 $PID 2>/dev/null || break               # QEMU ended early
  sleep 1
  i=$((i + 1))
done
kill $PID 2>/dev/null
wait $PID 2>/dev/null

grep -a "^nsk \|^board\|^cpu\|^gic\|CPUs online\|\[FAIL\]\|init: .* tests" "$LOG"
case $result in
  0) echo "$BOARD: all self tests passed" ;;
  1) echo "$BOARD: self tests FAILED (log: $LOG)" ;;
  *) echo "$BOARD: no test summary within ${LIMIT}s (log: $LOG)"; tail -20 "$LOG" ;;
esac
exit $result

#!/bin/sh
# Build and run the mini-os kernel test suite on QEMU (Cortex-M7).
# Usage:
#   ./run.sh             run all phases
#   ./run.sh 00 04       run selected phases only
#   ./run.sh --list      list available phases
set -e
cd "$(dirname "$0")"

if [ "$1" = "--list" ]; then
    cat <<'MSG'
00  port, cache, spinlock & memory
01  thread lifecycle & scheduler
02  time wheel, EDF & SCHED_DEADLINE
03  counting & binary semaphore
04  mutex & priority inheritance
05  message queue
06  event bitmap
07  timer & concurrency stress
08  permission whitelist, topic pub-sub & zero-copy mbox
09  hardware MPU sandbox, SVC gate & MemManage isolation
10  SMP IPI mailbox & per-core lock-free workqueue
MSG
    exit 0
fi

SEL=""
for a in "$@"; do
    case "$a" in
        [0-9]|0[0-9]|1[0-9]) SEL="${SEL:+$SEL,}$(printf '%02d' "$((10#$a))")" ;;
        *) echo "unknown phase: $a (use --list)"; exit 2 ;;
    esac
done

if ! cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DTEST_PHASES="$SEL" >/tmp/tst_cfg.log 2>&1; then
    echo "configure failed:"; tail -20 /tmp/tst_cfg.log; exit 1
fi
if ! cmake --build build -j >/tmp/tst_build.log 2>&1; then
    echo "build failed:"; tail -30 /tmp/tst_build.log; exit 1
fi

LOG=$(mktemp)
: > "$LOG"
qemu-system-arm -M mps2-an500 -cpu cortex-m7 -display none \
    -semihosting-config enable=on,target=native \
    -serial "file:$LOG" -kernel build/mini_os_qemu >/dev/null 2>&1 &
QPID=$!
tail -f --pid=$QPID "$LOG" 2>/dev/null | tr -d '\r'
wait $QPID || true

if grep -q 'RESULT: .* 0 fail' "$LOG"; then
    rm -f "$LOG"; exit 0
fi
rm -f "$LOG"
echo "FAILED"; exit 1

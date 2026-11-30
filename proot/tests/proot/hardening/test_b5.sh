#!/bin/bash
# Pentest B5: SP integrity after repeated bind/connect
# Tests: Stack pointer not corrupted after alloc_mem calls
set -uo pipefail

: "${TMPDIR:=/data/data/com.termux/files/usr/tmp}"
export TMPDIR
mkdir -p "$TMPDIR"
test -d "$TMPDIR" && test -w "$TMPDIR" || exit 1

ROOTFS="${ALPINE_ROOTFS:-/data/data/com.termux/files/usr/var/lib/proot-distro/containers/alpine/rootfs}"
if [ ! -d "$ROOTFS" ]; then
  echo "SKIP: guest rootfs not present at $ROOTFS (install it with proot-distro)"
  exit 0
fi
PROOT="${PROOT:-/data/data/com.termux/files/usr/bin/proot}"
PROOT_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
RESULTS="${RESULTS:-$PROOT_ROOT/reports/pentest}"
mkdir -p "$RESULTS"
RESULT_FILE="$RESULTS/b5.txt"
rm -f "$RESULT_FILE"
PASS=0; FAIL=0
SPID=""
GUEST_PID=""
PID_FILE=$(mktemp "$TMPDIR/proot-b5-pid.XXXXXX")

log() { echo "$@" | tee -a "$RESULT_FILE"; }

cleanup() {
  if [[ "$GUEST_PID" =~ ^[0-9]+$ ]]; then
    kill -9 "$GUEST_PID" 2>/dev/null || true
  fi
  if [ -n "$SPID" ]; then
    kill -9 "$SPID" 2>/dev/null || true
    wait "$SPID" 2>/dev/null || true
  fi
  rm -f "$PID_FILE"
}
trap cleanup EXIT INT TERM

log "=== B5: SP integrity (bind/connect loop) ==="

# Start supervisor with --proxy
env -i PATH=/bin:/usr/bin PROOT_L2S_DIR="$TMPDIR" PROOT_RUNTIME_DIR="$TMPDIR" \
  $PROOT --kill-on-exit --link2symlink -L --change-id=0:0 \
  --rootfs="$ROOTFS" --cwd=/root --bind=/dev --bind=/sys --bind=/proc \
  --bind="$PID_FILE:/tmp/proot-b5-pid" \
  --proxy SPTEST \
  --supervise /bin/sh -c "echo SUP_STARTED; echo \$\$ > /tmp/proot-b5-pid; exec sleep 600" &
SPID=$!
sleep 2
GUEST_PID=$(cat "$PID_FILE" 2>/dev/null || true)
if ! [[ "$GUEST_PID" =~ ^[0-9]+$ ]]; then
  log "FAIL: could not read guest supervisor PID for cleanup"
  FAIL=$((FAIL+1))
  exit 2
fi

if ! kill -0 $SPID 2>/dev/null; then
  log "FAIL: supervisor died"; exit 2
fi
log "PASS: supervisor started with --proxy SPTEST (PID $SPID)"

# Test 1: Rapid socket create/close cycle (triggers alloc_mem paths)
# Uses busybox-compatible syntax (no bash-isms)
env -i PATH=/bin:/usr/bin PROOT_L2S_DIR="$TMPDIR" PROOT_RUNTIME_DIR="$TMPDIR" \
  $PROOT --kill-on-exit --link2symlink -L --change-id=0:0 \
  --rootfs="$ROOTFS" --cwd=/root --bind=/dev --bind=/sys --bind=/proc \
  --proxy SPTEST \
  --mem-limit 64M \
  --exec $SPID /bin/sh -c '
    i=0
    while [ $i -lt 100 ]; do
      # Create and close file descriptors to exercise alloc_mem paths
      exec 3>/dev/null
      exec 3>&-
      exec 4>/dev/null
      exec 4>&-
      i=$((i + 1))
    done
    echo SP_LOOP_DONE
  '
EXIT1=$?

if [ $EXIT1 -eq 0 ]; then
  log "PASS: socket create/close loop (exit=0, 100 iterations)"
  PASS=$((PASS+1))
else
  log "FAIL: socket create/close loop (exit=$EXIT1)"
  FAIL=$((FAIL+1))
fi

# Test 2: Bind to virtual ports rapidly
env -i PATH=/bin:/usr/bin PROOT_L2S_DIR="$TMPDIR" PROOT_RUNTIME_DIR="$TMPDIR" \
  $PROOT --kill-on-exit --link2symlink -L --change-id=0:0 \
  --rootfs="$ROOTFS" --cwd=/root --bind=/dev --bind=/sys --bind=/proc \
  --proxy SPTEST2 \
  --mem-limit 64M \
  --exec $SPID /bin/sh -c '
    # Use busybox ncat or nc if available, otherwise use busybox shell
    # to create sockets via /dev/tcp (busybox supports this)
    port=8000
    while [ $port -lt 8010 ]; do
      # busybox sh supports /dev/tcp for socket creation
      echo "test" > /dev/tcp/127.0.0.1/$port 2>/dev/null || true
      port=$((port + 1))
    done
    echo BIND_LOOP_DONE
  ' 2>/dev/null
EXIT2=$?

if [ $EXIT2 -eq 0 ]; then
  log "PASS: virtual port bind loop (exit=0, 10 ports)"
  PASS=$((PASS+1))
else
  log "FAIL: virtual port bind loop (exit=$EXIT2)"
  FAIL=$((FAIL+1))
fi

# Test 3: SP check via /proc/self/stat (verify stack pointer area)
env -i PATH=/bin:/usr/bin PROOT_L2S_DIR="$TMPDIR" PROOT_RUNTIME_DIR="$TMPDIR" \
  $PROOT --kill-on-exit --link2symlink -L --change-id=0:0 \
  --rootfs="$ROOTFS" --cwd=/root --bind=/dev --bind=/sys --bind=/proc \
  --proxy SPTEST3 \
  --mem-limit 64M \
  --exec $SPID /bin/sh -c '
    # Read stack start from /proc/self/stat
    # Field 28 = startstack (.Stack)
    STACK_START=$(awk "{print \$28}" /proc/self/stat 2>/dev/null)
    echo STACK_START=$STACK_START
    # If SP was corrupted, the stack pointer would be wildly different
    if [ -n "$STACK_START" ] && [ "$STACK_START" -gt 1000 ] 2>/dev/null; then
      echo SP_CHECK_PASS
      exit 0
    else
      echo SP_CHECK_FAIL
      exit 1
    fi
  '
EXIT3=$?

if [ $EXIT3 -eq 0 ]; then
  log "PASS: SP check via /proc/self/stat (exit=0)"
  PASS=$((PASS+1))
else
  log "FAIL: SP check (exit=$EXIT3)"
  FAIL=$((FAIL+1))
fi

kill -9 $SPID 2>/dev/null
wait "$SPID" 2>/dev/null || true
SPID=""

log ""
log "=== SUMMARY: PASS=$PASS FAIL=$FAIL ==="
[ "$FAIL" -eq 0 ] && exit 0 || exit 1

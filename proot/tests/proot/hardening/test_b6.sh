#!/usr/bin/env bash
# B6: bridge children and helper must exit when their supervisor dies.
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
RESULT_FILE="$RESULTS/b6.txt"
rm -f "$RESULT_FILE"
PASS=0; FAIL=0
SPID=""
HELPER_PID=""
BRIDGE_PID=""
CLIENT_PID=""
GUEST_PID=""
PID_FILE=""
PROXY_NAME="B6_$$_${RANDOM}"
HOST_PORT=$((20000 + ($$ % 40000)))

log() { echo "$@" | tee -a "$RESULT_FILE"; }

helper_state() {
  local state
  state=$(ps -o stat= -p "$1" 2>/dev/null | tr -d '[:space:]')
  # This container's PID 1 can leave exited orphan children as zombies.
  [ -z "$state" ] || [[ "$state" == Z* ]]
}

process_running() {
  local state
  state=$(ps -o stat= -p "$1" 2>/dev/null | tr -d '[:space:]')
  [ -n "$state" ] && [[ "$state" != Z* ]]
}

cleanup() {
  if [ -n "$CLIENT_PID" ]; then
    kill -9 "$CLIENT_PID" 2>/dev/null || true
    wait "$CLIENT_PID" 2>/dev/null || true
  fi
  if [ -n "$GUEST_PID" ]; then
    kill -9 "$GUEST_PID" 2>/dev/null || true
  fi
  if [ -n "$SPID" ]; then
    kill -9 "$SPID" 2>/dev/null || true
    wait "$SPID" 2>/dev/null || true
  fi
  if [ -n "$HELPER_PID" ] && ! helper_state "$HELPER_PID"; then
    kill -9 "$HELPER_PID" 2>/dev/null || true
  fi
  if [ -n "$BRIDGE_PID" ] && process_running "$BRIDGE_PID"; then
    kill -9 "$BRIDGE_PID" 2>/dev/null || true
  fi
  if [ -n "$PID_FILE" ]; then
    rm -f "$PID_FILE"
  fi
}
trap cleanup EXIT INT TERM

log "=== B6: bridge children killed on helper exit ==="
PID_FILE=$(mktemp "$TMPDIR/b6-pid.XXXXXX")

# Keep a guest TCP listener and an exposed host connection active. Killing the
# tracer must close its helper control pipe; the helper must then kill/reap the
# bridge process even though the guest process has outlived the tracer.
env -i PATH=/bin:/usr/bin PROOT_L2S_DIR="$TMPDIR" PROOT_RUNTIME_DIR="$TMPDIR" \
  "$PROOT" --kill-on-exit --link2symlink -L --change-id=0:0 \
  --rootfs="$ROOTFS" --cwd=/root --bind=/dev --bind=/sys \
  --bind="$PID_FILE:/tmp/b6-pid" \
  --proxy "$PROXY_NAME" -p "$HOST_PORT:8080" \
  --supervise /bin/sh -c \
  "echo \$\$ > /tmp/b6-pid; exec /bin/busybox nc -l -p 8080 -s 127.0.0.1 </dev/zero >/dev/null" &
SPID=$!

for _ in $(seq 1 50); do
  if ! kill -0 "$SPID" 2>/dev/null; then
    log "FAIL: supervisor died before starting"
    FAIL=$((FAIL+1))
    exit 1
  fi
  HELPER_PID=$(pgrep -P "$SPID" -f "[p]root --vnp-helper ${PROXY_NAME} " 2>/dev/null | head -1 || true)
  [ -n "$HELPER_PID" ] && break
  sleep 0.1
done

for _ in $(seq 1 50); do
  GUEST_PID=$(cat "$PID_FILE" 2>/dev/null || true)
  [[ "$GUEST_PID" =~ ^[0-9]+$ ]] && break
  sleep 0.1
done
if ! [[ "$GUEST_PID" =~ ^[0-9]+$ ]]; then
  log "FAIL: could not read guest PID for cleanup"
  FAIL=$((FAIL+1))
  exit 1
fi

if [ -z "$HELPER_PID" ]; then
  log "FAIL: virtual-network helper did not start"
  FAIL=$((FAIL+1))
  exit 1
fi
log "PASS: helper started (PID $HELPER_PID)"
PASS=$((PASS+1))

# Wait until the guest listener has exec'd before connecting to the host port.
SERVER_READY=false
for _ in $(seq 1 50); do
  if pgrep -P "$SPID" -f '/bin/busybox nc -l -p 8080' >/dev/null 2>&1; then
    SERVER_READY=true
    break
  fi
  sleep 0.1
done
if [ "$SERVER_READY" != true ]; then
  log "FAIL: guest listener did not start"
  FAIL=$((FAIL+1))
  exit 1
fi

# Hold the host TCP socket open while the guest listener stays active. The
# guest reads /dev/zero so it does not exit when its inherited stdin is closed.
bash -c "exec 9<>/dev/tcp/127.0.0.1/$HOST_PORT || exit 1; exec sleep 600" \
  >/dev/null 2>&1 &
CLIENT_PID=$!
for _ in $(seq 1 50); do
  BRIDGE_PID=$(pgrep -P "$HELPER_PID" 2>/dev/null | head -1 || true)
  [ -n "$BRIDGE_PID" ] && break
  sleep 0.1
done
if [ -z "$BRIDGE_PID" ] || ! process_running "$BRIDGE_PID"; then
  log "FAIL: exposed TCP connection did not create a live bridge child"
  FAIL=$((FAIL+1))
  exit 1
fi
log "PASS: exposed TCP connection created bridge child (PID $BRIDGE_PID)"
PASS=$((PASS+1))

kill -9 "$SPID" 2>/dev/null || true
wait "$SPID" 2>/dev/null || true
SPID=""

for _ in $(seq 1 50); do
  helper_state "$HELPER_PID" && ! process_running "$BRIDGE_PID" && break
  sleep 0.1
done

if helper_state "$HELPER_PID"; then
  log "PASS: helper exited after supervisor death"
  PASS=$((PASS+1))
else
  log "FAIL: helper $HELPER_PID remained alive after supervisor death"
  FAIL=$((FAIL+1))
fi

if ! process_running "$BRIDGE_PID"; then
  log "PASS: helper reaped the bridge child"
  PASS=$((PASS+1))
else
  log "FAIL: bridge child $BRIDGE_PID survived helper exit"
  FAIL=$((FAIL+1))
fi

log ""
log "=== SUMMARY: PASS=$PASS FAIL=$FAIL ==="
[ "$FAIL" -eq 0 ]

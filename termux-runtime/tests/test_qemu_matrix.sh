#!/usr/bin/env bash
# CI integration test for Termux QEMU execution and filesystem isolation.
set -euo pipefail

REPO_ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)"
TERMUX_CLI="$REPO_ROOT/termux-runtime/termux"
ARCH="${1:-${TERMUX_QEMU_TEST_ARCH:-}}"
TMPDIR="${TMPDIR:-/tmp}"
export TMPDIR

case "$ARCH" in
    aarch64|armv7|i686) ;;
    *) echo "usage: $0 aarch64|armv7|i686" >&2; exit 2;;
esac

case "$ARCH" in
    aarch64) QEMU_NAME=qemu-aarch64;;
    armv7) QEMU_NAME=qemu-arm;;
    i686) QEMU_NAME=qemu-i386;;
esac
QEMU_BIN="${TERMUX_RUNTIME_STORE:-$HOME/.termux-runtime}/runtime/bin/$QEMU_NAME"
if [ ! -x "$QEMU_BIN" ]; then
    QEMU_BIN="$(command -v "$QEMU_NAME" || true)"
fi
if [ -z "$QEMU_BIN" ]; then
    echo "FAIL: $QEMU_NAME is not on PATH" >&2
    exit 1
fi
if readelf -l "$QEMU_BIN" 2>/dev/null | rg -q 'Requesting program interpreter'; then
    echo "FAIL: filesystem-isolated QEMU needs a static emulator; $QEMU_BIN has PT_INTERP" >&2
    exit 1
fi

if [ "$ARCH" = armv7 ] || [ "$ARCH" = i686 ]; then
    python3 - <<'PY'
import ctypes
import os

libc = ctypes.CDLL(None, use_errno=True)
personality = libc.personality
personality.argtypes = [ctypes.c_ulong]
personality.restype = ctypes.c_int
old = personality(ctypes.c_ulong(-1).value)
if old == -1:
    error = ctypes.get_errno()
    raise SystemExit(f"ERROR: host blocks the personality query: {os.strerror(error)}")
try:
    if personality(0x0008) == -1:  # PER_LINUX32, used by 32-bit QEMU guests.
        error = ctypes.get_errno()
        raise SystemExit(f"ERROR: host blocks personality(PER_LINUX32): {os.strerror(error)}")
finally:
    if personality(old) == -1:
        error = ctypes.get_errno()
        raise SystemExit(f"ERROR: could not restore host personality: {os.strerror(error)}")
PY
fi

if [ ! -x "$REPO_ROOT/proot/src/proot" ]; then
    echo "FAIL: build PRoot with proot/scripts/build-native.sh first" >&2
    exit 1
fi

if [ -z "${TERMUX_RUNTIME_STORE:-}" ]; then
    TERMUX_RUNTIME_STORE="$(mktemp -d "$TMPDIR/termux-qemu-matrix.XXXXXX")"
    export TERMUX_RUNTIME_STORE
    cleanup_store=1
else
    cleanup_store=0
fi
FIX="$(mktemp -d "$TMPDIR/termux-qemu-check.XXXXXX")"
cleanup() {
    rm -rf -- "$FIX"
    if [ "$cleanup_store" = 1 ]; then
        rm -rf -- "$TERMUX_RUNTIME_STORE"
    fi
}
trap cleanup EXIT INT TERM

echo "=== Setting up Termux $ARCH ==="
"$TERMUX_CLI" setup --arch "$ARCH"

doctor_json="$("$TERMUX_CLI" doctor --arch "$ARCH" --json)"
printf '%s\n' "$doctor_json" | jq -e \
    '.qemu_runtime == 1 and .selected_backend == "proot+qemu"' >/dev/null || {
        printf 'FAIL: QEMU preflight did not pass: %s\n' "$doctor_json" >&2
        exit 1
    }
echo "  ok - doctor selects proot+qemu"

uname_out="$("$TERMUX_CLI" run --backend proot --arch "$ARCH" -- uname -m)"
case "$ARCH:$uname_out" in
    aarch64:aarch64|armv7:armv7*|armv7:armv8*|armv7:arm|i686:i[3-6]86)
        echo "  ok - guest architecture reports $uname_out";;
    *) echo "FAIL: $ARCH guest reported unexpected uname -m: $uname_out" >&2; exit 1;;
esac

sentinel="$FIX/host-only-sentinel"
printf '%s\n' 'host-only' > "$sentinel"
isolated_out="$("$TERMUX_CLI" run --backend proot --arch "$ARCH" --isolated=fs -- \
    bash -c 'test ! -e /host-rootfs && test ! -e "$1" && printf filesystem-isolation-ok' \
    termux-qemu-test "$sentinel")"
if [ "$isolated_out" != "filesystem-isolation-ok" ]; then
    echo "FAIL: isolated guest could see a host-root path or the host sentinel" >&2
    exit 1
fi
echo "  ok - isolated guest does not see /host-rootfs or the host sentinel"

echo "=== Installing and running a Termux package ==="
"$TERMUX_CLI" install --backend proot --arch "$ARCH" tree
tree_out="$("$TERMUX_CLI" run --backend proot --arch "$ARCH" --isolated=fs -- tree --version)"
printf '%s\n' "$tree_out" | rg -q 'tree' || {
    echo "FAIL: installed tree did not run in the isolated guest" >&2
    printf '%s\n' "$tree_out" >&2
    exit 1
}
echo "PASS: $ARCH QEMU, isolated filesystem, and package execution"

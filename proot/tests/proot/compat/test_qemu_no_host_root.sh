#!/usr/bin/env bash
# Check the opt-in loader-free QEMU mode and retain the legacy -q binding.
set -euo pipefail

PROOT_ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)"
PROOT="${PROOT:-$PROOT_ROOT/src/proot}"
TMPDIR="${TMPDIR:-/tmp}"
export TMPDIR

if [ ! -x "$PROOT" ]; then
    echo "SKIP: PRoot is not built at $PROOT"
    exit 0
fi
if ! command -v readelf >/dev/null 2>&1; then
    echo "SKIP: readelf is required to identify a loader-free QEMU executable"
    exit 0
fi

QEMU_STATIC="${QEMU_STATIC:-}"
if [ -z "$QEMU_STATIC" ]; then
    for candidate in \
        /usr/bin/qemu-aarch64-static \
        /usr/bin/qemu-aarch64 \
        /usr/bin/qemu-arm-static \
        /usr/bin/qemu-arm \
        /tmp/termux-qemu-runtime/runtime/bin/qemu-aarch64; do
        if [ -x "$candidate" ] \
            && ! readelf -l "$candidate" 2>/dev/null | rg -q 'Requesting program interpreter'; then
            QEMU_STATIC="$candidate"
            break
        fi
    done
fi
if [ -z "$QEMU_STATIC" ] || [ ! -x "$QEMU_STATIC" ]; then
    echo "SKIP: no static QEMU executable was found"
    exit 0
fi
if readelf -l "$QEMU_STATIC" 2>/dev/null | rg -q 'Requesting program interpreter'; then
    echo "SKIP: $QEMU_STATIC is dynamically linked"
    exit 0
fi

mkdir -p "$TMPDIR"
FIX="$(mktemp -d "$TMPDIR/proot-qemu-no-host-root.XXXXXX")"
trap 'rm -rf -- "$FIX"' EXIT INT TERM
mkdir -p "$FIX/proot-tmp" "$FIX/proot-runtime"

run_proot() {
    env -i PATH="/usr/bin:/bin" HOME="$FIX" TMPDIR="$TMPDIR" \
        PROOT_TMP_DIR="$FIX/proot-tmp" PROOT_RUNTIME_DIR="$FIX/proot-runtime" \
        LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
        "$PROOT" "$@"
}

echo "=== PRoot QEMU without implicit host-root binding ==="

if output="$(run_proot --qemu-no-host-root -q "$QEMU_STATIC" -v 1 \
    /bin/sh -c 'test -x /host-qemu && test ! -e /host-rootfs && printf no-host-root-ok' 2>"$FIX/static.log")"; then
    :
else
    echo "FAIL: PRoot rejected static QEMU no-host-root mode" >&2
    cat "$FIX/static.log" >&2
    exit 1
fi
if [ "$output" = "no-host-root-ok" ] \
    && rg -q 'host rootfs = disabled' "$FIX/static.log"; then
    echo "  ok - static QEMU accepts --qemu-no-host-root and omits /host-rootfs"
else
    echo "FAIL: static QEMU no-host-root run failed: $output" >&2
    cat "$FIX/static.log" >&2
    exit 1
fi

if output="$(run_proot -q "$QEMU_STATIC" /bin/sh \
    -c 'test -e /host-rootfs/etc/passwd && printf legacy-host-root-ok' \
    2>"$FIX/legacy.log")"; then
    :
else
    echo "FAIL: legacy -q command failed" >&2
    cat "$FIX/legacy.log" >&2
    exit 1
fi
if [ "$output" = "legacy-host-root-ok" ]; then
    echo "  ok - legacy -q keeps the /host-rootfs binding"
else
    echo "FAIL: legacy -q behavior changed: $output" >&2
    cat "$FIX/legacy.log" >&2
    exit 1
fi

if run_proot --qemu-no-host-root -q /bin/sh /bin/true \
    >"$FIX/dynamic.out" 2>"$FIX/dynamic.log"; then
    echo "FAIL: dynamic QEMU was accepted without /host-rootfs" >&2
    exit 1
fi
if rg -q 'requires QEMU without PT_INTERP or DT_NEEDED libraries' "$FIX/dynamic.log"; then
    echo "  ok - dynamic QEMU is rejected with an actionable error"
else
    echo "FAIL: dynamic QEMU rejection did not explain the requirement" >&2
    cat "$FIX/dynamic.log" >&2
    exit 1
fi

if command -v gcc >/dev/null 2>&1; then
    cat >"$FIX/needed.c" <<'EOF'
int main(void) { return 0; }
EOF
    if gcc -Wl,--no-dynamic-linker -o "$FIX/needed-only" "$FIX/needed.c" \
        2>"$FIX/gcc.log" \
        && ! readelf -l "$FIX/needed-only" | rg -q 'Requesting program interpreter' \
        && readelf -d "$FIX/needed-only" | rg -q '\(NEEDED\)'; then
        if run_proot --qemu-no-host-root -q "$FIX/needed-only" /bin/true \
            >"$FIX/needed.out" 2>"$FIX/needed.log"; then
            echo "FAIL: QEMU with DT_NEEDED and no PT_INTERP was accepted" >&2
            exit 1
        fi
        if rg -q 'requires QEMU without PT_INTERP or DT_NEEDED libraries' "$FIX/needed.log"; then
            echo "  ok - DT_NEEDED is rejected even without PT_INTERP"
        else
            echo "FAIL: DT_NEEDED rejection did not explain the requirement" >&2
            cat "$FIX/needed.log" >&2
            exit 1
        fi
    else
        echo "SKIP: gcc cannot build a DT_NEEDED ELF without PT_INTERP"
    fi
else
    echo "SKIP: gcc is unavailable for the DT_NEEDED ELF regression"
fi

if run_proot --qemu-no-host-root /bin/true \
    >"$FIX/missing-qemu.out" 2>"$FIX/missing-qemu.log"; then
    echo "FAIL: --qemu-no-host-root without -q was accepted" >&2
    exit 1
fi
if rg -q 'requires -q/--qemu' "$FIX/missing-qemu.log"; then
    echo "  ok - the option requires a QEMU command"
else
    echo "FAIL: missing-QEMU error was not reported" >&2
    cat "$FIX/missing-qemu.log" >&2
    exit 1
fi

echo "PASS: QEMU no-host-root checks passed"

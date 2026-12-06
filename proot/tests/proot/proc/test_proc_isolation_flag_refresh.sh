#!/usr/bin/env bash
# Regression: accumulated proc_isolation options must refresh the syscall
# filter list, otherwise only the first extension flag is enforced.
set -euo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
PROOT_ROOT="$(CDPATH= cd -- "$SCRIPT_DIR/../../.." && pwd)"
PROOT="${PROOT:-$PROOT_ROOT/src/proot}"
TMPDIR="${TMPDIR:-/tmp}"
export TMPDIR

case "$(uname -m)" in
    x86_64|amd64) ;;
    *) echo "SKIP: syscall numbers in this regression are Linux x86_64 only"; exit 0;;
esac
if [[ ! -x "$PROOT" ]]; then
    echo "SKIP: native PRoot is not built at $PROOT"
    exit 0
fi
if ! command -v gcc >/dev/null 2>&1; then
    echo "SKIP: gcc is unavailable for the static syscall probe"
    exit 0
fi

mkdir -p "$TMPDIR"
FIX="$(mktemp -d "$TMPDIR/proc-isolation-flags.XXXXXX")"
trap 'rm -rf -- "$FIX"' EXIT INT TERM
mkdir -p "$FIX/proot-tmp" "$FIX/proot-runtime"
gcc -O2 -Wall -Wextra -ffunction-sections -fdata-sections \
    ${CPPFLAGS:-} -I"$PROOT_ROOT/src" \
    "$PROOT_ROOT/src/extension/proc_isolation/proc_isolation.c" \
    "$PROOT_ROOT/tests/probes/proc_isolation_flags_refresh.c" \
    ${LDFLAGS:-} -Wl,--gc-sections -ltalloc \
    -o "$FIX/proc-isolation-flags-refresh"
"$FIX/proc-isolation-flags-refresh"
gcc -O2 -static -Wall -Wextra -Werror \
    "$PROOT_ROOT/tests/probes/proc_isolation_syscalls.c" \
    -o "$FIX/proc-isolation-syscalls"

run_proot() {
    env -i PATH="/usr/bin:/bin" HOME="$FIX" TMPDIR="$TMPDIR" \
        PROOT_NO_SECCOMP=1 \
        PROOT_TMP_DIR="$FIX/proot-tmp" PROOT_RUNTIME_DIR="$FIX/proot-runtime" \
        LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
        "$PROOT" "$@"
}

# This order mirrors the runtime's Android profile: swap initializes the
# extension, then BPF/perf/handle add flags to the already-created extension.
if output="$(run_proot --swap-isolated --bpf-isolated --perf-isolated \
        --handle-isolated -r / "$FIX/proc-isolation-syscalls" 2>&1)"; then
    :
else
    echo "FAIL: PRoot did not block all requested kernel syscalls" >&2
    printf '%s\n' "$output" >&2
    exit 1
fi

for expected in 'swapon=errno:38' 'swapoff=errno:38' 'bpf=errno:38' \
    'perf_event_open=errno:2' 'open_by_handle_at=errno:95'; do
    if ! printf '%s\n' "$output" | grep -Fqx "$expected"; then
        echo "FAIL: expected $expected from combined isolation options" >&2
        printf '%s\n' "$output" >&2
        exit 1
    fi
done

echo "PASS: combined proc isolation options refresh the syscall filter list"

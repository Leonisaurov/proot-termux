#!/usr/bin/env bash
set -euo pipefail

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
IS_TERMUX=false
if [[ -n "${TERMUX_VERSION:-}" || "${PREFIX:-}" == *com.termux/files/usr ]]; then
    IS_TERMUX=true
fi

if [[ "$IS_TERMUX" == true ]]; then
    : "${TMPDIR:=/data/data/com.termux/files/usr/tmp}"
else
    : "${TMPDIR:=/tmp}"
fi
export TMPDIR
mkdir -p "$TMPDIR"
test -d "$TMPDIR" && test -w "$TMPDIR"

# Make native Linux tests use the just-built binary and host tools through a
# guest prefix, without installing files into /usr or a Termux prefix.
if [[ "$IS_TERMUX" == false && ! -x "${PREFIX:-}/bin/proot" ]]; then
    PREFIX="$TMPDIR/proot-native-test-prefix"
    mkdir -p "$PREFIX/bin" "$PREFIX/tmp"
    ln -sf "$ROOT/src/proot" "$PREFIX/bin/proot"
    for tool in sh true false sleep id stat touch cat python3 grep readlink find \
        mkdir rm chmod chown wc tr awk sort env head tail; do
        target=$(type -P "$tool" 2>/dev/null || true)
        [[ -n "$target" ]] && ln -sf "$target" "$PREFIX/bin/$tool"
    done
    export PREFIX
    PATH="$PREFIX/bin:$PATH"
    export PATH
    PROOT=${PROOT:-$ROOT/src/proot}
    export PROOT
fi

# Keep running the whole battery: report every failure instead of aborting on
# the first one (set -e would otherwise hide the remaining tests).
FAILED_TESTS=()

run_step() {
    local label=$1
    shift
    local rc=0
    echo "=== ${label} ==="
    "$@" || rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "!!! FAILED (exit ${rc}): ${label}" >&2
        FAILED_TESTS+=("$label")
    fi
}

run_dir() {
    local dir=$1
    local test
    while IFS= read -r test; do
        run_step "$test" bash "$test"
    done < <(find "$ROOT/tests/$dir" -type f -name 'test_*.sh' -print | sort)
}

run_control_api() {
    if command -v python3 >/dev/null; then
        run_step "control-api/python" env \
            PYTHONPATH="$ROOT/control-api/python${PYTHONPATH:+:$PYTHONPATH}" \
            python3 -m unittest discover -s "$ROOT/tests/control-api/python" -v
    else
        echo "SKIP: control-api/python (python3 unavailable)"
    fi
    if command -v cargo >/dev/null; then
        run_step "control-api/rust" env \
            CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-$ROOT/control-api/rust/target}" \
            cargo test --offline --manifest-path "$ROOT/control-api/rust/Cargo.toml"
    else
        echo "SKIP: control-api/rust (cargo unavailable)"
    fi
    if command -v bun >/dev/null; then
        run_step "control-api/bun" bun test "$ROOT/control-api/bun/control_api.test.ts"
    else
        echo "SKIP: control-api/bun (bun unavailable)"
    fi
}

case "${1:-all}" in
    build) run_dir build ;;
    proot) run_dir proot ;;
    termux-isolated)
        if [[ "$IS_TERMUX" == true ]]; then run_dir termux-isolated
        else echo "SKIP: termux-isolated suite requires Android/Termux"; fi
        ;;
    harness) run_dir harness ;;
    control-api) run_control_api ;;
    all)
        run_dir build
        run_dir proot
        if [[ "$IS_TERMUX" == true ]]; then run_dir termux-isolated
        else echo "SKIP: termux-isolated suite requires Android/Termux"; fi
        run_dir harness
        run_control_api
        ;;
    *)
        echo "usage: $0 {all|build|proot|termux-isolated|harness|control-api}" >&2
        exit 2
        ;;
esac

if [ "${#FAILED_TESTS[@]}" -ne 0 ]; then
    echo "" >&2
    echo "=== FAILURES (${#FAILED_TESTS[@]}) ===" >&2
    printf '  - %s\n' "${FAILED_TESTS[@]}" >&2
    exit 1
fi

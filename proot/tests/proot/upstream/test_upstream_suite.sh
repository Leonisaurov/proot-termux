#!/usr/bin/env bash
# Ejecuta directamente en el host las regresiones vendorizadas de termux/proot.
set -uo pipefail

TMPDIR=${TMPDIR:-/tmp}
export TMPDIR
mkdir -p "$TMPDIR"
test -d "$TMPDIR" && test -w "$TMPDIR" || exit 1

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROOT_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../../.." && pwd)
SUITE="$PROOT_ROOT/tests/upstream"
PROOT=${PROOT:-$PROOT_ROOT/src/proot}
ROOTFS=${ROOTFS:-/}
TIMEOUT=${TIMEOUT:-timeout}
TEST_TIMEOUT=${UPSTREAM_TEST_TIMEOUT_SECONDS:-90}
CC=${CC:-gcc}

[ -x "$PROOT" ] || {
	echo "SKIP: proot binary not found at $PROOT (build with ./proot/scripts/build-native.sh)"
	exit 0
}
[ -d "$SUITE" ] || { echo "SKIP: upstream test suite not found at $SUITE"; exit 0; }
command -v "$TIMEOUT" >/dev/null 2>&1 || {
	echo "SKIP: timeout utility is required to bound upstream tests"
	exit 0
}

FIX=$(mktemp -d "$TMPDIR/proot-upstream.XXXXXX") || exit 1
cleanup() { [ -n "${FIX:-}" ] && rm -rf -- "$FIX"; }
trap cleanup EXIT INT TERM

# Upstream's rootfs-only tests expect a handful of static helper programs in
# ROOTFS/bin. Build a minimal temporary rootfs when the caller did not supply
# one; this keeps those tests runnable on a normal Linux host without requiring
# Alpine or modifying the host's /bin.
if [ "${ROOTFS:-/}" = / ]; then
	ROOTFS="$FIX/rootfs"
	mkdir -p "$ROOTFS/bin" "$ROOTFS/tmp"
	for helper in open_tree fchmodat2 open_nofollow fork_regs puts_proc_self_exe; do
		"$CC" -static "$SUITE/$helper.c" -o "$ROOTFS/bin/$helper" || {
			echo "FAIL: could not build static upstream helper $helper" >&2
			exit 1
		}
	done
fi

PASS=0
SKIP=0
FAIL=0
TOTAL=0
for test_file in "$SUITE"/test-*.sh; do
	[ -f "$test_file" ] || continue
	TOTAL=$((TOTAL + 1))
	name=$(basename "$test_file")
	set +e
	out=$(env TMPDIR="$FIX" PROOT_TMP_DIR="$FIX" PROOT_RUNTIME_DIR="$FIX" \
		PROOT="$PROOT" ROOTFS="$ROOTFS" TIMEOUT="$TIMEOUT" \
		"$TIMEOUT" --kill-after=5s "${TEST_TIMEOUT}s" \
		bash "$test_file" 2>&1)
	rc=$?
	set -e
	case "$rc" in
		0)
			PASS=$((PASS + 1))
			printf 'PASS %s\n' "$name"
			;;
		125)
			SKIP=$((SKIP + 1))
			printf 'SKIP %s: %s\n' "$name" "$(printf '%s' "$out" | tail -1)"
			;;
		*)
			FAIL=$((FAIL + 1))
			printf 'FAIL %s (rc=%s):\n%s\n' "$name" "$rc" "$out" >&2
			;;
	esac
done

printf '=== upstream suite: total=%d pass=%d skip=%d fail=%d ===\n' \
	"$TOTAL" "$PASS" "$SKIP" "$FAIL"
[ "$FAIL" -eq 0 ]

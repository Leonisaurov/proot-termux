#!/usr/bin/env bash
# Functional tests for the microVM exec mode: arbitrary Termux/Bionic command
# execution inside real SELinux enforcing (enforcing=1 from boot, no permissive
# window), per-file ext4 labels, seccomp profiles, stdio/exit/env/cwd
# propagation, timeout cleanup, and the --fidelity microvm CLI path.
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="${MICROVM_IMAGE:-${1:-}}"
STORE="${TERMUX_RUNTIME_STORE:-$HOME/.termux-runtime}"
ROOTFS="${MICROVM_ROOTFS:-$STORE/rootfs}"
ROOTFS_IMAGE="${MICROVM_ROOTFS_IMAGE:-}"
TMP="${TMPDIR:-}"
if [ -z "$TMP" ] || [ ! -d "$TMP" ]; then
  if [ -d /tmp/opencode ]; then TMP=/tmp/opencode; else TMP="$(mktemp -d)"; fi
fi
WORK="$(mktemp -d "$TMP/trvm-exec-test.XXXXXX")"
trap 'rm -rf -- "$WORK"' EXIT INT TERM

if [ -z "$IMAGE" ] || { [ ! -f "$IMAGE/bzImage" ] && [ ! -f "$IMAGE/Image" ]; } || [ ! -f "$IMAGE/initrd.gz" ]; then
  echo "SKIP: microVM image unavailable (set MICROVM_IMAGE or pass DIR)"
  exit 0
fi
ARCH="${MICROVM_ARCH:-}"
if [ -z "$ARCH" ] && [ -f "$IMAGE/manifest.json" ]; then
  ARCH="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("arch",""))' "$IMAGE/manifest.json" 2>/dev/null || true)"
fi
[ -n "$ARCH" ] || { [ -f "$IMAGE/Image" ] && ARCH=aarch64 || ARCH=x86_64; }
PROFILE="android13-app-target28-$ARCH"
if [ -n "$ROOTFS_IMAGE" ]; then
  if [ ! -f "$ROOTFS_IMAGE" ]; then
    echo "SKIP: microVM rootfs image unavailable at $ROOTFS_IMAGE"
    exit 0
  fi
elif [ ! -x "$ROOTFS/system/bin/linker64" ]; then
  echo "SKIP: Termux x86_64 rootfs unavailable at $ROOTFS"
  exit 0
fi
QEMU_BIN="qemu-system-x86_64"
[ "$ARCH" = aarch64 ] && QEMU_BIN="qemu-system-aarch64"
prebuilt="$(command -v "$QEMU_BIN" || true)"
if [ -z "$prebuilt" ]; then
  echo "SKIP: $QEMU_BIN not installed (HOST_LIMITATION)"
  exit 0
fi

RUNNER="$ROOT/microvm/run-microvm.py"
PREFIX=/data/data/com.termux/files/usr
RUN_TMP="$WORK/runner-tmp"
mkdir -p "$RUN_TMP"
PASS=0 FAIL=0
ok() { echo "PASS: $*"; PASS=$((PASS + 1)); }
bad() { echo "FAIL: $*" >&2; FAIL=$((FAIL + 1)); }

run_mvm() {
  local name="$1" timeout="$2"; shift 2
  local out="$WORK/$name.out" err="$WORK/$name.err" meta="$WORK/$name.json"
  local rc=0
  local -a rootargs
  if [ -n "$ROOTFS_IMAGE" ]; then
    rootargs=(--rootfs-image "$ROOTFS_IMAGE")
  else
    rootargs=(--rootfs "$ROOTFS")
  fi
  TMPDIR="$RUN_TMP" timeout -k 5 $((timeout + 20)) python3 "$RUNNER" --image "$IMAGE" "${rootargs[@]}" \
    --mode auto --timeout "$timeout" --json-out "$meta" "$@" \
    >"$out" 2>"$err" || rc=$?
  printf '%s' "$rc"
}

check_meta() {
  local name="$1"; shift
  python3 - "$WORK/$name.json" "$@" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("ok") is True, d
assert d.get("mode") == "exec", d
assert d.get("selinux_enforcing_verified") is True, d
assert d.get("context_check_ok") is True and d.get("enforce_check_ok") is True, d
assert (d.get("context") or "").startswith("u:r:untrusted_app_27:s0:"), d
assert str(d.get("enforce")) == "1", d
assert str(d.get("enforce_boot")) == "1", d
def norm(v):
    if isinstance(v, bool):
        return "true" if v else "false"
    return str(v)
for arg in sys.argv[2:]:
    k, v = arg.split("=", 1)
    assert norm(d.get(k)) == v, (k, d.get(k), v, d)
PY
}

echo "== enforcing boot, stdio, exit code, environment, cwd, arguments =="
rc="$(run_mvm basic 30 --env TR_TEST=hello --cwd /tmp -- bash -c 'echo "out:$TR_TEST:$PWD:$1"; echo err-line >&2; exit 7' _ arg1)"
if [ "$rc" = 7 ] && printf '%s' "$(cat "$WORK/basic.out")" | grep -qx 'out:hello:/tmp:arg1' &&
   printf '%s' "$(cat "$WORK/basic.err")" | grep -qx 'err-line' &&
   check_meta basic exit_code=7 signal=0; then
  ok "command args/env/cwd/stdout/stderr/exit(7) propagate under enforcing=1 from boot"
else
  bad "basic exec (rc=$rc out=$(cat "$WORK/basic.out") err=$(cat "$WORK/basic.err") meta=$(cat "$WORK/basic.json" 2>/dev/null))"
fi

printf 'stdin-line-1\nstdin-line-2\n' > "$WORK/in.txt"
rc="$(run_mvm stdin 30 --stdin-file "$WORK/in.txt" -- bash -c 'cat; echo done')"
if [ "$rc" = 0 ] && python3 - "$WORK/stdin.out" <<'PY'
import sys
assert open(sys.argv[1], "rb").read() == b"stdin-line-1\nstdin-line-2\ndone\n"
PY
   check_meta stdin exit_code=0; then
  ok "stdin file is delivered verbatim to guest stdin"
else
  bad "stdin propagation (rc=$rc meta=$(cat "$WORK/stdin.json" 2>/dev/null))"
fi

# Use printf builtin in bash for binary output (does not rely on guest python).
rc="$(run_mvm binary 30 -- bash -c "printf '\\000\\001A\\377'; printf 'E\\002' >&2")"
if [ "$rc" = 0 ] && python3 - "$WORK/binary.out" "$WORK/binary.err" <<'PY'
import sys
assert open(sys.argv[1], "rb").read() == b"\x00\x01A\xff"
assert open(sys.argv[2], "rb").read() == b"E\x02"
PY
   check_meta binary exit_code=0; then
  ok "binary-safe stdout/stderr bytes"
else
  bad "binary stdio (rc=$rc size_out=$(wc -c <"$WORK/binary.out") err=$(cat "$WORK/binary.err"))"
fi

echo "== Termux Bionic execution and real SELinux enforcing =="
rc="$(run_mvm truebin 30 -- "$PREFIX/bin/true")"
if [ "$rc" = 0 ] && check_meta truebin exit_code=0; then
  ok "provisioned Termux Bionic binary executes under untrusted_app_27"
else
  bad "Bionic exec (rc=$rc meta=$(cat "$WORK/truebin.json" 2>/dev/null))"
fi

rc="$(run_mvm selinux 30 -- bash -c 'cd /tmp && echo x > trvm-a || exit 90; ln trvm-a trvm-b 2>/tmp/ln.err; echo ln_rc=$?; test -e trvm-b; echo exists_rc=$?')"
if [ "$rc" = 0 ] && grep -qx 'ln_rc=1' "$WORK/selinux.out" &&
   grep -qx 'exists_rc=1' "$WORK/selinux.out" && check_meta selinux exit_code=0; then
  ok "real kernel SELinux denies hardlink in untrusted_app_27 (ln fails, file absent)"
else
  bad "real SELinux hardlink denial (rc=$rc out=$(cat "$WORK/selinux.out") meta=$(cat "$WORK/selinux.json" 2>/dev/null))"
fi

echo "== per-inode ext4 labels (no mount context) and device nodes =="
rc="$(run_mvm labels 30 -- bash -c 'tr -d "\\000" < /proc/self/attr/current; echo; ls / >/dev/null 2>&1; echo root_ls=$?; echo x > /dev/null && echo null_ok; head -c 4 /dev/urandom | wc -c | tr -d " "')"
if [ "$rc" = 0 ] && python3 - "$WORK/labels.out" <<'PY'
import sys
lines = open(sys.argv[1]).read().splitlines()
assert lines[0] == "u:r:untrusted_app_27:s0:c1,c256,c512,c768", lines
assert lines[1].startswith("root_ls=") and lines[1] != "root_ls=0", lines
assert "null_ok" in lines[2:], lines
assert "4" in lines[3:], lines
PY
   check_meta labels exit_code=0; then
  ok "per-file xattr labels effective: root dir unreadable, /dev/null+urandom usable, app context exact"
else
  bad "per-file labels/devices (rc=$rc out=$(cat "$WORK/labels.out") meta=$(cat "$WORK/labels.json" 2>/dev/null))"
fi

echo "== seccomp profiles inside the microVM (TRBP applied before guest exec) =="
PROBE="$PREFIX/bin/tr-seccomp-probe"
rc="$(run_mvm probecheck 30 -- bash -c "test -x '$PROBE'")"
if [ "$rc" != 0 ]; then
  echo "SKIP: seccomp probe not injected in rootfs image ($PROBE)"
else
  rc="$(run_mvm sec_lethal 30 -- "$PROBE" openat2)"
  if [ "$rc" = 159 ] &&
     python3 - "$WORK/sec_lethal.json" "$PROFILE" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("ok") is True and d.get("done") is True, d
assert d.get("signal") == 31 and d.get("exit_code") == -1, d
assert d.get("seccomp_profile") == sys.argv[2], d
assert d.get("stdout_bytes") == 0, d
PY
  then
    ok "default profile traps lethal openat2 with SIGSYS in guest (signal 31, rc=159)"
  else
    bad "seccomp lethal trap (rc=$rc meta=$(cat "$WORK/sec_lethal.json" 2>/dev/null))"
  fi

  rc="$(run_mvm sec_graceful 30 -- "$PROBE" close_range)"
  if [ "$rc" = 0 ] && grep -q 'RESULT name=close_range rc=0 errno=0' "$WORK/sec_graceful.out" &&
     check_meta sec_graceful exit_code=0; then
    ok "allowlisted close_range reaches kernel (kernel 6.6 rc=0)"
  else
    bad "seccomp allowlist (rc=$rc out=$(cat "$WORK/sec_graceful.out") meta=$(cat "$WORK/sec_graceful.json" 2>/dev/null))"
  fi

  rc="$(run_mvm sec_k419 30 --seccomp-profile "$PROFILE-kernel419" -- "$PROBE" close_range)"
  if [ "$rc" = 0 ] && grep -q 'RESULT name=close_range rc=-1 errno=38' "$WORK/sec_k419.out" &&
     check_meta sec_k419 exit_code=0 "seccomp_profile=$PROFILE-kernel419"; then
    ok "kernel419 profile emulates Linux 4.19 gap (close_range ENOSYS)"
  else
    bad "seccomp kernel419 profile (rc=$rc out=$(cat "$WORK/sec_k419.out") meta=$(cat "$WORK/sec_k419.json" 2>/dev/null))"
  fi

  rc="$(run_mvm sec_off 30 --seccomp-profile off -- "$PROBE" openat2)"
  if [ "$rc" = 0 ] && grep -q 'RESULT name=openat2 rc=-1 errno=2' "$WORK/sec_off.out" &&
     check_meta sec_off exit_code=0 seccomp_profile=off; then
    ok "seccomp off leaves syscall unfiltered (openat2 reaches kernel)"
  else
    bad "seccomp off (rc=$rc out=$(cat "$WORK/sec_off.out") meta=$(cat "$WORK/sec_off.json" 2>/dev/null))"
  fi

  # Termux Nix M11 regression: unpatched rev1 probes openat2 and dies SIGSYS;
  # patched rev2 avoids it and succeeds under the same profile.
  rc="$(run_mvm nix_m11_rev1 30 -- "$PROBE" m11_rev1)"
  if [ "$rc" = 159 ] && python3 - "$WORK/nix_m11_rev1.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("ok") is True and d.get("signal") == 31, d
PY
  then
    ok "Termux Nix M11 regression: rev1 openat2 probe dies SIGSYS under app profile"
  else
    bad "Nix M11 rev1 (rc=$rc meta=$(cat "$WORK/nix_m11_rev1.json" 2>/dev/null))"
  fi
  rc="$(run_mvm nix_m11_rev2 30 -- "$PROBE" m11_rev2)"
  if [ "$rc" = 0 ] && grep -q 'RESULT name=m11_rev2' "$WORK/nix_m11_rev2.out" &&
     grep -q 'fallback=portable' "$WORK/nix_m11_rev2.out" &&
     check_meta nix_m11_rev2 exit_code=0; then
    ok "Termux Nix M11 regression: rev2 portable fallback succeeds under app profile"
  else
    bad "Nix M11 rev2 (rc=$rc out=$(cat "$WORK/nix_m11_rev2.out") meta=$(cat "$WORK/nix_m11_rev2.json" 2>/dev/null))"
  fi
fi

echo "== signals, file-based stdio evaluation and timeout cleanup =="
rc="$(run_mvm signal 30 -- bash -c 'kill -TERM $$')"
if [ "$rc" = 143 ] && python3 - "$WORK/signal.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("ok") is True and d.get("done") is True, d
assert d.get("signal") == 15 and d.get("exit_code") == -1, d
PY
then
  ok "guest death by SIGTERM propagates as signal=15 and runner rc=143"
else
  bad "signal propagation (rc=$rc meta=$(cat "$WORK/signal.json" 2>/dev/null))"
fi

rc="$(run_mvm stdio_kind 30 -- bash -c '[ -t 0 ] && echo stdin_tty || echo stdin_notty; [ -t 1 ] && echo stdout_tty || echo stdout_notty; if [ -p /proc/self/fd/0 ]; then echo stdin_pipe; elif [ -f /proc/self/fd/0 ]; then echo stdin_file; else echo stdin_other; fi')"
if [ "$rc" = 0 ] && [ "$(tr '\n' ' ' <"$WORK/stdio_kind.out")" = "stdin_notty stdout_notty stdin_file " ] &&
   check_meta stdio_kind exit_code=0; then
  ok "file-based stdio evaluated: non-TTY regular-file stdin/stdout (no streaming PTY in file mode)"
else
  bad "stdio evaluation (rc=$rc out=$(cat "$WORK/stdio_kind.out"))"
fi

rc="$(run_mvm timeout 6 -- bash -c 'sleep 30; echo should-not-run')"
if [ "$rc" = 124 ] && python3 - "$WORK/timeout.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("timed_out") is True and d.get("done") is False, d
assert d.get("ok") is False, d
assert d.get("error_line") is None, d
PY
then
  left="$(find "$RUN_TMP" -mindepth 1 -maxdepth 1 2>/dev/null | wc -l)"
  if [ "$left" -eq 0 ]; then
    ok "command timeout returns 124, kills QEMU and removes control/data temp images"
  else
    bad "timeout cleanup left $left entries in $RUN_TMP"
  fi
else
  bad "timeout handling (rc=$rc meta=$(cat "$WORK/timeout.json" 2>/dev/null))"
fi

echo "== writable rootfs overlay, ephemeral default and optional persistence =="
rc="$(run_mvm writable 30 -- bash -c 'mkdir -p /data/data/com.termux/files/usr/share/trvm-w && echo overlay-write > /data/data/com.termux/files/usr/share/trvm-w/f && cat /data/data/com.termux/files/usr/share/trvm-w/f')"
if [ "$rc" = 0 ] && grep -qx 'overlay-write' "$WORK/writable.out" &&
   check_meta writable exit_code=0 writable_rootfs=true persistent_overlay=false; then
  ok "writable rootfs via ephemeral qcow2 overlay (base image reusable/read-only)"
else
  bad "writable rootfs overlay (rc=$rc out=$(cat "$WORK/writable.out") meta=$(cat "$WORK/writable.json" 2>/dev/null))"
fi
rc="$(run_mvm writable_absent 30 -- bash -c 'test ! -e /data/data/com.termux/files/usr/share/trvm-w/f && echo ephemeral-ok')"
if [ "$rc" = 0 ] && grep -qx 'ephemeral-ok' "$WORK/writable_absent.out" &&
   check_meta writable_absent writable_rootfs=true persistent_overlay=false; then
  ok "ephemeral overlay changes are discarded after the run"
else
  bad "ephemeral overlay isolation (rc=$rc out=$(cat "$WORK/writable_absent.out"))"
fi
persist="$WORK/persist-overlay.qcow2"
rc="$(run_mvm persist_write 30 --persistent-overlay "$persist" -- bash -c 'mkdir -p /data/data/com.termux/files/usr/share/trvm-p && echo persisted > /data/data/com.termux/files/usr/share/trvm-p/f && sync')"
rc2="$(run_mvm persist_read 30 --persistent-overlay "$persist" -- bash -c 'cat /data/data/com.termux/files/usr/share/trvm-p/f')"
if [ "$rc" = 0 ] && [ "$rc2" = 0 ] && grep -qx 'persisted' "$WORK/persist_read.out" &&
   check_meta persist_read exit_code=0 writable_rootfs=true persistent_overlay=true; then
  ok "optional --persistent-overlay preserves selected rootfs state across invocations"
else
  bad "persistent overlay (rc=$rc/$rc2 out=$(cat "$WORK/persist_read.out" 2>/dev/null))"
fi

echo "== interactive PTY (tty, input, Ctrl+C/SIGINT, resize) =="
if [ -n "$ROOTFS_IMAGE" ]; then
  pty_rootfs="$ROOTFS_IMAGE"
else
  pty_rootfs="$STORE/microvm-rootfs-$ARCH.img"
fi
if [ -f "$ROOTFS/../microvm-rootfs-$ARCH.img" ] && [ -z "$ROOTFS_IMAGE" ]; then
  pty_rootfs="$ROOTFS/../microvm-rootfs-$ARCH.img"
fi
if [ -f "$pty_rootfs" ] && [ -f "$ROOT/tests/microvm_pty_test.py" ] &&
   python3 "$ROOT/tests/microvm_pty_test.py" --runner "$RUNNER" --image "$IMAGE" --rootfs-image "$pty_rootfs"; then
  ok "microVM interactive PTY: tty/input/Ctrl+C SIGINT/terminal resize"
else
  bad "microVM interactive PTY test failed"
fi

echo "== termux CLI --fidelity microvm =="
if [ -x "$ROOT/termux" ] && [ -x "$ROOTFS$PREFIX/bin/echo" ]; then
  cli_out="$(TERMUX_MICROVM_IMAGE="$IMAGE" TERMUX_RUNTIME_STORE="$STORE" \
    TERMUX_MICROVM_ROOTFS_IMAGE="$ROOTFS_IMAGE" \
    "$ROOT/termux" run --profile android --fidelity microvm -- "$PREFIX/bin/echo" microvm-cli-ok 2>"$WORK/cli.err")"
  rc=$?
  if [ "$rc" = 0 ] && printf '%s\n' "$cli_out" | grep -qx 'microvm-cli-ok' &&
     grep -q 'fidelity=microvm' "$WORK/cli.err"; then
    ok "termux run --profile android --fidelity microvm runs a guest command"
  else
    bad "CLI fidelity microvm (rc=$rc out=$cli_out err=$(tail -3 "$WORK/cli.err"))"
  fi
else
  echo "SKIP: termux CLI or guest echo unavailable"
fi

echo
echo "microVM exec tests: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]

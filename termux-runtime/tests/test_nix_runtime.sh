#!/usr/bin/env bash
# Host wrapper for the real termux-nix functional acceptance suite.
# Runs tests/nix/guest_functional.sh either through `termux run --env NAME
# --backend proot` (default) or inside the microVM backend with a writable
# qcow2 overlay. Parses PASS/FAIL evidence into a JSON report. Requires the
# environment prepared by scripts/prepare-nix-rootfs.py (release bootstrap m13
# or newer).
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ENV_NAME="termux-nix"
REPO=""
OUT=""
TIMEOUT=1800
BACKEND="proot"
MICROVM_IMAGE=""
MICROVM_ROOTFS_IMAGE=""
MICROVM_MODE="auto"
while [ $# -gt 0 ]; do
  case "$1" in
    --env) ENV_NAME="${2:-}"; shift 2;;
    --env=*) ENV_NAME="${1#--env=}"; shift;;
    --termux-nix-repo) REPO="${2:-}"; shift 2;;
    --termux-nix-repo=*) REPO="${1#--termux-nix-repo=}"; shift;;
    --out) OUT="${2:-}"; shift 2;;
    --out=*) OUT="${1#--out=}"; shift;;
    --timeout) TIMEOUT="${2:-1800}"; shift 2;;
    --timeout=*) TIMEOUT="${1#--timeout=}"; shift;;
    --backend) BACKEND="${2:-}"; shift 2;;
    --backend=*) BACKEND="${1#--backend=}"; shift;;
    --microvm-image) MICROVM_IMAGE="${2:-}"; shift 2;;
    --microvm-image=*) MICROVM_IMAGE="${1#--microvm-image=}"; shift;;
    --microvm-rootfs-image) MICROVM_ROOTFS_IMAGE="${2:-}"; shift 2;;
    --microvm-rootfs-image=*) MICROVM_ROOTFS_IMAGE="${1#--microvm-rootfs-image=}"; shift;;
    --microvm-mode) MICROVM_MODE="${2:-}"; shift 2;;
    --microvm-mode=*) MICROVM_MODE="${1#--microvm-mode=}"; shift;;
    *) echo "usage: test_nix_runtime.sh [--env NAME] [--backend proot|microvm] [--microvm-image DIR] [--microvm-rootfs-image FILE] [--termux-nix-repo DIR] [--out JSON] [--timeout S]" >&2; exit 2;;
  esac
done
case "$BACKEND" in proot|microvm) ;; *) echo "unsupported --backend: $BACKEND" >&2; exit 2;; esac

STORE="${TERMUX_RUNTIME_STORE:-$HOME/.termux-runtime}"
ARCH="x86_64"
ROOTFS="$STORE/envs/$ARCH/$ENV_NAME/rootfs"
GUEST_SRC="$ROOT/tests/nix/guest_functional.sh"
if [ ! -d "$ROOTFS/data/com.termux/files/usr" ]; then
  echo "SKIP: prepared environment rootfs unavailable at $ROOTFS" >&2
  exit 77
fi
if [ ! -f "$GUEST_SRC" ]; then
  echo "FAIL: guest functional script missing: $GUEST_SRC" >&2
  exit 1
fi
if [ "$BACKEND" = proot ]; then
  mkdir -p "$ROOTFS/data/com.termux/files/home"
  cp -f "$GUEST_SRC" "$ROOTFS/data/com.termux/files/home/trvm-nix-functional.sh"
  chmod 755 "$ROOTFS/data/com.termux/files/home/trvm-nix-functional.sh"
elif [ ! -f "$MICROVM_ROOTFS_IMAGE" ]; then
  echo "FAIL: microvm backend needs --microvm-rootfs-image FILE containing the guest script" >&2
  exit 2
fi

REPO_COMMIT=""
if [ -n "$REPO" ] && [ -d "$REPO/.git" ]; then
  REPO_COMMIT="$(git -C "$REPO" rev-parse HEAD 2>/dev/null || true)"
fi

python3 - "$ROOT" "$ENV_NAME" "$STORE" "$TIMEOUT" "$OUT" "$REPO" "$REPO_COMMIT" \
  "$BACKEND" "$MICROVM_IMAGE" "$MICROVM_ROOTFS_IMAGE" "$MICROVM_MODE" <<'PY'
import json, os, re, signal, subprocess, sys, time

(root, env_name, store, timeout_s, out_path, repo, repo_commit,
 backend, microvm_image, microvm_rootfs_image, microvm_mode) = sys.argv[1:12]
timeout_s = float(timeout_s)
if backend == "microvm":
    # The microVM shadows $HOME with the ephemeral data image, so the guest
    # script must live in the labeled rootfs prefix (injected with --extra).
    guest_script = "/data/data/com.termux/files/usr/bin/trvm-nix-functional.sh"
    cli = os.path.join(root, "termux")
    cmd = [sys.executable, os.path.join(root, "microvm", "run-microvm.py"),
           "--image", microvm_image, "--rootfs-image", microvm_rootfs_image,
           "--mode", microvm_mode, "--timeout", str(int(timeout_s)),
           "--network", "--", "bash", guest_script]
else:
    guest_script = "/data/data/com.termux/files/home/trvm-nix-functional.sh"
    cli = os.path.join(root, "termux")
    cmd = [cli, "run", "--env", env_name, "--backend", "proot", "--",
           "bash", guest_script]
env = dict(os.environ)
env["TERMUX_RUNTIME_STORE"] = store
env.setdefault("TERMUX_RUNTIME_ENV_TIMEOUT", str(int(timeout_s)))
t0 = time.monotonic()
timed_out = False
p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                     text=True, env=env, start_new_session=True)
wait_timeout = timeout_s + 90 if backend == "microvm" else timeout_s
try:
    stdout, stderr = p.communicate(timeout=wait_timeout)
    rc = p.returncode
except subprocess.TimeoutExpired:
    timed_out = True
    try:
        os.killpg(p.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    try:
        stdout, stderr = p.communicate(timeout=10)
    except Exception:
        stdout, stderr = "", ""
    rc = 124
elapsed = round(time.monotonic() - t0, 1)
m = re.search(r"RESULTADO: PASS=(\d+) FAIL=(\d+)", stdout or "")
passed = int(m.group(1)) if m else 0
failed = int(m.group(2)) if m else 0
ok = (not timed_out and rc == 0 and m is not None and failed == 0 and passed >= 10)
report = {
    "env": env_name,
    "backend": backend,
    "rc": rc,
    "timed_out": timed_out,
    "elapsed_s": elapsed,
    "passed": passed,
    "failed": failed,
    "ok": ok,
    "result_line": m.group(0) if m else None,
    "termux_nix_repo": repo,
    "termux_nix_repo_commit": repo_commit,
    "stdout_tail": (stdout or "").splitlines()[-200:],
    "stderr_tail": (stderr or "").splitlines()[-40:],
}
if out_path:
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w") as fh:
        json.dump(report, fh, indent=2, sort_keys=True)
        fh.write("\n")
for line in (stdout or "").splitlines():
    if line.startswith(("PASS:", "FAIL:", "== ", "RESULTADO:")):
        print(line)
if not ok:
    if m is None:
        print("FAIL: guest functional script produced no RESULTADO line", file=sys.stderr)
    for line in (stderr or "").splitlines()[-10:]:
        print("stderr:", line, file=sys.stderr)
print(f"termux-nix functional: ok={ok} rc={rc} passed={passed} failed={failed} elapsed={elapsed}s")
sys.exit(0 if ok else 1)
PY

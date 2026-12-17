#!/usr/bin/env bash
# Host wrapper for the real termux-nix functional acceptance suite.
# Copies tests/nix/guest_functional.sh into the prepared environment rootfs and
# runs it through `termux run --env NAME --backend proot`, parsing PASS/FAIL
# evidence into a JSON report. Requires the environment prepared by
# scripts/prepare-nix-rootfs.py (release bootstrap m13 or newer).
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ENV_NAME="termux-nix"
REPO=""
OUT=""
TIMEOUT=1800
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
    *) echo "usage: test_nix_runtime.sh [--env NAME] [--termux-nix-repo DIR] [--out JSON] [--timeout S]" >&2; exit 2;;
  esac
done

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
mkdir -p "$ROOTFS/data/com.termux/files/home"
cp -f "$GUEST_SRC" "$ROOTFS/data/com.termux/files/home/trvm-nix-functional.sh"
chmod 755 "$ROOTFS/data/com.termux/files/home/trvm-nix-functional.sh"

REPO_COMMIT=""
if [ -n "$REPO" ] && [ -d "$REPO/.git" ]; then
  REPO_COMMIT="$(git -C "$REPO" rev-parse HEAD 2>/dev/null || true)"
fi

python3 - "$ROOT" "$ENV_NAME" "$STORE" "$TIMEOUT" "$OUT" "$REPO" "$REPO_COMMIT" <<'PY'
import json, os, re, signal, subprocess, sys, time

root, env_name, store, timeout_s, out_path, repo, repo_commit = sys.argv[1:8]
timeout_s = float(timeout_s)
cli = os.path.join(root, "termux")
cmd = [cli, "run", "--env", env_name, "--backend", "proot", "--",
       "bash", "/data/data/com.termux/files/home/trvm-nix-functional.sh"]
env = dict(os.environ)
env["TERMUX_RUNTIME_STORE"] = store
env.setdefault("TERMUX_RUNTIME_ENV_TIMEOUT", str(int(timeout_s)))
t0 = time.monotonic()
timed_out = False
p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                     text=True, env=env, start_new_session=True)
try:
    stdout, stderr = p.communicate(timeout=timeout_s)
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
    "backend": "proot",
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

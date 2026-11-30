#!/usr/bin/env bash
set -euo pipefail

TMPDIR=${TMPDIR:-/tmp}
export TMPDIR
mkdir -p "$TMPDIR"
test -d "$TMPDIR" && test -w "$TMPDIR"

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../../.." && pwd)
PROOT=${PROOT:-$REPO_ROOT/src/proot}

if [[ ! -x "$PROOT" ]]; then
	echo "SKIP: proot is unavailable at $PROOT"
	exit 0
fi

python3 - "$PROOT" "$TMPDIR" <<'PY'
import os
import signal
import shutil
import subprocess
import sys

proot, tmpdir = map(os.path.abspath, sys.argv[1:])
true = shutil.which('true')
if true is None:
    raise SystemExit('SKIP: host true executable not found')
command = [proot, '-r', '/', '-w', '/', '--kill-on-exit', true]
for _ in range(2):
    command = [proot, '-r', '/', '-w', '/', '--kill-on-exit', *command]
env = dict(os.environ, TMPDIR=tmpdir, PROOT_TMP_DIR=tmpdir, PROOT_RUNTIME_DIR=tmpdir)
process = subprocess.Popen(command, env=env, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, start_new_session=True)
try:
    stdout, stderr = process.communicate(timeout=20)
except subprocess.TimeoutExpired:
    os.killpg(process.pid, signal.SIGKILL)
    stdout, stderr = process.communicate()
    sys.stderr.write(stderr.decode(errors='replace'))
    raise SystemExit('FAIL: three nested PRoot processes did not finish within 20 seconds')
if process.returncode != 0:
    sys.stderr.write(stderr.decode(errors='replace'))
    raise SystemExit(f'FAIL: nested PRoot returned {process.returncode}')
sys.stdout.write(stdout.decode(errors='replace'))
print('PASS: three nested PRoot processes exit cleanly')
PY

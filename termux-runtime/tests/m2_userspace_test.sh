#!/bin/bash
# Milestone 2: meaningful workloads with genuine Termux userspace (namespace backend).
# Installs python, git, openssl, sqlite, make via apt (Milestone 3 groundwork), then runs real work.
set -uo pipefail
R=/home/z/my-project/work/termux-docker/rootfs
WS=/home/z/my-project
mkdir -p "$R/host" "$R/proc" "$R/sys" "$R/dev" "$R/etc"
touch "$R/etc/resolv.conf"

PREFIX=/data/data/com.termux/files/usr
export SHIM_SO=/home/z/my-project/work/termux-runtime/src/libuidshim.so

run_in_ns() {
  unshare --user --map-root-user --mount -- bash -s -- "$1" <<EOF
set -uo pipefail
R="$R"
mount --rbind "$WS" "\$R/host"
mount --rbind /proc "\$R/proc"
mount --rbind /sys  "\$R/sys"
mount --rbind /dev  "\$R/dev"
mount --bind /etc/resolv.conf "\$R/etc/resolv.conf"
mount --bind /etc/hosts "\$R/etc/hosts" 2>/dev/null || true
env PATH=$PREFIX/bin HOME=/data/data/com.termux/files/home TMPDIR=$PREFIX/tmp PREFIX=$PREFIX TERM=xterm \
  /usr/sbin/chroot "\$R" $PREFIX/bin/bash -c "\$1" </dev/null
EOF
}

echo "=== M2.0: install python, git, openssl-tool, sqlite, make ==="
run_in_ns "
  cp $SHIM_SO \$PREFIX/lib/libuidshim.so 2>/dev/null || true
  LD_PRELOAD=\$PREFIX/lib/libuidshim.so DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends python git openssl-tool sqlite make 2>&1 | tail -3
" || echo "install step reported issues"

echo
echo "=== M2.1: python — compute + file I/O workload ==="
cat > "$WS/work/m2_python_work.py" <<'PY'
import hashlib, json
data = [i * i for i in range(1, 10001)]
digest = hashlib.sha256(json.dumps(data).encode()).hexdigest()[:16]
open("/host/work/m2_python_out.json", "w").write(json.dumps({"count": len(data), "sum": sum(data), "digest": digest}))
print("python-work-ok", sum(data) > 0)
PY
run_in_ns "python /host/work/m2_python_work.py" && echo "python output: $(cat "$WS/work/m2_python_out.json" 2>/dev/null)"

echo
echo "=== M2.2: git — init/commit/log in host workspace ==="
rm -rf "$WS/work/m2_repo"; mkdir -p "$WS/work/m2_repo"; echo "termux git test" > "$WS/work/m2_repo/file.txt"
run_in_ns "
  git config --global user.email t@t.local; git config --global user.name T
  cd /host/work/m2_repo && git init -q . && git add -A && git commit -qm 'commit-from-termux-git' && git log --oneline | head -2 && git status --porcelain | wc -l
"

echo
echo "=== M2.3: openssl + sqlite ==="
run_in_ns "
  echo -n termux-runtime | openssl dgst -sha256 | head -1
  sqlite3 /host/work/m2.db 'CREATE TABLE t(x INTEGER); INSERT INTO t VALUES (41),(1); SELECT SUM(x) FROM t;' 2>&1
"

echo
echo "=== M2.4: make-based build with Termux make ==="
mkdir -p "$WS/work/m2_build"
printf 'hello: hello.c\n\t$(CC) -O2 -o hello hello.c\n' > "$WS/work/m2_build/Makefile"
cat > "$WS/work/m2_build/hello.c" <<'HC'
#include <stdio.h>
int main(void){ printf("built-by-termux-make\n"); return 0; }
HC
run_in_ns "cd /host/work/m2_build && make && ./hello && file ./hello 2>/dev/null || ls -la hello"
echo "(note: compiled binary is Bionic-linked; runs inside the runtime)"

echo
echo "M2-DONE"

#!/bin/bash
# Cross-backend benchmarks: namespace vs PRoot vs host-native.
# Measures: cold startup, namespace setup-only cost, guest-side process spawn,
# filesystem stat+read/listdir throughput, apt install latency.
#
# Prerequisites: `termux setup` provisioned the runtime store, and a native
# proot build exists (see proot-termux proot/scripts/build-native.sh).
# Optional env overrides:
#   TERMUX_RUNTIME_STORE (default ~/.termux-runtime)
#   TERMUX_RUNTIME_WS    host workspace bound at /host (default: current dir)
#   PROOT_BIN            path to a native proot build (default: store runtime)
# Raw results are appended to $OUTCSV (CSV, microseconds).
set -uo pipefail
STORE="${TERMUX_RUNTIME_STORE:-$HOME/.termux-runtime}"
R="$STORE/rootfs"
WS="${TERMUX_RUNTIME_WS:-$(pwd)}"
B="${BENCH_DIR:-$STORE/bench}"
PROOT="${PROOT_BIN:-$STORE/runtime/bin/proot}"
TALLOC_DIR="${TALLOC_LIB_DIR:-$STORE/runtime/lib}"
PREFIX=/data/data/com.termux/files/usr
OUTCSV="$B/results.csv"
mkdir -p "$B"; : > "$OUTCSV"

ns_session() {  # ns_session "<cmd inside guest>" — one fresh namespace per call (cold)
  unshare --user --map-root-user --mount -- bash -c "
    R='$R'
    mount --rbind '$WS' \"\$R/host\"; mount --rbind /proc \"\$R/proc\"
    mount --rbind /sys \"\$R/sys\"; mount --rbind /dev \"\$R/dev\"
    mount --bind /etc/resolv.conf \"\$R/etc/resolv.conf\"
    env PATH=$PREFIX/bin HOME=/data/data/com.termux/files/home TMPDIR=$PREFIX/tmp \\
      /usr/sbin/chroot \"\$R\" $PREFIX/bin/bash -c '$1'
  " </dev/null 2>/dev/null
}

proot_session() {  # one fresh proot per call (cold)
  env -i LD_LIBRARY_PATH="$TALLOC_DIR" \
    PATH="$PREFIX/bin:/usr/bin:/bin" \
    "$PROOT" -0 -R "$R" -b /proc -b /dev -b "$WS:/host" \
    $PREFIX/bin/bash -c "$1" </dev/null 2>/dev/null
}

# persistent namespace (warm model): create once, feed commands via bash stdin
start_persistent_ns() {
  unshare --user --map-root-user --mount -- bash -c "
    R='$R'
    mount --make-rprivate /
    mount --rbind '$WS' \"\$R/host\"; mount --rbind /proc \"\$R/proc\"
    mount --rbind /sys \"\$R/sys\"; mount --rbind /dev \"\$R/dev\"
    mount --bind /etc/resolv.conf \"\$R/etc/resolv.conf\"
    exec env PATH=$PREFIX/bin HOME=/data/data/com.termux/files/home TMPDIR=$PREFIX/tmp \\
      /usr/sbin/chroot \"\$R\" $PREFIX/bin/bash
  " 2>/dev/null
}

median() { awk '{a[NR]=$1} END{n=asort(a); print (n%2)? a[int(n/2)+1] : (a[n/2]+a[n/2+1])/2}' "$1" 2>/dev/null || sort -g "$1" | awk '{a[NR]=$1} END{print a[int(NR/2)+1]}'; }

record() { echo "$1" >> "$OUTCSV"; }

echo "=== B1: cold startup (fresh env per invocation, exec guest /bin/true) ==="
# host native reference
for i in 1 2 3 4 5 6 7 8 9 10; do
  t0=$(date +%s%N); /bin/true; t1=$(date +%s%N)
  echo $(( (t1-t0)/1000 )) >> "$B/b1_native.csv"
done
record "B1-cold-startup-us,native-host,$(median "$B/b1_native.csv")"
for i in $(seq 1 10); do
  t0=$(date +%s%N); ns_session "true"; t1=$(date +%s%N)
  echo $(( (t1-t0)/1000 )) >> "$B/b1_ns.csv"
done
record "B1-cold-startup-us,namespace,$(median "$B/b1_ns.csv")"
for i in $(seq 1 10); do
  t0=$(date +%s%N); proot_session "true"; t1=$(date +%s%N)
  echo $(( (t1-t0)/1000 )) >> "$B/b1_proot.csv"
done
record "B1-cold-startup-us,proot,$(median "$B/b1_proot.csv")"

echo "=== B2: namespace setup-only cost (amortizable via persistent sessions) ==="
t0=$(date +%s%N)
unshare --user --map-root-user --mount -- bash -c "
  mount --make-rprivate /
  mount --rbind '$WS' '$R/host'; mount --rbind /proc '$R/proc'
  mount --rbind /sys '$R/sys'; mount --rbind /dev '$R/dev'
  mount --bind /etc/resolv.conf '$R/etc/resolv.conf'
" </dev/null
t1=$(date +%s%N)
record "B2-ns-setup-only-us,persistent-ns,$(( (t1-t0)/1000 ))"

echo "=== B3: guest-side process spawn (50x guest true within one session) ==="
SPAWN='for i in $(seq 1 50); do true; done'
# native host reference
t0=$(date +%s%N); bash -c "for i in \$(seq 1 50); do /bin/true; done"; t1=$(date +%s%N)
record "B3-spawn-50x-us,native-host,$(( (t1-t0)/1000 ))"
t0=$(date +%s%N); ns_session "$SPAWN"; t1=$(date +%s%N)
record "B3-spawn-50x-us,namespace,$(( (t1-t0)/1000 ))"
t0=$(date +%s%N); proot_session "$SPAWN"; t1=$(date +%s%N)
record "B3-spawn-50x-us,proot,$(( (t1-t0)/1000 ))"
# (warm spawn inside a persistent session is amortized by 'termux shell'; see docs)

echo "=== B4: filesystem workload in guest (python stat/read/listdir) ==="
mkdir -p "$B"
cat > "$B/fs_bench.py" <<'PY'
import os, time
P = "/data/data/com.termux/files/usr/bin/bash"
F = "/data/data/com.termux/files/usr/etc/apt/sources.list"
t0 = time.perf_counter()
for _ in range(500):
    os.stat(P)
t1 = time.perf_counter()
for _ in range(50):
    with open(F, "rb") as fh:
        fh.read()
t2 = time.perf_counter()
t3 = time.perf_counter()
for _ in range(50):
    os.listdir("/data/data/com.termux/files/usr/bin")
t4 = time.perf_counter()
print(f"stat_us={(t1-t0)/500*1e6:.2f};read_us={(t2-t1)/50*1e6:.2f};listdir_us={(t4-t3)/50*1e6:.2f}")
PY
run_in_ns() {
  unshare --user --map-root-user --mount -- bash -c "
    R='$R'
    mount --rbind '$WS' \"\$R/host\"; mount --rbind /proc \"\$R/proc\"; mount --rbind /dev \"\$R/dev\"
    env PATH=$PREFIX/bin HOME=/data/data/com.termux/files/home /usr/sbin/chroot \"\$R\" $PREFIX/bin/python '$1'
  " </dev/null 2>/dev/null
}
echo "namespace backend:"
run_in_ns /host/work/bench/fs_bench.py
echo "proot backend:"
proot_session "$PREFIX/bin/python /host/work/bench/fs_bench.py"
echo "host-native reference (same underlying files via host path):"
ROOTFS_HOST="$R" python3 - <<'PY'
import os, time
RH = os.environ["ROOTFS_HOST"]
P = RH + "/data/data/com.termux/files/usr/bin/bash"
F = RH + "/data/data/com.termux/files/usr/etc/apt/sources.list"
t0 = time.perf_counter()
for _ in range(500):
    os.stat(P)
t1 = time.perf_counter()
for _ in range(50):
    with open(F, "rb") as fh:
        fh.read()
t2 = time.perf_counter()
t3 = time.perf_counter()
for _ in range(50):
    os.listdir(RH + "/data/data/com.termux/files/usr/bin")
t4 = time.perf_counter()
print(f"stat_us={(t1-t0)/500*1e6:.2f};read_us={(t2-t1)/50*1e6:.2f};listdir_us={(t4-t3)/50*1e6:.2f}")
PY

echo "=== B5: apt-get install latency (small package, namespace backend) ==="
t0=$(date +%s%N)
ns_session "LD_PRELOAD=$PREFIX/lib/libuidshim.so DEBIAN_FRONTEND=noninteractive apt-get install -y cowsay >/dev/null 2>&1 && echo cowsay-installed"
t1=$(date +%s%N)
record "B5-apt-install-us,namespace,$(( (t1-t0)/1000 ))"

echo
echo "=== RESULTS (results.csv) ==="
cat "$OUTCSV"
echo "BENCH-DONE"

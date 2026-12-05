#!/bin/bash
# Milestone 1 validation: genuine Termux vim — namespace backend + PRoot backend.
# Tests: ELF identity, non-interactive edit of host files, config loading, child processes.
set -uo pipefail
R=/home/z/my-project/work/termux-docker/rootfs
WS=/home/z/my-project
OUT="$WS/work/m1"
mkdir -p "$OUT" "$R/host" "$R/proc" "$R/sys" "$R/dev" "$R/etc"
touch "$R/etc/resolv.conf"
rm -f "$OUT"/*

echo "=== M1.0: ELF identity of installed vim (host-side) ==="
VIMBIN="$R/data/data/com.termux/files/usr/libexec/vim/vim"
file "$VIMBIN"
readelf -l "$VIMBIN" | rg 'interpreter' | head -1
readelf -d "$VIMBIN" | rg 'NEEDED' | head -6

ns_run() {
  timeout 90 unshare --user --map-root-user --mount -- bash -s -- "$1" <<EOF
set -uo pipefail
R="$R"
mount --rbind "$WS" "\$R/host"
mount --rbind /proc "\$R/proc"
mount --rbind /sys  "\$R/sys"
mount --rbind /dev  "\$R/dev"
PREFIX=/data/data/com.termux/files/usr
env PATH=\$PREFIX/bin HOME=/data/data/com.termux/files/home TMPDIR=\$PREFIX/tmp PREFIX=\$PREFIX SHELL=\$PREFIX/bin/bash TERM=xterm \\
  /usr/sbin/chroot "\$R" \$PREFIX/bin/bash -c "\$1" </dev/null
EOF
}

echo
echo "=== M1.1: vim --version (genuine Termux vim, namespace backend) ==="
ns_run 'vim --version | head -4' || echo "FAIL M1.1"

echo
echo "=== M1.2: non-interactive editing of a HOST file ==="
echo "placeholder" > "$OUT/hostfile.txt"
ns_run "vim -es -c 'call setline(1,\"edited-by-genuine-termux-vim\")' -c 'wq' /host/work/m1/hostfile.txt" && echo "host file now: $(cat "$OUT/hostfile.txt")"

echo
echo "=== M1.3: configuration loading (.vimrc in Termux home) ==="
cat > "$R/data/data/com.termux/files/home/.vimrc" <<'VRC'
let g:termux_runtime_config_marker = 1
set number
VRC
ns_run "vim -es -c 'call writefile([exists(\"g:termux_runtime_config_marker\") ? \"config-loaded-via-vimrc\" : \"no-config\"], \"/host/work/m1/config.marker\")' -c 'qall!' /host/work/m1/empty.txt"
[ -f "$OUT/config.marker" ] && echo "config marker: $(cat "$OUT/config.marker")" || echo "config marker MISSING"

echo
echo "=== M1.4: child process execution from vim (:r !cmd) ==="
ns_run "vim -es -c 'silent !/data/data/com.termux/files/usr/bin/echo child-proc-ok > /host/work/m1/child.out' -c 'qall!'" 
[ -f "$OUT/child.out" ] && echo "child output: $(cat "$OUT/child.out")" || echo "child exec MISSING"

echo
echo "=== M1.5: same genuine vim under PRoot backend (Experiment D) ==="
export LD_LIBRARY_PATH=/home/z/my-project/work/local/lib
PROOT=/home/z/my-project/work/proot-termux/proot/src/proot
rm -f "$OUT/prootfile.txt"; echo "placeholder" > "$OUT/prootfile.txt"
env -i LD_LIBRARY_PATH=/home/z/my-project/work/local/lib PATH="$R/data/data/com.termux/files/usr/bin:/usr/bin:/bin" \
  timeout 60 "$PROOT" -0 -R "$R" -b /proc -b /dev -b "$WS:/host" \
  /data/data/com.termux/files/usr/bin/bash -c \
  "vim -es -c 'call setline(1,\"edited-under-proot-backend\")' -c 'wq' /host/work/m1/prootfile.txt; echo PEXIT=\$?" </dev/null \
  && echo "proot backend result: $(cat "$OUT/prootfile.txt")"

echo
echo "M1-DONE"

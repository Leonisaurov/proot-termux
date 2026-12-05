#!/bin/bash
# Experiment C3: root-mapped namespace + uid shim → genuine apt package operations.
set -euo pipefail
R=/home/z/my-project/work/termux-docker/rootfs
WS=/home/z/my-project
SHIM=/home/z/my-project/work/termux-runtime/src/libuidshim.so
mkdir -p "$R/host" "$R/proc" "$R/sys" "$R/dev" "$R/etc"
touch "$R/etc/resolv.conf"

unshare --user --map-root-user --mount -- bash -s <<EOF
set -uo pipefail
R="$R"
mount --rbind "$WS" "\$R/host"
mount --rbind /proc "\$R/proc"
mount --rbind /sys  "\$R/sys"
mount --rbind /dev  "\$R/dev"
mount --bind /etc/resolv.conf "\$R/etc/resolv.conf"
mount --bind /etc/hosts "\$R/etc/hosts" 2>/dev/null || true

PREFIX=/data/data/com.termux/files/usr
mkdir -p "\$R/data/data/com.termux/files/usr/tmp" "\$R/data/data/com.termux/files/home"
env PATH=\$PREFIX/bin HOME=\$PREFIX/home TMPDIR=\$PREFIX/tmp PREFIX=\$PREFIX SHELL=\$PREFIX/bin/bash TERM=\${TERM:-xterm-256color} \\
  /usr/sbin/chroot "\$R" \$PREFIX/bin/bash -c '
    set -o pipefail
    echo "uid seen by apt (with shim): "
    LD_PRELOAD=\$PREFIX/lib/libuidshim.so id -u || echo "id failed"
    cp /host/work/termux-runtime/src/libuidshim.so \$PREFIX/lib/libuidshim.so
    echo "== apt-get update =="
    LD_PRELOAD=\$PREFIX/lib/libuidshim.so apt-get update 2>&1 | tail -3
    echo "== apt-get install vim =="
    LD_PRELOAD=\$PREFIX/lib/libuidshim.so DEBIAN_FRONTEND=noninteractive apt-get install -y vim 2>&1 | tail -8
    echo "== identity of installed vim =="
    ls -la \$PREFIX/bin/vim 2>/dev/null || echo "vim not installed"
  '
echo "APT-FLOW-OK"
EOF

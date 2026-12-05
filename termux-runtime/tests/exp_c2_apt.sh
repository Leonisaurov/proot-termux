#!/bin/bash
# Experiment C2: non-root namespace (Termux app-uid 10001) + genuine apt package operations.
set -euo pipefail
R=/home/z/my-project/work/termux-docker/rootfs
WS=/home/z/my-project
mkdir -p "$R/host" "$R/proc" "$R/sys" "$R/dev" "$R/etc"
touch "$R/etc/resolv.conf"

unshare --user --mount -- bash -s <<EOF
set -euo pipefail
# Map namespace uid/gid to Termux-app-style uid 10001 (creator single-line rule)
echo '10001 1001 1' > /proc/self/uid_map
echo 'deny' > /proc/self/setgroups
echo '10001 1001 1' > /proc/self/gid_map
id
R="$R"
mount --rbind "$WS" "\$R/host"
mount --rbind /proc "\$R/proc"
mount --rbind /sys  "\$R/sys"
mount --rbind /dev  "\$R/dev"
mount --bind /etc/resolv.conf "\$R/etc/resolv.conf"
mount --bind /etc/hosts "\$R/etc/hosts" 2>/dev/null || true

export PATH=/data/data/com.termux/files/usr/bin
export HOME=/data/data/com.termux/files/home
export TMPDIR=/data/data/com.termux/files/usr/tmp
export PREFIX=/data/data/com.termux/files/usr
export SHELL=\$PREFIX/bin/bash
mkdir -p "\$TMPDIR" "\$HOME"

chroot "\$R" /usr/bin/env -i PATH=\$PATH HOME=\$HOME TMPDIR=\$TMPDIR PREFIX=\$PREFIX SHELL=\$SHELL TERM=\${TERM:-xterm-256color} \\
  /data/data/com.termux/files/usr/bin/bash -c '
    set -o pipefail
    echo "== uid inside namespace =="; id
    echo "== apt update (real package repo) =="
    apt-get update 2>&1 | tail -3
    echo "== apt install vim =="
    DEBIAN_FRONTEND=noninteractive apt-get install -y vim 2>&1 | tail -6
    echo "== vim is genuine? =="
    file \$PREFIX/bin/vim 2>/dev/null || readelf -l \$PREFIX/bin/vim 2>/dev/null | head -3
  '
echo "APT-OK"
EOF

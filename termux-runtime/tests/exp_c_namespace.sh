#!/bin/bash
# Experiment C: unprivileged namespace backend for native Termux execution.
# Kernel loads Bionic ELFs natively (PT_INTERP=/system/bin/linker64 exists in namespace).
# No ptrace, no syscall translation, no Docker.
set -euo pipefail
R=/home/z/my-project/work/termux-docker/rootfs
WS=/home/z/my-project

mkdir -p "$R/host" "$R/proc" "$R/sys" "$R/dev" "$R/etc"
# resolv.conf target must exist for bind
touch "$R/etc/resolv.conf"

unshare --user --map-root-user --mount -- bash -s <<EOF
set -euo pipefail
R="$R"
WS="$WS"

# Lite-mode host integration: workspace visible inside, real proc/sys/dev from host kernel
mount --rbind "$WS" "\$R/host"
mount --rbind /proc "\$R/proc"
mount --rbind /sys  "\$R/sys"
mount --rbind /dev  "\$R/dev"
mount --bind /etc/resolv.conf "\$R/etc/resolv.conf"
mount --bind /etc/hosts "\$R/etc/hosts" 2>/dev/null || true

echo "== C1: kernel-native exec of genuine Termux bash (no linker invocation) =="
chroot "\$R" /data/data/com.termux/files/usr/bin/bash -c 'export PATH=/data/data/com.termux/files/usr/bin:\$PATH; echo hello-from-native-bionic-bash; echo bash=\$BASH_VERSION; uname -m; cd /host && pwd'

echo
echo "== C2: TERMUX_PREFIX absolute paths resolve =="
chroot "\$R" /data/data/com.termux/files/usr/bin/bash -c 'export PATH=/data/data/com.termux/files/usr/bin:\$PATH; ls /data/data/com.termux/files/usr/bin | head -3; test -x /system/bin/linker64 && echo linker64-present'

echo
echo "== C3: coreutils workload (real files in host workspace) =="
echo "termux test line" > /tmp/c3test.txt
chroot "\$R" /data/data/com.termux/files/usr/bin/bash -c 'export PATH=/data/data/com.termux/files/usr/bin:\$PATH; ls /host | head -4; ls /host/work | head -4'
echo "C3-note: /host is the live host tree"

echo
echo "== C4: shebang handling (Termux-style script) =="
mkdir -p /tmp/c4
cat > "$WS/c4script.sh" <<'EOS'
#!/data/data/com.termux/files/usr/bin/sh
echo shebang-ok, running under \$0=\$0
EOS
chmod +x "$WS/c4script.sh"
chroot "\$R" /host/c4script.sh 2>&1 || chroot "\$R" /data/data/com.termux/files/usr/bin/sh /host/c4script.sh

echo
echo "== C5: networking (DNS + HTTPS via genuine Termux curl?) =="
command -v curl >/dev/null && { chroot "\$R" /data/data/com.termux/files/usr/bin/bash -c 'export PATH=/data/data/com.termux/files/usr/bin:\$PATH HOME=/data/data/com.termux/files/home TMPDIR=/data/data/com.termux/files/usr/tmp; timeout 15 curl -sI https://example.com 2>&1 | head -2' || echo "curl test failed"; }

echo
echo "== C6: package manager present =="
chroot "\$R" /data/data/com.termux/files/usr/bin/bash -c 'export PATH=/data/data/com.termux/files/usr/bin:\$PATH; command -v apt && apt --version 2>/dev/null | head -1 || dpkg --version | head -1'

echo
echo "EXPERIMENT-C-OK"
EOF

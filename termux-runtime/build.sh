#!/bin/bash
# Build the Termux Runtime low-level components (no root required).
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p src
gcc -O2 -Wall -o src/termux-exec-ns src/termux-exec-ns.c
gcc -O2 -Wall -Wextra -o src/termux-seccomp src/termux-seccomp.c
gcc -shared -fPIC -nostdlib -O2 -o src/libuidshim.so src/uid_shim.c
gcc -O2 -Wall -Wextra -o src/termux-landlock src/termux-landlock.c
gcc -O2 -Wall -Wextra -o src/termux-context src/termux-context.c src/termux-context-core.c
echo "built: src/termux-exec-ns, src/termux-seccomp, src/libuidshim.so, src/termux-landlock, src/termux-context"
# Optional: Bionic simulated libselinux preload shim (requires Android NDK).
if bash scripts/build-selinux-shim.sh >/dev/null 2>&1; then
  echo "built: src/libtermux-selinux-sim-*.so (optional SELinux context shim)"
else
  echo "skipped: optional SELinux context shim (Android NDK not found; run scripts/build-selinux-shim.sh)"
fi
# Optional: userspace SELinux policy evaluator (requires libsepol in prefix).
selinux_prefix="${SELINUX_PREFIX:-$HOME/Develop/.tmp/selinux-prefix}"
if [ -f "$selinux_prefix/include/sepol/policydb/services.h" ] && [ -f "$selinux_prefix/lib/libsepol.a" ]; then
  if bash scripts/build-selinux-evaluator.sh --prefix "$selinux_prefix"; then
    echo "built: src/termux-selinux (optional SELinux evaluator)"
  else
    echo "warning: skipped optional SELinux evaluator (build failed)" >&2
  fi
else
  echo "skipped: optional SELinux evaluator (libsepol prefix not found at $selinux_prefix; run scripts/build-selinux-tools.sh)"
fi

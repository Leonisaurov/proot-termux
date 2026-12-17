#!/bin/bash
# Build the Termux Runtime low-level components (no root required).
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p src
gcc -O2 -Wall -o src/termux-exec-ns src/termux-exec-ns.c
gcc -O2 -Wall -Wextra -o src/termux-seccomp src/termux-seccomp.c
gcc -shared -fPIC -nostdlib -O2 -o src/libuidshim.so src/uid_shim.c
gcc -O2 -Wall -Wextra -o src/termux-landlock src/termux-landlock.c
echo "built: src/termux-exec-ns, src/termux-seccomp, src/libuidshim.so, src/termux-landlock"

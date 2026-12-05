#!/bin/bash
# Build the Termux Runtime low-level components (no root required).
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p src
gcc -O2 -Wall -o src/termux-exec-ns src/termux-exec-ns.c
gcc -shared -fPIC -nostdlib -O2 -o src/libuidshim.so src/uid_shim.c
echo "built: src/termux-exec-ns, src/libuidshim.so"

#!/bin/bash
# Build termux-selinux (the userspace SELinux policy evaluator).
#
# Requires libsepol built by scripts/build-selinux-tools.sh in a prefix
# (default: $HOME/Develop/.tmp/selinux-prefix). Only libsepol is linked; no
# libselinux and no global installation are involved.
#
# Usage:
#   build-selinux-evaluator.sh [--prefix DIR] [--output FILE]
set -euo pipefail

cd "$(dirname "$0")/.."

PREFIX="${SELINUX_PREFIX:-$HOME/Develop/.tmp/selinux-prefix}"
OUTPUT="src/termux-selinux"

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix)
            [ $# -ge 2 ] || { echo "error: --prefix needs a directory" >&2; exit 2; }
            PREFIX="$2"; shift 2 ;;
        --prefix=*) PREFIX="${1#--prefix=}"; shift ;;
        --output)
            [ $# -ge 2 ] || { echo "error: --output needs a path" >&2; exit 2; }
            OUTPUT="$2"; shift 2 ;;
        --output=*) OUTPUT="${1#--output=}"; shift ;;
        -h|--help) sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "error: unknown argument: $1" >&2; exit 2 ;;
    esac
done

command -v gcc >/dev/null 2>&1 || { echo "error: gcc not found" >&2; exit 1; }
[ -f "$PREFIX/include/sepol/policydb/services.h" ] ||
    { echo "error: libsepol headers not found in $PREFIX; run scripts/build-selinux-tools.sh first" >&2; exit 1; }
[ -f "$PREFIX/lib/libsepol.a" ] ||
    { echo "error: $PREFIX/lib/libsepol.a not found; run scripts/build-selinux-tools.sh first" >&2; exit 1; }

mkdir -p "$(dirname "$OUTPUT")"
gcc -O2 -Wall -Wextra -std=c11 \
    -I"$PREFIX/include" \
    src/termux-selinux.c \
    -L"$PREFIX/lib" -l:libsepol.a \
    -o "$OUTPUT"
echo "built: $OUTPUT (prefix=$PREFIX)"

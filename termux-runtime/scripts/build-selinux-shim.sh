#!/bin/bash
# Build the per-architecture Bionic simulated libselinux preload shim
# (libtermux-selinux-sim-<arch>.so) used by the fast backend's
# --selinux simulated mode. Requires an Android NDK; outputs are build
# artifacts (not committed) like libbionic-compat-*.so.
set -euo pipefail
cd "$(dirname "$0")/.."
ndk="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-${NDK:-}}}"
while [ $# -gt 0 ]; do
  case "$1" in
    --ndk) ndk="${2:-}"; shift 2;;
    --ndk=*) ndk="${1#--ndk=}"; shift;;
    *) echo "unknown argument: $1" >&2; exit 2;;
  esac
done
if [ -z "$ndk" ] || [ ! -d "$ndk" ]; then
  for candidate in "$HOME"/opt/android-sdk/ndk/* "$HOME"/Android/Sdk/ndk/*; do
    [ -d "$candidate" ] && ndk="$candidate"
  done
fi
[ -n "$ndk" ] && [ -d "$ndk" ] || { echo "error: Android NDK not found" >&2; exit 1; }
prebuilt="$(find "$ndk/toolchains/llvm/prebuilt" -mindepth 1 -maxdepth 1 -type d | head -1)"
clang="$prebuilt/bin/clang"
sysroot="$prebuilt/sysroot"
[ -x "$clang" ] || { echo "error: missing $clang" >&2; exit 1; }
declare -A triple=([aarch64]=aarch64-linux-android24 [arm]=armv7a-linux-androideabi24 [i686]=i686-linux-android24 [x86_64]=x86_64-linux-android24)
for arch in aarch64 arm i686 x86_64; do
  "$clang" --target="${triple[$arch]}" --sysroot="$sysroot" \
    -shared -fPIC -O2 -Wall -Wextra \
    -Wl,--no-undefined -Wl,-soname,libtermux-selinux-sim.so \
    -o "src/libtermux-selinux-sim-$arch.so" \
    src/selinux-shim.c src/termux-context-core.c
  echo "built: src/libtermux-selinux-sim-$arch.so"
done

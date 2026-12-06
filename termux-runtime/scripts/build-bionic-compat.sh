#!/bin/bash
# Build the per-architecture Bionic compatibility shims (LIBC_R symbols).
#
# The Android system libraries in the Termux OCI rootfs are from Android 9 and
# lack libc symbols that current Termux packages reference under the LIBC_R
# version. src/bionic-compat.c re-exports them from the NDK's LLVM libunwind.a.
#
# Requires an Android NDK. Pass --ndk PATH or set ANDROID_NDK_HOME.
set -euo pipefail

cd "$(dirname "$0")/.."

ndk="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-${NDK:-}}}"
ndk_explicit=0
while [ $# -gt 0 ]; do
  case "$1" in
    --ndk) ndk="${2:-}"; ndk_explicit=1; shift 2;;
    --ndk=*) ndk="${1#--ndk=}"; ndk_explicit=1; shift;;
    -h|--help) sed -n '2,9p' "$0"; exit 0;;
    *) echo "unknown argument: $1" >&2; exit 2;;
  esac
done
if [ "$ndk_explicit" = 1 ] && { [ -z "$ndk" ] || [ ! -d "$ndk" ]; }; then
  echo "error: --ndk is not a directory: $ndk" >&2
  exit 1
fi
if [ -z "$ndk" ] || [ ! -d "$ndk" ]; then
  for candidate in "$HOME"/opt/android-sdk/ndk/* "$HOME"/Android/Sdk/ndk/*; do
    [ -d "$candidate" ] && ndk="$candidate"
  done
fi
if [ -z "$ndk" ] || [ ! -d "$ndk" ]; then
  echo "error: Android NDK not found; pass --ndk PATH or set ANDROID_NDK_HOME" >&2
  exit 1
fi

prebuilt="$(find "$ndk/toolchains/llvm/prebuilt" -mindepth 1 -maxdepth 1 -type d | head -1)"
[ -n "$prebuilt" ] || { echo "error: NDK has no llvm prebuilt toolchain" >&2; exit 1; }
clang="$prebuilt/bin/clang"
objcopy="$prebuilt/bin/llvm-objcopy"
ar="$prebuilt/bin/llvm-ar"
sysroot="$prebuilt/sysroot"
for tool in "$clang" "$objcopy" "$ar"; do
  [ -x "$tool" ] || { echo "error: missing $tool" >&2; exit 1; }
done

# runtime architecture name -> NDK ABI name
declare -A abi_for=([aarch64]=aarch64 [arm]=arm [i686]=i386 [x86_64]=x86_64)
declare -A clang_triple=([aarch64]=aarch64-linux-android24 [arm]=armv7a-linux-androideabi24 [i686]=i686-linux-android24 [x86_64]=x86_64-linux-android24)
# The probe needs an API level whose libc stub exports the LIBC_R symbols.
declare -A probe_triple=([aarch64]=aarch64-linux-android30 [arm]=armv7a-linux-androideabi30 [i686]=i686-linux-android30 [x86_64]=x86_64-linux-android30)
readelf_bin="$prebuilt/bin/llvm-readelf"
[ -x "$readelf_bin" ] || readelf_bin=readelf
nm_bin="$prebuilt/bin/llvm-nm"
[ -x "$nm_bin" ] || { echo "error: llvm-nm not found in the NDK toolchain" >&2; exit 1; }

tmp="$(mktemp -d "${TMPDIR:-/tmp}/bionic-compat.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT

for arch in "${!abi_for[@]}"; do
  abi="${abi_for[$arch]}"
  unwind="$(find "$prebuilt/lib/clang" -path "*/lib/linux/$abi/libunwind.a" | head -1)"
  [ -n "$unwind" ] || { echo "error: libunwind.a for $abi not found in the NDK" >&2; exit 1; }
  work="$tmp/$arch"
  mkdir -p "$work/members"
  ( cd "$work/members" && "$ar" x "$unwind" )
  for object in "$work/members"/*.o; do
    "$objcopy" \
      --redefine-sym _Unwind_GetIP=__bcompat_GetIP \
      --redefine-sym _Unwind_SetIP=__bcompat_SetIP \
      --redefine-sym _Unwind_GetLanguageSpecificData=__bcompat_GetLanguageSpecificData \
      --redefine-sym _Unwind_GetRegionStart=__bcompat_GetRegionStart \
      --redefine-sym _Unwind_SetGR=__bcompat_SetGR \
      --redefine-sym __register_frame=__bcompat_register_frame \
      --redefine-sym __deregister_frame=__bcompat_deregister_frame \
      "$object"
  done
  ( cd "$work/members" && "$ar" rcs "$work/libunwind-renamed.a" ./*.o )
  frame_flag="-DBCOMPAT_NO_FRAME_REGISTRATION"
  nm_out="$("$nm_bin" --defined-only "$unwind")"
  case "$nm_out" in
    *' __register_frame'*) frame_flag="";;
  esac
  "$clang" --target="${clang_triple[$arch]}" --sysroot="$sysroot" \
    -shared -fPIC -O2 $frame_flag \
    -Wl,--no-undefined \
    -Wl,--version-script=src/bionic-compat.map \
    -Wl,-soname,libbionic-compat.so \
    -o "src/libbionic-compat-$arch.so" \
    src/bionic-compat.c \
    -Wl,--whole-archive "$work/libunwind-renamed.a" -Wl,--no-whole-archive
  echo "built: src/libbionic-compat-$arch.so"

  "$clang" --target="${probe_triple[$arch]}" --sysroot="$sysroot" \
    -O0 -Wl,-z,now -nodefaultlibs -lc -ldl \
    -o "src/bionic-probe-$arch" tests/probes/bionic_compat_probe.c
  probe_syms="$("$readelf_bin" --dyn-syms --wide "src/bionic-probe-$arch")"
  case "$probe_syms" in
    *'_Unwind_GetRegionStart@LIBC_R'*) ;;
    *)
      echo "error: the $arch probe does not reference _Unwind_GetRegionStart@LIBC_R" >&2
      exit 1
      ;;
  esac
  echo "built: src/bionic-probe-$arch"

  # The ns package path preloads a uid shim; a 32-bit guest needs a 32-bit one.
  "$clang" --target="${clang_triple[$arch]}" -shared -fPIC -nostdlib -O2 \
    -o "src/libuidshim-$arch.so" src/uid_shim.c
  echo "built: src/libuidshim-$arch.so"
done

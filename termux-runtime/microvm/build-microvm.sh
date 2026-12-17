#!/usr/bin/env bash
# Build the minimal microVM smoke image (x86_64): pinned Linux 6.6 kernel
# with SELinux enabled, static init, and an initramfs carrying the authentic
# AOSP Android 13 SELinux policy pack. Heavy kernel build: intended for CI
# (or an explicit local invocation); cached bzImage/tarball avoid rebuilds.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
KERNEL_VERSION="6.6"
KERNEL_URL="https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${KERNEL_VERSION}.tar.xz"
KERNEL_SHA256="d926a06c63dd8ac7df3f86ee1ffc2ce2a3b81a2d168484e76b5b389aba8e56d0"
POLICY="$REPO/termux-runtime/policies/selinux/aosp-android13-plat-vendor-ts28/plat_vendor_sepolicy.policy"

OUT=""
CACHE="${TERMUX_RUNTIME_MICROVM_CACHE:-$HOME/.cache/termux-runtime/microvm}"
JOBS=2
KEEP_BUILD=0
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT="$2"; shift 2;;
    --out=*) OUT="${1#--out=}"; shift;;
    --cache) CACHE="$2"; shift 2;;
    --cache=*) CACHE="${1#--cache=}"; shift;;
    --jobs) JOBS="$2"; shift 2;;
    --jobs=*) JOBS="${1#--jobs=}"; shift;;
    --keep-build) KEEP_BUILD=1; shift;;
    *) echo "unknown argument: $1" >&2; exit 2;;
  esac
done
[ -n "$OUT" ] || { echo "--out DIR is required" >&2; exit 2; }
[ -f "$POLICY" ] || { echo "missing AOSP policy: $POLICY" >&2; exit 1; }
mkdir -p "$OUT" "$CACHE/kernel-${KERNEL_VERSION}"

KERNEL_CACHE="$CACHE/kernel-${KERNEL_VERSION}/bzImage"
if [ ! -s "$KERNEL_CACHE" ]; then
  TARBALL="$CACHE/linux-${KERNEL_VERSION}.tar.xz"
  if [ ! -s "$TARBALL" ]; then
    echo "downloading Linux ${KERNEL_VERSION}"
    curl -fL --retry 3 --max-time 600 -o "$TARBALL.part" "$KERNEL_URL"
    echo "${KERNEL_SHA256}  $TARBALL.part" | sha256sum -c -
    mv "$TARBALL.part" "$TARBALL"
  fi
  echo "${KERNEL_SHA256}  $TARBALL" | sha256sum -c -
  BDIR="${TMPDIR:-/tmp/opencode}/microvm-build-$$"
  mkdir -p "$BDIR"
  cleanup_build() { [ "$KEEP_BUILD" = 1 ] || rm -rf -- "$BDIR"; }
  trap cleanup_build EXIT
  echo "extracting kernel source"
  tar -xJf "$TARBALL" -C "$BDIR"
  KSRC="$BDIR/linux-${KERNEL_VERSION}"
  make -C "$KSRC" O="$BDIR/out" x86_64_defconfig >/dev/null
  "$KSRC/scripts/config" --file "$BDIR/out/.config" \
    -e SECURITY -e SECURITY_SELINUX -e SECURITY_SELINUX_BOOTPARAM \
    -e SECURITY_SELINUX_DEVELOP -e SECURITYFS -e TMPFS -e TMPFS_XATTR \
    -e DEVTMPFS -e DEVTMPFS_MOUNT -e BLK_DEV_INITRD -e RD_GZIP \
    -e BINFMT_ELF -e BINFMT_SCRIPT -e AUDIT -e RD_XZ -e XZ_DEC \
    -e PCI -e VIRTIO -e VIRTIO_PCI -e VIRTIO_PCI_LEGACY \
    -e NET -e NET_9P -e NET_9P_VIRTIO -e 9P_FS -e 9P_FS_POSIX_ACL \
    -e NAMESPACES -e USER_NS -e MULTIUSER \
    --set-val SECURITY_SELINUX_BOOTPARAM_VALUE 0 \
    -d MODULES -d DEBUG_INFO -d DEBUG_INFO_DWARF5 -d DRM -d SOUND
  make -C "$KSRC" O="$BDIR/out" olddefconfig >/dev/null
  grep -E '^CONFIG_SECURITY_SELINUX=|^CONFIG_SECURITY_SELINUX_DEVELOP=|^CONFIG_TMPFS_XATTR=|^CONFIG_BLK_DEV_INITRD=|^CONFIG_NET_9P=|^CONFIG_NET_9P_VIRTIO=|^CONFIG_9P_FS=|^CONFIG_VIRTIO_PCI=' "$BDIR/out/.config" || true
  echo "building kernel bzImage (jobs=$JOBS)"
  make -C "$KSRC" O="$BDIR/out" -j"$JOBS" bzImage
  cp "$BDIR/out/arch/x86/boot/bzImage" "$KERNEL_CACHE.part"
  mv "$KERNEL_CACHE.part" "$KERNEL_CACHE"
else
  echo "using cached kernel bzImage: $KERNEL_CACHE"
fi

echo "building static microVM init"
gcc -static -O2 -Wall -Wextra -o "$OUT/microvm-init" "$HERE/init.c"
python3 "$HERE/make_initramfs.py" --init "$OUT/microvm-init" --policy "$POLICY" --out "$OUT/initrd.gz"
cp -f "$KERNEL_CACHE" "$OUT/bzImage"
python3 - "$OUT" "$POLICY" "$KERNEL_VERSION" <<'PY'
import hashlib, json, os, sys
out, policy, kver = sys.argv[1:4]
def sha(p):
    h=hashlib.sha256()
    with open(p,'rb') as f:
        for c in iter(lambda:f.read(65536), b''): h.update(c)
    return h.hexdigest()
man={
 'format':1,
 'kernel_version':kver,
 'kernel_sha256':sha(os.path.join(out,'bzImage')),
 'init_sha256':sha(os.path.join(out,'microvm-init')),
 'initramfs_sha256':sha(os.path.join(out,'initrd.gz')),
 'policy_sha256':sha(policy),
 'policy_path':'policies/selinux/aosp-android13-plat-vendor-ts28/plat_vendor_sepolicy.policy',
 'selinux_expected':'enforcing',
 'domain':'u:r:untrusted_app_27:s0:c1,c256,c512,c768',
 'modes':['smoke','exec'],
 'initramfs_bytes':os.path.getsize(os.path.join(out,'initrd.gz')),
}
open(os.path.join(out,'manifest.json'),'w').write(json.dumps(man,indent=2,sort_keys=True)+'\n')
print('microvm image manifest:', json.dumps(man,sort_keys=True))
PY
echo "built microVM image in $OUT"

#!/usr/bin/env bash
# Build the minimal microVM image (x86_64 or aarch64): pinned Linux 6.6 kernel
# with SELinux enabled, static init, and an initramfs carrying the authentic
# AOSP Android 13 SELinux policy pack. Heavy kernel build: intended for CI (or
# an explicit local invocation); cached kernel images/tarball avoid rebuilds.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
KERNEL_VERSION="6.6"
KERNEL_URL="https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${KERNEL_VERSION}.tar.xz"
KERNEL_SHA256="d926a06c63dd8ac7df3f86ee1ffc2ce2a3b81a2d168484e76b5b389aba8e56d0"
POLICY="$REPO/termux-runtime/policies/selinux/aosp-android13-plat-vendor-ts28/plat_vendor_sepolicy.policy"

OUT=""
ARCH="x86_64"
CACHE="${TERMUX_RUNTIME_MICROVM_CACHE:-$HOME/.cache/termux-runtime/microvm}"
JOBS=2
KEEP_BUILD=0
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT="$2"; shift 2;;
    --out=*) OUT="${1#--out=}"; shift;;
    --arch) ARCH="$2"; shift 2;;
    --arch=*) ARCH="${1#--arch=}"; shift;;
    --cache) CACHE="$2"; shift 2;;
    --cache=*) CACHE="${1#--cache=}"; shift;;
    --jobs) JOBS="$2"; shift 2;;
    --jobs=*) JOBS="${1#--jobs=}"; shift;;
    --keep-build) KEEP_BUILD=1; shift;;
    *) echo "unknown argument: $1" >&2; exit 2;;
  esac
done
[ -n "$OUT" ] || { echo "--out DIR is required" >&2; exit 2; }
case "$ARCH" in
  x86_64|aarch64) ;;
  *) echo "--arch must be x86_64 or aarch64" >&2; exit 2;;
esac
[ -f "$POLICY" ] || { echo "missing AOSP policy: $POLICY" >&2; exit 1; }

if [ "$ARCH" = aarch64 ]; then
  KMAKE_ARCH=arm64
  KDEFCONFIG=defconfig
  KIMAGE=Image
  KPATH=arch/arm64/boot/Image
  if [ "$(uname -m)" = "aarch64" ]; then
    CROSS_COMPILE=""
    INIT_CC="${INIT_CC:-gcc}"
  else
    CROSS_COMPILE="${CROSS_COMPILE:-aarch64-linux-gnu-}"
    INIT_CC="${INIT_CC:-aarch64-linux-gnu-gcc}"
  fi
else
  KMAKE_ARCH=x86
  KDEFCONFIG=x86_64_defconfig
  KIMAGE=bzImage
  KPATH=arch/x86/boot/bzImage
  CROSS_COMPILE=""
  INIT_CC="${INIT_CC:-gcc}"
fi

mkdir -p "$OUT" "$CACHE/kernel-${KERNEL_VERSION}-${ARCH}"
KERNEL_CACHE="$CACHE/kernel-${KERNEL_VERSION}-${ARCH}/${KIMAGE}"
TARBALL="$CACHE/linux-${KERNEL_VERSION}.tar.xz"
if [ ! -s "$KERNEL_CACHE" ]; then
  if [ ! -s "$TARBALL" ]; then
    echo "downloading Linux ${KERNEL_VERSION}"
    curl -fL --retry 3 --max-time 600 -o "$TARBALL.part" "$KERNEL_URL"
    echo "${KERNEL_SHA256}  $TARBALL.part" | sha256sum -c -
    mv "$TARBALL.part" "$TARBALL"
  fi
  echo "${KERNEL_SHA256}  $TARBALL" | sha256sum -c -
  BDIR="${TMPDIR:-/tmp/opencode}/microvm-build-${ARCH}-$$"
  mkdir -p "$BDIR"
  cleanup_build() { [ "$KEEP_BUILD" = 1 ] || rm -rf -- "$BDIR"; }
  trap cleanup_build EXIT
  echo "extracting kernel source"
  tar -xJf "$TARBALL" -C "$BDIR"
  KSRC="$BDIR/linux-${KERNEL_VERSION}"
  make -C "$KSRC" O="$BDIR/out" ARCH="$KMAKE_ARCH" CROSS_COMPILE="$CROSS_COMPILE" \
    "$KDEFCONFIG" >/dev/null
  "$KSRC/scripts/config" --file "$BDIR/out/.config" \
    -e SECURITY -e SECURITY_NETWORK -e SECURITY_SELINUX -e SECURITY_SELINUX_BOOTPARAM \
    -e SECURITY_SELINUX_DEVELOP -e SECURITYFS -e TMPFS -e TMPFS_XATTR \
    -e DEVTMPFS -e DEVTMPFS_MOUNT -e BLK_DEV_INITRD -e RD_GZIP \
    -e BINFMT_ELF -e BINFMT_SCRIPT -e AUDIT -e INET -e RD_XZ -e XZ_DEC \
    -e BLOCK -e EXT4_FS -e EXT4_FS_SECURITY -e VIRTIO -e VIRTIO_BLK -e VIRTIO_MMIO \
    -e VIRTIO_NET -e NET -e INET -e NAMESPACES -e MULTIUSER \
    -e UNIX98_PTYS -e DEVPTS_MULTIPLE_INSTANCES \
    --set-val SECURITY_SELINUX_BOOTPARAM_VALUE 0 \
    --set-val LSM '"lockdown,yama,selinux"' \
    -d MODULES -d DEBUG_INFO -d DEBUG_INFO_DWARF5 -d DRM -d SOUND
  if [ "$ARCH" = x86_64 ]; then
    "$KSRC/scripts/config" --file "$BDIR/out/.config" \
      -e PCI -e VIRTIO_PCI -e VIRTIO_PCI_LEGACY -e NET_9P -e NET_9P_VIRTIO \
      -e 9P_FS -e 9P_FS_POSIX_ACL -e USER_NS
  else
    "$KSRC/scripts/config" --file "$BDIR/out/.config" \
      -e SERIAL_AMBA_PL011 -e SERIAL_AMBA_PL011_CONSOLE
  fi
  make -C "$KSRC" O="$BDIR/out" ARCH="$KMAKE_ARCH" CROSS_COMPILE="$CROSS_COMPILE" \
    olddefconfig >/dev/null
  grep -E '^CONFIG_(SECURITY_NETWORK|SECURITY_SELINUX|SECURITY_SELINUX_DEVELOP|TMPFS_XATTR|BLK_DEV_INITRD|EXT4_FS|EXT4_FS_SECURITY|VIRTIO_BLK|VIRTIO_MMIO|VIRTIO_NET|UNIX98_PTYS|SERIAL_AMBA_PL011|LSM)=' \
    "$BDIR/out/.config" || true
  echo "building kernel $KIMAGE for $ARCH (jobs=$JOBS)"
  make -C "$KSRC" O="$BDIR/out" ARCH="$KMAKE_ARCH" CROSS_COMPILE="$CROSS_COMPILE" \
    -j"$JOBS" "$KIMAGE"
  cp "$BDIR/out/$KPATH" "$KERNEL_CACHE.part"
  mv "$KERNEL_CACHE.part" "$KERNEL_CACHE"
else
  echo "using cached kernel $KIMAGE: $KERNEL_CACHE"
fi

echo "building static microVM init ($ARCH) with $INIT_CC"
"$INIT_CC" -static -O2 -Wall -Wextra -o "$OUT/microvm-init" "$HERE/init.c"
python3 "$HERE/make_initramfs.py" --init "$OUT/microvm-init" --policy "$POLICY" --out "$OUT/initrd.gz"
cp -f "$KERNEL_CACHE" "$OUT/$KIMAGE"
python3 - "$OUT" "$POLICY" "$KERNEL_VERSION" "$ARCH" "$KIMAGE" <<'PY'
import hashlib, json, os, sys
out, policy, kver, arch, kimage = sys.argv[1:6]
def sha(p):
    h=hashlib.sha256()
    with open(p,'rb') as f:
        for c in iter(lambda:f.read(65536), b''): h.update(c)
    return h.hexdigest()
man={
 'format':1,
 'arch':arch,
 'kernel_image':kimage,
 'kernel_version':kver,
 'kernel_sha256':sha(os.path.join(out,kimage)),
 'init_sha256':sha(os.path.join(out,'microvm-init')),
 'initramfs_sha256':sha(os.path.join(out,'initrd.gz')),
 'policy_sha256':sha(policy),
 'policy_path':'policies/selinux/aosp-android13-plat-vendor-ts28/plat_vendor_sepolicy.policy',
 'selinux_expected':'enforcing',
 'domain':'u:r:untrusted_app_27:s0:c1,c256,c512,c768',
 'modes':['smoke','exec'],
 'rootfs':'labeled ext4 image, per-inode security.selinux xattrs, uid 10001',
 'seccomp_profiles':'TRBP profiles injected under /seccomp by build-rootfs-image.py',
 'initramfs_bytes':os.path.getsize(os.path.join(out,'initrd.gz')),
}
open(os.path.join(out,'manifest.json'),'w').write(json.dumps(man,indent=2,sort_keys=True)+'\n')
print('microvm image manifest:', json.dumps(man,sort_keys=True))
PY
echo "built microVM image in $OUT"

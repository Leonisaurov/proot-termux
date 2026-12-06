#!/usr/bin/env bash
# Exercise copy-on-write environment creation and snapshot/restore semantics.
set -euo pipefail

REPO_ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)"
TERMUX_CLI="$REPO_ROOT/termux-runtime/termux"
TMPDIR="${TMPDIR:-/tmp}"
export TMPDIR
mkdir -p "$TMPDIR"
FIX="$(mktemp -d "$TMPDIR/termux-env-store.XXXXXX")"
STORE="$FIX/store"
trap 'rm -rf -- "$FIX"' EXIT INT TERM

case "$(uname -m)" in
  x86_64|amd64) ARCH=x86_64; LINKER=linker64;;
  aarch64|arm64) ARCH=aarch64; LINKER=linker64;;
  armv7*|arm*) ARCH=arm; LINKER=linker;;
  i?86|i686) ARCH=i686; LINKER=linker;;
  *) echo "SKIP: unsupported host architecture $(uname -m)"; exit 0;;
esac

ROOTFS="$STORE/rootfs"
APT_CACHE="$STORE/shared-cache/apt/$ARCH/archives"
mkdir -p "$ROOTFS/system/bin" "$ROOTFS/data/data/com.termux/files/usr/bin" \
  "$ROOTFS/data/data/com.termux/files/home" "$ROOTFS/data/data/com.termux/files/usr/var/lib/dpkg" \
  "$APT_CACHE"
cat > "$ROOTFS/system/bin/$LINKER" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod 755 "$ROOTFS/system/bin/$LINKER"
printf 'base-content\n' > "$ROOTFS/base-sentinel"
printf 'base package state\n' > "$ROOTFS/data/data/com.termux/files/usr/var/lib/dpkg/status"
printf 'shared apt cache fixture\n' > "$APT_CACHE/fixture.deb"

runtime() { TERMUX_RUNTIME_STORE="$STORE" "$TERMUX_CLI" "$@"; }
env_root() { printf '%s/envs/%s/%s/rootfs\n' "$STORE" "$ARCH" "$1"; }

echo "=== Termux environment create/snapshot/restore ($ARCH) ==="
runtime env create alpha --arch "$ARCH"
runtime env create beta --arch "$ARCH"

BASE_INODE="$(stat -c %i "$ROOTFS/base-sentinel")"
ALPHA_INODE="$(stat -c %i "$(env_root alpha)/base-sentinel")"
if [ "$BASE_INODE" = "$ALPHA_INODE" ]; then
  echo "FAIL: environment shares a mutable inode with its base rootfs" >&2
  exit 1
fi

printf 'alpha-only\n' > "$(env_root alpha)/alpha-sentinel"
[ ! -e "$(env_root beta)/alpha-sentinel" ] || { echo "FAIL: environments share writes" >&2; exit 1; }
[ ! -e "$ROOTFS/alpha-sentinel" ] || { echo "FAIL: environment write changed the base rootfs" >&2; exit 1; }

# Simulate interruption during restore and stale staging directories.
mv "$STORE/envs/$ARCH/alpha" "$STORE/envs/$ARCH/.alpha.previous"
mkdir -p "$STORE/envs/$ARCH/.alpha.tmp.interrupted" "$STORE/envs/$ARCH/.alpha.restore.interrupted" \
  "$STORE/snapshots/$ARCH/alpha/.orphan.tmp.interrupted"
runtime env snapshot alpha baseline --arch "$ARCH"
[ -d "$(env_root alpha)" ] || { echo "FAIL: interrupted restore backup was not recovered" >&2; exit 1; }
[ ! -e "$STORE/envs/$ARCH/.alpha.tmp.interrupted" ] &&
  [ ! -e "$STORE/envs/$ARCH/.alpha.restore.interrupted" ] &&
  [ ! -e "$STORE/snapshots/$ARCH/alpha/.orphan.tmp.interrupted" ] || {
    echo "FAIL: stale transaction staging directories were not cleaned" >&2
    exit 1
  }
printf 'mutated\n' > "$(env_root alpha)/alpha-sentinel"
printf 'partial package state\n' > "$(env_root alpha)/data/data/com.termux/files/usr/var/lib/dpkg/status"
runtime env restore alpha baseline --arch "$ARCH"
[ "$(cat "$(env_root alpha)/alpha-sentinel")" = alpha-only ] || { echo "FAIL: snapshot did not restore files" >&2; exit 1; }
[ "$(cat "$(env_root alpha)/data/data/com.termux/files/usr/var/lib/dpkg/status")" = 'base package state' ] || {
  echo "FAIL: snapshot did not restore package database state" >&2
  exit 1
}
[ ! -e "$(env_root beta)/alpha-sentinel" ] || { echo "FAIL: restore changed the sibling environment" >&2; exit 1; }
runtime env snapshots alpha --arch "$ARCH" | rg -q '^baseline[[:space:]]'

if runtime env create ../escape --arch "$ARCH" >/dev/null 2>&1; then
  echo "FAIL: environment path traversal was accepted" >&2
  exit 1
fi

# A symlinked store entry must not make destructive operations escape the store.
OUTSIDE="$FIX/outside"
mkdir -p "$OUTSIDE"
printf 'keep me\n' > "$OUTSIDE/sentinel"
ln -s "$OUTSIDE" "$STORE/envs/$ARCH/linked"
if runtime env delete linked --arch "$ARCH" >/dev/null 2>&1; then
  echo "FAIL: delete accepted a symlinked environment path" >&2
  exit 1
fi
if runtime env clean linked --arch "$ARCH" >/dev/null 2>&1; then
  echo "FAIL: clean accepted a symlinked environment path" >&2
  exit 1
fi
[ -f "$OUTSIDE/sentinel" ] || { echo "FAIL: symlink validation removed outside data" >&2; exit 1; }
rm "$STORE/envs/$ARCH/linked"

runtime env delete alpha --arch "$ARCH"
[ ! -e "$STORE/envs/$ARCH/alpha" ] || { echo "FAIL: environment was not deleted" >&2; exit 1; }
[ -e "$(env_root beta)/base-sentinel" ] && [ -e "$ROOTFS/base-sentinel" ] || {
  echo "FAIL: deleting one environment removed another environment or the base" >&2
  exit 1
}
runtime env restore alpha baseline --arch "$ARCH"
[ "$(cat "$(env_root alpha)/alpha-sentinel")" = alpha-only ] || {
  echo "FAIL: restoring a retained snapshot did not recreate the deleted environment" >&2
  exit 1
}

runtime env snapshot alpha disposable --arch "$ARCH"
ln -s "$OUTSIDE" "$STORE/snapshots/$ARCH/alpha/linked"
if runtime env snapshot-delete alpha linked --arch "$ARCH" >/dev/null 2>&1; then
  echo "FAIL: snapshot-delete accepted a symlinked snapshot path" >&2
  exit 1
fi
[ -f "$OUTSIDE/sentinel" ] || { echo "FAIL: snapshot-delete followed an outside symlink" >&2; exit 1; }
rm "$STORE/snapshots/$ARCH/alpha/linked"
usage_output="$(runtime env usage alpha --arch "$ARCH")"
printf '%s\n' "$usage_output" | rg -q '^alpha[[:space:]]+environment[[:space:]]' || {
  echo "FAIL: environment usage omitted the active rootfs" >&2
  printf '%s\n' "$usage_output" >&2
  exit 1
}
printf '%s\n' "$usage_output" | rg -q '^alpha/baseline[[:space:]]+snapshot[[:space:]]' || {
  echo "FAIL: environment usage omitted the retained baseline snapshot" >&2
  printf '%s\n' "$usage_output" >&2
  exit 1
}
runtime env snapshot-delete alpha disposable --arch "$ARCH"
[ ! -e "$STORE/snapshots/$ARCH/alpha/disposable" ] || { echo "FAIL: snapshot-delete kept its target" >&2; exit 1; }
[ -e "$STORE/snapshots/$ARCH/alpha/baseline" ] || { echo "FAIL: snapshot-delete removed a sibling snapshot" >&2; exit 1; }

echo "=== Testing snapshot retention and environment transfer ==="
runtime env snapshot beta retain-old --arch "$ARCH"
runtime env snapshot beta retain-middle --arch "$ARCH"
runtime env snapshot beta retain-new --keep 2 --arch "$ARCH"
[ ! -e "$STORE/snapshots/$ARCH/beta/retain-old" ] &&
  [ -d "$STORE/snapshots/$ARCH/beta/retain-middle/rootfs" ] &&
  [ -d "$STORE/snapshots/$ARCH/beta/retain-new/rootfs" ] || {
    echo "FAIL: --keep did not retain the newest two snapshots" >&2
    exit 1
  }
runtime env snapshot-delete beta retain-middle --arch "$ARCH"
runtime env snapshot-delete beta retain-new --arch "$ARCH"
runtime env snapshot beta prune-old --arch "$ARCH"
runtime env snapshot beta prune-newer --arch "$ARCH"
touch -d '@1000000000' "$STORE/snapshots/$ARCH/beta/prune-old"
touch -d '@1000000001' "$STORE/snapshots/$ARCH/beta/prune-newer"
runtime env prune beta --keep 1 --arch "$ARCH"
[ ! -e "$STORE/snapshots/$ARCH/beta/prune-old" ] &&
  [ -d "$STORE/snapshots/$ARCH/beta/prune-newer/rootfs" ] || {
    echo "FAIL: explicit prune did not keep the newest snapshot" >&2
    exit 1
  }

archive="$FIX/alpha-export.tar.gz"
runtime env export alpha "$archive" --arch "$ARCH"
runtime env import "$archive" imported --arch "$ARCH"
[ "$(cat "$(env_root imported)/alpha-sentinel")" = alpha-only ] &&
  [ "$(cat "$STORE/envs/$ARCH/imported/arch")" = "$ARCH" ] &&
  [ "$(cat "$STORE/envs/$ARCH/imported/base-id")" = "$(cat "$STORE/envs/$ARCH/alpha/base-id")" ] || {
    echo "FAIL: environment export/import did not preserve rootfs metadata and contents" >&2
    exit 1
  }
bad_archive="$FIX/path-traversal.tar.gz"
python3 - "$bad_archive" <<'PY'
import sys
import tarfile

with tarfile.open(sys.argv[1], "w:gz") as archive:
    member = tarfile.TarInfo("rootfs/../../outside/sentinel")
    member.size = 4
    archive.addfile(member, __import__("io").BytesIO(b"evil"))
PY
if runtime env import "$bad_archive" rejected --arch "$ARCH" >"$FIX/import-rejected.out" 2>&1; then
  echo "FAIL: environment import accepted a path-traversal archive" >&2
  exit 1
fi
[ ! -e "$STORE/envs/$ARCH/rejected" ] && [ "$(cat "$OUTSIDE/sentinel")" = 'keep me' ] || {
  echo "FAIL: rejected environment archive changed the store or outside data" >&2
  exit 1
}
runtime env delete imported --arch "$ARCH"
echo "  ok - snapshot retention, explicit pruning, safe export/import, traversal rejection"

store_usage="$(runtime env usage --arch "$ARCH")"
if printf '%s\n' "$store_usage" | rg -q '^beta[[:space:]]+environment[[:space:]]'; then
  :
else
  echo "FAIL: store usage omitted the sibling environment" >&2
  exit 1
fi
printf '%s\n' "$store_usage" | rg -q "^$ARCH/apt-archives[[:space:]]+cache[[:space:]]" || {
  echo "FAIL: store usage omitted the shared apt cache" >&2
  exit 1
}
runtime env clean alpha --arch "$ARCH"
[ ! -e "$STORE/envs/$ARCH/alpha" ] && [ ! -e "$STORE/snapshots/$ARCH/alpha" ] || {
  echo "FAIL: env clean kept an environment or retained snapshots" >&2
  exit 1
}
[ -e "$(env_root beta)/base-sentinel" ] && [ -e "$ROOTFS/base-sentinel" ] || {
  echo "FAIL: env clean removed a sibling environment or the base rootfs" >&2
  exit 1
}
[ -e "$APT_CACHE/fixture.deb" ] || { echo "FAIL: env clean removed the shared package cache" >&2; exit 1; }

echo "=== Testing size-bounded apt cache pruning ==="
rm -- "$APT_CACHE/fixture.deb"
printf 'old!' > "$APT_CACHE/old.deb"
printf 'middle' > "$APT_CACHE/middle.deb"
printf 'newest!' > "$APT_CACHE/newest.deb"
printf 'keep metadata' > "$APT_CACHE/notes.txt"
touch -d '@1000000000' "$APT_CACHE/old.deb"
touch -d '@1000000001' "$APT_CACHE/middle.deb"
touch -d '@1000000002' "$APT_CACHE/newest.deb"
runtime cache trim --arch "$ARCH" --max-size 7B
[ ! -e "$APT_CACHE/old.deb" ] && [ ! -e "$APT_CACHE/middle.deb" ] &&
  [ -f "$APT_CACHE/newest.deb" ] && [ -f "$APT_CACHE/notes.txt" ] || {
    echo "FAIL: cache trim did not remove oldest .deb files while preserving the limit and non-package files" >&2
    exit 1
  }
mkdir -p "$STORE/locks/apt/$ARCH"
printf '%s\n' "$$" > "$STORE/locks/apt/$ARCH/pid"
if runtime cache trim --arch "$ARCH" --max-size 0 >"$FIX/cache-locked.out" 2>&1; then
  rm -rf -- "$STORE/locks/apt/$ARCH"
  echo "FAIL: cache trim ignored an active shared-cache lock" >&2
  exit 1
fi
rg -q 'shared apt cache .* is busy' "$FIX/cache-locked.out" || {
  rm -rf -- "$STORE/locks/apt/$ARCH"
  echo "FAIL: cache trim lock refusal did not explain the contention" >&2
  cat "$FIX/cache-locked.out" >&2
  exit 1
}
rm -rf -- "$STORE/locks/apt/$ARCH"
runtime env delete beta --arch "$ARCH"

echo "PASS: isolated environments, snapshots, safe transfer, cache pruning, and symlink rejection"

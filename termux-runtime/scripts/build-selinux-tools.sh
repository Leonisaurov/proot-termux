#!/bin/bash
# Build libsepol + checkpolicy for the userspace SELinux evaluator.
#
# Sources are pinned to SELinuxProject/selinux v3.12.1 and installed into a
# private prefix (default: $HOME/Develop/.tmp/selinux-prefix). Nothing is
# installed globally and no privileged command is used.
#
# The script is idempotent and works offline when the two source tarballs are
# already in the cache directory (default: $HOME/Develop/.tmp/selinux-src-cache).
#
# Usage:
#   build-selinux-tools.sh [--prefix DIR] [--cache DIR] [--force]
#
# Environment:
#   SELINUX_PREFIX        install prefix (default $HOME/Develop/.tmp/selinux-prefix)
#   SELINUX_SOURCE_CACHE  tarball/source cache (default $HOME/Develop/.tmp/selinux-src-cache)
#   JOBS                  make parallelism (default 2)
set -euo pipefail

VERSION="3.12.1"
LIBS_PKG="libsepol-${VERSION}"
CHECK_PKG="checkpolicy-${VERSION}"
LIBS_URL="https://github.com/SELinuxProject/selinux/releases/download/v${VERSION}/${LIBS_PKG}.tar.gz"
CHECK_URL="https://github.com/SELinuxProject/selinux/releases/download/v${VERSION}/${CHECK_PKG}.tar.gz"
# sha256 of the release tarballs published under tag v3.12.1.
LIBS_SHA256="cbbbf484ae5f1f8c7ece2b044bf0122e9502684eb4a061f52a8ca2b49e402e63"
CHECK_SHA256="5f5767f431e7f97b0c1b5d66151e132254ce8c62906c13bdc284b22b915ac55d"

PREFIX="${SELINUX_PREFIX:-$HOME/Develop/.tmp/selinux-prefix}"
CACHE="${SELINUX_SOURCE_CACHE:-$HOME/Develop/.tmp/selinux-src-cache}"
JOBS="${JOBS:-2}"
FORCE=0

usage() {
    sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix)
            [ $# -ge 2 ] || { echo "error: --prefix needs a directory" >&2; exit 2; }
            PREFIX="$2"; shift 2 ;;
        --prefix=*) PREFIX="${1#--prefix=}"; shift ;;
        --cache)
            [ $# -ge 2 ] || { echo "error: --cache needs a directory" >&2; exit 2; }
            CACHE="$2"; shift 2 ;;
        --cache=*) CACHE="${1#--cache=}"; shift ;;
        --force) FORCE=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "error: unknown argument: $1" >&2; exit 2 ;;
    esac
done

log() { printf '[selinux-tools] %s\n' "$*"; }
die() { printf '[selinux-tools] error: %s\n' "$*" >&2; exit 1; }

for tool in gcc make flex bison tar sha256sum; do
    command -v "$tool" >/dev/null 2>&1 || die "required tool not found: $tool"
done

ready() {
    [ -f "$PREFIX/lib/libsepol.a" ] &&
    { [ -e "$PREFIX/lib/libsepol.so" ] || [ -e "$PREFIX/lib/libsepol.so.2" ]; } &&
    [ -f "$PREFIX/include/sepol/policydb/services.h" ] &&
    [ -x "$PREFIX/bin/checkpolicy" ] &&
    [ -f "$PREFIX/.selinux-tools-version" ] &&
    [ "$(cat "$PREFIX/.selinux-tools-version" 2>/dev/null || true)" = "$VERSION" ]
}

if [ "$FORCE" = 0 ] && ready; then
    log "already built version $VERSION in $PREFIX"
    exit 0
fi

mkdir -p "$CACHE" "$PREFIX/bin" "$PREFIX/lib" "$PREFIX/include"

fetch_tarball() {
    local name="$1" url="$2" want_sha="$3"
    local path="$CACHE/$name"
    local got_sha=""

    if [ -f "$path" ]; then
        got_sha="$(sha256sum "$path" | awk '{print $1}')"
        if [ "$got_sha" = "$want_sha" ]; then
            log "using cached $name ($want_sha)"
            return 0
        fi
        log "cached $name has wrong sha256 ($got_sha); re-downloading"
        if [ "$FORCE" = 0 ]; then
            rm -f "$path"
        fi
    fi

    command -v curl >/dev/null 2>&1 ||
        die "missing $name at $path and curl is not available (offline cache miss): $url"
    local tmp="$path.part"
    log "downloading $url"
    if ! curl -fsSL --retry 2 --max-time 120 -o "$tmp" "$url"; then
        rm -f "$tmp"
        die "download failed: $url (place the tarball in $CACHE to build offline)"
    fi
    got_sha="$(sha256sum "$tmp" | awk '{print $1}')"
    if [ "$got_sha" != "$want_sha" ]; then
        rm -f "$tmp"
        die "sha256 mismatch for $name: expected $want_sha, got $got_sha"
    fi
    mv "$tmp" "$path"
    log "verified $name sha256 $want_sha"
}

fetch_tarball "${LIBS_PKG}.tar.gz" "$LIBS_URL" "$LIBS_SHA256"
fetch_tarball "${CHECK_PKG}.tar.gz" "$CHECK_URL" "$CHECK_SHA256"

if [ ! -f "$CACHE/$LIBS_PKG/Makefile" ]; then
    log "extracting $LIBS_PKG"
    tar -xzf "$CACHE/${LIBS_PKG}.tar.gz" -C "$CACHE"
fi
if [ ! -f "$CACHE/$CHECK_PKG/Makefile" ]; then
    log "extracting $CHECK_PKG"
    tar -xzf "$CACHE/${CHECK_PKG}.tar.gz" -C "$CACHE"
fi

log "building libsepol $VERSION -> $PREFIX"
make -C "$CACHE/$LIBS_PKG" -j"$JOBS" \
    PREFIX="$PREFIX" \
    LIBDIR="$PREFIX/lib" \
    SHLIBDIR="$PREFIX/lib" \
    install

log "building checkpolicy $VERSION -> $PREFIX/bin/checkpolicy"
make -C "$CACHE/$CHECK_PKG" -j"$JOBS" \
    CPPFLAGS="-I$PREFIX/include" \
    LDFLAGS="-L$PREFIX/lib" \
    LIBSEPOLA="$PREFIX/lib/libsepol.a" \
    checkpolicy
install -m 755 "$CACHE/$CHECK_PKG/checkpolicy" "$PREFIX/bin/checkpolicy"

printf '%s\n' "$VERSION" > "$PREFIX/.selinux-tools-version"
"$PREFIX/bin/checkpolicy" --version
log "done: prefix=$PREFIX"

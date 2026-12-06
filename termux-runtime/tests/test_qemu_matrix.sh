#!/usr/bin/env bash
# Cross-arch runtime, environment snapshots, apt lifecycle, and Android profile.
set -euo pipefail

REPO_ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)"
TERMUX_CLI="$REPO_ROOT/termux-runtime/termux"
TERMUX_PREFIX="/data/data/com.termux/files/usr"
TERMUX_HOME="/data/data/com.termux/files/home"
ARCH="${1:-${TERMUX_QEMU_TEST_ARCH:-}}"
TMPDIR="${TMPDIR:-/tmp}"
export TMPDIR

case "$ARCH" in
    x86_64) TARGET_ARCH=x86_64; QEMU_NAME="";;
    aarch64) TARGET_ARCH=aarch64; QEMU_NAME=qemu-aarch64;;
    armv7) TARGET_ARCH=arm; QEMU_NAME=qemu-arm;;
    i686) TARGET_ARCH=i686; QEMU_NAME=qemu-i386;;
    *) echo "usage: $0 x86_64|aarch64|armv7|i686" >&2; exit 2;;
esac

# 32-bit QEMU needs PER_LINUX32; only check it when QEMU will actually run.
check_32bit_personality() {
    # The PER_LINUX32 preflight is an x86_64 concern for 32-bit x86 QEMU.
    [ "$(uname -m)" = x86_64 ] || return 0
    python3 - <<'PY'
import ctypes
import os

libc = ctypes.CDLL(None, use_errno=True)
personality = libc.personality
personality.argtypes = [ctypes.c_ulong]
personality.restype = ctypes.c_int
old = personality(ctypes.c_ulong(-1).value)
if old == -1:
    error = ctypes.get_errno()
    raise SystemExit(f"ERROR: host blocks the personality query: {os.strerror(error)}")
try:
    if personality(0x0008) == -1:  # PER_LINUX32, used by 32-bit QEMU guests.
        error = ctypes.get_errno()
        raise SystemExit(f"ERROR: host blocks personality(PER_LINUX32): {os.strerror(error)}")
finally:
    if personality(old) == -1:
        error = ctypes.get_errno()
        raise SystemExit(f"ERROR: could not restore host personality: {os.strerror(error)}")
PY
}

if [ ! -x "$REPO_ROOT/proot/src/proot" ]; then
    echo "FAIL: build PRoot with proot/scripts/build-native.sh first" >&2
    exit 1
fi

if [ -z "${TERMUX_RUNTIME_STORE:-}" ]; then
    TERMUX_RUNTIME_STORE="$(mktemp -d "$TMPDIR/termux-qemu-matrix.XXXXXX")"
    export TERMUX_RUNTIME_STORE
    cleanup_store=1
else
    cleanup_store=0
fi
FIX="$(mktemp -d "$TMPDIR/termux-qemu-check.XXXXXX")"
APT_FIXTURE_DIR=""
ENV_NAME="ci-${TARGET_ARCH}-$$"
SIBLING_ENV=""
host_pid=""
BACKEND="proot"
cleanup() {
    if [ -n "$host_pid" ]; then
        kill "$host_pid" 2>/dev/null || true
        wait "$host_pid" 2>/dev/null || true
    fi
    rm -rf -- "$FIX"
    [ -z "$APT_FIXTURE_DIR" ] || rm -rf -- "$APT_FIXTURE_DIR"
    "$TERMUX_CLI" env delete "$ENV_NAME" --arch "$ARCH" >/dev/null 2>&1 || true
    [ -z "$SIBLING_ENV" ] || "$TERMUX_CLI" env delete "$SIBLING_ENV" --arch "$ARCH" >/dev/null 2>&1 || true
    rm -rf -- "$TERMUX_RUNTIME_STORE/snapshots/$TARGET_ARCH/$ENV_NAME"
    [ -z "$SIBLING_ENV" ] || rm -rf -- "$TERMUX_RUNTIME_STORE/snapshots/$TARGET_ARCH/$SIBLING_ENV"
    if [ "$cleanup_store" = 1 ]; then rm -rf -- "$TERMUX_RUNTIME_STORE"; fi
}
trap cleanup EXIT INT TERM

run_env() {
    "$TERMUX_CLI" run --backend "$BACKEND" --arch "$ARCH" --env "$ENV_NAME" "$@"
}
apt_env() {
    "$TERMUX_CLI" apt --backend "$BACKEND" --arch "$ARCH" --env "$ENV_NAME" "$@"
}
apt_env_for() {
    local name="$1"
    shift
    "$TERMUX_CLI" apt --backend "$BACKEND" --arch "$ARCH" --env "$name" "$@"
}
install_env() {
    "$TERMUX_CLI" install --backend "$BACKEND" --arch "$ARCH" --env "$ENV_NAME" "$@"
}

echo "=== Setting up Termux $ARCH ==="
"$TERMUX_CLI" setup --arch "$ARCH"

doctor_json="$("$TERMUX_CLI" doctor --arch "$ARCH" --json)"
printf '%s\n' "$doctor_json" | jq -e \
    '(.proot_namespaces == 0 or .proot_namespaces == 1) and (.proot_network_namespace == 0 or .proot_network_namespace == 1)' >/dev/null || {
        printf 'FAIL: doctor did not report namespace capabilities as 0/1: %s\n' "$doctor_json" >&2
        exit 1
    }
if printf '%s\n' "$doctor_json" | jq -e '.host_arch == .target_arch' >/dev/null; then
    printf '%s\n' "$doctor_json" | jq -e \
        '.qemu_runtime == 0 and (.selected_backend == "ns" or .selected_backend == "proot")' >/dev/null || {
            printf 'FAIL: native preflight did not pass: %s\n' "$doctor_json" >&2
            exit 1
        }
    BACKEND="$(printf '%s\n' "$doctor_json" | jq -r '.selected_backend')"
    echo "  ok - doctor selects a native execution backend"
else
    if printf '%s\n' "$doctor_json" | jq -e '.abi_native == 1' >/dev/null; then
        printf '%s\n' "$doctor_json" | jq -e '.selected_backend == "proot"' >/dev/null || {
            printf 'FAIL: native ABI preflight did not pass: %s\n' "$doctor_json" >&2
            exit 1
        }
        echo "  ok - doctor selects proot with native $ARCH execution"
    else
        if [ "$ARCH" = armv7 ] || [ "$ARCH" = i686 ]; then
            check_32bit_personality
        fi
        QEMU_BIN="${TERMUX_RUNTIME_STORE:-$HOME/.termux-runtime}/runtime/bin/$QEMU_NAME"
        if [ ! -x "$QEMU_BIN" ]; then QEMU_BIN="$(command -v "$QEMU_NAME" || true)"; fi
        [ -n "$QEMU_BIN" ] || { echo "FAIL: $QEMU_NAME is not on PATH" >&2; exit 1; }
        if readelf -l "$QEMU_BIN" 2>/dev/null | rg -q 'Requesting program interpreter'; then
            echo "FAIL: filesystem-isolated QEMU needs a static emulator; $QEMU_BIN has PT_INTERP" >&2
            exit 1
        fi
        printf '%s\n' "$doctor_json" | jq -e \
            '.qemu_runtime == 1 and .selected_backend == "proot+qemu"' >/dev/null || {
                printf 'FAIL: QEMU preflight did not pass: %s\n' "$doctor_json" >&2
                exit 1
            }
        echo "  ok - doctor selects proot+qemu"
    fi
    BACKEND="proot"
fi
ABI_NATIVE="$(printf '%s\n' "$doctor_json" | jq -r '.abi_native // 0')"

"$TERMUX_CLI" env create "$ENV_NAME" --arch "$ARCH"
env_root="$TERMUX_RUNTIME_STORE/envs/$TARGET_ARCH/$ENV_NAME/rootfs"
[ -d "$env_root" ] || { echo "FAIL: environment rootfs was not created" >&2; exit 1; }

uname_out="$(run_env -- uname -m)"
case "$ARCH:$uname_out" in
    x86_64:x86_64|aarch64:aarch64|armv7:armv7*|armv7:armv8*|armv7:arm|i686:i[3-6]86)
        echo "  ok - guest architecture reports $uname_out";;
    *) echo "FAIL: $ARCH guest reported unexpected uname -m: $uname_out" >&2; exit 1;;
esac

bionic_state="$(run_env -- bash -c 'if [ -f "$PREFIX/lib/libbionic-compat.so" ]; then case "${LD_PRELOAD:-}" in *libbionic-compat.so*) printf shim-preloaded;; *) printf shim-missing-preload;; esac; else printf shim-absent; fi')"
case "$bionic_state" in
    shim-preloaded) echo "  ok - Bionic LIBC_R compatibility shim is installed and preloaded";;
    shim-absent) echo "  ok - Bionic LIBC_R compatibility shim not built for this run (skipped)";;
    *) echo "FAIL: Bionic compatibility shim is installed but not preloaded" >&2; exit 1;;
esac

probe_src="$REPO_ROOT/termux-runtime/src/bionic-probe-$TARGET_ARCH"
if [ -f "$probe_src" ] && [ -f "$env_root$TERMUX_PREFIX/lib/libbionic-compat.so" ]; then
    cp "$probe_src" "$env_root$TERMUX_PREFIX/tmp/bionic-probe"
    chmod +x "$env_root$TERMUX_PREFIX/tmp/bionic-probe"
    if ! probe_out="$(run_env -- "$TERMUX_PREFIX/tmp/bionic-probe" | tail -n 1)"; then
        echo "FAIL: LIBC_R probe failed to load with the Bionic compatibility shim" >&2
        exit 1
    fi
    [ "$probe_out" = probe-ok ] || {
        echo "FAIL: LIBC_R probe printed '$probe_out' instead of probe-ok" >&2
        exit 1
    }
    mv "$env_root$TERMUX_PREFIX/lib/libbionic-compat.so" "$FIX/libbionic-compat.so.bak"
    if run_env -- "$TERMUX_PREFIX/tmp/bionic-probe" >"$FIX/bionic-probe-negative.out" 2>&1; then
        mv "$FIX/libbionic-compat.so.bak" "$env_root$TERMUX_PREFIX/lib/libbionic-compat.so"
        echo "FAIL: LIBC_R probe loaded without the Bionic compatibility shim" >&2
        exit 1
    fi
    mv "$FIX/libbionic-compat.so.bak" "$env_root$TERMUX_PREFIX/lib/libbionic-compat.so"
    rg -q 'cannot locate symbol "_Unwind_GetRegionStart"' "$FIX/bionic-probe-negative.out" || {
        echo "FAIL: the shim-less probe did not fail on _Unwind_GetRegionStart" >&2
        cat "$FIX/bionic-probe-negative.out" >&2
        exit 1
    }
    echo "  ok - LIBC_R probe resolves through the shim and fails without it"
else
    echo "  ok - LIBC_R probe not built for this run (skipped)"
fi

mkdir -p "$env_root$TERMUX_HOME/.termux"
ln -sf "$TERMUX_PREFIX/bin/sh" "$env_root$TERMUX_HOME/.termux/shell"
shell_out="$(printf 'echo shell=$0\nexit\n' | "$TERMUX_CLI" shell --arch "$ARCH" --env "$ENV_NAME" | grep -m1 '^shell=' || true)"
case "$shell_out" in
    "shell=$TERMUX_PREFIX/bin/sh") echo "  ok - termux shell honors the chsh login shell";;
    *) echo "FAIL: termux shell ignored ~/.termux/shell: $shell_out" >&2; exit 1;;
esac
rm -f "$env_root$TERMUX_HOME/.termux/shell"
shell_out="$(printf 'echo shell=$0\nexit\n' | "$TERMUX_CLI" shell --arch "$ARCH" --env "$ENV_NAME" | grep -m1 '^shell=' || true)"
case "$shell_out" in
    "shell=$TERMUX_PREFIX/bin/bash") echo "  ok - termux shell falls back to bash";;
    *) echo "FAIL: termux shell did not fall back to bash: $shell_out" >&2; exit 1;;
esac

sentinel="$FIX/host-only-sentinel"
printf '%s\n' 'host-only' > "$sentinel"
isolated_out="$(run_env --isolated=fs -- \
    bash -c 'test ! -e /host-rootfs && test ! -e "$1" && printf filesystem-isolation-ok' \
    termux-runtime-test "$sentinel")"
if [ "$isolated_out" != "filesystem-isolation-ok" ]; then
    echo "FAIL: isolated guest could see a host-root path or the host sentinel" >&2
    exit 1
fi
echo "  ok - isolated guest does not see /host-rootfs or the host sentinel"

echo "=== Testing explicit shared storage mounts ($ARCH) ==="
storage_host="$FIX/shared storage"
mkdir -p "$storage_host"
printf 'host-provided storage\n' > "$storage_host/external.txt"
storage_out="$(run_env --isolated=fs --storage-dir "$storage_host" -- \
    bash -c 'test "$(cat /storage/emulated/0/external.txt)" = "host-provided storage" && test "$(cat /storage/self/primary/external.txt)" = "host-provided storage" && printf "written through sdcard\n" > /sdcard/from-guest.txt && cat /sdcard/from-guest.txt')"
[ "$storage_out" = 'written through sdcard' ] &&
    [ "$(cat "$storage_host/from-guest.txt")" = 'written through sdcard' ] || {
        echo "FAIL: explicit shared storage aliases did not provide a bidirectional host view" >&2
        exit 1
    }
if run_env --isolated=fs --storage-dir "$storage_host" --storage-access read-only -- \
    bash -c 'printf denied > /storage/emulated/0/should-not-write' >"$FIX/storage-read-only.out" 2>&1; then
    echo "FAIL: read-only shared storage accepted a guest write" >&2
    exit 1
fi
[ ! -e "$storage_host/should-not-write" ] || { echo "FAIL: read-only shared storage changed host data" >&2; exit 1; }
echo "  ok - /storage/emulated/0, /storage/self/primary, and /sdcard share one explicit directory with read-only enforcement"

if [ "$ARCH" = x86_64 ]; then
    landlock_doctor="$(printf '%s\n' "$doctor_json" | jq -r '.landlock_write')"
    if [ "$landlock_doctor" = 1 ]; then
        landlock_out="$("$TERMUX_CLI" run --backend proot --arch "$ARCH" --env "$ENV_NAME" \
            --isolated=landlock --storage-dir "$storage_host" -- \
            bash -c 'printf "rootfs write\n" > "$PREFIX/tmp/landlock-rootfs" && printf "storage write\n" > /storage/emulated/0/landlock-storage && printf landlock-ok')"
        [ "$landlock_out" = landlock-ok ] &&
            [ "$(cat "$env_root/data/data/com.termux/files/usr/tmp/landlock-rootfs")" = 'rootfs write' ] &&
            [ "$(cat "$storage_host/landlock-storage")" = 'storage write' ] || {
                echo "FAIL: Landlock did not preserve writes to its rootfs and explicitly allowed storage paths" >&2
                exit 1
            }
        if "$TERMUX_CLI" run --backend proot --arch "$ARCH" --env "$ENV_NAME" \
            --isolated=landlock --storage-dir "$storage_host" --storage-access read-only -- \
            bash -c 'printf denied > /storage/emulated/0/landlock-read-only' >"$FIX/landlock-read-only.out" 2>&1; then
            echo "FAIL: Landlock read-only storage accepted a guest write" >&2
            exit 1
        fi
        [ ! -e "$storage_host/landlock-read-only" ] || { echo "FAIL: Landlock read-only storage changed host data" >&2; exit 1; }
        echo "  ok - Landlock permits the rootfs and explicit writable storage while retaining read-only storage"
    else
        if "$TERMUX_CLI" run --backend proot --arch "$ARCH" --env "$ENV_NAME" \
            --isolated=landlock -- true >"$FIX/landlock-unavailable.out" 2>&1; then
            echo "FAIL: unavailable Landlock was silently accepted" >&2
            exit 1
        fi
        rg -q 'Landlock write confinement is unavailable' "$FIX/landlock-unavailable.out" || {
            echo "FAIL: unavailable Landlock request did not fail closed" >&2
            cat "$FIX/landlock-unavailable.out" >&2
            exit 1
        }
        echo "  ok - unavailable Landlock is reported without falling back"
    fi
fi

echo "=== Testing package lifecycle and snapshots ($ARCH) ==="
install_env tree
tree_out="$(run_env --isolated=fs -- tree --version)"
printf '%s\n' "$tree_out" | rg -q 'tree' || {
    echo "FAIL: installed tree did not run in the isolated guest" >&2
    printf '%s\n' "$tree_out" >&2
    exit 1
}
apt_env install --reinstall -y tree
apt_env upgrade -y

echo "=== Testing shared apt archives ($ARCH) ==="
apt_env install --download-only --reinstall -y tree
apt_cache="$TERMUX_RUNTIME_STORE/shared-cache/apt/$TARGET_ARCH/archives"
cached_deb="$(find "$apt_cache" -maxdepth 1 -type f -name '*.deb' -print -quit)"
[ -n "$cached_deb" ] || { echo "FAIL: apt did not populate the shared archive cache" >&2; exit 1; }
SIBLING_ENV="${ENV_NAME}-sibling"
"$TERMUX_CLI" env create "$SIBLING_ENV" --arch "$ARCH"
apt_env_for "$SIBLING_ENV" clean
[ ! -e "$cached_deb" ] || { echo "FAIL: apt clean in a sibling environment did not clear the shared cache" >&2; exit 1; }
"$TERMUX_CLI" env delete "$SIBLING_ENV" --arch "$ARCH"
echo "  ok - a sibling environment sees and cleans the shared package archive cache"

"$TERMUX_CLI" env snapshot "$ENV_NAME" post-upgrade --arch "$ARCH"
apt_env remove -y tree
if run_env -- tree --version >"$FIX/tree-removed.out" 2>"$FIX/tree-removed.err"; then
    echo "FAIL: tree still runs after apt remove" >&2
    exit 1
fi
"$TERMUX_CLI" env restore "$ENV_NAME" post-upgrade --arch "$ARCH"
restored_tree="$(run_env -- tree --version)"
printf '%s\n' "$restored_tree" | rg -q 'tree' || { echo "FAIL: restoring snapshot did not restore tree" >&2; exit 1; }
apt_env purge -y tree
if run_env -- tree --version >"$FIX/tree-purged.out" 2>"$FIX/tree-purged.err"; then
    echo "FAIL: tree still runs after apt purge" >&2
    exit 1
fi
install_env tree
run_env -- tree --version | rg -q 'tree' || { echo "FAIL: tree did not reinstall after purge" >&2; exit 1; }
echo "  ok - apt update/install/reinstall/upgrade/remove/purge and snapshot restore"

if command -v dpkg-deb >/dev/null 2>&1; then
    echo "=== Testing recovery from a failed maintainer script ==="
    APT_FIXTURE_DIR="$(mktemp -d "$REPO_ROOT/.termux-runtime-apt.XXXXXX")"
    mkdir -p "$APT_FIXTURE_DIR/pkg/DEBIAN"
    chmod 755 "$APT_FIXTURE_DIR/pkg/DEBIAN"
    cat > "$APT_FIXTURE_DIR/pkg/DEBIAN/control" <<'EOF'
Package: termux-runtime-regression
Version: 1.0
Architecture: all
Maintainer: Termux Runtime Test <runtime@example.invalid>
Description: Disposable package for maintainer-script recovery regression
EOF
    cat > "$APT_FIXTURE_DIR/pkg/DEBIAN/postinst" <<'EOF'
#!/bin/sh
exit 1
EOF
    chmod 755 "$APT_FIXTURE_DIR/pkg/DEBIAN/postinst"
    dpkg-deb --build "$APT_FIXTURE_DIR/pkg" "$APT_FIXTURE_DIR/termux-runtime-regression.deb" >/dev/null
    if install_env "$APT_FIXTURE_DIR/termux-runtime-regression.deb" >"$FIX/dpkg-failure.out" 2>"$FIX/dpkg-failure.err"; then
        echo "FAIL: package with a failing postinst unexpectedly configured" >&2
        exit 1
    fi
    status="$(run_env -- dpkg-query -W -f='${Status}' termux-runtime-regression 2>/dev/null || true)"
    [[ "$status" == 'install ok half-configured' ]] || {
        echo "FAIL: interrupted package did not remain half-configured: $status" >&2
        cat "$FIX/dpkg-failure.err" >&2
        exit 1
    }
    postinst="$env_root/data/data/com.termux/files/usr/var/lib/dpkg/info/termux-runtime-regression.postinst"
    [ -f "$postinst" ] || { echo "FAIL: installed postinst fixture is missing" >&2; exit 1; }
    printf '#!/bin/sh\nexit 0\n' > "$postinst"
    chmod 755 "$postinst"
    run_env -- dpkg --configure -a
    status="$(run_env -- dpkg-query -W -f='${Status}' termux-runtime-regression)"
    [ "$status" = 'install ok installed' ] || { echo "FAIL: dpkg recovery did not configure fixture: $status" >&2; exit 1; }
    apt_env remove -y termux-runtime-regression
    echo "  ok - dpkg --configure -a recovered the interrupted package"
else
    echo "SKIP: dpkg-deb is unavailable for the interrupted-package test"
fi

echo "=== Testing Android compatibility and stronger isolation ==="
profile_process_filter=1
if [ "$ABI_NATIVE" = 0 ] && { [ "$ARCH" = armv7 ] || [ "$ARCH" = i686 ]; }; then
    check_process_isolation_rejected() {
        local label="$1"
        shift
        if "$TERMUX_CLI" run "$@" --arch "$ARCH" --env "$ENV_NAME" -- true >"$FIX/profile-blocked.out" 2>&1; then
            echo "FAIL: $label unexpectedly enabled process isolation with 32-bit QEMU" >&2
            exit 1
        fi
        rg -q 'PRoot process filtering cannot be combined with 32-bit QEMU' "$FIX/profile-blocked.out" || {
            echo "FAIL: $label rejection did not explain the proc/maps conflict" >&2
            cat "$FIX/profile-blocked.out" >&2
            exit 1
        }
    }
    check_process_isolation_rejected '--isolated=proc' --isolated=proc
    check_process_isolation_rejected '--profile android with explicit proc' --profile android --isolated=proc
    profile_process_filter=0
    echo "  ok - explicit PRoot process filtering is rejected for 32-bit QEMU"
fi

permission_dir="$env_root/data/data/com.termux/files/usr/tmp/android-permissions"
permission_ok_host="$permission_dir/owner-readable"
permission_denied_host="$permission_dir/owner-denied"
permission_ok_guest="/data/data/com.termux/files/usr/tmp/android-permissions/owner-readable"
permission_denied_guest="/data/data/com.termux/files/usr/tmp/android-permissions/owner-denied"
case "$ARCH" in
    x86_64) android_abi=x86_64;;
    aarch64) android_abi=arm64-v8a;;
    armv7) android_abi=armeabi-v7a;;
    i686) android_abi=x86;;
esac
mkdir -p "$permission_dir"
printf 'app-owned readable file\n' > "$permission_ok_host"
printf 'app-owned denied file\n' > "$permission_denied_host"
chmod 600 "$permission_ok_host"
chmod 000 "$permission_denied_host"
sleep 120 &
host_pid=$!
android_out="$("$TERMUX_CLI" run --profile android --android-api-level 33 --arch "$ARCH" --env "$ENV_NAME" -- \
    bash -c 'test "$(id -u)" = 10001 && test "$(stat -c %u "$3")" = 10001 && test -r "$3" && test ! -r "$4" && test ! -e /host-rootfs && test ! -e "$1" && test -c /dev/null && test ! -e /sys/kernel || exit 21; if [ "$5" = 1 ]; then test ! -e "/proc/$2" && ! kill -0 "$2" 2>/dev/null || exit 22; else test -e "/proc/$2" || exit 23; fi; test "$(getprop ro.build.version.sdk)" = 33 && test "$(getprop ro.build.version.release)" = 13 && test "$(getprop ro.product.cpu.abi)" = "$6" && test "$(getprop ro.product.cpu.abilist)" = "$6" && test -z "$(getprop ro.build.version.security_patch)" && ! getprop ro.build.version.sdk 35 >/dev/null 2>&1 && getprop | grep -q "\[ro.build.version.sdk\]: \[33\]" || exit 24; printf android-profile-ok' \
    termux-android-test "$sentinel" "$host_pid" "$permission_ok_guest" "$permission_denied_guest" "$profile_process_filter" "$android_abi")"
kill "$host_pid" 2>/dev/null || true
wait "$host_pid" 2>/dev/null || true
host_pid=""
printf '%s\n' "$android_out" | rg -q 'android-profile-ok' || {
    echo "FAIL: Android compatibility profile did not enforce its supported view" >&2
    printf '%s\n' "$android_out" >&2
    exit 1
}
default_api="$("$TERMUX_CLI" run --profile android --arch "$ARCH" --env "$ENV_NAME" -- getprop ro.build.version.sdk | tail -n 1)"
[ "$default_api" = 35 ] || { echo "FAIL: Android profile's default getprop API level was $default_api, expected 35" >&2; exit 1; }
latest_api="$("$TERMUX_CLI" run --profile android --android-api-level 37 --arch "$ARCH" --env "$ENV_NAME" -- bash -c 'test "$(getprop ro.build.version.sdk)" = 37 && test "$(getprop ro.build.version.release)" = 17 && printf api-37-ok' | tail -n 1)"
[ "$latest_api" = api-37-ok ] || { echo "FAIL: Android profile did not report API level 37 as Android 17" >&2; exit 1; }
if [ "$ARCH" = x86_64 ]; then
    if "$TERMUX_CLI" run --profile android --android-api-level 23 --arch "$ARCH" --env "$ENV_NAME" -- true >"$FIX/android-api-invalid.out" 2>&1; then
        echo "FAIL: Android profile accepted an unsupported API level" >&2
        exit 1
    fi
    rg -q 'API level must be an integer from 24 through 37' "$FIX/android-api-invalid.out" || {
        echo "FAIL: invalid Android API level did not report its supported range" >&2
        cat "$FIX/android-api-invalid.out" >&2
        exit 1
    }
fi
if [ "$profile_process_filter" = 0 ]; then
    printf '%s\n' "$android_out" | rg -q 'keeps the host process view visible' || {
        echo "FAIL: partial 32-bit Android profile did not explain visible host processes" >&2
        printf '%s\n' "$android_out" >&2
        exit 1
    }
    echo "  ok - partial Android profile keeps app permissions, private filesystem, devices, and kernel controls"
else
    echo "  ok - app permissions, private filesystem, process filtering, minimal devices, and hidden sysfs"
fi

if [ "$ARCH" = x86_64 ]; then
    echo "=== Testing Android profile kernel syscall behavior ==="
    gcc -O2 -static -Wall -Wextra -Werror \
        "$REPO_ROOT/proot/tests/probes/proc_isolation_syscalls.c" \
        -o "$FIX/profile-syscalls" || {
            echo "FAIL: could not build the static syscall regression helper" >&2
            exit 1
        }
    syscall_guest="$TERMUX_PREFIX/tmp/profile-syscalls"
    install -m 755 "$FIX/profile-syscalls" "$env_root$syscall_guest"
    syscall_out="$("$TERMUX_CLI" run --profile android --arch x86_64 --env "$ENV_NAME" -- "$syscall_guest")"
    for expected in 'swapon=errno:38' 'swapoff=errno:38' 'bpf=errno:38' \
        'perf_event_open=errno:2' 'open_by_handle_at=errno:95'; do
        printf '%s\n' "$syscall_out" | rg -q -F "$expected" || {
            echo "FAIL: Android profile did not enforce $expected" >&2
            printf '%s\n' "$syscall_out" >&2
            exit 1
        }
    done
    echo "  ok - swap, BPF, perf, and file-handle syscalls return the profile's documented errors"
fi

echo "=== Testing optional Linux namespace isolation ==="
namespace_doctor="$("$TERMUX_CLI" doctor --arch "$ARCH" --json)"
if printf '%s\n' "$namespace_doctor" | jq -e '.proot_namespaces == 1' >/dev/null; then
    sleep 120 &
    host_pid=$!
    namespace_args=(--backend proot --arch "$ARCH" --env "$ENV_NAME" --isolated=namespaces)
    namespace_expect_app_uid=0
    if [ "$profile_process_filter" = 0 ]; then
        namespace_args+=(--profile android)
        namespace_expect_app_uid=1
    fi
    namespace_out="$("$TERMUX_CLI" run "${namespace_args[@]}" -- \
        bash -c 'test -r /proc/self/maps && test ! -e /host-rootfs && test ! -e "/proc/$1" && test ! -e "$2" && { test "$3" = 0 || test "$(id -u)" = 10001; } && printf namespace-isolation-ok' \
        termux-namespace-test "$host_pid" "$sentinel" "$namespace_expect_app_uid")"
    kill "$host_pid" 2>/dev/null || true
    wait "$host_pid" 2>/dev/null || true
    host_pid=""
    [ "$namespace_out" = namespace-isolation-ok ] || {
        echo "FAIL: Linux namespaces did not isolate PID and filesystem views" >&2
        printf '%s\n' "$namespace_out" >&2
        exit 1
    }
    echo "  ok - user, mount, and PID namespaces contain PRoot and its guest"
else
    if "$TERMUX_CLI" run --backend proot --arch "$ARCH" --env "$ENV_NAME" \
        --isolated=namespaces -- true >"$FIX/namespaces-unavailable.out" 2>&1; then
        echo "FAIL: unsupported Linux namespaces were silently accepted" >&2
        exit 1
    fi
    rg -q 'Linux user/mount/PID namespaces are unavailable' "$FIX/namespaces-unavailable.out" || {
        echo "FAIL: unavailable namespace request did not explain the host limitation" >&2
        cat "$FIX/namespaces-unavailable.out" >&2
        exit 1
    }
    echo "  ok - host namespace restriction is detected and reported without fallback"
fi
if printf '%s\n' "$namespace_doctor" | jq -e '.proot_network_namespace == 1' >/dev/null; then
    host_netns="$(readlink /proc/self/ns/net)"
    isolated_netns="$("$TERMUX_CLI" run --backend proot --arch "$ARCH" --env "$ENV_NAME" \
        --isolated=fs,net,namespaces -- readlink /proc/self/ns/net)"
    [ "$isolated_netns" != "$host_netns" ] || {
        echo "FAIL: network namespace isolation retained the host network namespace" >&2
        exit 1
    }
    echo "  ok - optional network namespace has a distinct kernel namespace identity"
else
    if "$TERMUX_CLI" run --backend proot --arch "$ARCH" --env "$ENV_NAME" \
        --isolated=net,namespaces -- true >"$FIX/network-namespace-unavailable.out" 2>&1; then
        echo "FAIL: unsupported network namespace request was silently accepted" >&2
        exit 1
    fi
    rg -q 'Linux user/mount/PID/network namespaces are unavailable' "$FIX/network-namespace-unavailable.out" || {
        echo "FAIL: unavailable network namespace request did not explain the host limitation" >&2
        cat "$FIX/network-namespace-unavailable.out" >&2
        exit 1
    }
    echo "  ok - unavailable network namespaces are reported separately"
fi

resource_out="$("$TERMUX_CLI" run --backend proot --arch "$ARCH" --env "$ENV_NAME" --isolated=resources --cpu-limit 1 -- nproc)"
[ "$resource_out" = 1 ] || { echo "FAIL: CPU limit was not reflected to the guest: $resource_out" >&2; exit 1; }
echo "  ok - configurable PRoot resource profile reports one CPU"

"$TERMUX_CLI" env delete "$ENV_NAME" --arch "$ARCH"
echo "PASS: $ARCH Termux runtime, package lifecycle, shared apt cache, and snapshots"

#!/data/data/com.termux/files/usr/bin/bash
# Small, read-only Android property view for scripts running in the Android
# compatibility profile. This is intentionally not a property service.
set -u

api="${TERMUX_RUNTIME_ANDROID_API_LEVEL:-35}"
abi="${TERMUX_RUNTIME_ANDROID_CPU_ABI:-}"

release_for_api() {
    case "$1" in
        24) printf '7.0\n';;
        25) printf '7.1\n';;
        26) printf '8.0\n';;
        27) printf '8.1\n';;
        28) printf '9\n';;
        29) printf '10\n';;
        30) printf '11\n';;
        31|32) printf '12\n';;
        33) printf '13\n';;
        34) printf '14\n';;
        35) printf '15\n';;
        36) printf '16\n';;
        37) printf '17\n';;
        *) return 1;;
    esac
}

property_value() {
    case "$1" in
        ro.build.version.sdk) printf '%s\n' "$api";;
        ro.build.version.release) release_for_api "$api" || :;;
        ro.product.cpu.abi|ro.product.cpu.abilist) printf '%s\n' "$abi";;
        *) return 1;;
    esac
}

if [ "$#" -eq 0 ]; then
    for key in ro.build.version.sdk ro.build.version.release \
        ro.product.cpu.abi ro.product.cpu.abilist; do
        value="$(property_value "$key" 2>/dev/null || true)"
        [ -n "$value" ] && printf '[%s]: [%s]\n' "$key" "$value"
    done
    exit 0
fi

if [ "$#" -ne 1 ]; then
    printf 'getprop: this Android profile exposes read-only properties\n' >&2
    exit 1
fi

property_value "$1" 2>/dev/null || :

#!/data/data/com.termux/files/usr/bin/bash
# Bounded Termux Nix M13 acceptance inside the enforcing microVM backend.
# Runs real bootstrap/evaluation/flake/signed-cache/profile/package operations;
# the full repeated-generation lifecycle is exercised in the PRoot suite
# (guest_functional.sh). Kept focused because CI microVM runners use TCG.
set -u

PREFIX=${PREFIX:-/data/data/com.termux/files/usr}
HOME=${HOME:-/data/data/com.termux/files/home}
PASS=0
FAIL=0

ok() { PASS=$((PASS + 1)); printf 'PASS: %s\n' "$*"; }
bad() { FAIL=$((FAIL + 1)); printf 'FAIL: %s\n' "$*"; }

run_check() {
    local desc=$1
    shift
    local out rc
    out=$("$@" 2>&1)
    rc=$?
    if [ $rc -eq 0 ]; then
        ok "$desc"
    else
        bad "$desc (rc=$rc): $(printf '%s' "$out" | tail -n 4 | tr '\n' ' ')"
    fi
}

run_match() {
    local desc=$1 pat=$2
    shift 2
    local out rc
    out=$("$@" 2>&1)
    rc=$?
    if [ $rc -eq 0 ] && printf '%s\n' "$out" | grep -Eq -- "$pat"; then
        ok "$desc"
    else
        bad "$desc (rc=$rc, missing /$pat/): $(printf '%s' "$out" | tail -n 4 | tr '\n' ' ')"
    fi
}

echo "== microVM Nix environment (real termux-nix M13 bootstrap)"
echo "PREFIX=$PREFIX HOME=$HOME uid=$(id -u)"
run_match "new prefix bash runs" 'bash' bash -c 'echo bash-ok'
run_match "Nix binary is the Termux port 2.36.0" '^nix \(Nix\) 2\.36\.0' nix --version
run_match "Nix build marker is termux-nix m13" 'termux-nix-build m13' \
    bash -c 'cat "$PREFIX"/nix/store/*-nix-*/share/nix/termux-build-marker.txt 2>/dev/null | head -n 1'
run_check "native termux-nix frontend exists" test -x "$PREFIX/nix/bin/termux-nix"
run_match "pkg is the native termux-nix frontend" 'pkg' pkg help
run_check "bootstrap state manager is nix" test "$(cat "$PREFIX/nix/var/lib/termux-nix/manager" 2>/dev/null)" = nix
run_check "store database exists" test -s "$PREFIX/nix/var/nix/db/db.sqlite"
run_check "default profile exists" test -e "$PREFIX/nix/var/nix/profiles/default"
run_check "no APT in the Nix prefix" test ! -x "$PREFIX/bin/apt-get"
run_match "nix.conf enforces signed substitution" '^require-sigs = true$' grep -E '^require-sigs = true$' "$PREFIX/nix/etc/nix.conf"
run_match "nix.conf uses HTTPS substituters" '^substituters = https://' grep -E '^substituters = https://' "$PREFIX/nix/etc/nix.conf"
run_check "store has nix and seed paths" bash -c 'ls -d "$PREFIX"/nix/store/*-nix-* >/dev/null'

echo "== Nix evaluation, signed cache and flake termux"
out=$(nix eval --json --expr '1+1' 2>&1)
rc=$?
if [ $rc -eq 0 ] && [ "$out" = "2" ]; then ok "nix eval --json 1+1 -> 2"; else bad "nix eval 1+1 (rc=$rc out=$out)"; fi
run_match "nix search termux hello (signed flake catalog)" '"description"' \
    bash -c 'nix search --json termux hello 2>/dev/null'
run_check "nix flake show termux" bash -c 'nix flake show termux >/dev/null'
out=$(nix build --no-link --print-out-paths termux#hello 2>&1)
rc=$?
hello_path=$(printf '%s\n' "$out" | tail -n 1)
if [ $rc -eq 0 ] && [ -n "$hello_path" ] && [ -x "$hello_path/bin/hello" ] &&
    [ "$("$hello_path/bin/hello")" = "Hello, world!" ]; then
    ok "nix build termux#hello reuses signed store path and executes"
else
    bad "nix build termux#hello (rc=$rc out=$(printf '%s' "$out" | tail -n 2 | tr '\n' ' '))"
fi
run_match "nix shell termux#hello --command hello" 'Hello, world!' \
    nix shell termux#hello --command hello
alt_profile="$HOME/trvm-nix-microvm-profile"
run_check "nix profile add termux#hello (disposable profile)" \
    nix profile add --profile "$alt_profile" termux#hello
if nix profile list --profile "$alt_profile" --json 2>/dev/null | grep -q -- '-hello-'; then
    ok "nix profile list reports hello"
else
    bad "nix profile list missing hello"
fi
run_check "nix profile remove hello (disposable profile)" \
    nix profile remove --profile "$alt_profile" "$hello_path"
run_check "nix profile rollback restores hello" \
    nix profile rollback --profile "$alt_profile"
if nix profile list --profile "$alt_profile" --json 2>/dev/null | grep -q -- '-hello-'; then
    ok "nix profile rollback restores hello in disposable profile"
else
    bad "hello not restored after nix profile rollback"
fi

echo "== signed package manager operations (update, install, execute, remove)"
run_check "pkg update (signed snapshot)" pkg update
run_match "pkg search finds hello" 'hello' pkg search hello
gen0=$(readlink -f "$PREFIX/nix/var/nix/profiles/default" 2>/dev/null || true)
run_check "pkg install hello from signed cache" pkg install hello
gen1=$(readlink -f "$PREFIX/nix/var/nix/profiles/default" 2>/dev/null || true)
if [ -n "$gen0" ] && [ -n "$gen1" ] && [ "$gen0" != "$gen1" ]; then
    ok "pkg install creates a new profile generation"
else
    bad "install generation unchanged (gen0=$gen0 gen1=$gen1)"
fi
run_match "pkg list-installed reports hello" 'hello' pkg list-installed
run_match "installed hello executes (Hello, world!)" 'Hello, world!' pkg run hello
run_match "pkg info hello" 'hello' pkg info hello
run_check "pkg files hello returns paths" bash -c 'pkg files hello 2>&1 | head -n 1 | grep -q .'
run_check "pkg remove hello" pkg remove hello
if pkg list-installed 2>/dev/null | grep -Eq 'hello'; then
    bad "hello still listed after remove"
else
    ok "hello removed from profile"
fi
run_check "pkg clean --dry-run (GC reachable without deletion)" pkg clean --dry-run

echo "== final"
printf 'RESULTADO: PASS=%s FAIL=%s\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]

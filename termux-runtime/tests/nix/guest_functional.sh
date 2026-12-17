#!/data/data/com.termux/files/usr/bin/bash
# Functional acceptance checks for the real termux-nix bootstrap inside a
# Termux Runtime environment. Run through `termux run --env NAME --backend proot`.
# Uses the published Nix-for-Termux prefix (Nix 2.36.0, native pkg, signed
# binary cache) and exercises evaluation, package substitution/installation,
# execution, profile generations/rollback and manager operations.
set -u

PREFIX=${PREFIX:-/data/data/com.termux/files/usr}
HOME=${HOME:-/data/data/com.termux/files/home}
PASS=0
FAIL=0

ok() { PASS=$((PASS + 1)); printf 'PASS: %s\n' "$*"; }
bad() { FAIL=$((FAIL + 1)); printf 'FAIL: %s\n' "$*"; }

run_check() { # desc command...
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

run_match() { # desc regex command...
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

echo "== environment"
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

echo "== Nix evaluation and local store operations"
out=$(nix eval --json --expr '1+1' 2>&1)
rc=$?
if [ $rc -eq 0 ] && [ "$out" = "2" ]; then
    ok "nix eval --json 1+1 -> 2"
else
    bad "nix eval 1+1 (rc=$rc out=$out)"
fi
out=$(nix eval --json --expr '"termux-runtime-nix"' 2>&1)
rc=$?
if [ $rc -eq 0 ] && [ "$out" = '"termux-runtime-nix"' ]; then
    ok "nix eval --json string literal"
else
    bad "nix eval string (rc=$rc out=$out)"
fi
printf 'trvm-nix-input\n' > "$HOME/trvm-nix-input.txt"
run_match "nix store prefetch-file local input works" 'trvm-nix-input' \
    bash -c 'nix store prefetch-file "file://$HOME/trvm-nix-input.txt" 2>&1 | head -c 200; echo'
if [ -f "$PREFIX/nix/etc/termux-flake/flake.nix" ]; then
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
        bad "nix build termux#hello (rc=$rc out=$out)"
    fi
    run_match "nix subset: shell termux#hello --command hello" 'Hello, world!' \
        nix shell termux#hello --command hello
    alt_profile="$HOME/trvm-nix-alt-profile"
    run_check "nix profile add termux#hello (disposable profile)" \
        nix profile add --profile "$alt_profile" termux#hello
    if nix profile list --profile "$alt_profile" --json 2>/dev/null | grep -q -- '-hello-'; then
        ok "nix profile list reports hello"
    else
        bad "nix profile list missing hello"
    fi
    run_check "nix profile remove hello (disposable profile)" \
        nix profile remove --profile "$alt_profile" "$hello_path"
    if nix profile list --profile "$alt_profile" --json 2>/dev/null | grep -q -- '-hello-'; then
        bad "hello still present after nix profile remove"
    else
        ok "nix profile remove removes hello"
    fi
    run_check "nix profile rollback restores hello" \
        nix profile rollback --profile "$alt_profile"
    if nix profile list --profile "$alt_profile" --json 2>/dev/null | grep -q -- '-hello-'; then
        ok "nix profile rollback restores hello in disposable profile"
    else
        bad "hello not restored after nix profile rollback"
    fi
else
    bad "shipped bootstrap lacks termux flake"
fi

echo "== package manager: update, install, execute, remove"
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
out=$(pkg files hello 2>&1)
rc=$?
if [ $rc -eq 0 ] && [ -n "$out" ]; then
    ok "pkg files hello returns paths"
else
    bad "pkg files hello (rc=$rc)"
fi

echo "== upgrade/no-op, removal and clean"
run_check "pkg upgrade (no-op with current catalog)" pkg upgrade
run_check "pkg remove hello" pkg remove hello
run_check "pkg rollback restores hello" pkg rollback
if pkg list-installed 2>/dev/null | grep -Eq 'hello'; then
    ok "pkg rollback restores hello in profile"
else
    bad "hello not restored after pkg rollback"
fi
run_check "pkg remove hello again" pkg remove hello
gen2=$(readlink -f "$PREFIX/nix/var/nix/profiles/default" 2>/dev/null || true)
if [ -n "$gen1" ] && [ -n "$gen2" ] && [ "$gen1" != "$gen2" ]; then
    ok "pkg remove creates a new profile generation"
else
    bad "remove generation unchanged (gen1=$gen1 gen2=$gen2)"
fi
if pkg list-installed 2>/dev/null | grep -Eq '^hello([[:space:]]|$)' || pkg list-installed 2>/dev/null | grep -Eq 'termux-hello'; then
    bad "hello still listed after remove"
else
    ok "hello removed from profile"
fi
if pkg run hello >/dev/null 2>&1; then
    bad "removed hello still executes"
else
    ok "removed hello no longer executes"
fi
run_check "pkg clean --dry-run (GC reachable without deletion)" pkg clean --dry-run

echo "== final"
printf 'RESULTADO: PASS=%s FAIL=%s\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]

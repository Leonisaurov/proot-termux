#!/usr/bin/env bash
# Regresión del shadow de pipes: PRoot mantiene una referencia al extremo de
# lectura de cada pipe para evitar EPIPE en process substitution. Si esa
# referencia no se suelta cuando el pipe ya tiene datos, `productor | head`
# se queda bloqueado para siempre (el shadow es un lector que nunca lee).
set -uo pipefail

TMPDIR=${TMPDIR:-/tmp}
export TMPDIR

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)

find_proot() {
	local candidate
	for candidate in "${PROOT_BIN:-}" "${PROOT:-}" "$ROOT/src/proot" "$ROOT/build-host/proot"; do
		if [ -n "$candidate" ] && [ -x "$candidate" ]; then
			printf '%s\n' "$candidate"
			return 0
		fi
	done
	return 1
}

PROOT=$(find_proot) || { echo "SKIP: proot no disponible"; exit 0; }
BASH_BIN=$(command -v bash) || { echo "SKIP: falta bash"; exit 0; }
TIMEOUT_BIN=$(command -v timeout) || { echo "SKIP: falta timeout"; exit 0; }

FAILS=0
ERR="$TMPDIR/pipe-shadow.$$.err"
trap 'rm -f -- "$ERR"' EXIT INT TERM
fail() { echo "FAIL: $*" >&2; FAILS=$((FAILS + 1)); }
pass() { echo "  ok - $*"; }

# Ejecuta un script con el bash del host dentro de proot (-r /). El timeout
# convierte un cuelgue en fallo reportable en vez de colgar la suite.
guest() {
	"$TIMEOUT_BIN" 20 "$PROOT" -r / "$BASH_BIN" -c "$1" 2>"$ERR"
}

# 1. El caso que colgaba: el productor infinito debe morir con EPIPE.
if guest 'yes | head -1 >/dev/null'; then
	pass "yes | head -1 termina"
else
	fail "yes | head -1 no terminó"
fi

# 2. Un productor grande con un único consumidor.
if [ "$(guest 'seq 100000 | head -1')" = 1 ]; then
	pass "seq | head -1 devuelve 1"
else
	fail "seq | head -1 no devolvió 1"
fi

# 3. Pipe intermedio cerrado por head -c.
if guest 'test "$(cat /dev/zero | head -c 10 | wc -c)" = 10'; then
	pass "head -c cierra el pipe intermedio"
else
	fail "cat /dev/zero | head -c 10 no terminó"
fi

# 4. Consumidor que abandona con el pipe potencialmente lleno.
if guest 'yes | (read x; exit)'; then
	pass "lector que abandona no bloquea al productor"
else
	fail "yes | (read x; exit) no terminó"
fi

# 4b. Consumidor que no lee nada: el SIGIO del shadow debe despertar al loop.
if guest 'yes | true'; then
	pass "consumidor que no lee libera al productor"
else
	fail "yes | true no terminó"
fi
if guest 'echo <(head -c 100000 /dev/zero) >/dev/null'; then
	pass "substitution con escritura grande no se bloquea"
else
	fail "echo <(head -c 100000 /dev/zero) no terminó"
fi

# 5. Process substitution: el motivo original del shadow, sin EPIPE.
if guest 'for i in $(seq 30); do echo <(echo a) >/dev/null; done' &&
	! grep -q 'Broken pipe' "$ERR"; then
	pass "process substitution no produce EPIPE"
else
	fail "process substitution produjo EPIPE o falló"
fi
if [ "$(guest 'cat <(echo hi)')" = hi ]; then
	pass "cat <(echo hi)"
else
	fail "cat <(echo hi) no devolvió hi"
fi
if guest 'diff <(seq 3) <(seq 3)'; then
	pass "diff con dos substitutions"
else
	fail "diff <(seq 3) <(seq 3)"
fi

if [ "$FAILS" -ne 0 ]; then
	echo "FAILURES: $FAILS"
	exit 1
fi
echo "PASS: pipe shadow conserva EPIPE y process substitution"

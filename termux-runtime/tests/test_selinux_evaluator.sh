#!/usr/bin/env bash
# Test the userspace SELinux evaluator (termux-selinux).
#
# Builds libsepol/checkpolicy if needed (sources pinned by
# scripts/build-selinux-tools.sh), compiles the evaluator and the test fixture,
# and checks the JSON contract and access decisions.
#
# Exit codes: 0 pass, 1 failure, 77 clear SKIP (libsepol unavailable).
set -uo pipefail

cd "$(dirname "$0")/.."

PREFIX="${SELINUX_PREFIX:-$HOME/Develop/.tmp/selinux-prefix}"
TMPDIR="${TMPDIR:-/tmp}"
mkdir -p "$TMPDIR"
FIX="$(mktemp -d "$TMPDIR/termux-selinux-test.XXXXXX")"
trap 'rm -rf -- "$FIX"' EXIT INT TERM

if ! command -v python3 >/dev/null 2>&1; then
    echo "FAIL: python3 is required for JSON validation" >&2
    exit 1
fi

if ! command -v gcc >/dev/null 2>&1; then
    echo "SKIP: gcc not available; cannot build SELinux evaluator"
    exit 77
fi

# Build libsepol + checkpolicy if the prefix is not already ready. If the
# sources cannot be fetched/built (offline host, no cache, missing toolchain),
# report a clear SKIP instead of a false PASS.
if ! [ -f "$PREFIX/lib/libsepol.a" ] || ! [ -x "$PREFIX/bin/checkpolicy" ] ||
   ! [ -f "$PREFIX/include/sepol/policydb/services.h" ]; then
    echo "== building pinned SELinux tools (3.12.1) into $PREFIX =="
    if ! bash scripts/build-selinux-tools.sh --prefix "$PREFIX" >"$FIX/build-tools.log" 2>&1; then
        echo "SKIP: libsepol/checkpolicy unavailable and could not be built"
        tail -20 "$FIX/build-tools.log" | sed 's/^/  | /'
        exit 77
    fi
fi

echo "== building termux-selinux evaluator =="
if ! bash scripts/build-selinux-evaluator.sh --prefix "$PREFIX" --output "$FIX/termux-selinux" >"$FIX/build-eval.log" 2>&1; then
    echo "FAIL: evaluator build failed"
    cat "$FIX/build-eval.log" >&2
    exit 1
fi
BIN="$FIX/termux-selinux"

echo "== compiling fixture policy =="
if ! "$PREFIX/bin/checkpolicy" -M -c 35 -o "$FIX/fixture.policy" tests/selinux/fixture.te >"$FIX/fixture.log" 2>&1; then
    echo "FAIL: fixture.te did not compile with checkpolicy"
    cat "$FIX/fixture.log" >&2
    exit 1
fi
POLICY="$FIX/fixture.policy"
[ -f tests/selinux/fixture.policy ] || { echo "FAIL: committed fixture.policy missing" >&2; exit 1; }

cat > "$FIX/check_json.py" <<'PY'
import hashlib, json, sys

def load(path):
    with open(path, "r", encoding="utf-8") as f:
        return json.load(f)

def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        h.update(f.read())
    return h.hexdigest()

def fail(msg):
    print(msg, file=sys.stderr)
    sys.exit(1)

cmd = sys.argv[1]
try:
    d = load(sys.argv[2])
except Exception as e:
    fail(f"invalid JSON: {e}")

if d.get("classification") != "simulated" or d.get("engine") != "libsepol":
    fail("missing/incorrect classification=simulated or engine=libsepol")

if cmd == "info":
    policy = sys.argv[3]
    if d.get("policy_sha256") != sha256(policy):
        fail("policy_sha256 mismatch")
    if d.get("mls") is not True or d.get("version") != 35:
        fail(f"unexpected mls/version: {d.get('mls')}/{d.get('version')}")
    c = d.get("counts", {})
    for k in ("types", "classes", "roles", "users", "bools"):
        if not isinstance(c.get(k), int) or c.get(k) <= 0 and k != "bools":
            fail(f"bad counts.{k}: {c.get(k)!r}")
    if not isinstance(c.get("bools"), int):
        fail("bad counts.bools")
elif cmd == "eval":
    policy = sys.argv[3]
    if d.get("policy_sha256") != sha256(policy):
        fail("policy_sha256 mismatch")
    for k in ("source", "target", "class", "perms", "allowed", "denied_perms"):
        if k not in d:
            fail(f"missing key {k}")
    if not isinstance(d["allowed"], bool) or not isinstance(d["perms"], list):
        fail("allowed/perms have wrong types")
    perms = {p["name"]: p["allowed"] for p in d["perms"]}
    denied = [p["name"] for p in d["perms"] if not p["allowed"]]
    if denied != d["denied_perms"]:
        fail(f"denied_perms mismatch: {denied} vs {d['denied_perms']}")
    if d["allowed"] != (len(denied) == 0):
        fail("global allowed does not match per-perm results")
elif cmd == "validate":
    for k in ("context", "valid"):
        if k not in d:
            fail(f"missing key {k}")
    if not isinstance(d["valid"], bool):
        fail("valid is not bool")
elif cmd == "allowed":
    if not isinstance(d.get("allowed_perms"), list):
        fail("allowed_perms missing/not list")
else:
    fail(f"unknown check command {cmd}")

sys.exit(0)
PY

PASS=0
FAIL=0
ok() { PASS=$((PASS + 1)); echo "PASS: $1"; }
bad() { FAIL=$((FAIL + 1)); echo "FAIL: $1" >&2; }

SRC="u:r:untrusted_app_27:s0:c0,c1"
TGT="u:object_r:app_data_file:s0:c0,c1"

# 1. info
"$BIN" info --policy "$POLICY" > "$FIX/info.json" 2>"$FIX/info.err"
rc=$?
if [ "$rc" -eq 0 ] && python3 "$FIX/check_json.py" info "$FIX/info.json" "$POLICY"; then
    ok "info JSON (classification/engine/version/mls/counts/sha256)"
else
    bad "info JSON (rc=$rc)"; cat "$FIX/info.err" >&2
fi

# 2. read allowed
"$BIN" eval --policy "$POLICY" --source "$SRC" --target "$TGT" \
    --class file --perm read > "$FIX/read.json" 2>"$FIX/read.err"
rc=$?
if [ "$rc" -eq 0 ] && python3 "$FIX/check_json.py" eval "$FIX/read.json" "$POLICY" &&
   python3 - "$FIX/read.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d["allowed"] is True and d["denied_perms"] == []
assert d["source"].startswith("u:r:untrusted_app_27") and d["class"] == "file"
assert d["perms"] == [{"name": "read", "allowed": True}]
PY
then ok "eval read allowed (exit 0, allowed=true)"
else bad "eval read allowed (rc=$rc)"; cat "$FIX/read.err" >&2; cat "$FIX/read.json" >&2; fi

# 3. link implicitly denied -> exit 1
"$BIN" eval --policy "$POLICY" --source "$SRC" --target "$TGT" \
    --class file --perm link > "$FIX/link.json" 2>"$FIX/link.err"
rc=$?
if [ "$rc" -eq 1 ] && python3 "$FIX/check_json.py" eval "$FIX/link.json" "$POLICY" &&
   python3 - "$FIX/link.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d["allowed"] is False and d["denied_perms"] == ["link"]
assert d["perms"] == [{"name": "link", "allowed": False}]
assert "te" in d.get("deny_reason", [])
PY
then ok "eval link denied (exit 1, implicit deny)"
else bad "eval link denied (rc=$rc)"; cat "$FIX/link.err" >&2; cat "$FIX/link.json" >&2; fi

# 4. execute_no_trans allowed
"$BIN" eval --policy "$POLICY" --source "$SRC" --target "$TGT" \
    --class file --perm execute_no_trans > "$FIX/exec.json" 2>"$FIX/exec.err"
rc=$?
if [ "$rc" -eq 0 ] && python3 "$FIX/check_json.py" eval "$FIX/exec.json" "$POLICY" &&
   python3 - "$FIX/exec.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d["allowed"] is True and d["perms"] == [{"name": "execute_no_trans", "allowed": True}]
PY
then ok "eval execute_no_trans allowed (exit 0)"
else bad "eval execute_no_trans allowed (rc=$rc)"; cat "$FIX/exec.err" >&2; cat "$FIX/exec.json" >&2; fi

# 5. mixed permissions: read allowed, link denied
"$BIN" eval --policy "$POLICY" --source "$SRC" --target "$TGT" \
    --class file --perm read --perm link > "$FIX/mixed.json" 2>"$FIX/mixed.err"
rc=$?
if [ "$rc" -eq 1 ] && python3 "$FIX/check_json.py" eval "$FIX/mixed.json" "$POLICY" &&
   python3 - "$FIX/mixed.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d["allowed"] is False and d["denied_perms"] == ["link"]
assert {p["name"]: p["allowed"] for p in d["perms"]} == {"read": True, "link": False}
PY
then ok "eval mixed perms (allowed=false, denied_perms=[link])"
else bad "eval mixed perms (rc=$rc)"; cat "$FIX/mixed.err" >&2; cat "$FIX/mixed.json" >&2; fi

# 6. MLS/MCS mismatch denied by constraint
"$BIN" eval --policy "$POLICY" --source "u:r:untrusted_app_27:s0:c0" --target "$TGT" \
    --class file --perm read > "$FIX/mls.json" 2>"$FIX/mls.err"
rc=$?
if [ "$rc" -eq 1 ] && python3 "$FIX/check_json.py" eval "$FIX/mls.json" "$POLICY" &&
   python3 - "$FIX/mls.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d["allowed"] is False and d["denied_perms"] == ["read"]
assert "constraint" in d.get("deny_reason", []), d.get("deny_reason")
PY
then ok "eval MLS/MCS mismatch denied by constraint (exit 1)"
else bad "eval MLS mismatch (rc=$rc)"; cat "$FIX/mls.err" >&2; cat "$FIX/mls.json" >&2; fi

# 7. validate-context: valid context
"$BIN" validate-context --policy "$POLICY" --context "$SRC" > "$FIX/vc_ok.json" 2>"$FIX/vc_ok.err"
rc=$?
if [ "$rc" -eq 0 ] && python3 "$FIX/check_json.py" validate "$FIX/vc_ok.json" &&
   python3 - "$FIX/vc_ok.json" <<'PY'
import json, sys
assert json.load(open(sys.argv[1]))["valid"] is True
PY
then ok "validate-context valid context (exit 0, valid=true)"
else bad "validate-context valid (rc=$rc)"; cat "$FIX/vc_ok.err" >&2; cat "$FIX/vc_ok.json" >&2; fi

# 8. validate-context: invalid MLS category
"$BIN" validate-context --policy "$POLICY" --context "u:r:untrusted_app_27:s0:c9" > "$FIX/vc_cat.json" 2>/dev/null
rc=$?
if [ "$rc" -eq 1 ] && python3 "$FIX/check_json.py" validate "$FIX/vc_cat.json" &&
   python3 - "$FIX/vc_cat.json" <<'PY'
import json, sys
assert json.load(open(sys.argv[1]))["valid"] is False
PY
then ok "validate-context invalid MLS category rejected (exit 1, valid=false)"
else bad "validate-context invalid category (rc=$rc)"; cat "$FIX/vc_cat.json" >&2; fi

# 9. validate-context: unknown type
"$BIN" validate-context --policy "$POLICY" --context "u:r:no_such_type:s0:c0" > "$FIX/vc_type.json" 2>/dev/null
rc=$?
if [ "$rc" -eq 1 ] && python3 "$FIX/check_json.py" validate "$FIX/vc_type.json" &&
   python3 - "$FIX/vc_type.json" <<'PY'
import json, sys
assert json.load(open(sys.argv[1]))["valid"] is False
PY
then ok "validate-context unknown type rejected (exit 1, valid=false)"
else bad "validate-context unknown type (rc=$rc)"; cat "$FIX/vc_type.json" >&2; fi

# 10. validate-context: malformed context
"$BIN" validate-context --policy "$POLICY" --context "garbage" > "$FIX/vc_bad.json" 2>/dev/null
rc=$?
if [ "$rc" -eq 1 ] && python3 "$FIX/check_json.py" validate "$FIX/vc_bad.json" &&
   python3 - "$FIX/vc_bad.json" <<'PY'
import json, sys
assert json.load(open(sys.argv[1]))["valid"] is False
PY
then ok "validate-context malformed context rejected (exit 1, valid=false)"
else bad "validate-context malformed context (rc=$rc)"; cat "$FIX/vc_bad.json" >&2; fi

# 11. allowed command lists effective permissions
"$BIN" allowed --policy "$POLICY" --source "$SRC" --target "$TGT" --class file > "$FIX/allowed.json" 2>/dev/null
rc=$?
if [ "$rc" -eq 0 ] && python3 "$FIX/check_json.py" allowed "$FIX/allowed.json" &&
   python3 - "$FIX/allowed.json" <<'PY'
import json, sys
p = set(json.load(open(sys.argv[1]))["allowed_perms"])
assert {"read", "write", "execute", "execute_no_trans"} <= p, p
assert "link" not in p, p
PY
then ok "allowed lists effective permissions (read/write/execute/execute_no_trans, no link)"
else bad "allowed command (rc=$rc)"; cat "$FIX/allowed.json" >&2; fi

# 12. error exit code 2 for unknown permission
"$BIN" eval --policy "$POLICY" --source "$SRC" --target "$TGT" \
    --class file --perm no_such_perm > "$FIX/errperm.json" 2>/dev/null
rc=$?
if [ "$rc" -eq 2 ] && python3 - "$FIX/errperm.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert "error" in d and d.get("classification") == "simulated"
PY
then ok "eval unknown permission returns exit 2 with JSON error"
else bad "eval unknown permission exit 2 (rc=$rc)"; cat "$FIX/errperm.json" >&2; fi

# 13. error exit code 2 for missing policy file
"$BIN" info --policy "$FIX/does-not-exist.policy" > "$FIX/errfile.json" 2>/dev/null
rc=$?
if [ "$rc" -eq 2 ] && python3 - "$FIX/errfile.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert "error" in d and d.get("classification") == "simulated"
PY
then ok "missing policy returns exit 2 with JSON error"
else bad "missing policy exit 2 (rc=$rc)"; cat "$FIX/errfile.json" >&2; fi

# 14. transition computation from compiled type_transition rule
"$BIN" transition --policy "$POLICY" --source "u:r:shell:s0:c0.c3" \
    --target "u:r:untrusted_app_27:s0:c0.c3" --class process > "$FIX/transition.json" 2>/dev/null
rc=$?
if [ "$rc" -eq 0 ] && python3 - "$FIX/transition.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("classification") == "simulated" and d.get("engine") == "libsepol"
assert d.get("result_context") == "u:r:untrusted_app_27:s0:c0.c3", d
PY
then ok "transition computes domain transition context (simulated)"
else bad "transition (rc=$rc)"; cat "$FIX/transition.json" >&2; fi

echo
echo "SELinux evaluator tests: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]

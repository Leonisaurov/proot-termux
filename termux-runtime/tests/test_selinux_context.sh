#!/usr/bin/env bash
# Tests for compact AOSP SELinux context resolution (TRCX/1), libselinux
# text file_contexts semantics, and simulated restorecon. All results are
# labelled simulated; no host security.selinux label is touched.
set -uo pipefail

cd "$(dirname "$0")/.."
ROOT="$PWD"
TMP="$(mktemp -d "${TMPDIR:-/tmp/opencode}/tr-selinux-context.XXXXXX")"
trap 'rm -rf -- "$TMP"' EXIT INT TERM

BIN="$ROOT/src/termux-context"
if [ ! -x "$BIN" ]; then
  gcc -O2 -Wall -Wextra -o "$BIN" src/termux-context.c src/termux-context-core.c || {
    echo "FAIL: could not build termux-context"; exit 1;
  }
fi

P13="$ROOT/policies/selinux/aosp-android13-plat-vendor-ts28/contexts.bin"
P14="$ROOT/policies/selinux/aosp-android14-plat-vendor-ts28/contexts.bin"
[ -f "$P13" ] || { echo "FAIL: missing $P13"; exit 1; }
[ -f "$P14" ] || { echo "FAIL: missing $P14"; exit 1; }

pass=0 fail=0
ok() { echo "PASS: $*"; pass=$((pass + 1)); }
bad() { echo "FAIL: $*" >&2; fail=$((fail + 1)); }

expect_context() {
  local desc="$1" want="$2"; shift 2
  local out rc
  out="$("$BIN" "$@" 2>"$TMP/err")"
  rc=$?
  if [ "$rc" -eq 0 ] && python3 - "$out" "$want" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d.get("classification") == "simulated", d
assert d.get("engine") == "context-table", d
assert d.get("context") == sys.argv[2], d
PY
  then
    ok "$desc"
  else
    bad "$desc (rc=$rc expected=$want out=$out err=$(cat "$TMP/err"))"
  fi
}

expect_error() {
  local desc="$1" want_rc="$2" want_errno="$3"; shift 3
  local out rc
  out="$("$BIN" "$@" 2>"$TMP/err")"
  rc=$?
  if [ "$rc" -eq "$want_rc" ] && python3 - "$out" "$want_errno" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d.get("classification") == "simulated", d
if sys.argv[2] != "any":
    assert str(d.get("errno")) == sys.argv[2], d
PY
  then
    ok "$desc"
  else
    bad "$desc (rc=$rc want_rc=$want_rc errno=$want_errno out=$out)"
  fi
}

echo "== TRCX table metadata =="
out="$("$BIN" info --contexts "$P13")"
if python3 - "$out" "$P13" <<'PY'
import json, struct, sys
d = json.loads(sys.argv[1])
assert d["classification"] == "simulated" and d["format"] == "TRCX/1"
assert d["file_contexts_entries"] == 978 and d["seapp_entries"] == 36
h = open(sys.argv[2], "rb").read(96)
assert h[:4] == b"TRCX"
assert h[56:88].hex() == d["policy_sha256"]
PY
then ok "AOSP 13 TRCX/1 table metadata and embedded policy sha"; else bad "AOSP 13 table metadata: $out"; fi

echo "== file_contexts resolution (AOSP 13) =="
expect_context "exact literal /system/bin/linker64" \
  "u:object_r:system_linker_exec:s0" file --contexts "$P13" --path /system/bin/linker64 --mode file
expect_context "regex/prefix /system/lib64/libc.so" \
  "u:object_r:system_lib_file:s0" file --contexts "$P13" --path /system/lib64/libc.so --mode file
expect_context "more specific bootstrap lib prefix wins" \
  "u:object_r:system_bootstrap_lib_file:s0" file --contexts "$P13" --path /system/lib64/bootstrap/libc.so --mode file
expect_context "regex with PCRE \\d translated (/data/rollback)" \
  "u:object_r:apk_data_file:s0" file --contexts "$P13" --path /data/rollback/123/com.foo/base.apk --mode file
expect_context "regex /data/app/.../oat -> dalvikcache_data_file" \
  "u:object_r:dalvikcache_data_file:s0" file --contexts "$P13" --path /data/app/x/y/oat/arm64/base.odex --mode file
expect_context "device node /dev/null (char)" \
  "u:object_r:null_device:s0" file --contexts "$P13" --path /dev/null --mode char
expect_context "mode-specific regular file entry matches file" \
  "u:object_r:flags_health_check_exec:s0" file --contexts "$P13" --path /system/bin/flags_health_check --mode file
expect_context "mode-specific regular file entry skipped for dir (falls back to /system prefix)" \
  "u:object_r:system_file:s0" file --contexts "$P13" --path /system/bin/flags_health_check --mode dir
expect_context "generic /data/local/tmp label" \
  "u:object_r:shell_data_file:s0" file --contexts "$P13" --path /data/local/tmp/probe --mode file
expect_context "/data/data directory itself stays system_data_file" \
  "u:object_r:system_data_file:s0" file --contexts "$P13" --path /data/data --mode dir

echo "== app-data contextual override (seapp + MCS categories) =="
L28="u:object_r:app_data_file:s0:c1,c256,c512,c768"
expect_context "/data/data/com.termux path gets app_data_file with app MCS level" \
  "$L28" file --contexts "$P13" --path /data/data/com.termux/files/usr/bin/bash --mode file --uid 10001 --seinfo default:targetSdkVersion=28
expect_context "/data/user/0/com.termux contextual override" \
  "$L28" file --contexts "$P13" --path /data/user/0/com.termux/files/x --mode file --uid 10001 --seinfo default:targetSdkVersion=28
expect_context "/data/user_de/0/com.termux contextual override" \
  "$L28" file --contexts "$P13" --path /data/user_de/0/com.termux/x --mode file --uid 10001 --seinfo default:targetSdkVersion=28
expect_context "/data/misc_ce/0/sdksandbox app-data override" \
  "$L28" file --contexts "$P13" --path /data/misc_ce/0/sdksandbox/com.termux/x --mode file --uid 10001 --seinfo default:targetSdkVersion=28
expect_context "uid 10122 app categories c122,c256,c512,c768" \
  "u:object_r:app_data_file:s0:c122,c256,c512,c768" file --contexts "$P13" --path /data/data/com.termux/files/x --mode file --uid 10122 --seinfo default:targetSdkVersion=28

echo "== seapp_contexts domain/type selection and MCS levels =="
expect_context "targetSdk 28 -> untrusted_app_27 domain" \
  "u:r:untrusted_app_27:s0:c1,c256,c512,c768" seapp --contexts "$P13" --kind domain --uid 10001 --seinfo default:targetSdkVersion=28
expect_context "targetSdk 28 -> app_data_file type" \
  "$L28" seapp --contexts "$P13" --kind type --uid 10001 --seinfo default:targetSdkVersion=28
expect_context "targetSdk 30 -> untrusted_app_30 domain" \
  "u:r:untrusted_app_30:s0:c1,c256,c512,c768" seapp --contexts "$P13" --kind domain --uid 10001 --seinfo default:targetSdkVersion=30
expect_context "targetSdk 32 AOSP13 -> untrusted_app" \
  "u:r:untrusted_app:s0:c1,c256,c512,c768" seapp --contexts "$P13" --kind domain --uid 10001 --seinfo default:targetSdkVersion=32
expect_context "targetSdk 24 -> untrusted_app_25 levelFrom=user (c512,c768 only)" \
  "u:r:untrusted_app_25:s0:c512,c768" seapp --contexts "$P13" --kind domain --uid 10001 --seinfo default:targetSdkVersion=24
expect_context "package+seinfo rule com.android.traceur" \
  "u:r:traceur_app:s0:c1,c256,c512,c768" seapp --contexts "$P13" --kind domain --uid 10001 --seinfo platform:targetSdkVersion=28 --package com.android.traceur
expect_context "AOSP14 targetSdk 32 -> untrusted_app_32" \
  "u:r:untrusted_app_32:s0:c1,c256,c512,c768" seapp --contexts "$P14" --kind domain --uid 10001 --seinfo default:targetSdkVersion=32
expect_context "AOSP14 targetSdk 34 -> untrusted_app" \
  "u:r:untrusted_app:s0:c1,c256,c512,c768" seapp --contexts "$P14" --kind domain --uid 10001 --seinfo default:targetSdkVersion=34
expect_error "unknown uid with no passwd name fails cleanly" 1 2 \
  seapp --contexts "$P13" --kind domain --uid 1234 --seinfo default:targetSdkVersion=28

echo "== batch resolver and AOSP 14 file contexts =="
batch_in="$(printf 'file\t/system/bin/linker64\ndir\t/data/data/com.termux\nfile\t/no/such/path\n')"
batch_out="$(printf '%s' "$batch_in" | "$BIN" batch --contexts "$P13" --uid 10001 --seinfo default:targetSdkVersion=28 2>"$TMP/batch.err")"
if python3 - "$batch_out" <<'PY'
import sys
lines = sys.argv[1].splitlines()
assert len(lines) == 3, lines
assert lines[0] == "u:object_r:system_linker_exec:s0", lines
assert lines[1] == "u:object_r:app_data_file:s0:c1,c256,c512,c768", lines
assert lines[2].startswith("!2"), lines
PY
then ok "termux-context batch resolves ordered paths and reports per-line errno"; else bad "batch resolver: $batch_out $(cat "$TMP/batch.err")"; fi
expect_context "AOSP14 exact literal /system/bin/linker64" \
  "u:object_r:system_linker_exec:s0" file --contexts "$P14" --path /system/bin/linker64 --mode file
expect_context "AOSP14 regex /system/lib64/libc.so" \
  "u:object_r:system_lib_file:s0" file --contexts "$P14" --path /system/lib64/libc.so --mode file
expect_context "AOSP14 app-data override with MCS" \
  "$L28" file --contexts "$P14" --path /data/data/com.termux/files/usr/bin/bash --mode file --uid 10001 --seinfo default:targetSdkVersion=28
expect_context "AOSP14 targetSdk34 -> app_data_file type" \
  "$L28" seapp --contexts "$P14" --kind type --uid 10001 --seinfo default:targetSdkVersion=34

echo "== plain file_contexts (selabel semantics from APKC differential) =="
cat > "$TMP/fc" <<'EOF'
/apkc/oreotest(/.*)? u:object_r:system_file:s0
/apkc/oreotest/secret -- u:object_r:vendor_file:s0
/apkc/oreotest/dir -d u:object_r:shell_data_file:s0
/apkc/oreotest/none <<none>>
EOF
expect_context "text file_contexts regex match" "u:object_r:system_file:s0" \
  selabel --file "$TMP/fc" --path /apkc/oreotest/file --mode file
expect_context "text exact entry overrides regex" "u:object_r:vendor_file:s0" \
  selabel --file "$TMP/fc" --path /apkc/oreotest/secret --mode file
expect_context "text mode-specific dir entry" "u:object_r:shell_data_file:s0" \
  selabel --file "$TMP/fc" --path /apkc/oreotest/dir --mode dir
expect_error "text <<none>> yields ENOENT" 1 2 \
  selabel --file "$TMP/fc" --path /apkc/oreotest/none --mode file
expect_error "text unmatched path yields ENOENT" 1 2 \
  selabel --file "$TMP/fc" --path /apkc/unmatched --mode file
expect_error "missing file_contexts file yields ENOENT" 2 2 \
  selabel --file "$TMP/no-such-file" --path /x --mode file
printf '/apkc/( u:object_r:system_file:s0\n' > "$TMP/badfc"
expect_error "invalid regex fails lookup with EINVAL" 1 22 \
  selabel --file "$TMP/badfc" --path /apkc/x --mode file

echo "== simulated restorecon state overlay =="
mkdir -p "$TMP/root/data/data/com.termux/files/usr/bin" "$TMP/root/system/bin" "$TMP/root/data/local/tmp"
printf x > "$TMP/root/system/bin/linker64"
printf x > "$TMP/root/data/data/com.termux/files/usr/bin/bash"
printf x > "$TMP/root/data/local/tmp/f"
out="$("$BIN" restorecon --contexts "$P13" --root "$TMP/root" --state "$TMP/state.tsv" --dry-run)"
if python3 - "$out" "$TMP/state.tsv" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
assert d["classification"] == "simulated" and d["dry_run"] is True
assert d["matched"] == d["scanned"] and d["errors"] == 0 and d["relabeled"] == 0
assert not os.path.exists(sys.argv[2]), "dry-run must not write state"
PY
then ok "restorecon --dry-run scans and reports without writing state"; else bad "restorecon dry-run: $out"; fi
out="$("$BIN" restorecon --contexts "$P13" --root "$TMP/root" --state "$TMP/state.tsv")"
if python3 - "$out" "$TMP/state.tsv" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["classification"] == "simulated" and d["errors"] == 0
assert d["would_relabel"] > 0 and d["would_relabel"] == d["relabeled"]
lines = dict(line.rstrip("\n").split("\t", 1) for line in open(sys.argv[2]))
assert lines["/system/bin/linker64"] == "u:object_r:system_linker_exec:s0"
assert lines["/data/data/com.termux/files/usr/bin/bash"] == "u:object_r:app_data_file:s0:c1,c256,c512,c768"
assert lines["/data/local/tmp/f"] == "u:object_r:shell_data_file:s0"
PY
then ok "restorecon writes simulated labels to private state file"; else bad "restorecon run: $out"; fi
out="$("$BIN" restorecon --contexts "$P13" --root "$TMP/root" --state "$TMP/state.tsv")"
if python3 - "$out" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["would_relabel"] == 0 and d["unchanged"] == d["scanned"], d
PY
then ok "second restorecon is idempotent (no relabels)"; else bad "restorecon idempotency: $out"; fi

echo "== precomputed TRDC/1 decision table =="
D13="$ROOT/policies/selinux/aosp-android13-plat-vendor-ts28/decisions.bin"
D14="$ROOT/policies/selinux/aosp-android14-plat-vendor-ts28/decisions.bin"
[ -f "$D13" ] || { bad "missing $D13"; D13=/dev/null; }
[ -f "$D14" ] || { bad "missing $D14"; D14=/dev/null; }
expect_decide() {
  local desc="$1" want_rc="$2" want_json="$3"; shift 3
  local out rc
  out="$("$BIN" decide "$@" 2>"$TMP/derr")"
  rc=$?
  if [ "$rc" -eq "$want_rc" ] && python3 - "$out" "$want_json" <<'JSONCHECK'
import json, sys
d = json.loads(sys.argv[1])
assert d.get("classification") == "simulated" and d.get("engine") == "decision-table", d
for item in sys.argv[2].split(","):
    if not item: continue
    k, v = item.split("=", 1)
    if k.startswith("perm:"):
        m = {p["name"]: p.get("allowed") for p in d["perms"]}
        assert m.get(k[5:]) is (v == "1"), (k, m)
    elif k in ("supported", "allowed"):
        assert d.get(k) is (v == "1"), (k, d.get(k), v, d)
    else:
        assert str(d.get(k)) == v, (k, d.get(k), v)
JSONCHECK
  then ok "$desc"; else bad "$desc (rc=$rc out=$out)"; fi
}
S28="u:r:untrusted_app_27:s0:c1,c256,c512,c768"
T28="u:object_r:app_data_file:s0:c1,c256,c512,c768"
expect_decide "TRDC targetSdk28 app-data read+execute allowed" 0 "supported=1,perm:read=1,perm:execute_no_trans=1" \
  --decisions "$D13" --source "$S28" --target "$T28" --class file --perm read --perm execute_no_trans
expect_decide "TRDC targetSdk28 hardlink denied" 1 "supported=1,perm:link=0" \
  --decisions "$D13" --source "$S28" --target "$T28" --class file --perm link
expect_decide "TRDC targetSdk30 W^X execute_no_trans denied, read allowed" 1 "supported=1,perm:execute_no_trans=0,perm:read=1" \
  --decisions "$D13" --source "u:r:untrusted_app_30:s0:c1,c256,c512,c768" --target "$T28" --class file --perm execute_no_trans --perm read
expect_decide "TRDC system_file read allowed" 0 "supported=1,perm:read=1" \
  --decisions "$D13" --source "$S28" --target "u:object_r:system_file:s0" --class file --perm read
expect_decide "TRDC unlisted domain/type is unsupported (never allowed)" 2 "supported=0,allowed=false" \
  --decisions "$D13" --source "$S28" --target "u:object_r:no_such_file_type:s0" --class file --perm read
expect_decide "TRDC MLS category mismatch is unsupported" 2 "supported=0,allowed=false" \
  --decisions "$D13" --source "$S28" --target "u:object_r:app_data_file:s0:c9,c9,c512,c768" --class file --perm read
expect_decide "TRDC AOSP14 targetSdk32 domain untrusted_app_32 read allowed" 0 "supported=1,perm:read=1" \
  --decisions "$D14" --source "u:r:untrusted_app_32:s0:c1,c256,c512,c768" --target "$T28" --class file --perm read

echo "== TRDC/1 decision table vs live libsepol AOSP policy =="
EVAL="$ROOT/src/termux-selinux"
if [ -x "$EVAL" ]; then
  if python3 - "$BIN" "$EVAL" "$ROOT/policies/selinux" <<'PY'
import json, os, subprocess, sys
resolver, evaluator, selinux_dir = sys.argv[1:4]
packs = [
    ("aosp-android13-plat-vendor-ts28",
     "u:r:untrusted_app_27:s0:c1,c256,c512,c768",
     ["u:r:untrusted_app_27:s0:c1,c256,c512,c768",
      "u:r:untrusted_app_30:s0:c1,c256,c512,c768"]),
    ("aosp-android14-plat-vendor-ts28",
     "u:r:untrusted_app_27:s0:c1,c256,c512,c768",
     ["u:r:untrusted_app_27:s0:c1,c256,c512,c768",
      "u:r:untrusted_app_32:s0:c1,c256,c512,c768",
      "u:r:untrusted_app:s0:c1,c256,c512,c768"]),
]
app_data = "u:object_r:app_data_file:s0:c1,c256,c512,c768"
targets = [
    (app_data, "file", ["read", "write", "open", "create", "execute", "execute_no_trans", "link"]),
    (app_data, "dir", ["search", "read", "write", "add_name", "remove_name"]),
    ("u:object_r:system_file:s0", "file", ["read", "open", "execute", "execute_no_trans", "write"]),
    ("u:object_r:system_lib_file:s0", "file", ["read", "open", "execute", "execute_no_trans"]),
    ("u:object_r:shell_data_file:s0", "file", ["read", "write", "open", "link"]),
    ("u:object_r:null_device:s0", "chr_file", ["open", "read", "write", "getattr"]),
    ("u:object_r:rootfs:s0", "dir", ["search", "read", "open"]),
    ("u:object_r:system_data_file:s0", "file", ["read", "open", "write"]),
]
compared = 0
mismatches = []
for pack, src_default, domains in packs:
    d = os.path.join(selinux_dir, pack)
    decisions = os.path.join(d, "decisions.bin")
    policy = os.path.join(d, "plat_vendor_sepolicy.policy")
    if not (os.path.isfile(decisions) and os.path.isfile(policy)):
        continue
    for src in domains:
        for tgt, klass, perms in targets:
            args = [resolver, "decide", "--decisions", decisions,
                    "--source", src, "--target", tgt, "--class", klass]
            for perm in perms:
                args += ["--perm", perm]
            r = subprocess.run(args, capture_output=True, text=True)
            rd = json.loads(r.stdout)
            assert rd.get("engine") == "decision-table", rd
            trdc = {}
            for item in rd["perms"]:
                if item.get("supported", True):
                    trdc[item["name"]] = item["allowed"]
            if not trdc:
                continue
            eargs = [evaluator, "eval", "--policy", policy,
                     "--source", src, "--target", tgt, "--class", klass]
            for perm in perms:
                eargs += ["--perm", perm]
            er = subprocess.run(eargs, capture_output=True, text=True)
            ed = json.loads(er.stdout)
            assert ed.get("engine") == "libsepol" and ed.get("classification") == "simulated", ed
            ep = {p["name"]: p["allowed"] for p in ed["perms"]}
            for name, allowed in trdc.items():
                compared += 1
                if ep.get(name) is not allowed:
                    mismatches.append((pack, src, tgt, klass, name, allowed, ep.get(name)))
if compared < 20:
    raise SystemExit(f"too few TRDC/evaluator comparisons: {compared}")
if mismatches:
    for m in mismatches[:10]:
        print("MISMATCH", m, file=sys.stderr)
    raise SystemExit(f"{len(mismatches)} TRDC/evaluator mismatches over {compared} decisions")
print(f"TRDC vs libsepol AOSP decisions: {compared} compared, 0 mismatches")
PY
  then ok "TRDC/1 masks match live libsepol decisions across AOSP13/14 domains/classes"; else bad "TRDC vs libsepol cross-check failed"; fi
else
  echo "SKIP: termux-selinux evaluator not built; TRDC vs libsepol cross-check skipped"
fi

echo
echo "SELinux context tests: $pass passed, $fail failed"
[ "$fail" -eq 0 ]

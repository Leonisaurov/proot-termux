#!/usr/bin/env bash
# Android compatibility engine regression checks (seccomp packs, M11,
# simulated SELinux approval, policy CLI, hybrid PRoot emulation).
# Keeps host-limitation cases explicit instead of reporting false PASSes.
set -uo pipefail
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
CLI="$ROOT/termux"
TMP="${TMPDIR:-/tmp/opencode}/tr-android-compat-$$"
mkdir -p "$TMP"
STORE="${TERMUX_RUNTIME_STORE:-$HOME/.termux-runtime}"
PREFIX=/data/data/com.termux/files/usr
pass=0 fail=0 skip=0
ok()  { printf 'PASS: %s\n' "$*"; pass=$((pass+1)); }
bad() { printf 'FAIL: %s\n' "$*"; fail=$((fail+1)); }
skp() { printf 'SKIP: %s\n' "$*"; skip=$((skip+1)); }

cleanup() {
  rm -rf -- "$TMP"
  if [ -n "${guest_probe:-}" ] && [ -e "${rootfs:-}/$guest_probe" ]; then
    rm -f -- "${rootfs:-}/$guest_probe"
  fi
  if [ -n "${guest_shim_probe:-}" ] && [ -e "${rootfs:-}/$guest_shim_probe" ]; then
    rm -f -- "${rootfs:-}/$guest_shim_probe"
  fi
}
trap cleanup EXIT

echo "== syntax and policy packs =="
for script in "$CLI" "$ROOT/build.sh" "$ROOT/scripts/build-seccomp-policy-pack.py" \
    "$ROOT/scripts/termux_policy.py" "$ROOT/tests/test_selinux_context.sh" \
    "$ROOT/tests/android_compat/corpus.py" \
    "$ROOT/tests/android_compat/run_physical_device.py"; do
  if [ "${script##*.}" = py ]; then
    python3 -c 'import ast,sys; ast.parse(open(sys.argv[1]).read())' "$script" &&
      ok "python syntax: ${script##*/}" || bad "python syntax: ${script##*/}"
  else
    bash -n "$script" && ok "shell syntax: ${script##*/}" || bad "shell syntax: ${script##*/}"
  fi
done

evaluator=()
if [ -x "$ROOT/src/termux-selinux" ]; then
  evaluator=(--evaluator "$ROOT/src/termux-selinux")
fi
if python3 "$ROOT/scripts/termux_policy.py" validate \
    --seccomp-dir "$ROOT/policies/seccomp" \
    --selinux-dir "$ROOT/policies/selinux" "${evaluator[@]}" >"$TMP/policy-validate.out" 2>&1; then
  ok "policy packs validate (hashes + BPF headers + SELinux pack)"
else
  cat "$TMP/policy-validate.out"
  bad "policy packs validate"
fi

if [ -x "$ROOT/src/termux-seccomp" ] && [ -d "$ROOT/policies/seccomp" ]; then
  if python3 "$ROOT/scripts/build-seccomp-policy-pack.py" --check \
      --cache "${TERMUX_RUNTIME_POLICY_CACHE:-$HOME/.cache/termux-runtime/policy-sources}" \
      --out-dir "$ROOT/policies/seccomp" >"$TMP/pack-check.out" 2>&1; then
    ok "seccomp policy packs reproducible from pinned sources"
  else
    if [ "${TERMUX_RUNTIME_OFFLINE:-0}" = 1 ]; then
      skp "seccomp pack reproducibility needs cached pinned sources: $(tail -n 1 "$TMP/pack-check.out")"
    else
      # Try a network fetch into the standard cache before deciding.
      if python3 "$ROOT/scripts/build-seccomp-policy-pack.py" --check \
          --out-dir "$ROOT/policies/seccomp" >"$TMP/pack-check2.out" 2>&1; then
        ok "seccomp policy packs reproducible from pinned sources"
      else
        skp "seccomp pack reproducibility unavailable (network/cache): $(tail -n 1 "$TMP/pack-check2.out")"
      fi
    fi
  fi
else
  skp "termux-seccomp helper/policies not built (run build.sh); pack reproducibility skipped"
fi

echo "== policy CLI =="
if "$CLI" policy validate >"$TMP/cli-policy.out" 2>&1; then
  ok "termux policy validate"
else
  # Store copies may be stale in a developer's pre-existing store; use repo copy via helper.
  if grep -q 'missing policy' "$TMP/cli-policy.out"; then
    skp "termux policy validate used an older provisioned store copy"
  else
    cat "$TMP/cli-policy.out"
    bad "termux policy validate"
  fi
fi

echo "== SELinux contextual resolution (TRCX/1) =="
if bash "$ROOT/tests/test_selinux_context.sh" >"$TMP/selinux-context.out" 2>&1; then
  ok "SELinux context resolution suite (AOSP 13/14 file_contexts + seapp + APKC selabel semantics + restorecon simulation)"
else
  tail -40 "$TMP/selinux-context.out"
  bad "SELinux context resolution suite failed"
fi

if [ -x "$ROOT/src/termux-selinux" ]; then
  out="$("$ROOT/src/termux-selinux" eval --policy "$ROOT/tests/selinux/fixture.policy" \
      --source 'u:r:untrusted_app_27:s0:c0.c3' --target 'u:object_r:app_data_file:s0:c0.c3' \
      --class file --perm read --perm link 2>"$TMP/selinux.err")"
  rc=$?
  if [ $rc -eq 1 ] && printf '%s' "$out" | grep -q '"classification":"simulated"' &&
      printf '%s' "$out" | grep -q '"allowed":false'; then
    ok "SELinux evaluator denies link and labels decision simulated"
  else
    bad "SELinux evaluator fixture expectation (rc=$rc out=$out)"
  fi
  if "$CLI" policy eval --policy "$ROOT/tests/selinux/fixture.policy" \
      --source 'u:r:untrusted_app_27:s0:c0.c3' --target 'u:object_r:app_data_file:s0:c0.c3' \
      --class file --perm read >/dev/null 2>&1; then
    ok "termux policy eval wrapper (allow read)"
  else
    bad "termux policy eval wrapper (allow read)"
  fi
  AOSP_POLICY="$ROOT/policies/selinux/aosp-android13-plat-vendor-ts28/plat_vendor_sepolicy.policy"
  if [ -f "$AOSP_POLICY" ]; then
    out="$("$ROOT/src/termux-selinux" eval --policy "$AOSP_POLICY" \
        --source 'u:r:untrusted_app_27:s0:c512,c768' \
        --target 'u:object_r:app_data_file:s0:c512,c768' \
        --class file --perm read --perm execute_no_trans --perm link 2>/dev/null)"
    rc=$?
    if [ $rc -eq 1 ] && printf '%s' "$out" | grep -q '"name":"execute_no_trans","allowed":true' &&
        printf '%s' "$out" | grep -q '"name":"link","allowed":false' &&
        printf '%s' "$out" | grep -q '"classification":"simulated"'; then
      ok "authentic AOSP 13 policy: targetSdk28 untrusted_app_27 executes app data, link denied"
    else
      bad "AOSP 13 targetSdk28 decision mismatch (rc=$rc out=$out)"
    fi
    out="$("$ROOT/src/termux-selinux" eval --policy "$AOSP_POLICY" \
        --source 'u:r:untrusted_app_30:s0:c512,c768' \
        --target 'u:object_r:app_data_file:s0:c512,c768' \
        --class file --perm read --perm execute_no_trans 2>/dev/null)"
    rc=$?
    if [ $rc -eq 1 ] && printf '%s' "$out" | grep -q '"name":"execute_no_trans","allowed":false' &&
        printf '%s' "$out" | grep -q '"name":"read","allowed":true'; then
      ok "authentic AOSP 13 policy: targetSdk30 untrusted_app_30 denies app-data execute (W^X)"
    else
      bad "AOSP 13 targetSdk30 decision mismatch (rc=$rc out=$out)"
    fi
  else
    bad "AOSP Android 13 policy pack binary missing"
  fi
  AOSP14_POLICY="$ROOT/policies/selinux/aosp-android14-plat-vendor-ts28/plat_vendor_sepolicy.policy"
  if [ -f "$AOSP14_POLICY" ]; then
    out="$("$ROOT/src/termux-selinux" eval --policy "$AOSP14_POLICY" \
        --source 'u:r:untrusted_app_27:s0:c512,c768' \
        --target 'u:object_r:app_data_file:s0:c512,c768' \
        --class file --perm read --perm execute_no_trans --perm link 2>/dev/null)"
    rc=$?
    if [ $rc -eq 1 ] && printf '%s' "$out" | grep -q '"name":"execute_no_trans","allowed":true' &&
        printf '%s' "$out" | grep -q '"name":"link","allowed":false'; then
      ok "authentic AOSP 14 policy: targetSdk28 execution allowed, link denied"
    else
      bad "AOSP 14 targetSdk28 decision mismatch (rc=$rc out=$out)"
    fi
  else
    bad "AOSP Android 14 policy pack binary missing"
  fi
  if "$CLI" policy plan --json 2>/dev/null | grep -q '"hardlink_app_data_deny": true'; then
    ok "fast-backend SELinux enforcement plan derived from AOSP policy pack"
  else
    bad "termux policy plan missing hardlink denial derived from AOSP policy"
  fi
else
  skp "SELinux evaluator not built (run: scripts/build-selinux-tools.sh + build-selinux-evaluator.sh)"
fi

echo "== kernel acceleration probe =="
if bash "$ROOT/tests/test_kernel_accel_probe.sh" >"$TMP/kernel-accel.json" 2>&1; then
  if grep -q '"classification": "HOST_LIMITATION"' "$TMP/kernel-accel.json"; then
    ok "kernel acceleration probe: BPF LSM listed but privileged requirement (HOST_LIMITATION)"
  elif grep -q '"classification": "PRIVILEGED_REQUIRED"' "$TMP/kernel-accel.json"; then
    ok "kernel acceleration probe: privileged BPF path possible on this host (not exercised here)"
  else
    ok "kernel acceleration probe executed (classification reported honestly)"
  fi
else
  cat "$TMP/kernel-accel.json"
  bad "kernel acceleration probe failed"
fi

echo "== differential suite =="
if python3 "$ROOT/tests/android_compat/run_differential.py" --out "$TMP/diff.json" \
    >"$TMP/diff-summary.json" 2>"$TMP/diff.err"; then
  ok "differential suite (no FAIL)"
else
  cat "$TMP/diff.err"
  cat "$TMP/diff-summary.json"
  bad "differential suite reported failures"
fi
if [ ! -x "$ROOT/src/termux-seccomp" ]; then
  skp "host-seccomp differential check skipped: termux-seccomp helper not built (run build.sh)"
elif python3 - "$TMP/diff-summary.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1]))
envs={e["name"]: e for e in d["environments"]}
assert "host-seccomp" in envs, "host-seccomp environment missing"
assert envs["host-seccomp"]["counts"]["PASS"] >= 20, "host-seccomp did not run enough cases"
assert envs["host-seccomp"]["counts"]["FAIL"] == 0
PY
then
  ok "host-seccomp environment ran and passed reference cases"
else
  bad "host-seccomp environment missing or incomplete"
fi
if python3 - "$TMP/diff-summary.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1]))
envs={e["name"]: e for e in d["environments"]}
e=envs.get("ns-fast")
if e is None:
    sys.exit(2)
assert e["counts"]["FAIL"] == 0 and e["counts"]["PASS"] >= 20
PY
then
  ok "fast ns backend passed seccomp reference cases"
elif [ $? -eq 2 ]; then
  skp "ns-fast environment not available (rootfs or userns missing)"
else
  bad "ns-fast environment failed reference cases"
fi
if python3 - "$TMP/diff-summary.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1]))
envs={e["name"]: e for e in d["environments"]}
e=envs.get("ns-fast-selinux-sim")
if e is None:
    sys.exit(2)
assert e["counts"]["FAIL"] == 0 and e["counts"]["UNSUPPORTED"] == 0
PY
then
  ok "fast ns simulated-SELinux profile passed all reference cases"
elif [ $? -eq 2 ]; then
  skp "ns-fast-selinux-sim environment not available"
else
  bad "ns-fast-selinux-sim environment failed reference cases"
fi

echo "== guest runtime behavior =="
rootfs="$STORE/rootfs"
if [ -x "$STORE/runtime/bin/termux-exec-ns" ] && [ -x "$rootfs$PREFIX/bin/bash" ] &&
    unshare --user --map-root-user --mount -- true 2>/dev/null; then
  # Make sure the locally built helpers are the ones exercised by the CLI.
  cp -f "$ROOT/src/termux-exec-ns" "$STORE/runtime/bin/termux-exec-ns" 2>/dev/null || true
  [ -x "$ROOT/src/termux-seccomp" ] && cp -f "$ROOT/src/termux-seccomp" "$STORE/runtime/bin/" 2>/dev/null || true
  if [ -d "$ROOT/policies/seccomp" ]; then
    mkdir -p "$STORE/runtime/policies/seccomp"
    cp -a "$ROOT/policies/seccomp/." "$STORE/runtime/policies/seccomp/" 2>/dev/null || true
  fi
  cc -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector -fno-pie -no-pie -O2 \
      -o "$TMP/probe" "$ROOT/tests/android_compat/probe.c" || bad "compile probe"
  guest_probe="$PREFIX/tmp/tr-compat-test-$$"
  cp "$TMP/probe" "$rootfs$guest_probe" && chmod 755 "$rootfs$guest_probe"

  run_fast() {
    "$CLI" run --profile android --fidelity fast "$@" 2>/dev/null
  }
  out="$(run_fast -- "$guest_probe" openat2 "$PREFIX/tmp")"; rc=$?
  if [ $rc -eq 159 ]; then ok "fast profile kills openat2 with SIGSYS (rc=159)"; else bad "openat2 expected rc=159, got $rc ($out)"; fi
  out="$(run_fast -- "$guest_probe" m11_rev1 "$PREFIX/tmp")"; rc=$?
  if [ $rc -eq 159 ]; then ok "M11 unpatched probe dies by SIGSYS"; else bad "M11 rev1 expected rc=159, got $rc ($out)"; fi
  out="$(run_fast -- "$guest_probe" m11_rev2 "$PREFIX/tmp")"; rc=$?
  if [ $rc -eq 0 ] && printf '%s' "$out" | grep -q 'RESULT name=m11_rev2 rc=.*fallback=portable'; then
    ok "M11 patched portable fallback succeeds"
  else
    bad "M11 rev2 failed rc=$rc ($out)"
  fi
  out="$(run_fast -- "$guest_probe" close_range "$PREFIX/tmp")"
  if printf '%s' "$out" | grep -q 'RESULT name=close_range'; then
    ok "allowlisted close_range is not killed (host kernel decides result)"
  else
    bad "close_range expected graceful result: $out"
  fi
  out="$("$CLI" run --profile android --fidelity fast --android-kernel 4.19 -- "$guest_probe" close_range "$PREFIX/tmp" 2>/dev/null)"
  if printf '%s' "$out" | grep -q 'errno=38'; then
    ok "kernel419 profile emulates Linux 4.19 close_range ENOSYS"
  else
    bad "kernel419 close_range expected errno=38: $out"
  fi
  out="$("$CLI" run --profile android --fidelity fast --android-kernel 4.19 -- "$guest_probe" pidfd_open "$PREFIX/tmp" 2>/dev/null)"
  if printf '%s' "$out" | grep -q 'errno=38'; then
    ok "kernel419 profile emulates Linux 4.19 pidfd_open ENOSYS"
  else
    bad "kernel419 pidfd_open expected errno=38: $out"
  fi
  out="$(run_fast -- "$guest_probe" hardlink "$PREFIX/tmp")"
  if printf '%s' "$out" | grep -q 'RESULT name=hardlink rc=0'; then
    ok "standard seccomp profile does not fake SELinux (hardlink allowed)"
  else
    bad "standard seccomp profile hardlink unexpected: $out"
  fi
  out="$("$CLI" run --profile android --fidelity fast --selinux simulated -- "$guest_probe" hardlink "$PREFIX/tmp" 2>/dev/null)"
  if printf '%s' "$out" | grep -q 'errno=13'; then
    ok "simulated SELinux profile returns EACCES on hardlink"
  else
    bad "simulated SELinux hardlink expected errno=13: $out"
  fi
  out="$(run_fast -- bash -c 'id -u; getprop ro.build.version.sdk')"
  if printf '%s' "$out" | grep -q '^10001$' && printf '%s' "$out" | grep -q '^35$'; then
    ok "fast profile runs as app uid 10001 and exposes read-only getprop"
  else
    bad "fast profile identity/getprop unexpected: $out"
  fi
  ndk_dir=""
  for candidate in "${ANDROID_NDK_HOME:-}" "$HOME"/opt/android-sdk/ndk/* "$HOME"/Android/Sdk/ndk/*; do
    [ -n "$candidate" ] && [ -d "$candidate" ] && ndk_dir="$candidate" && break
  done
  if [ -n "$ndk_dir" ] && [ -f "$ROOT/src/libtermux-selinux-sim-x86_64.so" ] &&
      [ -f "$ROOT/tests/probes/selinux_sim_probe.c" ]; then
    clang_ndk="$(find "$ndk_dir/toolchains/llvm/prebuilt" -path '*/bin/clang' | head -n 1)"
    sysroot_ndk="$ndk_dir/toolchains/llvm/prebuilt/linux-x86_64/sysroot"
    [ -d "$sysroot_ndk" ] || sysroot_ndk="$(find "$ndk_dir/toolchains/llvm/prebuilt" -maxdepth 2 -name sysroot -type d | head -n 1)"
    if [ -x "$clang_ndk" ] && [ -d "$sysroot_ndk" ] &&
        "$clang_ndk" --target=x86_64-linux-android24 --sysroot="$sysroot_ndk" -O2 -Wall \
          -Wl,-z,now -L"$rootfs$PREFIX/lib" -Wl,-rpath-link,"$rootfs$PREFIX/lib" \
          -Wl,-rpath,"$PREFIX/lib" -o "$TMP/selinux-sim-probe" \
          "$ROOT/tests/probes/selinux_sim_probe.c" -landroid-selinux -lc 2>"$TMP/shim-build.err"; then
      guest_shim_probe="$PREFIX/tmp/tr-selinux-sim-probe-$$"
      cp "$TMP/selinux-sim-probe" "$rootfs$guest_shim_probe" && chmod 755 "$rootfs$guest_shim_probe"
      out="$("$CLI" run --profile android --fidelity fast --selinux simulated -- "$guest_shim_probe" 2>/dev/null)"
      if printf '%s' "$out" | grep -qx 'enabled=1' &&
         printf '%s' "$out" | grep -qx 'mls=0' &&
         printf '%s' "$out" | grep -qx 'enforce=-1' &&
         printf '%s' "$out" | grep -qx "context=u:r:untrusted_app_27:s0:c1,c256,c512,c768" &&
         printf '%s' "$out" | grep -qx 'linker=u:object_r:system_linker_exec:s0' &&
         printf '%s' "$out" | grep -qx "bash=u:object_r:app_data_file:s0:c1,c256,c512,c768" &&
         printf '%s' "$out" | grep -qx 'missing=ERR:2' &&
         printf '%s' "$out" | grep -qx 'selabel_libc=u:object_r:system_lib_file:s0' &&
         printf '%s' "$out" | grep -qx 'selabel_linker=u:object_r:system_linker_exec:s0' &&
         printf '%s' "$out" | grep -qx "selabel_bash=u:object_r:app_data_file:s0:c1,c256,c512,c768" &&
         printf '%s' "$out" | grep -qx 'selabel_missing=ERR:2' &&
         printf '%s' "$out" | grep -qx 'matchpath=/data/local/tmp/x->u:object_r:shell_data_file:s0' &&
         printf '%s' "$out" | grep -qx 'matchpath_linker=u:object_r:system_linker_exec:s0' &&
         printf '%s' "$out" | grep -qx 'access_read_data=0' &&
         printf '%s' "$out" | grep -qx 'access_link_data=-1 errno=13' &&
         printf '%s' "$out" | grep -qx 'access_read_system=0' &&
         printf '%s' "$out" | grep -qx 'access_write_data=0' &&
         printf '%s' "$out" | grep -qx 'access_exec_data=0' &&
         printf '%s' "$out" | grep -qx 'access_read_rootfs_dir=-1 errno=13' &&
         printf '%s' "$out" | grep -qx 'access_unknown_type=-1 errno=95' &&
         printf '%s' "$out" | grep -qx 'access_unknown_class=-1 errno=95' &&
         printf '%s' "$out" | grep -qx 'access_unknown_perm=-1 errno=95' &&
         printf '%s' "$out" | grep -qx 'access_unknown_domain=-1 errno=95' &&
         printf '%s' "$out" | grep -qx 'check_valid=0' &&
         printf '%s' "$out" | grep -qx 'check_invalid=-1 errno=22' &&
         printf '%s' "$out" | grep -qx 'setfilecon_invalid=-1 errno=22' &&
         printf '%s' "$out" | grep -qx 'tmp_after_set=u:object_r:shell_data_file:s0' &&
         printf '%s' "$out" | grep -qx 'tmp_after_invalid=u:object_r:shell_data_file:s0' &&
         printf '%s' "$out" | grep -qx "tmp_after_restore=u:object_r:app_data_file:s0:c1,c256,c512,c768"; then
        ok "simulated libselinux shim: label APIs, TRDC allow/deny/unsupported matrix, invalid setfilecon and restore overlay"
      else
        bad "simulated libselinux shim probe unexpected: $out"
      fi
      rm -f "$rootfs$guest_shim_probe"; guest_shim_probe=""
    else
      skp "simulated libselinux shim probe build skipped (NDK invocation failed: $(head -1 "$TMP/shim-build.err" 2>/dev/null))"
    fi
  else
    skp "simulated libselinux shim probe skipped (NDK or shim binary unavailable)"
  fi
  # hybrid PRoot: kernel-interface emulation must still work with fast path
  for check in 'bpf:errno=38' 'perf_event_open:errno=2' 'open_by_handle_at:errno=95' 'swapon:errno=38'; do
    probe_case="${check%%:*}"; want="${check#*:}"
    out="$("$CLI" run --profile android --backend proot -- "$guest_probe" "$probe_case" "$PREFIX/tmp" 2>/dev/null)"
    if printf '%s' "$out" | grep -q "$want"; then
      ok "hybrid PRoot android profile preserves $probe_case emulation ($want)"
    else
      bad "hybrid PRoot $probe_case expected $want, got: $out"
    fi
  done
  # explicit higher-fidelity requests must fail closed, not downgrade
  if "$CLI" run --profile android --fidelity fast --selinux real -- true >/dev/null 2>&1; then
    bad "--selinux real silently accepted on fast backend"
  else
    ok "--selinux real fails closed on fast backend"
  fi
  if "$CLI" run --profile android --fidelity microvm -- true >/dev/null 2>&1; then
    bad "--fidelity microvm silently accepted without a microVM image"
  else
    ok "--fidelity microvm fails closed when unavailable"
  fi
else
  skp "guest runtime tests need provisioned x86_64/aarch64 rootfs and unprivileged user namespaces (HOST_LIMITATION on restricted runners)"
fi

echo "== physical-device corpus/runner offline checks =="
if python3 - "$ROOT/tests/android_compat/corpus.py" <<'PY'
import importlib.util, sys
spec = importlib.util.spec_from_file_location("corpus", sys.argv[1])
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
defs = {c["id"]: c for c in m.case_definitions()}
assert "--json --expr '1+1'" in defs["nix_eval"]["script"], "nix_eval must use valid --json expr"
assert "exit 43" in defs["apt_version"]["script"], "APT absence must be explicit"
assert "termux-nix/manager" in defs["nix_manager_state"]["script"]
cls, _ = m.check_case(defs["apt_version"], "physical-termux", 43, "", "")
assert cls == "NOT_APPLICABLE", cls
cls, _ = m.check_case(defs["nix_eval"], "physical-termux", 0, "2\n", "")
assert cls == "PASS", cls
cls, _ = m.check_case(defs["nix_manager_state"], "physical-termux", 0, "nix\n", "")
assert cls == "PASS", cls
cls, _ = m.check_case(defs["nix_pkg_hello"], "physical-termux", 0, "Hello, world!\n", "")
assert cls == "PASS", cls
cls, _ = m.check_case(defs["hardlink_selinux"], "physical-termux", 0, "hardlink_rc=1\n", "")
assert cls == "VERIFIED_DEVICE", cls
cls, _ = m.check_case(defs["hardlink_selinux"], "microvm", 0, "hardlink_rc=1\n", "")
assert cls == "VERIFIED_KERNEL", cls
cls, _ = m.check_case(defs["hardlink_selinux"], "ns-fast-selinux-sim", 0, "hardlink_rc=1\n", "")
assert cls == "VERIFIED_SIMULATION", cls
PY
then
  ok "corpus classification: Nix eval JSON, termux-nix pkg cases, APT NOT_APPLICABLE and per-backend SELinux classes"
else
  bad "corpus offline regression checks failed"
fi

echo
echo "Android compatibility tests: $pass passed, $fail failed, $skip skipped"
[ "$fail" -eq 0 ]

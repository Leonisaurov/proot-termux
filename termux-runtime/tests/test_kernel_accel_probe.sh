#!/usr/bin/env bash
# Controlled, non-destructive probe for optional kernel acceleration paths.
# Reports capabilities and classifies the unprivileged BPF LSM path honestly
# (HOST_LIMITATION instead of claiming an implementation that does not exist).
set -uo pipefail
ARCH="$(uname -m)"
case "$ARCH" in
  x86_64|amd64) NR_BPF=321;;
  aarch64|arm64) NR_BPF=280;;
  *) NR_BPF="";;
esac
rank() {
  case "$1" in
    UNSUPPORTED|HOST_LIMITATION|PRIVILEGED_REQUIRED|NOT_TESTED) echo "$1";;
    *) echo "UNKNOWN";;
  esac
}
lsm="$(cat /sys/kernel/security/lsm 2>/dev/null || echo '')"
bpf_listed=0
case ",$lsm," in *,bpf,*) bpf_listed=1;; esac
unpriv_val="$(cat /proc/sys/kernel/unprivileged_bpf_disabled 2>/dev/null || echo unknown)"
cap_eff="$(sed -n 's/^CapEff:[[:space:]]*//p' /proc/self/status 2>/dev/null | head -1)"
cap_bpf=0; cap_sys_admin=0
if [ -n "$cap_eff" ] && [ "$cap_eff" != "0000000000000000" ]; then
  val=$((16#$cap_eff))
  [ $(( (val >> 39) & 1 )) -eq 1 ] && cap_bpf=1
  [ $(( (val >> 21) & 1 )) -eq 1 ] && cap_sys_admin=1
fi
probe_load() {
  # Attempt bpf(BPF_PROG_LOAD) with a zeroed bpf_attr in a child process.
  # A zeroed attr is rejected before loading any program; EPERM indicates
  # the kernel/LSM capability requirement, not a loaded program.
  [ -n "$NR_BPF" ] || { echo "not_tested"; return; }
  python3 - "$NR_BPF" <<'PY'
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
buf = ctypes.create_string_buffer(144)
r = libc.syscall(int(sys.argv[1]), 5, ctypes.byref(buf), 144)  # BPF_PROG_LOAD=5
e = ctypes.get_errno()
if r >= 0:
    print("success")
elif e in (1, 13):
    print(f"errno={e}({os.strerror(e)})")
else:
    print(f"errno={e}({os.strerror(e)})")
PY
}
load_out="$(probe_load)"
userns_load_out="not_tested"
if unshare --user --map-root-user -- true 2>/dev/null; then
  userns_load_out="$(unshare --user --map-root-user -- bash -c "$(declare -f probe_load); NR_BPF=$NR_BPF; probe_load" 2>/dev/null || echo error)"
fi
classification="UNSUPPORTED"
if [ "$bpf_listed" = 1 ]; then
  if [ "$cap_bpf" = 1 ] || [ "$cap_sys_admin" = 1 ]; then
    classification="PRIVILEGED_REQUIRED"
  elif printf '%s' "$load_out" | grep -q 'errno=1\|errno=13'; then
    classification="HOST_LIMITATION"
  else
    classification="UNSUPPORTED"
  fi
fi
python3 - "$ARCH" "$lsm" "$bpf_listed" "$unpriv_val" "$cap_eff" "$cap_bpf" "$cap_sys_admin" "$load_out" "$userns_load_out" "$classification" <<'PY'
import json, sys
keys = ["arch","lsm","bpf_lsm_listed","unprivileged_bpf_disabled","cap_eff",
        "has_cap_bpf","has_cap_sys_admin","bpf_prog_load_probe","userns_root_bpf_prog_load_probe",
        "classification"]
vals = sys.argv[1:]
out = dict(zip(keys, vals))
for k in ("bpf_lsm_listed","has_cap_bpf","has_cap_sys_admin"):
    out[k] = out[k] == "1"
print(json.dumps(out, indent=2, sort_keys=True))
type(out)
PY
echo "note: this probe never loads an LSM program and makes no kernel/host policy changes"
echo "classification: $(rank "$classification")"

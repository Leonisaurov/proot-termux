# Differential Android compatibility tests

## Design

One freestanding probe (`tests/android_compat/probe.c`) is built for x86_64
or aarch64 with no libc/loader (`cc -nostdlib -static -ffreestanding ...`).
It can run directly on the host, be copied into a Termux rootfs, or be pushed
to a device/emulator. Each case runs in its own subprocess because seccomp
can kill the process.

The runner (`tests/android_compat/run_differential.py`) executes the cases in
each available environment, records metadata, and classifies results as:

- `PASS`: observed behavior matches the reference expectation.
- `FAIL`: mismatch (runner exits nonzero).
- `UNSUPPORTED`: environment does not implement the behavior under test
  (e.g. hybrid PRoot does not enforce the seccomp pack; standard seccomp
  profile does not simulate SELinux). Never counted as PASS.
- `NOT_TESTED`: environment/setup missing.
- `HOST_LIMITATION`: host capability restriction (used where a requirement
  cannot be satisfied locally).

Environments built by the runner:

| Environment | What it exercises |
|---|---|
| `host` | baseline host kernel (observations only, not compared to Android) |
| `host-seccomp` | static probe under the precompiled profile via `termux-seccomp` (no namespaces/rootfs needed) |
| `ns-fast` | `termux run --profile android --fidelity fast` inside the real Termux rootfs |
| `ns-fast-selinux-sim` | same with `--selinux simulated` |
| `proot-android` | `termux run --profile android --backend proot` (hybrid, no userns required) |

`ns-fast*` environments are created only when the rootfs exists and
`unshare --user --map-root-user --mount` actually succeeds; restricted CI
runners report the guest checks as `SKIP`/`HOST_LIMITATION` instead of false
failures or false PASSes.

For a physical device, DroidLoom, official emulator, or Cuttlefish, build the
probe for the target arch, copy it to a writable app-data dir, and run the
same cases under the app identity (not `adb shell`), recording Android
version, API, target SDK, kernel, SELinux context/state, seccomp status,
signal/errno and return code. Keep resulting JSON as reusable evidence; do
not require a phone for every iteration.

## Reference semantics

`tests/android_compat/reference/android13-termux-target28.json` encodes the
physical SM-G781U measurements (Android 13, API 33, targetSdk 28, kernel
4.19.113, aarch64, `untrusted_app_27`, SELinux Enforcing, `Seccomp: 2`):

- 12 lethal syscalls (plus the `m11_rev1` probe) -> SIGSYS (signal 31);
- 8 graceful syscalls -> not killed (`close_range` -> ENOSYS verified;
  exact return/errno for the rest marked `measured-device-not-killed`);
- hardlink -> EACCES (SELinux), symlink -> OK;
- `m11_rev2` (portable fallback, Nix 0007 pattern) -> OK.

Each case carries `confidence` and `evidence` fields so approximate values are
distinguishable from verified ones.

## Running

```bash
# fast host + seccomp checks (no rootfs needed)
python3 termux-runtime/tests/android_compat/run_differential.py \
  --only host,host-seccomp --out /tmp/opencode/diff.json

# full local suite (needs provisioned store + helpers; proot built)
python3 termux-runtime/tests/android_compat/run_differential.py --out /tmp/opencode/diff.json

# regression wrapper used by CI
bash termux-runtime/tests/test_android_compat.sh
```

Local result on 2026-12-16 (x86_64 host, kernel 7.3.8):

- `host`: 24 PASS (baseline observations);
- `host-seccomp`: 23 PASS, 1 UNSUPPORTED (selinux-only hardlink case);
- `ns-fast`: 23 PASS, 1 UNSUPPORTED;
- `ns-fast-selinux-sim`: 24 PASS, 0 FAIL/UNSUPPORTED;
- `proot-android`: 2 PASS (symlink, patched M11 path), 22 UNSUPPORTED
  (hybrid PRoot does not apply seccomp/SELinux packs; documented gap).

## M11 regression

`m11_rev1` creates a file and calls `openat2(... RESOLVE_BENEATH ...)` with
the unpatched Nix 2.36 fallback pattern (expects ENOSYS before falling back
to iterative `openat`). Under the Android profile it dies with SIGSYS
(rc 159 in shell wrappers) on both host-seccomp and ns-fast. `m11_rev2`
skips `openat2` and succeeds (`fallback=portable`), matching Nix patch 0007.

## CI

`.github/workflows/termux-runtime-compat.yml` runs, with narrow path filters
and concurrency cancellation:

1. `policy-packs`: rebuild/check seccomp packs from pinned sources, validate
   packs, run the compatibility script with host-seccomp cases.
2. `host-seccomp-matrix`: x86_64 and aarch64 runners run host-seccomp
   differential cases for their native profile and upload JSON artifacts.
3. `selinux-evaluator`: builds pinned libsepol/checkpolicy in a cached private
   prefix, builds `termux-selinux`, runs the 14 evaluator tests, validates
   packs including the evaluator.
4. `fast-runtime-x86_64`: builds PRoot + helpers, provisions the x86_64
   rootfs, runs guest fast/hybrid checks, and a lightweight paired benchmark.
   If the runner denies unprivileged user namespaces, guest checks are
   reported as `SKIP` with `HOST_LIMITATION`, never PASS.

The workflow is added on the feature branch; GitHub Actions execution needs a
push/PR (not performed without authorization), so run IDs are not recorded yet.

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
- 8 graceful syscalls -> not killed. They are allowlisted in AOSP Bionic;
  the device kernel 4.19 returned ENOSYS for `close_range` (verified) and
  lacks `pidfd_open`; other kernels may succeed. The reference marks these
  `kernel_dependent:true`; `--android-kernel 4.19` reproduces the 4.19 gaps;
- hardlink -> EACCES (SELinux, on device), symlink -> OK;
- `m11_rev2` (portable fallback, Nix 0007 pattern) -> OK.

The differential runner classifies `not_killed` as PASS for the base profile
even when the host kernel returns success (e.g. `close_range` on Linux 7.3);
this is an explicit kernel-version difference, not a seccomp mismatch. Guest
tests additionally assert `--android-kernel 4.19` returns ENOSYS for
`close_range` and `pidfd_open` and that the base profile does not kill them.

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

## Consumer corpus (`tests/android_compat/corpus.py`)

The raw-syscall probe above is complemented by a benign, reproducible corpus
of real Termux operations: Bionic `true`/`echo`, shell pipeline/subprocess,
app-data file create/read/rename, symlink, hardlink/SELinux semantics,
`dpkg-query`/`apt-get` queries, app UID, and Nix (`nix --version`,
`nix eval --expr '1+1'`) when Nix is installed. It runs across available
backends and records the capability classification matrix:

- `VERIFIED_KERNEL` — observed inside the microVM under real kernel SELinux
  enforcing (e.g. hardlink denied);
- `VERIFIED_SIMULATION` — fast `--selinux simulated` modeled behavior and
  TRCX/1 contextual resolution;
- `POLICY_EVALUATED` — AOSP decisions reproduced by libsepol;
- `APPROXIMATE` — observed with a documented approximation (e.g. PRoot uid);
- `UNSUPPORTED` — backend profile intentionally does not enforce the feature
  (fast standard/proot for SELinux hardlink);
- `HOST_LIMITATION` — runner lacks unprivileged user namespaces (all fast
  guest cases reported explicitly, never PASS);
- `NOT_TESTED` — Nix binary absent in that rootfs, seccomp covered by probe,
  physical device not accessed in that run (documented SM-G781U reference).
- `FAIL` only for unexpected mismatches in non-SELinux cases.

`--microvm-image DIR` adds the microVM environment (exec mode in the CI
microVM workflow). `--out file.json` stores observations, reasons and the
matrix. The corpus is a consumer validation layer, not a replacement for the
reference raw-syscall differential suite.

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
4. `aosp-selinux-pack`: caches pinned AOSP sepolicy/selinux archives and
   AOSP checkpolicy build, verifies `build-aosp-selinux-pack.py --check`,
   re-evaluates every manifest decision with the live libsepol evaluator,
   runs `test_android_compat.sh`, and uploads the AOSP pack artifact.
5. `fast-runtime-x86_64`: builds PRoot + helpers, provisions the x86_64
   rootfs, runs guest fast/hybrid checks, the Termux/Nix consumer corpus
   across available backends, and a lightweight paired benchmark. If the
   runner denies unprivileged user namespaces, guest checks are reported as
   `SKIP`/`HOST_LIMITATION`, never PASS.

A separate workflow `.github/workflows/termux-runtime-microvm.yml` builds the
minimal Linux 6.6 microVM image in CI for x86_64 and aarch64 (pinned kernel,
labeled ext4 rootfs image, enforcing=1 from boot, TRBP seccomp inside the
guest), boots it with QEMU, verifies real SELinux enforcing in
`untrusted_app_27`, runs arbitrary Termux command tests
(`tests/test_microvm_exec.sh`, 16 cases including seccomp lethal/graceful/
kernel419/off, Nix M11 rev1/rev2 probes, per-inode labels, signals and
timeout cleanup) and the consumer corpus with the microVM as reference, and
uploads the reusable image artifact (`bzImage`/`Image`, `initrd.gz`,
`microvm-init`, manifest, serial log, logs/JSON). `corpus.py` accepts
`--microvm-rootfs-image FILE` (or `TERMUX_MICROVM_ROOTFS_IMAGE`). A separate
`termux-runtime-nix.yml` workflow runs the real `termux-nix` bootstrap
environment and functional suite. See `PROGRESS.md` for latest RUN_IDs; TCG
runs are labelled `HOST_LIMITATION` and carry no performance claim.

CI history on the feature branch: initial run `49944263958` failed
`policy-packs` on a transient HTTP 429 fetching policy sources (fixed with
retries/mirrors in `7b61f0b57c`); run `49944651670` passed all five jobs;
run `49947036806` passed everything except the new `aosp-selinux-pack` job's
host-seccomp check (the job had not built `termux-seccomp`, fixed in
`58e66a14ad`). The architecture matrix workflow passed all four QEMU targets
in runs `49944263548` and `49947036715`.

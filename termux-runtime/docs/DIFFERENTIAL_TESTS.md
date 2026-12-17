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
- `VERIFIED_DEVICE`: observed on the authorized physical Termux app process
  via TX (and for raw libsepol/TRCX comparisons, exact match to the device).
- `VERIFIED_KERNEL` / `VERIFIED_SIMULATION` / `POLICY_EVALUATED`: corpus
  classification for real microVM kernel SELinux, fast simulated SELinux, and
  libsepol policy evaluation respectively.
- `NOT_APPLICABLE`: environment variant lacks the interface being queried
  (e.g. APT/dpkg absent on a termux-nix prefix); not a runtime mismatch.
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

The authorized-device runner `run_physical_device.py` now prefers the Termux
**TX bridge** (`tx exec`, real Termux app process context) and falls back to
`adb shell run-as com.termux` only for debuggable builds. The TX path is
required for release/GitHub Termux APKs (`TERMUX_APP__IS_DEBUGGABLE_BUILD=false`),
where `run-as` is denied. It uploads the aarch64 freestanding probe as
gzip+base64 into a dedicated `$PREFIX/tmp/trvm-device-probe-<pid>`, runs each
case in its own process (isolated from the main Termux session), collects
sanitized metadata (no serial/model/fingerprint), checks libselinux
interfaces on a temporary file, compares TRCX/1 resolution against observed
labels, and deletes only the temporary paths it created. `corpus.py
--device-tx` runs the consumer corpus the same way; `--transport tx` can be
used to require TX explicitly.

## Reference semantics

`tests/android_compat/reference/android13-termux-target28.json` encodes the
physical reference measurements (Android 13, API 33, targetSdk 28, kernel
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
  physical device not accessed in that run (documented physical reference).
- `FAIL` only for unexpected mismatches in non-SELinux cases.

`--microvm-image DIR` adds the microVM environment (exec mode in the CI
microVM workflow). `--out file.json` stores observations, reasons and the
matrix. The corpus is a consumer validation layer, not a replacement for the
reference raw-syscall differential suite.

## Physical device validation (2026-12-17, TX transport)

Environment observed inside the real Termux app process (via `tx exec`, not
`adb shell`): Android 13 / API 33, `arm64-v8a`, Linux 4.19.113 vendor kernel,
SELinux domain `untrusted_app_27` with device MCS categories, `Seccomp: 2`,
targetSdk 28, Termux `0.119.0-beta.3` (GitHub release, non-debuggable),
termux-nix bootstrap `m11 revision 2`, Nix 2.36.0, `libandroid-selinux.so`
present. The process UID is an app UID in 10000..19999; exact device
identifiers were collected only in local raw output and are not published.

### Raw-syscall differential probe

`run_physical_device.py` result: **VERIFIED_DEVICE 24/24, FAIL 0**; TRCX
comparison **3/3 VERIFIED_DEVICE**. The 12 lethal syscalls and `m11_rev1`
die with SIGSYS (signal 31); `m11_rev2` succeeds with `fallback=portable`;
`hardlink` returns EACCES (errno 13); `symlink` succeeds. The 8 allowlisted
"graceful" syscalls are not killed; exact observed values compared with the
microVM (Linux 6.6, local KVM, AOSP enforcing) and fast/hybrid backends:

| Probe case | Physical device | microVM (6.6) | fast ns (base) | fast ns + SELinux sim | hybrid PRoot |
|---|---|---|---|---|---|
| `openat2` / `fchmodat2` / `clone3` / `rseq` / etc. (12 lethal) | SIGSYS 31 | SIGSYS 31 | SIGSYS 31 (`PASS`) | SIGSYS 31 (`PASS`) | not enforced (`UNSUPPORTED`) |
| `m11_rev1` (openat2 pattern) | SIGSYS 31 | SIGSYS 31 | SIGSYS 31 (`PASS`) | SIGSYS 31 (`PASS`) | ok rc=3 (`UNSUPPORTED`) |
| `m11_rev2` (portable fallback) | ok rc=3 | ok rc=3 | ok rc=3 (`PASS`) | ok rc=3 (`PASS`) | ok rc=3 (`PASS`) |
| `close_range` | ENOSYS 38 | ok rc=0 (kernel 6.6) | ok rc=0 (`PASS`) | ok rc=0 (`PASS`) | ok rc=0 (`UNSUPPORTED`) |
| `statx` | ok rc=0 | ok rc=0 | ok rc=0 | ok rc=0 | ok rc=0 (`UNSUPPORTED`) |
| `memfd_create` | ok rc=3 | ok rc=3 | ok rc=3 | ok rc=3 | ok rc=3 (`UNSUPPORTED`) |
| `copy_file_range` | EBADF 9 | EBADF 9 | EBADF 9 | EBADF 9 | EBADF 9 (`UNSUPPORTED`) |
| `membarrier` | ok rc=127 | ok rc=1023 | ok rc=1023 | ok rc=1023 | ok rc=1023 (`UNSUPPORTED`) |
| `capget` | EINVAL 22 | EINVAL 22 | EINVAL 22 | EINVAL 22 | EINVAL 22 (`UNSUPPORTED`) |
| `renameat2` | EROFS 30 | EROFS 30 | ENOENT 2 | ENOENT 2 | ENOENT 2 (`UNSUPPORTED`) |
| `pidfd_open` | ok rc=3 | ok rc=3 | ok rc=3 | ok rc=3 | ok rc=3 (`UNSUPPORTED`) |
| `hardlink` | EACCES 13 | EACCES 13 | ok rc=0 (`UNSUPPORTED`) | EACCES 13 (`VERIFIED_SIMULATION`) | ok rc=0 (`UNSUPPORTED`) |
| `symlink` | ok rc=0 | ok rc=0 | ok rc=0 | ok rc=0 | ok rc=0 |

Local differential runner (`run_differential.py`): host 24 PASS; host-seccomp
23 PASS + 1 UNSUPPORTED (hardlink is SELinux-only); ns-fast 23 PASS + 1
UNSUPPORTED; ns-fast-selinux-sim 24 PASS; proot-android 2 PASS + 22 UNSUPPORTED.
The microVM row above was measured locally with the CI artifact image and a
labeled ext4 rootfs (`tr-seccomp-probe`).

Known discrepancy causes (none are missing seccomp enforcement):

- `close_range` ENOSYS: physical kernel is Linux 4.19 (syscall added in 5.4);
  microVM/host run Linux 6.6. The `-kernel419` profile emulates ENOSYS 38 and
  matches the device; base fast/microVM profiles leave allowlisted syscalls to
  their kernel, as designed.
- `pidfd_open` ok on device: this vendor 4.19.113 kernel backported syscall
  434, although generic 4.19 lacks it. The reference JSON was corrected to the
  measured device result; `-kernel419` still returns ENOSYS for generic 4.19
  (vendor backports are not generalized).
- `membarrier` command mask and `renameat2` error (EROFS on read-only `/` vs
  ENOENT on host root) are kernel/filesystem-version differences; the
  reference only requires the syscall not to kill the process.
- Hybrid PRoot does not apply seccomp/SELinux policy packs (`UNSUPPORTED` by
  design); fast without `--selinux simulated` does not model SELinux hardlink.

### Consumer corpus matrix

`corpus.py --device-tx` exited 0 (`failed=false`):

| Corpus case | ns-fast | ns-fast-selinux-sim | proot-android | microvm | physical-termux |
|---|---|---|---|---|---|
| `app_uid` | PASS | PASS | PASS | PASS | PASS |
| `bionic_true` / `bionic_echo_args` | PASS | PASS | PASS | PASS | PASS |
| `shell_pipeline_subprocess` / `process_fork_wait` | PASS | PASS | PASS | PASS | PASS |
| `file_create_read_rename` / `symlink_allowed` | PASS | PASS | PASS | PASS | PASS |
| `hardlink_selinux` | UNSUPPORTED | VERIFIED_SIMULATION | UNSUPPORTED | VERIFIED_KERNEL | VERIFIED_DEVICE |
| `apt_version` / `package_dpkg_query` / `package_count` | PASS | PASS | PASS | PASS | NOT_APPLICABLE |
| `nix_version` / `nix_eval` / `nix_manager_state` / `nix_pkg_list` / `nix_pkg_hello` | NOT_TESTED | NOT_TESTED | NOT_TESTED | NOT_TESTED | PASS |
| `seccomp_lethal_openat2` | NOT_TESTED | NOT_TESTED | NOT_TESTED | NOT_TESTED | NOT_TESTED (covered by raw probe) |

Counts: ns-fast 10 PASS / 1 UNSUPPORTED / 6 NOT_TESTED; ns-fast-selinux-sim
10 PASS / 1 VERIFIED_SIMULATION / 6 NOT_TESTED; proot-android 10 PASS / 1
UNSUPPORTED / 6 NOT_TESTED; microvm 10 PASS / 1 VERIFIED_KERNEL / 6 NOT_TESTED;
physical-termux 12 PASS / 1 VERIFIED_DEVICE / 3 NOT_APPLICABLE / 1 NOT_TESTED.
`NOT_APPLICABLE` is an environment variant: the physical Termux prefix uses
the termux-nix `pkg` frontend and has no APT/dpkg; the new `nix_*` cases verify
that frontend instead. Local fast/proot/microVM rootfs are APT-based and have
no Nix binary, hence `nix_*` = `NOT_TESTED` there (covered by the separate Nix
CI workflow on m13).

### SELinux / libselinux contrast

- TRCX/1 `seapp --uid <device-app-uid> --seinfo default:targetSdkVersion=28:complete`
  reproduces the physical `/proc/self/attr/current` **exactly**
  (`u:r:untrusted_app_27:s0:<device-app-MCS>`, including the device-specific
  category set; exact category values are omitted here and kept only in local
  raw evidence).
- TRCX/1 file resolution reproduces the physical `getfilecon` labels exactly:
  `/system/bin/linker64` → `u:object_r:system_linker_exec:s0`; an app-data
  temporary directory/file → `u:object_r:app_data_file:s0:<same MCS level>`.
- Physical libandroid-selinux: `is_selinux_enabled()=1`,
  `is_selinux_mls_enabled()=0`, `security_getenforce()=-1` (selinuxfs
  unreadable to the app), `getcon/getpidcon` return the exact process context,
  `getfilecon` returns exact xattr labels. `setfilecon` returns -1 even for the
  same label; `chcon -t app_data_file` is a no-op rc=0 while changing to
  `system_file` is denied (permission denied); `setfattr security.selinux` is
  denied. `selabel_open(NULL)` fails with "No path given to file labeling
  backend" and `matchpathcon_init(explicit)` returns -1 because
  `/system/etc/selinux/*` is unreadable to the app; TRCX provides the same
  labels offline (`VERIFIED_SIMULATION`), which is a capability of the
  precomputed table rather than a claim of kernel enforcement.
- Shim correction from this contrast: `is_selinux_mls_enabled()` now returns
  0 and `security_getenforce()` defaults to -1 (device-visible interface),
  with `TERMUX_SELINUX_ENFORCE=1` still available as an explicit simulated
  override. No kernel enforcement claim is made for the fast backend.
- libsepol evaluator policy checks (`POLICY_EVALUATED`): targetSdk 28 allows
  `read`/`execute_no_trans` on `app_data_file` and denies `link`; targetSdk 30
  denies `execute_no_trans` (W^X), matching the physical hardlink denial and
  microVM kernel result.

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

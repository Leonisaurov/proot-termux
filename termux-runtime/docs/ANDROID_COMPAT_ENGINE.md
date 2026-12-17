# Android Compatibility Engine

This document describes the compatibility engine added to Termux Runtime. It
is deliberately independent from the execution backend: profiles and policy
packs are shared data, enforcement is backend-specific, and every reported
capability carries an honest classification.

## Layers

1. **Representation** (`policies/seccomp/manifest.json`,
   `policies/selinux/*/manifest.json`): versioned packs with Android release,
   API level, target SDK, architecture/ABI, Bionic source commit, Linux UAPI
   commit, hashes, provenance and limitations.
2. **Analysis** (`scripts/build-seccomp-policy-pack.py`,
   `scripts/termux_policy.py`): offline generation of classic-BPF filters from
   pinned AOSP Bionic allow/block lists and Linux syscall tables; hash/structure
   validation of packs.
3. **Evaluation** (`src/termux-selinux.c`): userspace access-vector and context
   evaluation over a compiled binary SELinux policy using libsepol.
4. **Enforcement**:
   - `src/termux-seccomp-load.h` / `src/termux-seccomp.c`: loads a precompiled
     `.bpf` pack and installs it with `PR_SET_NO_NEW_PRIVS` +
     `PR_SET_SECCOMP`. No policy is compiled at startup.
   - `src/termux-exec-ns.c`: fast ns backend installs the seccomp filter after
     chroot and uid drop, immediately before `execve`; also supports minimal
     devices, read-only file binds and in-launcher Landlock write confinement.
   - `microvm/` (optional, max fidelity): QEMU/Linux 6.6 microVM (x86_64 and
     aarch64 images) with real kernel SELinux enforcing from boot
     (`selinux=1 enforcing=1`, no permissive post-load window); exec mode runs
     arbitrary Termux Bionic commands over a read-only per-inode-labeled ext4
     rootfs, ephemeral control/data ext4 images, and applies the selected
     TRBP seccomp profile immediately before guest `execve`.
   - PRoot hybrid: existing Android profile switches to PRoot's seccomp fast
     path when the host itself has no seccomp filter (`Seccomp: 0`), while
     retaining all extension syscalls in PRoot's filter.
5. **Simulation**: `--selinux simulated` on the fast backend adds a
   seccomp `SECCOMP_RET_ERRNO(EACCES)` rule for `link`/`linkat` to model the
   measured `untrusted_app` hardlink denial, and preloads a Bionic
   libselinux shim backed by compact precomputed tables: TRCX/1
   (`contexts.bin`, AOSP `file_contexts` + `seapp_contexts` + MCS/app-data
   rules) and TRDC/1 (`decisions.bin`, access masks for supported app
   domains). It resolves labels, `selabel_*`, `matchpathcon`,
   `security_check_context`, `selinux_check_access`, and simulates
   `setfilecon`/`restorecon` in a private overlay. It is still a simulation,
   not label-aware kernel SELinux; the CLI and JSON outputs call it
   simulated. See `SELINUX_CONTEXT_RESOLUTION.md`.
6. **Backend selection and diagnostics**: `termux doctor --json` (including
   `seccomp_filter`, `selinux_evaluator`, `selinux_context_resolver`,
   `selinux_context_table`, `selinux_decision_table`, `microvm_image`,
   `kvm`, `bpf_lsm`), `termux policy info/validate/plan/resolve/decide/eval`,
   `termux compatibility report`, and the per-run `android-compat:` stderr
   line. Explicitly requested higher fidelity never silently degrades.
7. **Differential validation** (`tests/android_compat/`): one raw-syscall
   probe and reference semantics shared across host, seccomp host, fast ns,
   fast ns + simulated SELinux, hybrid PRoot and the microVM; the TX-based
   physical-device runner (`run_physical_device.py`) and `corpus.py
   --device-tx` add the real Termux app process as `VERIFIED_DEVICE` evidence
   without `run-as`/root/debuggable builds.

## Seccomp profiles

Profiles currently shipped (8 BPF packs):

| Profile family | Android | API | targetSdk | Arch | Notes |
|---|---|---|---|---|---|
| `android13-app-target28-<arch>` | 13 | 33 | 28 | x86_64/i686, aarch64/arm | faithful AOSP Bionic allowlist; allowlisted syscalls reach the guest kernel |
| `android13-app-target28-<arch>-simulated-selinux` | 13 | 33 | 28 | same | AOSP-policy-derived `link`/`linkat` -> `EACCES` (global approximation) |
| `android13-app-target28-<arch>-kernel419` | 13 | 33 | 28 | same | emulates Linux 4.19 gaps: `close_range`/`pidfd_open` -> `ENOSYS` |
| `android13-app-target28-<arch>-kernel419-simulated-selinux` | 13 | 33 | 28 | same | kernel419 gaps + hardlink denial |

The filter is a compact balanced decision tree (~500–630 BPF instructions)
with two AUDIT_ARCH sections. Syscalls not allowed by the AOSP policy return
`SECCOMP_RET_TRAP` (SIGSYS). The 12 measured lethal syscalls are verified to
be outside the AOSP allowlist; the 8 "graceful" syscalls (`close_range`,
`statx`, `memfd_create`, `copy_file_range`, `membarrier`, `capget`,
`renameat2`, `pidfd_open`) are **allowlisted** by AOSP Bionic
(`SECCOMP_ALLOWLIST_COMMON.TXT` / `SYSCALLS.TXT`), so the faithful profile
lets the kernel decide. On the reference Linux 4.19 device those return
ENOSYS/success depending on kernel version (`close_range`/`pidfd_open` are
absent from 4.19 and return ENOSYS); the `-kernel419` variant reproduces
those kernel gaps explicitly while `--android-kernel host` keeps host-kernel
semantics (e.g., `close_range` succeeds on Linux 7.3).

## SELinux evaluator

`termux-selinux` reads a compiled kernel-format SELinux policy with libsepol
and evaluates access vectors, MLS/MCS constraints, context validity, effective
permission lists, and userspace context transitions (`type_transition`/MLS
rules via `sepol_transition_sid`). It never touches `/sys/fs/selinux`, never
changes host policy, does not execute transitions, and does not label files.
The fixture policy under `tests/selinux/` is synthetic test data, not AOSP
policy.

Authentic AOSP Android 13 and Android 14 policy packs are now built from
pinned sources by `scripts/build-aosp-selinux-pack.py` (see `POLICY_PACKS.md`):
`aosp-android13-plat-vendor-ts28` and `aosp-android14-plat-vendor-ts28` ship
`plat_sepolicy.policy` (platform) and `plat_vendor_sepolicy.policy` (platform
+ AOSP generic vendor rules), policy version 30, MLS/MCS, with contexts
derived from AOSP `seapp_contexts` / `file_contexts` and decisions evaluated
for `untrusted_app_27` (targetSdk 28) and newer target SDK domains (Android 14
adds `untrusted_app_32` at targetSdk 32 and `untrusted_app` at 34). All evaluator output carries
`"classification":"simulated"` and `"engine":"libsepol"`. The same pinned
sources also produce `contexts.bin` (TRCX/1 label table) and `decisions.bin`
(TRDC/1 precomputed masks); `termux-selinux` adds `batch` and `class-perms`
for offline mask generation and `termux-context` resolves labels/decisions
without libsepol on the hot path. The fast backend consumes the pack's
`backend-plan.env` (AOSP-policy-derived hardlink denial + targetSdk 28
execute allowance + process/app-data contexts for uid 10001), binds the pack
read-only and preloads the shim only for `--selinux simulated`; it reports
the pack id and hashes in its `android-compat:` line.

## CLI

```bash
# existing default ns backend stays fast
termux run -- uname -a

# fast Android profile: ns backend + seccomp pack + app uid 10001 +
# minimal devices + filesystem isolation + read-only getprop
termux run --profile android --fidelity fast -- bash -c 'id -u; getprop ro.build.version.sdk'

# simulated SELinux hardlink denial driven by the AOSP policy backend plan
termux run --profile android --fidelity fast --selinux simulated -- bash -c 'ln a b'

# reproduce Linux 4.19 kernel gaps explicitly (close_range/pidfd_open ENOSYS)
termux run --profile android --fidelity fast --android-kernel 4.19 -- uname -m

# contextual SELinux resolution / precomputed decisions (simulated)
termux policy resolve file --path /data/data/com.termux/files/usr/bin/bash
termux policy decide --source u:r:untrusted_app_27:s0:c1,c256,c512,c768 \
  --target u:object_r:app_data_file:s0:c1,c256,c512,c768 --class file --perm link

# minimal QEMU microVM image test (real SELinux enforcing, no GUI)
termux microvm status
termux microvm test --image /path/to/image --mode auto
# labeled ext4 rootfs image built with microvm/build-rootfs-image.py; can be
# passed via --rootfs-image/TERMUX_MICROVM_ROOTFS_IMAGE (or legacy --rootfs DIR)
TERMUX_MICROVM_ROOTFS_IMAGE=/path/rootfs.img \
  termux microvm run --image /path/to/image -- bash -c 'id -u; echo hi'
termux microvm run --image /path/to/image --seccomp-profile off -- bash -c 'id -u'
termux run --profile android --fidelity microvm -- bash -c 'id -u'

# consumer corpus across available backends (Termux/Nix operations)
python3 termux-runtime/tests/android_compat/corpus.py --no-microvm

# existing default for --profile android remains the PRoot hybrid profile
termux run --profile android -- getprop ro.build.version.sdk

# diagnostics and policy tools
termux doctor --json
termux compatibility report
termux policy info [--json]
termux policy validate
termux policy eval --policy tests/selinux/fixture.policy \
  --source u:r:untrusted_app_27:s0:c0.c3 \
  --target u:object_r:app_data_file:s0:c0.c3 --class file --perm read --perm link
```

`--selinux real` is rejected for fast/hybrid backends (they never claim
enforcing SELinux). `--fidelity microvm` requires a microVM image and
provisioned x86_64 rootfs and fails closed when unavailable (never falls back
silently).

## Fidelity matrix (verified vs pending)

| Capability | Status | Evidence |
|---|---|---|
| Native Bionic execution (ns) | verified | existing matrix + local runs |
| Seccomp app profile (x86_64, host + guest) | verified | 23/24 PASS + 1 UNSUPPORTED (selinux-only) in differential; M11 tests |
| Seccomp profile (aarch64) | built + validated structurally | not executed locally (x86_64 host); CI arm64 job runs host-seccomp |
| Device-measured lethal syscalls -> SIGSYS | verified | host-seccomp + ns-fast + probe subprocess |
| Device graceful syscalls -> ENOSYS | verified for close_range, approximated for the rest | reference JSON confidence fields |
| Simulated hardlink denial -> EACCES | verified | ns-fast-selinux-sim passes 24/24 |
| SELinux policy evaluator (libsepol) | verified on fixture | 14/14 tests, simulated classification |
| Real AOSP policy packs | verified in CI (`aosp-selinux-pack` job) | AOSP 13 (targetSdk 28/29/30/32) and AOSP 14 (28/29/30/32/34), evaluator reproduces manifest decisions |
| Contextual label resolution (TRCX/1) | verified | 48/48 `test_selinux_context.sh`; AOSP 13/14 file_contexts/seapp/app-data/MCS/restorecon; batch resolver; APKC selabel text semantics |
| Precomputed decisions (TRDC/1) | verified | 12000/15270 masks; validator + live cross-check of 155 TRDC/libsepol decisions across AOSP 13/14 (0 mismatches); guest shim probe checks label APIs, EACCES/EOPNOTSUPP and overlay separation |
| Simulated libselinux shim (fast) | verified in guest (local; CI runners restrict userns) | `tests/test_android_compat.sh` guest probe: labels, check_context, selinux_check_access, setfilecon overlay, missing ENOENT; shim preload adds ~+8.8% cold start (opt-in) |
| Termux/Nix consumer corpus | verified where backends available | fast/simulated/proot PASS where applicable; microVM VERIFIED_KERNEL; Nix itself `NOT_TESTED` when absent in APT rootfs; physical Termux app via TX (2026-12-17): 12 PASS / 1 VERIFIED_DEVICE (hardlink SELinux EACCES) / 3 NOT_APPLICABLE (APT absent, termux-nix `pkg` frontend) / 1 NOT_TESTED (raw seccomp probe); raw probe 24/24 VERIFIED_DEVICE; TRCX vs device contexts/labels 3/3 VERIFIED_DEVICE |
| SELinux/libselinux interfaces vs physical device | verified via TX | `is_selinux_enabled=1`, `is_selinux_mls_enabled=0`, `security_getenforce=-1` (selinuxfs unreadable to app), `getcon/getfilecon` exact labels; shim defaults corrected to match device-visible status; rejected `setfilecon`/`chcon` to other type match enforcing policy; physical APT absence is environment variant, not runtime failure |
| Real SELinux enforcing | verified in CI and locally with KVM | independent Linux 6.6 kernel + AOSP policy, `selinux=1 enforcing=1` from boot (`enforce_boot=1`), kernel denies `link()` with EACCES in `untrusted_app_27`; per-inode ext4 labels; smoke and exec modes |
| ns backend Landlock write confinement | verified locally | rootfs/storage writes + read-only storage denial |
| PRoot hybrid seccomp fast path | verified locally + CI | `Seccomp: 0` host, ~22 ms vs ~30 ms startup, extension emulation intact |
| Kernel BPF LSM acceleration | controlled probe: HOST_LIMITATION | `bpf_lsm` listed, `unprivileged_bpf_disabled=2`, `BPF_PROG_LOAD` EPERM (also in userns) |
| MicroVM arbitrary command backend | implemented/verified (see PROGRESS for latest RUN_IDs) | x86_64 (KVM/TCG) and aarch64 (CI TCG) images; labeled ext4 rootfs per inode behind an ephemeral writable qcow2 overlay (optional `--persistent-overlay`), ephemeral ext4 control/data, no userns, enforcing from boot, TRBP seccomp profiles, argv/env/cwd, binary-safe file stdio and interactive guest PTY (tty/input/Ctrl+C/resize) over the serial relay, optional QEMU user networking, signals, timeout cleanup; Nix M13 functional suite validated inside microVM; `--fidelity microvm` wired. Limits: no RAM snapshots/resident session, aarch64 TCG functional only |

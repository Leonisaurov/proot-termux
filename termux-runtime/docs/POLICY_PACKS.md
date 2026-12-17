# Policy packs

Policy packs are versioned, content-addressed data consumed by the engine.
Nothing is compiled at runtime and no pack is prepared from AOSP files on
each invocation.

## Seccomp packs

- Location: `termux-runtime/policies/seccomp/`.
- Manifest: `manifest.json` (schema 1) with:
  - `bionic_commit` (`0b981d1ec055efaef86d8a5d402cf1b3167ba10b`,
    AOSP `android13-release`) and `linux_uapi_commit`
    (`ffc253263a1375a65fa6c9f62a893e9767fbebfa`, Linux v6.6);
  - source URLs + sha256 of every fetched input (9 files, <120 KB total);
  - per profile: id, file, sha256, size, android release/API, target SDK,
    policy family, classification, BPF instruction count, allowed counts,
    device overrides, limits.
- Binary format `.bpf` (little-endian): 32-byte header (`TRBP`, version 1,
  flags, primary/secondary `AUDIT_ARCH`, instruction count) followed by
  `struct sock_filter` instructions. Loader rejects wrong magic/size/arch and
  caps at `BPF_MAXINSNS` (4096).
- Build: `python3 termux-runtime/scripts/build-seccomp-policy-pack.py`
  fetches/caches sources under `~/.cache/termux-runtime/policy-sources`,
  builds the profiles deterministically, and `--check` verifies committed
  artifacts match a fresh build. CI caches the source directory with a key
  derived from the generator script hash.
- Validation: `termux policy validate` or
  `scripts/termux_policy.py validate --seccomp-dir ...` checks sha256 and
  header consistency without network.
- Policy source notes:
  - Bionic allowlist = `SYSCALLS.TXT` minus `SECCOMP_BLOCKLIST_{APP,COMMON}`
    plus `SECCOMP_ALLOWLIST_{APP,COMMON}`, per Bionic arch selector
    (`arm`, `arm64`, `x86`, `x86_64`, `lp32`, `lp64`, `all`).
  - Lethal/graceful device deltas come from the physical SM-G781U
    measurements recorded in termux-nix `docs/ANDROID-CONSTRAINTS.md`;
    the secondary 32-bit ABI receives the AOSP allowlist only (not measured).
  - Syscall numbers are parsed from pinned Linux v6.6 tables
    (`syscall_64.tbl`, `syscall_32.tbl`, `arm/tools/syscall.tbl`,
    `asm-generic/unistd.h`).

Seccomp profiles now include `-simulated-selinux` and `-kernel419` variants
for both architectures (8 profiles). The `-kernel419` variants emulate only
syscalls absent from Linux 4.19 among those allowlisted by AOSP
(`close_range`, `pidfd_open`) as `ENOSYS`; the base profiles leave allowlisted
syscalls to the guest kernel. The generator asserts that the measured lethal
syscalls are outside the AOSP allowlist and the 8 graceful syscalls are inside
it, failing loudly if a source pin changes those assumptions.

## SELinux packs

### Shipped AOSP pack: `aosp-android13-plat-vendor-ts28`

Built by `scripts/build-aosp-selinux-pack.py` from pinned AOSP `android13-release`
sources (platform `system/sepolicy` commit
`6f6029407a5e7059e2ae2ac2e6cfd0c9b4e00509`, Android `external/selinux` v3.3
commit `485bf1839c176d68f2552912afee391de83c9714`; source tree SHA-256 digests
recorded in manifest). Contents:

- `plat_sepolicy.policy` — AOSP platform `public+private` compiled with AOSP
  checkpolicy `-M -c 30` (policy version 30, MLS, 1 sensitivity, 1024 cats).
- `plat_vendor_sepolicy.policy` — platform plus AOSP generic `vendor/*` rules.
- `manifest.json` — provenance, source digests, contexts derived from AOSP
  `private/seapp_contexts` / `private/file_contexts`, decisions matrix for
  targetSdk 28 (`untrusted_app_27`), 29 (`untrusted_app_29`), 30
  (`untrusted_app_30`), 32 (`untrusted_app`), limitations, validation checks.
- `backend-plan.env` / `.json` — decisions consumed by the fast backend:
  targetSdk 28 `untrusted_app_27` context
  `u:r:untrusted_app_27:s0:c512,c768`, `link` denied (TE), `execute_no_trans`
  on `app_data_file` allowed, system file read allowed, app data write allowed.
- Reproducibility: `build-aosp-selinux-pack.py --check` rebuilds from cache and
  compares all outputs byte-for-byte; `termux_policy.py validate --evaluator`
  independently re-evaluates every manifest decision with `termux-selinux`.
- Verified AOSP differences: targetSdk 30 (`untrusted_app_30`) denies
  `execute_no_trans` on `app_data_file` (W^X), matching the platform policy
  and why Termux targets SDK 28.

### Android 14 pack: `aosp-android14-plat-vendor-ts28`

The same builder (`--release 14`) also produces an authentic Android 14 pack
from pinned `system/sepolicy` commit
`7595d4f4c36d27150d247701f3f87fb512b68d18` and Android
`external/selinux` v3.5 commit
`48691508f03d1b3861522fdbf7536a9c4d325700` (tree digests recorded in its
manifest). Policy version 30, platform + AOSP generic vendor binaries.
Domains/decisions cover targetSdk 28 (`untrusted_app_27`), 29, 30, 32
(`untrusted_app_32`, new in Android 14) and 34 (`untrusted_app`).
Reproducibility (`--check`) and evaluator re-validation pass locally and in
CI. The fast-backend plan remains pinned to the Android 13 targetSdk 28
reference pack; Android 14 is available for evaluation/context comparison and
future backend selection.

The packs remain `classification:"simulated"` for userspace evaluation. Real
kernel enforcement is only performed by the opt-in microVM image, which loads
the Android 13 compiled policy.

- Location: `termux-runtime/policies/selinux/<pack-id>/manifest.json` plus
  the compiled policy binary inside the pack directory.
- Required fields: id, version, classification (`simulated`), provenance
  (origin, source, aosp_derived, notes), sha256, android_api, archs, domains,
  target_sdk, `selinux_policy` {type, path, source, version, mls, sha256,
  size_bytes, compile_command}, contexts (valid/invalid examples), limitations,
  validation_evidence (script, last_run, result, checks, libsepol_version).
- The shipped fixture pack is synthetic (`aosp_derived: false`) and exists to
  validate the evaluator and pack format. It is not a platform policy.
- Policy warnings/errors are never silently converted into allow decisions;
  the evaluator exit codes are 0 allowed/valid, 1 denied/invalid, 2 error.
- Adding an AOSP pack: compile platform + vendor policy from pinned AOSP
  sepolicy sources with pinned checkpolicy/secilc in CI, copy the resulting
  kernel binary into the pack directory, fill provenance/hashes/evidence, run
  `termux policy validate` and the fixture/evaluator tests. The pack must
  remain classified `simulated` for userspace evaluation; only the microVM
  backend may report real enforcing SELinux.

## Invalidation

- Seccomp packs are content hashes in the manifest and are validated against
  the `.bpf` file before use. Changing source pins or generator logic changes
  the manifest/artifact hashes; CI `--check` catches drift.
- The runtime locates packs under `$STORE/runtime/policies/` first (installed
  copy) and falls back to the source tree. `termux setup` refreshes store
  copies from the source tree.
- SELinux evaluator reads the policy file for each invocation (no stale
  cross-policy cache); a future decision cache must key on policy sha256,
  context strings, class and permissions.

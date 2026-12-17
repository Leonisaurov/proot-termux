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

## SELinux packs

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

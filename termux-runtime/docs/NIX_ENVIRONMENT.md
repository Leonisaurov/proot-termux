# Reproducible termux-nix environment and functional suite

This phase integrates the **real** Termux-native Nix product from
<https://github.com/Leonisaurov/termux-nix>, not a generic glibc/Nix rootfs.

## Pinned inputs

| Input | Pin |
|---|---|
| termux-nix repository components (`scripts/`, `ci/`, tests) | commit `b69de7fa8cfd23fc55d63917c65284b40cebd866` (checked out by the workflow) |
| Published bootstrap artifact | Release tag `m13`, `bootstrap-x86_64.tar.gz` (113,254,657 bytes), SHA-256 `d452fbf8363d42ce94eac8853c1f5a1cf381bc5d1241cdf2f2101abf9d9f3571` |
| Signed manifest | `bootstrap-x86_64.tar.gz.json` + `.json.sig`, verified with the pinned repository key `keys/catalog-metadata.pub.pem` before extraction |
| Base rootfs | Termux Runtime provisioned `x86_64` rootfs (same cache key as the compat/microVM workflows where available) |

The workflow `.github/workflows/termux-runtime-nix.yml` downloads the artifact
into a cache keyed by the pinned tag/commit/SHA, verifies SHA-256 and the
ed25519 manifest signature, runs the pinned repository's own unit tests
(`tests.test_bootstrap_prefix`, `tests.test_bootstrap_switch`, 46 tests), and
only then creates the environment.

## Environment preparation (`scripts/prepare-nix-rootfs.py`)

1. `termux env create termux-nix --arch x86_64` creates a writable runtime
   environment with metadata (`arch`, `base-id`).
2. The script verifies the bootstrap SHA-256 and safe tar member paths,
   extracts the release prefix and validates its structure (`bin/bash`,
   `bin/sh`, native `bin/pkg` shim, `nix/bin/termux-nix`, store DB, default
   profile, `nix/etc/nix.conf`, `nix/store/*-nix-*`).
3. It swaps the extracted Termux prefix into the environment. Termux Runtime
   keeps `/system` inside the prefix (`TR-007`), so the runtime-only
   `opt/aosp` and `libbionic-compat.so`/`libuidshim.so` from the base prefix
   are carried into the new prefix exactly as termux-nix's
   `dev/bootstrap-e2e.sh` workaround documents (not needed on a physical
   Android device). Provenance is written to `termux-nix-prepare.json`
   (release, bootstrap SHA, repo commit).
4. Everything else — Nix 2.36.0 (m13 revision 3 native Bionic build), the
   signed store/cache configuration, default profile, catalog, flake
   `termux`, and the native `pkg` shim — comes from the published
   termux-nix bootstrap; no binary is substituted by Termux Runtime.

## Functional acceptance suite (`tests/test_nix_runtime.sh` + `tests/nix/guest_functional.sh`)

Runs inside the prepared environment via
`termux run --env termux-nix --backend proot` and records PASS/FAIL evidence
in JSON:

- environment/identity: prefix bash, native Nix 2.36.0, m13 build marker,
  native `pkg` frontend, manager state `nix`, store DB/profile, require-sigs
  and HTTPS substituter config, absence of APT;
- evaluation: `nix eval --json --expr '1+1'` == `2`, string literal eval,
  `nix store prefetch-file file://...` (local input), `nix search --json
  termux hello` against the shipped signed flake catalog;
- package lifecycle: `pkg update` (signature-verified snapshot/catalog/flake),
  `pkg search hello`, `pkg install hello` (signed substitution from the
  published binary cache), `pkg list-installed`, `pkg run hello` prints
  `Hello, world!`, `pkg info`, `pkg files`;
- generations/manager operations: `pkg install`, `pkg upgrade` (no-op) and
  `pkg remove hello` each create/update the profile generation (verified with
  `readlink -f .../profiles/default`), `pkg list-installed` confirms presence
  then absence, removed `hello` no longer executes, and `pkg clean --dry-run`
  verifies GC is reachable. `pkg reinstall`/`pkg rollback` profile cycles are
  covered by termux-nix's own CI/device matrix and are not repeated here
  because each profile activation rewrites ~4k links and takes several minutes
  under PRoot (the two required lifecycle operations install+remove already
  represent the heavy activation path).

This suite is separate from the consumer corpus and is never satisfied by a
rootfs without Nix: every check invokes the real prefix binaries/scripts and
the workflow requires `RESULTADO: PASS>=10 FAIL=0` with exit code 0.

## Separation from other validation layers

- Fast backend `--selinux simulated` and the microVM SELinux/seccomp work stay
  distinct: this Nix environment is a writable userspace/packaging test bed;
- real kernel enforcement (SELinux + Android seccomp) is validated in the
  microVM (`termux-runtime-microvm.yml`) including the Nix M11 rev1/rev2
  seccomp probes; the Nix workflow tests the real Termux-native package
  manager/evaluator operations end to end rather than reimplementing them;
- physical-device validation remains `NOT_TESTED` unless an authorized device
  is attached (`tests/android_compat/run_physical_device.py` records this
  honestly; current runs have no device attached).

## Verified CI result

- Run `49982427544` (commit `2bab487df2`, `ubuntu-24.04`): **PASS**.
- Bootstrap download verified: `bootstrap-x86_64.tar.gz: OK` (SHA-256
  `d452fbf8…`), ed25519 manifest signature verified with the pinned key.
- Pinned termux-nix repository unit tests: `Ran 46 tests ... OK`.
- Real functional suite inside `termux run --env termux-nix --backend proot`:
  `RESULTADO: PASS=30 FAIL=0`, `ok=True rc=0 elapsed=804.6s` (includes
  signed `pkg update`, `pkg install hello`, `pkg run hello` ->
  `Hello, world!`, info/files, new profile generations on install and remove,
  `pkg upgrade` no-op, removal verification and `pkg clean --dry-run`).
- Artifact `nix-functional-x86_64` (30-day retention) contains
  `nix-functional.json` and the provenance `termux-nix-prepare.json`.

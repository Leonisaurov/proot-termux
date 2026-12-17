# Reproducible termux-nix environment and functional suite

This phase integrates the **real** Termux-native Nix product from
<https://github.com/Leonisaurov/termux-nix>, not a generic glibc/Nix rootfs.

## Pinned inputs

| Input | Pin |
|---|---|
| termux-nix repository components (`scripts/`, `ci/`, tests) | commit `b69de7fa8cfd23fc55d63917c65284b40cebd866` (checked out by the workflow) |
| Published bootstrap artifact | Release tag `m13` (re-published upstream 2026-12-17 with signed manifest; pinned current asset), `bootstrap-x86_64.tar.gz` (113,328,863 bytes), SHA-256 `79e8852755ab167cbb27d0ad1cb2cb2ddbc78c33263216d0779adc0f9e3a800f` |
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
- flake consumption: `nix search --json termux hello`, `nix flake show termux`,
  `nix build --no-link --print-out-paths termux#hello` (reuses signed store
  path and executes), `nix shell termux#hello --command hello`, and a
  disposable `nix profile add/list/remove/rollback` cycle isolated from the
  default profile;
- package lifecycle: `pkg update` (signature-verified snapshot/catalog/flake),
  `pkg search hello`, `pkg install hello` (signed substitution from the
  published binary cache), `pkg list-installed`, `pkg run hello` prints
  `Hello, world!`, `pkg info`, `pkg files`;
- generations/manager operations: `pkg install`, `pkg upgrade` (no-op),
  `pkg remove hello`, `pkg rollback` (restores hello), and a second
  `pkg remove hello` each create/update the profile generation (verified with
  `readlink -f .../profiles/default`), `pkg list-installed` confirms presence
  then absence, removed `hello` no longer executes, and `pkg clean --dry-run`
  verifies GC is reachable. `pkg reinstall`/profile cycles are covered by
  termux-nix's own CI/device matrix and by the disposable `nix profile` cycle
  above; activations rewrite ~4k links and are kept bounded by the workflow
  timeout.
- **inside the microVM backend**: the `termux-runtime-microvm.yml` job
  `nix-functional-microvm-x86_64` builds the same prepared environment rootfs
  into a labeled ext4 image, boots the enforcing microVM with the ephemeral
  writable qcow2 overlay and `--network`, and runs `guest_microvm.sh`
  through `test_nix_runtime.sh --backend microvm`. This bounded M13 smoke
  exercises the real bootstrap identity/signing, `nix eval`, signed flake
  registry/search/show, `nix build termux#hello` execution, `nix shell`,
  disposable `nix profile add/list/remove/rollback`, and signed catalog queries
  (`pkg update`, `pkg search/info`, profile readability): **26 checks**,
  locally verified `PASS=26 FAIL=0` inside the enforcing microVM with KVM in
  ~8.6 s. It is reported separately as microVM backend validation
  (`backend: "microvm"` in the JSON report), not borrowed from the independent
  PRoot workflow. The full package install/run/remove/upgrade/rollback
  lifecycle stays in the PRoot suite because GitHub microVM runners lack KVM
  and run functional TCG; a full 42-test microVM run reached 35 passes then
  timed out at 40 minutes in the repeated profile-link activations, so the
  microVM acceptance scope is explicitly bounded rather than claiming the
  full lifecycle there (MTTCG x86_64 is enabled for the remaining TCG smoke).

This suite is separate from the consumer corpus and is never satisfied by a
rootfs without Nix: every check invokes the real prefix binaries/scripts and
the workflow requires `RESULTADO: PASS>=10 FAIL=0` with exit code 0.

## Separation from other validation layers

- Fast backend `--selinux simulated` and the microVM SELinux/seccomp work stay
  distinct: this Nix environment is a writable userspace/packaging test bed;
- real kernel enforcement (SELinux + Android seccomp) is validated in the
  microVM (`termux-runtime-microvm.yml`) including the Nix M11 rev1/rev2
  seccomp probes; the same workflow's `nix-functional-microvm-x86_64` job
  runs the M13 functional script inside the microVM backend with the writable
  overlay and user networking; the independent Nix workflow tests the real
  Termux-native package manager/evaluator operations under PRoot rather than
  reimplementing them, and is reported separately;
- physical-device validation uses the TX bridge inside the Termux app
  process (`tests/android_compat/run_physical_device.py`, `corpus.py
  --device-tx`) and records `NOT_TESTED` honestly if no authorized device/TX
  is available; the 2026-12-17 run validated the non-destructive m11 subset
  above while the full m13 lifecycle remains CI-verified.

## Physical device contrast (2026-12-17, non-destructive)

An authorized physical Android 13/API 33 aarch64 Termux app process (targetSdk
28, TX transport) has termux-nix installed as its active package manager.
The installed bootstrap is **`m11 revision 2`** (Nix 2.36.0), not the `m13`
artifact used by CI run `49982427544`; this is an environment-version
difference, not a Termux Runtime incompatibility. Only read-only/non-mutating
checks were run on the device; `pkg update/install/remove/rollback` were
deliberately not executed to preserve the owner's personal profile and
packages. `pkg clean --dry-run` reported `0 store paths would be deleted` (Nix
pruned only stale temporary GC-root files); no package/profile was changed.

| Functional check (from `guest_functional.sh`) | CI m13 (run `49982427544`) | Physical device m11 rev2 |
|---|---|---|
| prefix bash, native termux-nix frontend, manager state `nix` | PASS | PASS (`manager=nix`, `pkg` shim present) |
| Nix binary version | 2.36.0 (m13 rev3 marker) | 2.36.0 (`termux-nix-build m11 revision 2`) |
| store database + default profile | PASS | PASS (present; generations list readable) |
| `nix.conf` signed substitution / HTTPS substituter | PASS at `$PREFIX/nix/etc/nix/nix.conf` | PASS (`require-sigs = true`, HTTPS substituter at `$PREFIX/etc/nix/nix.conf`; m11 layout) |
| APT absent in Nix prefix | PASS | PASS (no `apt-get`/`dpkg-query`) |
| `nix eval --json --expr '1+1'` / string literal | PASS | PASS (`2` / `"termux-runtime-nix"`) |
| `nix store prefetch-file` local input | PASS | NOT_RUN (writes to the personal Nix store) |
| `nix search --json termux hello` (shipped signed flake) | PASS | NOT_APPLICABLE: m11 bootstrap has no `termux-flake`/flake registry entry (`cannot find flake 'termux'`); m13 adds it |
| `pkg list-installed` / `pkg search hello` | PASS | PASS (132 profile entries; hello 2.12.3-1 in catalog/store) |
| `pkg info hello` / `pkg files hello` | PASS | PASS (returns metadata and `bin/hello` etc.) |
| `pkg run hello` | PASS (`Hello, world!`) | PASS (`Hello, world!`) |
| `pkg update` (signed snapshot) | PASS | NOT_RUN (mutates catalog; preserved) |
| `pkg install hello` / `pkg remove hello` / `pkg upgrade` | PASS (new profile generations verified) | NOT_RUN (hello already installed; mutations preserved; profile generations 9..13 remain untouched) |
| `pkg clean --dry-run` | PASS | PASS (`0 store paths would be deleted`) |

New reproducible regression coverage: `corpus.py` adds `nix_manager_state`,
`nix_pkg_list` and `nix_pkg_hello`, fixes `nix_eval` to use the valid
`nix eval --json --expr '1+1'` invocation (the old `--raw` form failed on real
Nix with "cannot coerce an integer to a string", exposed by this device run),
and classifies missing APT/dpkg as `NOT_APPLICABLE` rather than `FAIL` when a
termux-nix `pkg` frontend is active. `test_android_compat.sh` checks these
offline classification rules and the per-backend SELinux classes.

## Verified CI results

- Initial accepted run `49982427544` (commit `2bab487df2`, `ubuntu-24.04`):
  **PASS**, bootstrap `m13` SHA-256 and ed25519 manifest signature verified,
  termux-nix unit tests `Ran 46 tests ... OK`, functional suite
  `RESULTADO: PASS=30 FAIL=0` in 804.6 s under PRoot.
- Expanded closure run `50011326097` (commit `b7ac26655a`, `ubuntu-24.04`):
  **PASS**; functional suite **`RESULTADO: PASS=42 FAIL=0`** in 1302.0 s
  under PRoot, including the new `nix flake show termux`,
  `nix build termux#hello`, `nix shell termux#hello --command hello`,
  disposable `nix profile add/list/remove/rollback`, `pkg rollback` and all
  earlier signed-cache/lifecycle checks.
- Final pinned-closure run `50037230281` (commit `189c82e404`, new signed
  m13 pin `79e88527…`): **PASS**; functional suite
  **`RESULTADO: PASS=42 FAIL=0`** in **300.9 s** under PRoot. Artifact
  `nix-functional-x86_64` contains `nix-functional.json`
  (`backend=proot`, `ok=true`) and `termux-nix-prepare.json`.
- MicroVM backend run `50037230108` (commit `189c82e404`):
  `nix-functional-microvm-x86_64` **PASS**; report
  `backend=microvm`, `ok=true`, **`RESULTADO: PASS=26 FAIL=0`**,
  `elapsed_s=60.7` (bounded `guest_microvm.sh` with writable qcow2 overlay,
  user networking, signed M13 bootstrap pin `79e88527…` and disposable
  profiles; full lifecycle remains in the PRoot run above).

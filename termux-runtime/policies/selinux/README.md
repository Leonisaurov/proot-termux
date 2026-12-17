# SELinux policy packs (userspace simulation)

This directory documents a reusable **SELinux policy pack** format for
`termux-runtime`'s userspace evaluator (`termux-selinux`).

## Honest classification: simulated, not enforcing

`termux-selinux` evaluates a compiled SELinux **kernel binary policy** in
userspace using `libsepol`. It answers questions such as "would source context
`s` be allowed `read` on target context `t` in class `file`?" and validates
context strings against the policy.

It is **not** SELinux enforced by the kernel:

- It never loads the policy into the kernel, never changes `/sys/fs/selinux`
  or enforcing/permissive state, and never applies labels to files.
- It does not use `libselinux`. It links only `libsepol` (statically against
  `libsepol.a` built in a private prefix).
- `classification` in every JSON result is `"simulated"` and `engine` is
  `"libsepol"`. Do not present these decisions as live kernel enforcement or
  as Android's `seapp_contexts` label computation.
- Callers must supply the final context strings themselves; label
  computation, `file_contexts` matching, `genfscon`, `portcon`, and
  per-process `setexeccon` are out of scope. Domain transitions can be
  *computed* in userspace with `transition` from the compiled
  `type_transition`/MLS rules (simulated), but are never executed or applied.

## Components

| Path | Purpose |
|------|---------|
| `scripts/build-selinux-tools.sh` | Idempotently downloads (curl) and verifies pinned SELinuxProject tarballs (`v3.12.1`, sha256 checked) and builds `libsepol` + `checkpolicy` into `${SELINUX_PREFIX:-$HOME/Develop/.tmp/selinux-prefix}`. Works offline when tarballs are in `${SELINUX_SOURCE_CACHE:-$HOME/Develop/.tmp/selinux-src-cache}`. Never installs globally. |
| `scripts/build-selinux-evaluator.sh` | Compiles `src/termux-selinux.c` against the prefix (`-I.../include -L.../lib -l:libsepol.a`). Output: `src/termux-selinux` (gitignored). |
| `src/termux-selinux.c` | CLI evaluator: `info`, `eval`, `validate-context`, `allowed`, `transition`. |
| `tests/selinux/fixture.te` | Synthetic test policy source (created for these tests, **not AOSP**). |
| `tests/selinux/fixture.policy` | Compiled fixture binary policy (version 35, MLS/MCS enabled). |
| `tests/test_selinux_evaluator.sh` | End-to-end test suite (exit 0 pass, 1 fail, 77 SKIP if libsepol unavailable and cannot be built). |
| `policies/selinux/fixture-pack/manifest.json` | Example policy-pack manifest describing the fixture. |
| `build.sh` | Optional hook: builds the evaluator only if the libsepol prefix exists; the main build succeeds without it. |

### Pinned build inputs

`libsepol-3.12.1.tar.gz` and `checkpolicy-3.12.1.tar.gz` are downloaded from
`https://github.com/SELinuxProject/selinux/releases/download/v3.12.1/` and
verified before extraction:

```
cbbbf484ae5f1f8c7ece2b044bf0122e9502684eb4a061f52a8ca2b49e402e63  libsepol-3.12.1.tar.gz
5f5767f431e7f97b0c1b5d66151e132254ce8c62906c13bdc284b22b915ac55d  checkpolicy-3.12.1.tar.gz
```

No packages are installed on the system and no privileged command is used.

## CLI contract

All commands print a single JSON object on stdout. Diagnostics may also be
written to stderr by libsepol (for invalid contexts, for example); stdout
remains valid JSON.

Exit codes:

| Command | 0 | 1 | 2 |
|---------|---|---|---|
| `eval` | all requested permissions allowed | at least one permission denied | error (bad policy, invalid context/class/perm) |
| `validate-context` | context valid | context invalid | error |
| `info`, `allowed`, `transition` | success | — | error |

### `info --policy FILE`

```json
{
  "classification": "simulated",
  "engine": "libsepol",
  "policy_sha256": "dcee76ec...",
  "version": 35,
  "mls": true,
  "counts": {"types": 7, "classes": 6, "roles": 2, "users": 1, "bools": 0}
}
```

`version` is the binary policy version (`policydb.policyvers`). `counts` are
libsepol symbol-table counts (`p_*.nprim`); `types` includes type attributes.
`mls` reflects whether the compiled policy has MLS/MCS enabled.

### `eval --policy FILE --source CONTEXT --target CONTEXT --class CLASS --perm PERM [--perm ...]`

```json
{
  "classification": "simulated",
  "engine": "libsepol",
  "policy_sha256": "dcee76ec...",
  "source": "u:r:untrusted_app_27:s0:c0,c1",
  "target": "u:object_r:app_data_file:s0:c0,c1",
  "class": "file",
  "perms": [
    {"name": "read", "allowed": true},
    {"name": "link", "allowed": false}
  ],
  "allowed": false,
  "denied_perms": ["link"],
  "deny_reason": ["te"]
}
```

`deny_reason` lists the libsepol reason flags for denials:
`te`, `constraint` (Type Enforcement constraint or MLS/MCS constraint),
`rbac`, `bounds`.

### `validate-context --policy FILE --context CONTEXT`

Validates the context with `sepol_context_to_sid()`: user/role/type must exist,
role must be authorized for the type, the user must be authorized for the
role, and the MLS/MCS level/range must be valid for the policy and user
(`mlsconstrain` ranges and categories are checked). Example:

```json
{
  "classification": "simulated",
  "engine": "libsepol",
  "policy_sha256": "dcee76ec...",
  "context": "u:r:untrusted_app_27:s0:c0,c1",
  "valid": true
}
```

On an invalid context `valid` is `false`, `error` is present, and exit code is
1. The JSON fields do not expose libsepol's detailed error text; run with
stderr visible for diagnosis.

### `allowed --policy FILE --source CONTEXT --target CONTEXT --class CLASS`

Lists all effective allowed permission names for the class, after TE rules,
constraints, MLS/MCS constraints and role/bounds checks:

```json
{
  "classification": "simulated",
  "engine": "libsepol",
  "policy_sha256": "dcee76ec...",
  "source": "u:r:untrusted_app_27:s0:c0,c1",
  "target": "u:object_r:app_data_file:s0:c0,c1",
  "class": "file",
  "allowed_perms": ["read", "write", "execute", "execute_no_trans"],
  "allowed_mask": 12294
}
```

### `transition --policy FILE --source CONTEXT --target CONTEXT --class CLASS`

Computes the resulting context from compiled `type_transition`/MLS rules
(simulated; the transition is not executed in the kernel):

```json
{
  "classification": "simulated",
  "engine": "libsepol",
  "policy_sha256": "dcee76ec...",
  "source": "u:r:shell:s0:c0.c3",
  "target": "u:r:untrusted_app_27:s0:c0.c3",
  "class": "process",
  "result_context": "u:r:untrusted_app_27:s0:c0.c3"
}
```

## Shipped packs

- `fixture-pack/` — synthetic minimal fixture (`aosp_derived:false`) used by
  evaluator unit tests.
- `aosp-android13-plat-vendor-ts28/` — authentic AOSP Android 13 policy built
  from pinned `system/sepolicy` and `external/selinux` sources by
  `scripts/build-aosp-selinux-pack.py` (platform + AOSP generic vendor rules,
  version 30, MLS/MCS). Contains `plat_sepolicy.policy`,
  `plat_vendor_sepolicy.policy`, `manifest.json` with contexts/decisions for
  targetSdk 28/29/30/32, and `backend-plan.env/.json` consumed by the fast
  backend. See `docs/POLICY_PACKS.md` for details and reproducibility checks.

## Policy pack format

A policy pack is a directory containing a `manifest.json` and the referenced
binary policy (or a path to it). The manifest is intentionally self-describing
and records provenance and validation evidence so a simulated result is never
mistaken for a real AOSP platform policy.

Required top-level fields:

| Field | Type | Meaning |
|-------|------|---------|
| `id` | string | Stable pack identifier. |
| `version` | string | Pack/manifest version (not the binary policy version). |
| `classification` | string | Must be `"simulated"` for evaluator-only packs. |
| `provenance` | object | Origin: source file, URL/commit or `created-for-tests`, `aosp_derived` boolean, notes. Never claim AOSP origin without verifiable source. |
| `sha256` | string | Lowercase hex sha256 of the binary policy file (`selinux_policy.path`). |
| `android_api` | integer or null | Android platform API the pack targets, or `null` if synthetic/not tied to a release. |
| `archs` | array | Target architectures covered (`["x86_64"]`, `["aarch64"]`, or `["any"]` for policy-only synthetic packs). |
| `domains` | array | SELinux domain types modelled or relevant. |
| `target_sdk` | integer or null | Android target SDK modelled, or `null` for synthetic packs. |
| `selinux_policy` | object | `type` (`"kernel-binary"`), `path`, `version` (binary policy version), `mls` (bool), `sha256`. |
| `contexts` | object | Example/known valid contexts and test roles used to interpret the policy. |
| `limitations` | array of strings | Explicit capabilities and gaps (simulation-only, no enforcement, no label lookup, etc.). |
| `validation_evidence` | object | Commands run and observed results (e.g. `tests/test_selinux_evaluator.sh` pass counts, date). |

Pack policy files must be **compiled kernel binary policies** (the
`sepolicy`/`policy.35` format produced by `checkpolicy -M -c 35` or extracted
from an Android image), not CIL or module source. `termux-selinux` accepts the
policy versions supported by libsepol 3.12.1 (30–35).

## Fixture policy (`tests/selinux/fixture.te`)

`fixture.te` is a **synthetic policy created for the tests**, not derived from
AOSP. It compiles with `checkpolicy -M -c 35 -o fixture.policy fixture.te`
(deterministic output, 2734 bytes, sha256
`dcee76ec7836cc84edf7276e0bc46b0a346910feaccea07693498c2a8ac892af`).

It models:

- Domains/types: `untrusted_app_27`, `shell`, `kernel`; file types
  `app_data_file`, `system_file`.
- Classes: `file`, `dir`, `process`, `fd`, `chr_file`, `unix_stream_socket`.
- `allow untrusted_app_27 app_data_file:file { read write execute execute_no_trans }`
  and no `link` allow, so `link` is an implicit TE deny.
- A `type_transition shell untrusted_app_27:process untrusted_app_27` rule
  (computed in userspace by `transition`; never executed).
- MLS/MCS enabled: sensitivity `s0`, categories `c0.c3`, and
  `mlsconstrain file { read write ... } l1 dom l2` (and same for `dir`), so a
  source level that does not dominate the target category set is denied with
  reason `constraint`.

## Real limitations

- **Simulation only**: no kernel enforcement, no policy load, no permissive
  mode, no audit, no live SELinux status.
- **No label computation**: `seapp_contexts`, `file_contexts`,
  `genfscon`, `portcon`, `netifcon`, `nodecon` and dynamic transitions are not
  resolved by this CLI. Provide contexts directly.
- **Boolean values**: the policy's compiled/default boolean values are used;
  runtime boolean toggles are not exposed.
- **Static libsepol**: the evaluator is linked against `libsepol.a` from the
  build prefix, so the binary is self-contained (about 270 KB) but must be
  rebuilt if the pinned libsepol changes.
- **Policy versions**: libsepol 3.12.1 understands kernel policy versions
  30–35. Older/newer Android policies may be rejected with exit 2.
- **No type-attribute display or `neverallow` checks**: `info` reports symbol
  counts; it does not run full policy verification.
- `validate-context` error text on stderr comes from libsepol; the JSON only
  carries a generic error.

## Running the tests

```bash
cd termux-runtime
bash tests/test_selinux_evaluator.sh
```

Exit 0 means all checks passed; exit 77 with `SKIP:` means libsepol was not
available and could not be built (for example, offline without a cached
tarball). It never reports a false PASS in that case.

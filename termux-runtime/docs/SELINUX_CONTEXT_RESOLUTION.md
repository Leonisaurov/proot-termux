# SELinux contextual resolution and simulated libselinux interfaces

This document describes the contextual SELinux layer added on top of the
libsepol evaluator and AOSP policy packs. It separates four different things
that must never be conflated:

| Layer | What happens | Where | Classification |
|---|---|---|---|
| Kernel-applied policy | Real SELinux accessing decisions, enforcing=1, AVC mediation | opt-in microVM (`untrusted_app_27`, real Linux 6.6 kernel) | verified kernel enforcement |
| Seccomp-modeled decision | Global `link`/`linkat` -> `EACCES` in the fast profile's `-simulated-selinux` BPF variant, derived from the AOSP decision | fast backend, opt-in `--selinux simulated` | simulated, label-agnostic approximation |
| Contextual simulation | Label/context resolution, `seapp_contexts` selection, MCS levels, label queries, `restorecon` overlay, precomputed access masks | `termux-context`, TRCX/1 + TRDC/1 tables, Bionic preload shim | simulated userspace state; **not** a security boundary |
| Policy evaluation | AV/MLS/context/transition queries over the compiled AOSP kernel policy | `termux-selinux` (libsepol), one-shot or batch | `classification:"simulated"`, engine `libsepol` |

No fast/ns/PRoot backend output claims enforcing SELinux. `--selinux real`
remains rejected outside the microVM.

## 1. Reuse analysis: APKC work (`apkc-web`, branch `integracion-apkc-web`)

Reference artefacts inspected in the owner's repository:

- Workflow `.github/workflows/aosp-l612-selinux.yml` and historical run
  `49179452798`, artifact `l612-selinux-build`.
- It reconstructs **AOSP Android 8.0.0_r1 (API 26) AArch64** `libselinux` from
  pinned sources: `platform/external/selinux`
  `513d660a96626a5e00256986d7a45cff3044b70d`,
  `platform/external/pcre` `9501ba8e6c687f66fb3910d221d4504c7b895233`,
  `platform/external/boringssl` `2e8a405f1bd8f55597bd7e862e6507c15916417e`,
  `platform/system/core` `f6a78079a81a177a3edebc9980829cbf39bf6655`,
  `platform/bionic` `f711b078b9656f7dbb52a046a7f992a450e8fa13`, with exact
  source-closure ELF export/ABI comparison against the Android SDK API 26
  `libselinux.so`.
- Its differential probe loads `libselinux.so` and exercises
  `selabel_open(SELABEL_CTX_FILE, ...)`, `selabel_lookup` for regex/exact
  matches, missing file (`ENOENT`), unmatched path (`ENOENT`), and malformed
  `file_contexts`. It verifies provider dependencies
  (`libpcre2.so`, `libcrypto.so`, `libpackagelistparser.so`) and records
  implementation details such as the Oreo `fgets_unlocked` compatibility
  mapping and `-DUSE_PCRE2 -DNO_PERSISTENTLY_STORED_PATTERNS`.

What was reused, and what was deliberately not:

- **Reused as knowledge/contracts:** the `file_contexts` parsing and lookup
  semantics (anchored full-path match, exact over regex priority, mode
  filters, `ENOENT` on no match/`<<none>>`), the libselinux API surface worth
  supporting, and the differential fixture style. The findings are encoded in
  `tests/test_selinux_context.sh` and `src/termux-context.c`.
- **Not reused as binaries:** the old AArch64/API 26 `.so` is ABI- and
  version-specific, depends on PCRE2/crypto/packagelistparser, and is not a
  Termux/Android 13/14 host shim. It is not shipped or loaded anywhere in this
  repository.
- **Not replaced:** libsepol remains the authoritative userspace evaluator for
  policy decisions (`termux-selinux`). libselinux provides a different
  interface family (labels, file_contexts lookup, process/app contexts), so
  the new resolver implements that interface family over pinned AOSP sources
  rather than duplicating or replacing libsepol.
- **Dependencies:** the runtime resolver is self-contained (libc + POSIX
  regex); it adds no PCRE2/crypto dependency to the fast backend. The Bionic
  preload shim is built with the Android NDK for each target ABI
  (`scripts/build-selinux-shim.sh`) and loaded only for the opt-in
  `--selinux simulated` profile.

## 2. Compact contextual tables

Generated offline by `scripts/build-aosp-selinux-pack.py` from the same pinned
AOSP `system/sepolicy` sources as the policy binaries. Nothing is parsed from
text at runtime.

### TRCX/1 — label/context table (`contexts.bin`)

AOSP 13: 978 file rules, 36 seapp rules, 529 type names, 94.5 KB.
AOSP 14: 1040 file rules, 43 seapp rules, 542 type names, 100.9 KB.

- Header (96 bytes): magic `TRCX`, version 1, counts/offsets, embedded policy
  SHA-256 (must equal the pack policy hash).
- File-context specs: pattern, context, mode, kind, fixed literal prefix
  length, stem. Kinds: exact literal, literal prefix (`base` or `base/...`),
  raw literal prefix (`base` + any suffix), and anchored POSIX ERE.
- Runtime semantics mirror AOSP `libselinux`:
  - anchored full-path match, last matching rule wins;
  - specs without meta characters keep libselinux's exact-path priority even
    when they come from an alternation expansion (the generator tracks the
    original `hasMetaChars` solely for sort placement);
  - mode-specific entries (`--`, `-d`, `-l`, `-c`, `-b`, `-p`, `-s`) are
    filtered by the queried file type;
  - stem prefilter (`/system`, `/vendor`, `/data`, ...) like `label_file.c`;
  - leading `/(a|b)rest` alternations are expanded into equivalent concrete
    rules to preserve match order and avoid regex execution for the common
    vendor/odm/product/system_ext corpus; PCRE shorthands used by AOSP
    (`\d`) are translated to POSIX ERE at pack build time;
  - regexes are compiled lazily and only after mode, stem, and fixed-literal
    prefix checks pass.
- `seapp_contexts` rules are stored in AOSP `seapp_context_cmp` precedence
  order. Selectors: `user`, `seinfo`, `name`, `minTargetSdkVersion`,
  `isSystemServer`/`isPrivApp`, `isEphemeralApp`, `fromRunAs`, and the Android 14
  `isIsolatedComputeApp`/`isSdkSandboxNext` selectors (the latter two never
  match the generic app resolver). `seinfo` parsing follows
  `android_platform.c`: base seinfo before `:`, `:targetSdkVersion=N`,
  `:privapp`, `:ephemeralapp`, `:fromRunAs`.
- MCS level generation matches `set_range_from_level`:
  `levelFrom=app` -> `s0:c{appid&0xff},c{256+(appid>>8)}`,
  `levelFrom=user` -> `s0:c{512+(userid&0xff)},c{768+(userid>>8)}`,
  `levelFrom=all` -> both. `APP_UID=10001` -> appid 1, user 0 ->
  `s0:c1,c256,c512,c768`.
- Contextual file labels reproduce `restorecon_sb`/`pkgdir_selabel_lookup`:
  a normal `file_contexts` lookup first, then for app-data paths
  (`/data/data/<pkg>`, `/data/user/<n>/<pkg>`, `/data/user_de/<n>/<pkg>`,
  `/data/misc_ce|de/<n>/sdksandbox/<pkg>`) the `seapp_contexts` `type` rule is
  applied with the app's MCS categories, overriding the generic `/data`
  label. Examples:

  | Query | Result |
  |---|---|
  | `/system/bin/linker64` (file) | `u:object_r:system_linker_exec:s0` |
  | `/system/lib64/libc.so` | `u:object_r:system_lib_file:s0` |
  | `/system/lib64/bootstrap/libc.so` | `u:object_r:system_bootstrap_lib_file:s0` |
  | `/data/local/tmp/x` | `u:object_r:shell_data_file:s0` |
  | `/data/data/com.termux/files/usr/bin/bash` (uid 10001) | `u:object_r:app_data_file:s0:c1,c256,c512,c768` |
  | seapp domain, targetSdk 28 | `u:r:untrusted_app_27:s0:c1,c256,c512,c768` |
  | seapp domain, targetSdk 30 | `u:r:untrusted_app_30:s0:c1,c256,c512,c768` |
  | seapp domain, targetSdk 32 (AOSP 14) | `u:r:untrusted_app_32:s0:c1,c256,c512,c768` |

### TRDC/1 — precomputed access decision table (`decisions.bin`)

AOSP 13: 4 domains x 500 target types x 6 classes = 12000 masks (63.3 KB).
AOSP 14: 5 domains x 509 target types x 6 classes = 15270 masks (76.7 KB).

- Generated through the evaluator's batch mode (`termux-selinux batch`), one
  policy load per pack. Classes: `file`, `dir`, `lnk_file`, `chr_file`,
  `sock_file`, `fifo_file`. Target types come from file contexts and seapp
  types; target app-data types are evaluated with the source MCS level.
- Runtime lookup is a binary search on the sorted target type and a bit test
  (`ns_per_decision` ~0.15 us in-process). Unlisted domain/type/class/permission
  or an MLS level mismatch returns `EOPNOTSUPP`, never an implicit allow.
- `termux_policy.py validate --context-resolver` compares TRDC masks against
  the manifest's libsepol decisions for targetSdk 28/30 on every CI run.

## 3. Simulated libselinux shim and interfaces

`src/selinux-shim.c` + `src/termux-context-core.c` are compiled for Bionic
(`libtermux-selinux-sim-<arch>.so`) and preloaded only when the fast profile
runs with `--selinux simulated`. It reads the pack's `contexts.bin` and
`decisions.bin` read-only from a bind mount; the only writable state is a
per-run overlay file under guest `$PREFIX/tmp` that is removed after the run.
It never reads or writes host/guest `security.selinux` xattrs and never talks
to selinuxfs.

Interface coverage:

| Interface family | Functions | Source of answer |
|---|---|---|
| Status | `is_selinux_enabled`, `is_selinux_mls_enabled`, `security_getenforce` | device-compatible defaults: enabled=1, mls=0, enforce=-1 (physical Android app cannot read selinuxfs); `TERMUX_SELINUX_ENFORCE=1` overrides the simulated enforce flag |
| Process context | `getcon[_raw]`, `getpidcon[_raw]` (self), `setcon[_raw]`, `selinux_raw_to_trans_context`, `selinux_trans_to_raw_context` | `TERMUX_SELINUX_CONTEXT` / seapp resolution; self only |
| File labels | `lgetfilecon[_raw]`, `getfilecon[_raw]`, `fgetfilecon[_raw]` | TRCX contextual resolution + overlay, `ENOENT` if the file is absent |
| Simulated relabel | `setfilecon[_raw]`, `lsetfilecon[_raw]`, `fsetfilecon[_raw]`, `selinux_android_restorecon[_pkgdir]` | overlay state file only; no xattrs |
| Context validation | `security_check_context[_raw]` | structural + type membership in TRCX type table |
| Label handles | `selabel_open/lookup[_raw]/lookup_best_match[_raw]/partial_match/close/stats` | TRCX table for default; text `file_contexts` parser for `SELABEL_OPT_PATH` |
| matchpathcon | `matchpathcon[_init/_init_prefix/_fini/_index]` + `set_matchpathcon_*` | TRCX contextual resolution or explicit text path |
| Android helpers | `selinux_android_file_context_handle`, `selinux_android_set_sehandle`, `selinux_android_setcon`, `selinux_android_setcontext`, `selinux_android_context_with_level`, `selinux_android_restorecon`, `selinux_android_restorecon_pkgdir` | seapp/TRCX + overlay |
| Access decision | `selinux_check_access` | TRDC mask; `EACCES` on deny, `EOPNOTSUPP` if unlisted/mismatched |
| Memory | `freecon`, `freeconary` | libc free |

Not implemented/not overridden: kernel policy loading, kernel AVC/audit
interfaces (`avc_*`), `security_compute_*`, `security_load_policy`, boolean
interfaces, `getpeercon`, `setexeccon`/`fscreatecon` enforcement, Binder and
framework permission checks. Programs calling those either reach the guest's
real `libandroid-selinux.so` (which sees no selinuxfs) or get no simulated
answer; no result is mislabeled as kernel-enforced.

Errors are kept coherent: unmatched/missing file contexts return `ENOENT`
(observed APKC contract), invalid text regex returns `EINVAL`, missing
`file_contexts` file returns `ENOENT`, invalid context validation returns
`EINVAL`, TRDC denial returns `EACCES`, and unsupported questions return
`EOPNOTSUPP`.

## 4. Simulated restorecon

`termux-context restorecon --contexts contexts.bin --root DIR --state FILE
[--dry-run] [--verbose] [--uid U] [--package PKG] [--seinfo STR]` walks a test
tree using logical guest paths (`/` at `--root`), resolves each label, and
records changes in a private TSV overlay (`path<TAB>context`). A second run is
idempotent. `--dry-run` writes nothing. No real SELinux label is read or
changed; the test environment is host/rootfs files without `security.selinux`
modification.

## 5. CLI

```bash
termux policy resolve info
termux policy resolve file --path /system/bin/linker64 --mode file
termux policy resolve seapp --kind domain --uid 10001 \
  --seinfo default:targetSdkVersion=28 --package com.termux
termux policy resolve restorecon --root /tmp/tree --state /tmp/state.tsv --dry-run
# ordered batch resolution (stdin: mode<TAB>path; stdout: context or !errno)
printf 'file\t/system/bin/linker64\n' | termux policy resolve batch
termux policy decide --source u:r:untrusted_app_27:s0:c1,c256,c512,c768 \
  --target u:object_r:app_data_file:s0:c1,c256,c512,c768 --class file --perm link
termux policy decide --source ... --target ... --class file --perm read --perm execute_no_trans
```

All outputs carry `"classification":"simulated"`. Exit codes: 0 match/allow,
1 no match/denied, 2 error/unsupported. `termux-exit-code` semantics for
`decide` follow evaluator conventions.

## 6. Performance (local x86_64, paired/bench harness)

From `docs/bench-compat-results.csv` (`tests/bench_compat.py --reps 9`):

| Metric | p50 | Notes |
|---|---:|---|
| TRCX/1 file+app-data contextual lookup (in-process) | ~3.2 us | warm caches, includes path normalization, seapp override, allocation |
| TRCX/1 seapp resolve (in-process) | ~0.8 us | |
| TRDC/1 decision bit test (in-process) | ~0.15 us | |
| TRCX/1 CLI open + 20k lookups | ~129 ms | includes process start and 20k lookups |
| AOSP 13 policy load + eval (libsepol CLI) | ~15-16 ms | unchanged evaluator path; not used in the fast hot path |
| fast profile `--selinux simulated` vs off | ~44.4 vs 40.8 ms | ~+8.8% for plan sourcing, extra binds, shim preload and table open |

The contextual layer is opt-in (`--selinux simulated`); the default fast
profile pays no shim, bind, or table cost. If a workload needs lower overhead
it can run without `--selinux simulated` (labels unavailable, hardlink not
modeled) or use the evaluator/microVM for on-demand questions.

## 6.1 Physical-device contrast (2026-12-17, TX in Termux app process)

Observed on an authorized physical Android 13/API 33 aarch64 device
(targetSdk 28, SELinux domain `untrusted_app_27`, `Seccomp: 2`):

- **Context resolution matches exactly**: feeding the device app UID and
  `default:targetSdkVersion=28:complete` into `termux-context seapp` returns
  the same context as `/proc/self/attr/current` (domain `untrusted_app_27` and
  the device MCS category set). `termux-context file` returns the same labels
  as physical `getfilecon`: `/system/bin/linker64` ->
  `u:object_r:system_linker_exec:s0`, app-data temp dir/file ->
  `u:object_r:app_data_file:s0:<same app MCS level>`. All three comparisons
  are `VERIFIED_DEVICE` in `run_physical_device.py`.
- **Real libandroid-selinux interfaces** (Bionic library on device):
  `is_selinux_enabled()=1`; `is_selinux_mls_enabled()=0`;
  `security_getenforce()=-1` (app cannot read `/sys/fs/selinux/enforce` or
  `/sys/fs/selinux/mls`; errno unchanged); `getcon`/`getpidcon` return the
  exact app context; `getfilecon` reads xattr labels. `setfilecon` returns -1
  (even for the same label); `chcon -t app_data_file` is a successful no-op
  while `chcon -t system_file` is denied; `setfattr security.selinux` is
  denied. `selabel_open(NULL)` fails and `matchpathcon_init(explicit)` returns
  -1 because `/system/etc/selinux/*` is unreadable to the app; the TRCX table
  nevertheless resolves the same labels offline.
- **Engine correction**: the fast shim now matches the device-visible status
  defaults (`is_selinux_enabled`=1, `is_selinux_mls_enabled`=0,
  `security_getenforce`=-1) while keeping `TERMUX_SELINUX_ENFORCE=1` as an
  explicit override. Its offline TRCX label resolution, TRDC decisions and
  overlay `setfilecon` remain classified `VERIFIED_SIMULATION`/simulated,
  never kernel enforcement. The microVM and physical device both deny
  `link()` with EACCES on app data; the libsepol evaluator reproduces the
  targetSdk 28 allow(read, execute_no_trans)/deny(link) and targetSdk 30 W^X
  deny decisions (`POLICY_EVALUATED`).

## 7. Honest limitations

- Userspace simulation only; it is not an enforcing SELinux boundary.
- `file_contexts` matching uses POSIX ERE with AOSP's PCRE shorthands
  translated; PCRE2-only constructs outside the pinned AOSP corpus are not
  supported by the runtime parser (explicit text handles with such patterns
  fail with `EINVAL` at lookup, never silently match).
- The AOSP pack uses AOSP generic vendor rules, not OEM device policies.
- TRDC covers the listed app domains, target types, six file-like classes and
  the documented source level; other queries are reported unsupported.
- App-data labels use the simulated app UID (10001) and computed MCS
  categories by default; a physical device's package UID/categories differ
  (passing the real `--uid`/`--seinfo` reproduces them exactly, verified on
  device).
- Device status defaults (`mls=0`, `enforce=-1`) reflect the Android app's
  inability to read selinuxfs; `TERMUX_SELINUX_ENFORCE=1` explicitly opts into
  the simulated enforcing flag for callers/tests that need it.
- The shim's writable state is an overlay file, not a real inode label; other
  processes and the kernel do not see it.
- `security_check_context` validates syntax/types against the pack table, not
  full policy constraints; use `termux-selinux validate-context` for full
  libsepol validation.
- The microVM applies real kernel SELinux over **per-inode ext4 xattrs**
  computed by the image builder from TRCX/1 (uid 10001, targetSdk 28) — not a
  single mount context: `/system` targets keep `system_*`/`system_linker_exec`
  types, Termux app-data files carry `app_data_file` with the app MCS level,
  control files are `shell_data_file`, and device nodes carry their AOSP
  `*_device` labels (the PTY relay uses `/dev/trvm-console` labeled
  `owntty_device`, allowed to `untrusted_app_27`). Files created at runtime on
  the writable rootfs qcow2 overlay or ephemeral ext4 data image inherit their
  label through ext4/SELinux transitions; the base rootfs image is never
  relabeled in place. See `KERNEL_ACCELERATION.md`.
- `termux-context batch` delivers the same TRCX contextual resolution in one
  process for ordered `(mode, path)` lines (used by the rootfs image builder)
  and `test_selinux_context.sh` now cross-checks 155 TRDC masks against live
  libsepol evaluations across AOSP 13/14 domains/classes with zero mismatches.
  The guest shim probe covers label APIs (`selabel_lookup`, `matchpathcon`),
  TRDC allow/deny/unsupported (`EACCES`/`EOPNOTSUPP`) and `setfilecon`/restore
  overlay without touching real xattrs; these remain classification
  `simulated`/`VERIFIED_SIMULATION`, while the microVM enforces the kernel
  boundary (`VERIFIED_KERNEL`).

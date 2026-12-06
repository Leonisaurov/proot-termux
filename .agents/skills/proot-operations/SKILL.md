---
name: proot-operations
description: Use this skill to run, configure, debug, extend, build, or test the proot-termux PRoot fork. It covers guest/host path semantics, bindings, identity and permission emulation, QEMU, network and process isolation, resource limits, control-fd harnesses, and this repository's validation rules.
---

# PRoot Operations in proot-termux

Use this skill for work whose behavior belongs to PRoot itself or when a caller needs exact PRoot arguments. First read the repository's `AGENTS.md`; its current instructions are authoritative for branch, build, revision, path, and test policy.

## Identify the layer first

- **PRoot core** (`proot/src/`): generic path translation, bindings, syscall emulation, extensions, QEMU handoff, and CLI options.
- **Termux launcher** (`proot/bin/termux-isolated`): Termux-specific paths, defaults, and isolation preset. Test it through the launcher when changing its behavior.
- **Control API** (`proot/control-api/` and `--control-fd`): protocol codec and client. PRoot emits decisions; an external harness remains responsible for reading and answering them.
- **Tests and harnesses** (`proot/tests/`): choose the suite matching the layer. Do not replace a launcher or lifetime-aware harness test with a direct one-shot PRoot command.

Do not move Termux paths, integration defaults, authorization policy, or consumer presets into generic PRoot. A core feature should work without Termux and without the control API.

## Choose path mode before composing a command

Always label each path as **host** or **guest** before testing.

| Mode | Guest paths | Typical executable |
|---|---|---|
| Termux paths | `$PREFIX/bin/sh`, `$PREFIX/etc`, commonly `/data/data/com.termux/files/usr/...` | `proot/bin/termux-isolated --termux-paths` |
| Linux rootfs | `/bin/sh`, `/etc`, `/usr`, `/home` under the selected rootfs | `proot -r ROOTFS /bin/sh` |
| Host-style translated view | The requested path is translated through bindings | `proot -r ROOTFS -b HOST:GUEST COMMAND` |

Never assume `/bin`, `/etc`, `/usr`, or `/home` are guest paths in Termux-path mode. `/data` and `/storage` are not generic guest paths. `termux-isolated` masks storage by default; `--with-storage` opts into host Android storage, while `--storage-dir HOST_DIR` maps a selected host directory to `/storage/emulated/0` and its usual aliases. `--storage-read-only` makes that binding read-only. This remains an ordinary PRoot binding and does not emulate Android FUSE/scoped-storage behavior; never change host permissions to make a bind work.

### Rootfs and binding choices

- `-r ROOTFS` changes the guest root only. Add every required host binding explicitly.
- `-R ROOTFS` adds recommended host bindings such as `/etc`, `/dev`, `/proc`, `/sys`, `/tmp`, `/run`, and `$HOME`. Use it only when those host views are intended.
- `-S ROOTFS` is a package-install convenience: it implies fake root identity and a smaller recommended set of bindings. It still exposes those bound host paths.
- `-b HOST:GUEST` binds host content at a guest path. Treat it as an explicit host-data exposure. A trailing `!` on the guest destination disables symlink dereferencing.
- `--mbind HOST:GUEST` seeds the host directory from the guest directory before binding; it fails with `EEXIST` if the host directory already contains files.
- Recommended `/etc` binds are read-only by default. `--recommended-etc-rw` restores legacy write access; avoid it unless the caller needs it.

For `--isolated=fs`, do not accidentally reintroduce host paths through `-R`, `$HOME`, `/tmp`, or a broad bind. Use an explicit `-r` root and only the pseudo-filesystem or data binds the mode requires. Explain that `/proc`, `/dev`, `/sys`, and the host kernel can remain visible when bound; PRoot is not a kernel namespace or a complete security boundary.

## Compose safe, reproducible commands

Use Bash arrays when building argument lists. Avoid `eval` and concatenated command strings for user-supplied arguments. Keep the environment explicit for direct PRoot tests:

```bash
tmp_root="${TMPDIR:-/tmp}/proot-case"
mkdir -p "$tmp_root/tmp" "$tmp_root/runtime"
env -i PATH=/usr/bin:/bin \
  TMPDIR="$tmp_root/tmp" \
  PROOT_TMP_DIR="$tmp_root/tmp" \
  PROOT_RUNTIME_DIR="$tmp_root/runtime" \
  proot -r "$ROOTFS" /bin/sh -c 'printf "%s\n" "$PWD"'
```

`PROOT_TMP_DIR` and `PROOT_RUNTIME_DIR` are host-side writable paths. A guest `TMPDIR` may be different and must exist in the guest view. Use `$TMPDIR` in Termux; `/tmp` is only the Linux fallback.

For native same-architecture Bionic tracees, PRoot executes a generated loader from `PROOT_TMP_DIR`. If the guest must not see host `/tmp`, place that host-side directory inside the selected rootfs at a guest-visible location such as Termux `$PREFIX/tmp`; otherwise the Bionic process may fail while resolving `/proc/self/exe`.

For commands that cross an integration boundary, preserve each argument as one token. Prefer repeated `--proot-arg ARG` to a space-split `--proot-args` value when an argument can contain spaces.

## Discover and reason about features

Do not infer behavior from an option name alone. Inspect the built binary's `proot --help` and the source descriptor in `proot/src/cli/proot.h`; trace the handler, extension callback, and tests under `proot/src/extension/` and `proot/tests/`.

The fork includes these extension families: `net_policy`, `virtual_net`, `resource_limit`, `proc_isolation`, `fake_id0`, `kompat`, `port_switch`, `sysvipc`, `link2symlink`, `hidden_files`, `mountinfo`, `fix_symlink_size`, and `ashmem_memfd`. See the architecture notes in `AGENTS.md` and the test directory README for current contracts.

Useful option groups include:

- **Identity and file metadata:** `-0` / `--root-id`, `-i UID:GID` / `--change-id`, `--fake-permissions`, `--link2symlink`.
- **Visibility:** `--hide PATH`, `-H`, `--proc-isolated`, `--ptrace-isolated`, `--proc-isolation`.
- **Network:** `--net-policy off|deny|allow`, `--net-allow`, `--net-deny`, bind rules, `--proxy NAME`, `-p HOST:VIRTUAL`, and `--control-fd FD`.
- **Host syscall restrictions:** `--reboot-isolated`, `--swap-isolated`, `--kexec-isolated`, `--ioport-isolated`, `--bpf-isolated`, `--perf-isolated`, and `--handle-isolated`.
- **Resources:** `--cpu-limit`, `--single-core`, `--mem-limit`, `--nice`, `--fd-limit`, `--proc-limit`, and `--resource-isolated`.
- **Long-running supervision:** `--supervise` with a separate `--exec PID COMMAND` client.
- **Compatibility:** `-k RELEASE` for kernel-release compatibility and `-L` for symlink-size handling.

These are syscall/path emulations, not complete isolation. In particular, `-0` only fakes identity and selected operation results; it does not grant host root or reproduce all of `fakeroot`. Resource flags also have different sides: CPU affinity, nice, and FD limits affect the host PRoot/tracees; memory and process limits are enforced on guest tracees. Read `--help` and the relevant test before promising semantics.

### PRoot process filtering with QEMU user mode

When PRoot's `--proc-isolated`/process-isolation extension filters `/proc/self/maps`, 32-bit QEMU user-mode cannot reliably reserve a guest address base. In this repository, the Termux runtime rejects explicit `--isolated=proc` for ARMv7/i686 QEMU targets; its Android profile keeps other compatibility behaviors and leaves the host process view visible on those targets. Its `--isolated=namespaces` option is a Termux runtime wrapper, not a PRoot core feature: it creates user/mount/PID namespaces, mounts a namespace-local `/proc`, and implies filesystem/minimal-device views. `net` adds a network namespace. Check `termux doctor` before using it because host user-namespace policy may block the request. Keep this policy in the Termux adapter; do not add Termux-specific presets to PRoot itself.

### Network policy and control-fd

`--net-policy deny` blocks by default; allow rules cannot override deny rules. Domain rules are resolved by the tracer and fixed for the session. With `--control-fd`, wildcard destinations may be handed to the PRCT harness as unknown decisions, but the harness must still authorize them. Malformed messages, EOF, and timeouts fail closed. A unit test of the codec is not enough: test the live harness while PRoot is running.

## QEMU and architecture handoff

`-q QEMU_COMMAND` routes foreign guest executables through QEMU user mode. The legacy mode binds the host root at `/host-rootfs`; that is a broad exposure. The opt-in `--qemu-no-host-root` mode requires `-q` and a static executable without `PT_INTERP` or `DT_NEEDED`. It binds that emulator read-only at `/host-qemu` and avoids the implicit host-root binding. It does not isolate host kernel or bound pseudo-filesystems.

When a runtime explicitly selects a cross-architecture QEMU target, account for ELF machine families that overlap the host. On x86_64, PRoot may classify `EM_386` as a host ELF; use `PROOT_FORCE_FOREIGN_BINARY=1` when every guest executable must go through QEMU. Check the runtime matrix and QEMU preflight before attributing a launch failure to PRoot.

## Preflight, build, and test workflow

Before building or running a test, inspect the relevant code, scripts, workflows, and docs, then record a non-building preflight: `uname -m`, compiler/tool versions, available memory and disk, writable `TMPDIR`, cache/network availability, and the target environment. Diagnose failures before editing or rebuilding.

Build through the maintained script, never by invoking `make` directly:

```bash
# Linux x86_64 development build; no package or install.
TMPDIR=/tmp bash ./proot/scripts/build-native.sh --skip-package

# Termux build/install/package using the supported wrapper.
bash ./proot/scripts/build-native.sh -i

# Android package CI build.
./proot/ci/termux/scripts/run-docker.sh \
  ./proot/ci/termux/build-package.sh -I -a aarch64 --format pacman proot
```

Use `-j 2` or `--jobs 2` with a separate argument. Do not use `-j2`. Do not remove `target/`, build caches, or `sccache` without a demonstrated cause. If editing `proot/src/` or the package recipe, bump `TERMUX_PKG_REVISION` in `proot/ci/termux/packages/proot/build.sh` before committing, and keep `proot/scripts/build-native.sh` aligned.

Write regression scripts under the matching `proot/tests/<area>/test_*.sh` before running a new feature case. Include a preflight, temporary fixtures under `$TMPDIR`, host/guest path distinction, and cleanup. Start with the smallest relevant test, then add integration/protocol coverage. Useful selections:

```bash
bash -n proot/tests/proot/networking/test_net_policy.sh
git diff --check
./proot/tests/run.sh proot
./proot/tests/run.sh termux-isolated
./proot/tests/run.sh control-api
./proot/tests/run.sh harness
./proot/tests/run.sh all
```

The full suite can be expensive. Run only suites that match the changed layer first, but do not declare a change complete while a relevant regression or build failure is unresolved. Rootfs/Alpine-dependent tests may report a clean skip when their fixture is absent; distinguish that from a pass.

## Failure triage

1. Preserve the full error and exact command/environment.
2. Reproduce with the smallest command and decide whether the fault is PRoot, a wrapper, the guest binary/rootfs, the host kernel/seccomp, or the harness.
3. Confirm all paths exist in the correct host/guest view; inspect ELF machine and `PT_INTERP` for exec failures.
4. Check binds before diagnosing a missing file; a recommended bind or symlink can change the visible destination.
5. Check whether an option is host-side, guest-side, or merely an emulated return value.
6. Add a regression before changing a core callback; rerun the minimal test, relevant suite, and build.

Avoid claims that a passing rootfs command proves Android compatibility or a security sandbox. State which backend, architecture, kernel, bindings, and QEMU build were actually tested.

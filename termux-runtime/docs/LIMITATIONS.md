# Known limitations (explicit, per spec §21)

## Execution backends

1. **Direct native exec (`--backend native`)** is impossible on rootless hosts:
   the kernel requires `PT_INTERP=/system/bin/linker64` to exist at that
   absolute host path, and modern Bionic linkers refuse "linker runs program"
   argv-mode (verified: banner + exit 0, program not executed). Available only
   where the host already provides `/system/bin/linker64` (root provision).
2. **ns backend** requires `kernel.unprivileged_userns_clone`/`max_user_namespaces`
   to permit unprivileged user namespaces. On hosts where they are disabled,
   the proot backend is selected automatically (with its measured per-syscall
   cost — `termux doctor --json` reports the selection). The PRoot path can
   run Termux apt as uid 10001 without sudo.
3. **Sandbox hosts that block `uid_map` writes** (e.g. this CI environment's
   seccomp): the C launcher reports `map-write-failed` (exit 126) and the CLI
   falls back to `unshare --map-root-user`; the guest then runs as ns-root, and
   package tools need the uid shim (presenting the Termux app-uid 10001). On
   standard hosts the C launcher maps the guest to uid 10001 directly and no
   shim is used.
4. **Cross-arch runs need host QEMU and PRoot.** Supported Termux OCI targets
   are x86_64, AArch64, ARM (including ARMv7 aliases), and i686. QEMU user mode
   is slower than native execution. Legacy PRoot `-q` exposes the host root at
   `/host-rootfs`; `--isolated=fs` instead requests `--qemu-no-host-root`, which
   requires a QEMU executable without `PT_INTERP` or `DT_NEEDED` entries (a
   loader-free emulator). Dynamic emulators are rejected for filesystem-isolated
   cross-arch runs. This limits
   the guest filesystem view but is not a complete security sandbox. 32-bit
   ARM and i686 also need the host to permit QEMU's `personality(2)` calls. This
   Cloud host's seccomp policy denies them, so `termux doctor --arch armv7` and
   `termux doctor --arch i686` report QEMU as blocked. Those targets need a
   host/container policy that permits those calls.

## Fidelity / semantics

5. **Lite mode is not a security sandbox.** It exposes the host kernel, host
   devices (`/dev` rbind), and (unless `--isolated=fs`) the working directory
   tree. Spec §11 distinction: successful execution here does NOT prove a
   package works on an Android device.
6. **Android fidelity profile is validate-and-report only** in v0.1. Seccomp
   restriction emulation, Android permission semantics, and API-level behavior
   are roadmap items; nothing pretends to emulate them yet.
7. **Kernel seams differ from Android**: syscalls unavailable on Android
   (reboot via seccomp, accept() on arm64) may succeed in the ns backend since
   the guest sees a desktop Linux kernel. Packages relying on Android-specific
   behavior need the proot backend's emulation extensions (proc-isolated,
   virtual_net) — these are opt-in, not default.
8. **Provisioning-time adaptations** (documented in ARCHITECTURE.md): passwd
   entries for uid 0/10001, empty `resolv.conf`/`hosts` placeholders, uid shim
   copied into the prefix. These change the *runtime copy* only; genuine
   Termux binaries are never modified.
9. **listdir variance** in B4 (ns 2.6× host reference) is not yet explained
   with paired measurements; flagged for the CI harness rather than claimed
   as a property.

## Infrastructure

10. `ghcr.io/leonisaurov/package-builder` image inspection deferred (GHCR
    anonymous manifest API requires auth); the OCI pull path used for
    termux-docker will be reused once credentials are available.
11. Benchmarks in this v1 harness are single-run medians on a sandbox host;
    CI will use alternating paired runs (the repo's established methodology)
    and publish raw results.
12. apt caching/proxying (spec §15 resource efficiency: shared download caches,
    hardlink/reflink sharing across environments) is designed into the store
    layout (`envs/` CoW) but not yet implemented.
